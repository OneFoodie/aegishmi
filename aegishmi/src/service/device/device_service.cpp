#include "service/device/device_service.h"

#include "engine/facade/engine_facade.h"
#include "service/device/services/device_protocol_service.h"
#include "service/device/io_thread_pool.h"
#include "service/device/services/custom_device_service.h"
#include "service/device/services/eip_device_service.h"
#include "service/device/services/modbus_device_service.h"
#include "service/device/services/mqtt_device_service.h"
#include "service/device/services/opcua_device_service.h"
#include "service/device/services/scpi_device_service.h"
#include "service/device/services/secs_device_service.h"

#include <QDateTime>
#include <QMetaObject>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <chrono>

namespace aegis::service {

// =============================================================================
// 构造函数：创建共享收包 worker、启动通信线程、初始化心跳与重连调度。
// 具体协议客户端由各协议服务在首次连接时惰性创建。
// =============================================================================
DeviceService::DeviceService(QObject* parent, const core::DeviceConfig& config,
                             QThread* ioThread, bool engineProxy)
    : QObject(parent)
    , config_(config)
    , engineProxyMode_(engineProxy)
{
    if (engineProxyMode_)
        return; // v2 代理模式：不创建线程/协议服务/收包 worker

    // 线程归属：外部传入（IoThreadPool 借出）时共享，否则自建独占线程。
    if (ioThread != nullptr) {
        thread_ = ioThread;
        borrowedThread_ = true;
    } else {
        thread_ = new QThread(this);
    }

    // 摘要/统计/采集全部由收包 worker 处理，这里只创建并迁移到通信线程。
    ingest_ = new IngestWorker(config_, &ringPtr_, &lastInboundMs_, &hexLogging_, &captureStore_);
    ingest_->moveToThread(thread_);
    connect(thread_, &QThread::finished, ingest_, &QObject::deleteLater);
    connect(ingest_, &IngestWorker::summaryReady, this, &DeviceService::summaryReady,
            Qt::QueuedConnection);
    connect(ingest_, &IngestWorker::statsSnapshot, this, &DeviceService::onStatsSnapshot,
            Qt::QueuedConnection);
    connect(ingest_, &IngestWorker::logMessage, this, &DeviceService::logMessage,
            Qt::QueuedConnection);
    connect(ingest_, &IngestWorker::captureFinished, this,
            &DeviceService::onIngestCaptureFinished, Qt::QueuedConnection);
    // 连接建立后重置相对时间轴（worker 在通信线程内执行）。
    connect(this, &DeviceService::connectedChanged, ingest_,
            [this](bool connected, const QString&) {
                if (connected && ingest_ != nullptr)
                    ingest_->resetSession();
            },
            Qt::QueuedConnection);

    // 共享线程由线程池启动并常驻，这里不能重复 start。
    if (!borrowedThread_)
        thread_->start();

    // 链路心跳：连接建立后按周期检查入站活性（默认 5 秒一次）。
    heartbeatTimer_ = new QTimer(this);
    heartbeatTimer_->setInterval(heartbeatIntervalMs_);
    connect(heartbeatTimer_, &QTimer::timeout, this, &DeviceService::sendHeartbeat);
    connect(this, &DeviceService::connectedChanged, this,
            [this](bool connected, const QString&) {
                if (connected)
                    startHeartbeat();
                else
                    stopHeartbeat();
            });
}

// 析构：独占线程请求退出并等待；共享线程只摘除对象并释放引用。
DeviceService::~DeviceService()
{
    if (engineProxyMode_)
        return;
    flushIngestSummary(); // 退出前保存最后不完整的一秒

    if (borrowedThread_) {
        shutdownSharedThread();
        for (auto& service : services_)
            service.reset();
        activeService_ = nullptr;
        IoThreadPool::instance().release(thread_);
        thread_ = nullptr;
        return;
    }

    if (thread_ != nullptr) {
        // 先摘除环形缓冲，避免线程在退出过程中继续写入即将释放的内存。
        ringPtr_.store(nullptr, std::memory_order_release);
        thread_->quit(); // 请求事件循环退出
        if (!thread_->wait(3000)) {
            // 线程仍卡在阻塞调用里：再等一轮，仍未退出就放弃回收，
            // 避免析构一个仍在运行的 QThread 触发 Qt fatal。
            if (!thread_->wait(7000))
                thread_->setParent(nullptr); // 有意泄漏，优先保证不崩溃
        }
        thread_ = nullptr;
    }

    for (auto& service : services_)
        service.reset();
    activeService_ = nullptr;
}

// 共享线程析构：不能 quit 线程，但要保证 worker 不再写即将释放的环形缓冲，
// 且各通信客户端在所属线程内被删除（不能跨线程 delete）。
void DeviceService::shutdownSharedThread()
{
    if (thread_ == nullptr)
        return;

    if (ingest_ != nullptr && thread_->isRunning()) {
        QMetaObject::invokeMethod(ingest_, [this] {
            ringPtr_.store(nullptr, std::memory_order_release);
        }, Qt::BlockingQueuedConnection);
    }

    for (auto& service : services_) {
        if (service != nullptr)
            service->shutdownOnThread();
    }

    if (ingest_ != nullptr) {
        IngestWorker* worker = ingest_;
        ingest_ = nullptr;
        if (thread_->isRunning()) {
            QMetaObject::invokeMethod(worker, [worker] { worker->deleteLater(); },
                                      Qt::BlockingQueuedConnection);
        }
    }
}

void DeviceService::bindEngineProxy(engine::EngineFacade* engine, quint32 key)
{
    engineProxy_ = engine;
    engineKey_ = key;
}

void DeviceService::deliverConnectedChanged(bool connected, const QString& detail)
{
    if (engineProxyMode_ && engineProxy_ != nullptr)
        connected_.store(connected);
    emit connectedChanged(connected, detail);
}

void DeviceService::deliverSampleWindowReady(quint64 captureId, int channel,
                                             const QVector<qint16>& samples)
{
    emit sampleWindowReady(captureId, channel, samples);
}

void DeviceService::deliverSampleWindowFailed(quint64 captureId, const QString& reason)
{
    emit sampleWindowFailed(captureId, reason);
}

bool DeviceService::isConnected() const
{
    if (engineProxyMode_)
        return engineProxy_ != nullptr && engineProxy_->isLinkConnected(engineKey_);
    return connected_.load();
}

bool DeviceService::hasRing() const
{
    return ring_ != nullptr;
}

int DeviceService::reconnectAttempts() const
{
    if (engineProxyMode_)
        return engineProxy_ != nullptr ? engineProxy_->reconnectAttempts(engineKey_) : 0;
    return reconnectAttempt_;
}

core::ChunkRingBuffer* DeviceService::ring()
{
    if (engineProxyMode_)
        return engineProxy_ != nullptr ? engineProxy_->ring(engineKey_) : nullptr;
    if (ring_ == nullptr) {
        ring_ = std::make_unique<core::ChunkRingBuffer>(config_.channelCount, 512, 256);
        ringPtr_.store(ring_.get(), std::memory_order_release);
    }
    return ring_.get();
}

// =============================================================================
// 协议服务管理：按模式惰性创建独立服务，并连接其生命周期信号。
// =============================================================================
DeviceProtocolService* DeviceService::ensureService(ConnectionMode mode)
{
    const int index = static_cast<int>(mode);
    if (index < 0 || index >= kModeCount)
        return nullptr;
    if (services_[index] != nullptr)
        return services_[index].get();

    DeviceServiceContext context;
    context.thread = thread_;
    context.ingest = ingest_;
    context.acks = &acks_;
    context.config = &config_;
    context.hexLogging = &hexLogging_;
    context.lastInboundMs = &lastInboundMs_;

    std::unique_ptr<DeviceProtocolService> created;
    switch (mode) {
    case ConnectionMode::CustomProtocol:
        created = std::make_unique<CustomDeviceService>(context);
        break;
    case ConnectionMode::ModbusTcp:
        created = std::make_unique<ModbusDeviceService>(context, false);
        break;
    case ConnectionMode::ModbusRtu:
        created = std::make_unique<ModbusDeviceService>(context, true);
        break;
    case ConnectionMode::OpcUa:
        created = std::make_unique<OpcUaDeviceService>(context);
        break;
    case ConnectionMode::Scpi:
        created = std::make_unique<ScpiDeviceService>(context);
        break;
    case ConnectionMode::Mqtt:
        created = std::make_unique<MqttDeviceService>(context);
        break;
    case ConnectionMode::EthernetIp:
        created = std::make_unique<EipDeviceService>(context);
        break;
    case ConnectionMode::Secs:
        created = std::make_unique<SecsDeviceService>(context);
        break;
    }

    DeviceProtocolService* raw = created.get();
    connect(raw, &DeviceProtocolService::opened, this, &DeviceService::onProtocolOpened);
    connect(raw, &DeviceProtocolService::closed, this, &DeviceService::onProtocolClosed);
    connect(raw, &DeviceProtocolService::errorOccurred, this, &DeviceService::onProtocolError);
    connect(raw, &DeviceProtocolService::logMessage, this, &DeviceService::logMessage);

    if (auto* secs = dynamic_cast<SecsDeviceService*>(raw)) {
        connect(secs, &SecsDeviceService::probeEvent, this, &DeviceService::probeEvent);
        connect(secs, &SecsDeviceService::probeMetrics, this, &DeviceService::probeMetrics);
        connect(secs, &SecsDeviceService::probeStatus, this, &DeviceService::probeStatus);
        connect(secs, &SecsDeviceService::probeAlarm, this, &DeviceService::probeAlarm);
        connect(secs, &SecsDeviceService::probeOnlineResult, this,
                &DeviceService::probeOnlineResult);
        connect(secs, &SecsDeviceService::probeCommandResult, this,
                &DeviceService::probeCommandResult);
        connect(secs, &SecsDeviceService::probeRecipeResult, this,
                &DeviceService::probeRecipeResult);
        connect(secs, &SecsDeviceService::probeRecipeVerified, this,
                &DeviceService::probeRecipeVerified);
        connect(secs, &SecsDeviceService::probeTerminalMessage, this,
                &DeviceService::probeTerminalMessage);
        connect(secs, &SecsDeviceService::probeTerminalSent, this,
                &DeviceService::probeTerminalSent);
    }

    services_[index] = std::move(created);
    return raw;
}

void DeviceService::activateService(ConnectionMode mode, DeviceProtocolService* service)
{
    if (activeService_ != nullptr && activeService_ != service)
        activeService_->close();
    mode_ = mode;
    manualDisconnect_ = false;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;
    activeService_ = service;
}

void DeviceService::onProtocolOpened(const QString& detail, const QString& logText)
{
    connected_ = true;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;
    emit connectedChanged(true, detail);
    emit logMessage(logText);
}

void DeviceService::onProtocolClosed(const QString& logText)
{
    connected_ = false;
    flushIngestSummary(); // 断线前把不完整的一秒也存下来
    emit connectedChanged(false, QStringLiteral("未连接"));
    emit logMessage(logText);
    scheduleReconnect();
}

void DeviceService::onProtocolError(const QString& logText)
{
    emit logMessage(logText);
    scheduleReconnect();
}

// =============================================================================
// 各协议连接入口：委托给对应协议服务。
// =============================================================================
void DeviceService::connectTcp(const QString& host, quint16 port)
{
    if (engineProxyMode_)
        return;
    DeviceProtocolService* service = ensureService(ConnectionMode::CustomProtocol);
    activateService(ConnectionMode::CustomProtocol, service);
    if (thread_ == nullptr || !thread_->isRunning() || service == nullptr)
        return;
    static_cast<CustomDeviceService*>(service)->open(host, port);
}

void DeviceService::connectCustomSerial(const QString& portName, int baudRate)
{
    if (engineProxyMode_)
        return;
    DeviceProtocolService* service = ensureService(ConnectionMode::CustomProtocol);
    activateService(ConnectionMode::CustomProtocol, service);
    if (thread_ == nullptr || !thread_->isRunning() || service == nullptr)
        return;
    static_cast<CustomDeviceService*>(service)->openSerial(portName, baudRate);
}

void DeviceService::connectModbusTcp(const QString& host, quint16 port, int unitId)
{
    if (engineProxyMode_)
        return;
    DeviceProtocolService* service = ensureService(ConnectionMode::ModbusTcp);
    activateService(ConnectionMode::ModbusTcp, service);
    if (thread_ == nullptr || !thread_->isRunning() || service == nullptr)
        return;
    static_cast<ModbusDeviceService*>(service)->openTcp(host, port, unitId);
}

void DeviceService::connectModbusRtu(const QString& portName, int baudRate, int unitId)
{
    if (engineProxyMode_)
        return;
    DeviceProtocolService* service = ensureService(ConnectionMode::ModbusRtu);
    activateService(ConnectionMode::ModbusRtu, service);
    if (thread_ == nullptr || !thread_->isRunning() || service == nullptr)
        return;
    static_cast<ModbusDeviceService*>(service)->openRtu(portName, baudRate, unitId);
}

void DeviceService::connectOpcUa(const QString& endpoint)
{
    if (engineProxyMode_)
        return;
    DeviceProtocolService* service = ensureService(ConnectionMode::OpcUa);
    activateService(ConnectionMode::OpcUa, service);
    if (thread_ == nullptr || !thread_->isRunning() || service == nullptr)
        return;
    static_cast<OpcUaDeviceService*>(service)->open(endpoint);
}

void DeviceService::connectScpi(const QString& host, quint16 port,
                                const QString& measureCommand, int pollMs, double scale)
{
    if (engineProxyMode_)
        return;
    DeviceProtocolService* service = ensureService(ConnectionMode::Scpi);
    activateService(ConnectionMode::Scpi, service);
    if (thread_ == nullptr || !thread_->isRunning() || service == nullptr)
        return;
    static_cast<ScpiDeviceService*>(service)->open(host, port, measureCommand, pollMs, scale);
}

void DeviceService::connectMqtt(const QString& host, quint16 port, const QJsonObject& options)
{
    if (engineProxyMode_)
        return;
    DeviceProtocolService* service = ensureService(ConnectionMode::Mqtt);
    activateService(ConnectionMode::Mqtt, service);
    if (thread_ == nullptr || !thread_->isRunning() || service == nullptr)
        return;
    static_cast<MqttDeviceService*>(service)->open(host, port, options);
}

void DeviceService::connectEip(const QString& host, quint16 port, const QJsonObject& options)
{
    if (engineProxyMode_)
        return;
    DeviceProtocolService* service = ensureService(ConnectionMode::EthernetIp);
    activateService(ConnectionMode::EthernetIp, service);
    if (thread_ == nullptr || !thread_->isRunning() || service == nullptr)
        return;
    static_cast<EipDeviceService*>(service)->open(host, port, options);
}

void DeviceService::connectSecs(const QString& host, quint16 port, const QJsonObject& options)
{
    if (engineProxyMode_)
        return;
    DeviceProtocolService* service = ensureService(ConnectionMode::Secs);
    activateService(ConnectionMode::Secs, service);
    if (thread_ == nullptr || !thread_->isRunning() || service == nullptr)
        return;
    static_cast<SecsDeviceService*>(service)->open(host, port, options);
}

// =============================================================================
// 探针台控制：仅 SECS 协议服务支持。
// =============================================================================
SecsDeviceService* DeviceService::activeSecsService() const
{
    if (engineProxyMode_ || mode_.load() != ConnectionMode::Secs)
        return nullptr;
    return dynamic_cast<SecsDeviceService*>(activeService_);
}

void DeviceService::probeRequestOnline()
{
    SecsDeviceService* secs = activeSecsService();
    if (secs == nullptr) {
        emit probeOnlineResult(false, 0xFF);
        return;
    }
    secs->requestOnline();
}

void DeviceService::probeSendCommand(const QString& cpName,
                                     const QVector<QPair<QString, QString>>& params)
{
    SecsDeviceService* secs = activeSecsService();
    if (secs == nullptr) {
        emit probeCommandResult(cpName, false, QStringLiteral("当前链路不是 SECS"));
        return;
    }
    secs->sendRemoteCommand(cpName, params);
}

void DeviceService::probeDownloadRecipe(const QString& ppid, const QByteArray& content)
{
    SecsDeviceService* secs = activeSecsService();
    if (secs == nullptr) {
        emit probeRecipeResult(ppid, false, 0xFF);
        return;
    }
    secs->sendRecipe(ppid, content);
}

void DeviceService::probeSendTerminalMessage(const QString& text)
{
    SecsDeviceService* secs = activeSecsService();
    if (secs == nullptr) {
        emit probeTerminalSent(false);
        return;
    }
    secs->sendTerminalMessage(text);
}

void DeviceService::reportLinkUnavailable(const QString& reason)
{
    emit logMessage(reason);
    emit connectedChanged(false, reason);
}

void DeviceService::disconnectDevice()
{
    if (engineProxyMode_) {
        if (engineProxy_ != nullptr)
            engineProxy_->disconnectLink(engineKey_);
        return;
    }
    // 手动断开：禁止自动重连，并让已排队的重连定时器失效。
    manualDisconnect_ = true;
    reconnectPending_ = false;
    ++reconnectToken_;

    closeCurrentLink();
}

// 按当前协议关闭对应通信对象。
void DeviceService::closeCurrentLink()
{
    if (thread_ == nullptr || !thread_->isRunning())
        return;
    if (activeService_ != nullptr)
        activeService_->close();
}

// =============================================================================
// 自动重连
//
// 1/2/4/8/16/30 秒退避；每次安排都会自增 token，任何手动连接/断开都会让
// 旧定时器失效，避免"用户已放弃、后台还在重连"。
// =============================================================================
void DeviceService::scheduleReconnect()
{
    if (!autoReconnect_ || manualDisconnect_ || reconnectPending_)
        return;

    reconnectPending_ = true;
    const int token = ++reconnectToken_;
    const int attempt = reconnectAttempt_;
    const int delaySec = std::min(30, 1 << std::min(attempt, 4));

    emit logMessage(QStringLiteral("连接已断开，%1 秒后自动重连（第 %2 次）")
                        .arg(delaySec)
                        .arg(attempt + 1));

    QTimer::singleShot(delaySec * 1000, this, [this, token] {
        reconnectPending_ = false;
        if (token != reconnectToken_ || manualDisconnect_ || !autoReconnect_
            || connected_.load()) {
            return;
        }
        ++reconnectAttempt_;
        emit logMessage(QStringLiteral("正在自动重连…"));
        reopen();
    });
}

void DeviceService::reopen()
{
    if (thread_ == nullptr || !thread_->isRunning())
        return;
    if (activeService_ != nullptr)
        activeService_->reopen();
}

// =============================================================================
// 链路心跳（EQ-03）
//
// 自定义协议额外每 5 秒发送 Ping；OPC UA 不按入站静默超时；
// 其它协议由各自周期轮询/订阅产生入站数据，仅做超时判定。
// =============================================================================
void DeviceService::setHeartbeatTiming(int intervalMs, int timeoutMs)
{
    heartbeatIntervalMs_ = std::max(50, intervalMs);
    heartbeatTimeoutMs_ = std::max(heartbeatIntervalMs_ * 2, timeoutMs);
    if (heartbeatTimer_)
        heartbeatTimer_->setInterval(heartbeatIntervalMs_);
}

void DeviceService::startHeartbeat()
{
    if (!heartbeatTimer_)
        return;
    lastInboundMs_.store(QDateTime::currentMSecsSinceEpoch(), std::memory_order_relaxed);
    if (!heartbeatTimer_->isActive())
        heartbeatTimer_->start();
}

void DeviceService::stopHeartbeat()
{
    if (heartbeatTimer_)
        heartbeatTimer_->stop();
}

void DeviceService::sendHeartbeat()
{
    if (!connected_.load(std::memory_order_acquire))
        return;

    // OPC UA 订阅只在数值变化时回调，静态工况下长时间没有入站事件；
    // 链路活性由 UA 会话保活负责，这里不能用字节静默判定，否则会周期性误判断线。
    if (activeService_ != nullptr && !activeService_->supportsInboundTimeout())
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 lastInbound = lastInboundMs_.load(std::memory_order_relaxed);
    if (lastInbound == 0) {
        lastInboundMs_.store(now, std::memory_order_relaxed);
        return;
    }

    if (now - lastInbound > heartbeatTimeoutMs_) {
        const qint64 silentSec = (now - lastInbound) / 1000;
        stopHeartbeat();
        emit logMessage(QStringLiteral("链路 %1 秒无入站数据，判定心跳超时")
                            .arg(silentSec));

        // 与手动断开区分：这里要允许自动重连，因此不走 disconnectDevice()。
        closeCurrentLink();
        connected_ = false;
        manualDisconnect_ = false;
        reconnectPending_ = false;
        ++reconnectToken_;
        emit connectedChanged(false, QStringLiteral("心跳超时"));
        scheduleReconnect();
        return;
    }

    if (activeService_ != nullptr)
        activeService_->sendHeartbeat();
}

// =============================================================================
// 命令 / 版本查询：委托给当前激活协议服务。
// =============================================================================
bool DeviceService::sendCommand(test::DeviceCommand command, int channel, int value,
                                int timeoutMs, quint8& status, const QString& linkId)
{
    Q_UNUSED(linkId) // 每个 DeviceService 只负责一条链路，路由由 DeviceManager 完成
    if (engineProxyMode_)
        return engineProxy_ != nullptr
            && engineProxy_->sendCommand(engineKey_, command, channel, value,
                                         timeoutMs, status);
    if (!connected_)
        return false;
    if (activeService_ == nullptr)
        return false;
    return activeService_->sendCommand(command, channel, value, timeoutMs, status);
}

bool DeviceService::queryText(const QString& cmd, int timeoutMs,
                              QString* value, QString* errorMessage,
                              const QString& linkId)
{
    Q_UNUSED(linkId) // 每个 DeviceService 只负责一条链路，路由由 DeviceManager 完成
    if (engineProxyMode_) {
        if (engineProxy_ == nullptr)
            return false;
        return engineProxy_->queryText(engineKey_, cmd, timeoutMs, value, errorMessage);
    }
    auto fail = [errorMessage](const QString& reason) {
        if (errorMessage)
            *errorMessage = reason;
        return false;
    };

    if (!connected_.load())
        return fail(QStringLiteral("设备未连接"));
    if (activeService_ == nullptr)
        return fail(QStringLiteral("当前协议不支持版本读取"));
    return activeService_->queryText(cmd, timeoutMs, value, errorMessage);
}

// =============================================================================
// sampleWindow / requestSampleWindow：共享收包 worker 负责采集。
// =============================================================================
std::vector<std::int16_t> DeviceService::sampleWindow(int channel, int windowMs,
                                                      const QString& linkId)
{
    Q_UNUSED(linkId) // 路由由 DeviceManager 完成，本对象只对应一条链路
    if (engineProxyMode_)
        return engineProxy_ != nullptr
            ? engineProxy_->sampleWindow(engineKey_, channel, windowMs)
            : std::vector<std::int16_t>{};
    if (channel < 0 || channel >= config_.channelCount)
        return {};
    if (!connected_)
        return {};
    if (thread_ == nullptr || !thread_->isRunning() || ingest_ == nullptr)
        return {};

    const quint64 id = nextCaptureId_.fetch_add(1);
    {
        // 先登记"这是同步等待"，再投递；主线程的完成回调会跳过该 id。
        std::lock_guard<std::mutex> lock(syncCaptureMutex_);
        syncCaptureIds_.insert(id);
    }
    QMetaObject::invokeMethod(ingest_, [worker = ingest_, id, channel, windowMs] {
        worker->beginCapture(id, channel, windowMs);
    }, Qt::QueuedConnection);

    std::unique_lock<std::mutex> lock(captureStore_.mutex);
    const bool ready = captureStore_.cv.wait_for(
        lock, std::chrono::milliseconds(std::max(1, windowMs) + 300),
        [this, id] { return captureStore_.results.find(id) != captureStore_.results.end(); });

    if (!ready) {
        lock.unlock();
        {
            std::lock_guard<std::mutex> syncLock(syncCaptureMutex_);
            syncCaptureIds_.erase(id);
        }
        QMetaObject::invokeMethod(ingest_, [worker = ingest_, id] {
            worker->cancelCapture(id);
        }, Qt::QueuedConnection);
        return {};
    }

    CaptureResult result = std::move(captureStore_.results[id]);
    captureStore_.results.erase(id);
    lock.unlock();

    {
        std::lock_guard<std::mutex> syncLock(syncCaptureMutex_);
        syncCaptureIds_.erase(id);
    }

    return result.ok ? result.samples : std::vector<std::int16_t>{};
}

quint64 DeviceService::requestSampleWindow(int channel, int windowMs)
{
    if (engineProxyMode_)
        return engineProxy_ != nullptr
            ? engineProxy_->requestSampleWindow(engineKey_, channel, windowMs) : 0;
    if (channel < 0 || channel >= config_.channelCount)
        return 0;
    if (!connected_ || thread_ == nullptr || !thread_->isRunning() || ingest_ == nullptr)
        return 0;

    const quint64 id = nextCaptureId_.fetch_add(1);
    QMetaObject::invokeMethod(ingest_, [worker = ingest_, id, channel, windowMs] {
        worker->beginCapture(id, channel, windowMs);
    }, Qt::QueuedConnection);
    return id;
}

void DeviceService::cancelSampleWindow(quint64 captureId)
{
    if (captureId == 0)
        return;
    if (engineProxyMode_) {
        if (engineProxy_ != nullptr)
            engineProxy_->cancelSampleWindow(captureId);
        return;
    }
    canceledCaptures_.insert(captureId);
    if (ingest_ != nullptr) {
        QMetaObject::invokeMethod(ingest_, [worker = ingest_, captureId] {
            worker->cancelCapture(captureId);
        }, Qt::QueuedConnection);
    }
}

void DeviceService::onIngestCaptureFinished(quint64 captureId, int channel, bool ok,
                                            const QString& error)
{
    const auto canceled = canceledCaptures_.find(captureId);
    if (canceled != canceledCaptures_.end()) {
        canceledCaptures_.erase(canceled);
        return; // 主动取消，不向界面报失败
    }

    {
        // 同步等待的请求由等待线程自己取结果，这里不能抢先取走。
        std::lock_guard<std::mutex> lock(syncCaptureMutex_);
        const auto sync = syncCaptureIds_.find(captureId);
        if (sync != syncCaptureIds_.end()) {
            syncCaptureIds_.erase(sync);
            return;
        }
    }

    CaptureResult result;
    if (!captureStore_.take(captureId, result))
        return; // 已被同步调用方取走

    if (result.ok) {
        QVector<qint16> samples;
        samples.reserve(static_cast<int>(result.samples.size()));
        for (const std::int16_t value : result.samples)
            samples.append(static_cast<qint16>(value));
        emit sampleWindowReady(captureId, channel, samples);
    } else {
        emit sampleWindowFailed(captureId, result.error.isEmpty() ? error : result.error);
    }
}

void DeviceService::onStatsSnapshot(const aegis::service::DeviceStats& stats)
{
    std::lock_guard<std::mutex> lock(statsMutex_);
    statsCache_ = stats;
}

DeviceStats DeviceService::stats() const
{
    if (engineProxyMode_)
        return engineProxy_ != nullptr ? engineProxy_->linkStats(engineKey_)
                                       : DeviceStats{};
    std::lock_guard<std::mutex> lock(statsMutex_);
    return statsCache_;
}

void DeviceService::flushIngestSummary()
{
    if (ingest_ == nullptr || thread_ == nullptr || !thread_->isRunning())
        return;
    if (QThread::currentThread() == thread_)
        return; // 已经在通信线程内，避免自投递死锁

    QMetaObject::invokeMethod(ingest_, [worker = ingest_] { worker->flushSummary(); },
                              Qt::BlockingQueuedConnection);
}

int DeviceService::sampleRateHz(const QString& linkId) const
{
    Q_UNUSED(linkId)
    if (engineProxyMode_)
        return engineProxy_ != nullptr ? engineProxy_->sampleRateHz(engineKey_) : 0;
    if (activeService_ != nullptr)
        return activeService_->sampleRateHz();
    return config_.sampleRateHz;
}

// =============================================================================
// runMotion / abortMotion：委托给当前协议服务（仅自定义协议支持）。
// =============================================================================
test::MotionOutcome DeviceService::runMotion(const test::MotionSpec& spec,
                                             const QString& linkId)
{
    Q_UNUSED(linkId) // 运动走本服务自己的控制通道，不跨链路路由
    if (engineProxyMode_) {
        test::MotionOutcome outcome;
        outcome.error = QStringLiteral("v2 引擎暂不提供流式运动控制，请切换 AEGIS_ENGINE=legacy");
        return outcome;
    }
    if (activeService_ == nullptr) {
        test::MotionOutcome outcome;
        outcome.error = QStringLiteral("运动控制仅支持自定义帧协议链路");
        return outcome;
    }
    return activeService_->runMotion(spec);
}

void DeviceService::abortMotion(const QString& linkId)
{
    Q_UNUSED(linkId)
    if (engineProxyMode_)
        return;
    if (activeService_ != nullptr)
        activeService_->abortMotion();
}

// 链路健康：入站时间由收包 worker 写入原子变量，界面线程直接读取。
qint64 DeviceService::lastInboundAgeMs() const
{
    if (engineProxyMode_)
        return engineProxy_ != nullptr ? engineProxy_->lastInboundAgeMs(engineKey_) : -1;
    const qint64 lastInbound = lastInboundMs_.load(std::memory_order_relaxed);
    if (lastInbound <= 0)
        return -1;
    return std::max<qint64>(0, QDateTime::currentMSecsSinceEpoch() - lastInbound);
}

} // namespace aegis::service
