#include "service/device_service.h"

#include "engine/engine_facade.h"

#include "control/motion_controller.h" // 实时闭环运动控制（motion 步骤）
#include "infra/eip_client.h"        // EtherNet/IP CIP 显式报文
#include "infra/secs_client.h"       // SECS/GEM（HSMS-SS）半导体设备
#include "infra/modbus_rtu_client.h" // Modbus RTU 主站
#include "infra/modbus_tcp_client.h" // Modbus TCP 主站
#include "infra/mqtt_client.h"       // MQTT 3.1.1 客户端
#include "infra/opcua_client.h"      // OPC UA 客户端
#include "infra/scpi_client.h"       // SCPI 仪器客户端（TCP）
#include "infra/tcp_transport.h"     // 需要完整类型才能 new 和连接信号
#include "protocol/eip_cip.h"         // EtherNet/IP 数据类型常量
#include "protocol/frame_codec.h"     // 自定义帧编解码（心跳/命令发送）
#include "protocol/probe_contract.h"  // 探针台 SVID 下标/CEID/ALID 契约
#include "service/io_thread_pool.h"   // 共享 I/O 线程的引用释放

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QMetaObject> // QMetaObject::invokeMethod：跨线程调用槽函数
#include <QTimer>

#include <algorithm> // std::clamp / std::max
#include <chrono>    // 等待超时
#include <cmath>     // std::abs

namespace aegis::service {

namespace {
// 版本寄存器约定（详见 docs/07 4.1）：
//   保持寄存器 0x0100 起 12 个 = 24 字节，大端 ASCII，NUL 之后的内容忽略。
constexpr quint16 kVersionRegisterAddress = 0x0100;
constexpr quint16 kVersionRegisterCount = 12;

// 把版本寄存器解码成文本（去掉 NUL 之后的填充）。
QString decodeVersionRegisters(const QVector<quint16>& registers)
{
    QByteArray raw;
    raw.reserve(registers.size() * 2);
    for (const quint16 value : registers) {
        raw.append(static_cast<char>((value >> 8) & 0xFF));
        raw.append(static_cast<char>(value & 0xFF));
    }

    const int nul = raw.indexOf('\0');
    if (nul >= 0)
        raw.truncate(nul);
    return QString::fromUtf8(raw).trimmed();
}
} // namespace

// =============================================================================
// 构造函数：创建通信对象、迁移到子线程、建立信号槽连接、启动线程
// =============================================================================
DeviceService::DeviceService(QObject* parent, const core::DeviceConfig& config,
                             QThread* ioThread, bool engineProxy)
    : QObject(parent)
    , config_(config)
    , engineProxyMode_(engineProxy)
{
    if (engineProxyMode_)
        return; // v2 代理模式：不创建线程/协议对象/收包 worker

    // 线程归属：外部传入（IoThreadPool 借出）时共享，否则自建独占线程。
    if (ioThread != nullptr) {
        thread_ = ioThread;
        borrowedThread_ = true;
    } else {
        thread_ = new QThread(this);
    }

    // 摘要/统计/采集全部由收包 worker 处理，这里只创建并迁移到通信线程。
    // 1) 创建通信对象。注意：此时它仍属于主线程。
    transport_ = new infra::TcpTransport();

    // 2) 把对象"移动"到子线程。
    //    之后它的槽函数会在子线程执行，内部 socket 的 readyRead 也在子线程触发。
    transport_->moveToThread(thread_);

    // 3) 线程结束时删除通信对象，避免泄漏。
    //    QThread::finished 在子线程事件循环退出时发出。
    connect(thread_, &QThread::finished, transport_, &QObject::deleteLater);

    // 4) 连接成功：更新状态并通知界面。
    //    Qt::QueuedConnection 表示"把调用排到接收者所在线程的事件队列里执行"，
    //    这里是主线程。跨线程时必须用队列连接，否则会在子线程直接操作 UI，导致崩溃。
    connect(transport_, &infra::TcpTransport::opened, this, [this] {
        connected_ = true;
        reconnectAttempt_ = 0;
        reconnectPending_ = false;
        ++reconnectToken_;
        emit connectedChanged(true, QStringLiteral("已连接"));
        emit logMessage(QStringLiteral("TCP 连接建立"));
    }, Qt::QueuedConnection);

    // 5) 连接断开：同样回到主线程处理。
    connect(transport_, &infra::TcpTransport::closed, this, [this] {
        connected_ = false;
        flushIngestSummary(); // 断线前把不完整的一秒也存下来
        emit connectedChanged(false, QStringLiteral("未连接"));
        emit logMessage(QStringLiteral("TCP 连接断开"));
        scheduleReconnect();
    }, Qt::QueuedConnection);

    // 6) 网络错误：只记录日志；连接状态由 opened/closed 负责维护。
    connect(transport_, &infra::TcpTransport::failed, this, [this](const QString& reason) {
        emit logMessage(QStringLiteral("网络错误: ") + reason);
        scheduleReconnect();
    }, Qt::QueuedConnection);

    // 7) 收到字节：直接在通信线程内交给收包 worker 解析（同线程直连，零跨线程拷贝）。
    ingest_ = new IngestWorker(config_, &ringPtr_, &lastInboundMs_, &hexLogging_, &captureStore_);
    ingest_->moveToThread(thread_);
    connect(thread_, &QThread::finished, ingest_, &QObject::deleteLater);
    connect(ingest_, &IngestWorker::summaryReady, this, &DeviceService::summaryReady,
            Qt::QueuedConnection);
    connect(ingest_, &IngestWorker::statsSnapshot, this, &DeviceService::onStatsSnapshot,
            Qt::QueuedConnection);
    connect(ingest_, &IngestWorker::infoFrame, this, &DeviceService::onCustomInfoFrame,
            Qt::QueuedConnection);
    connect(ingest_, &IngestWorker::ackFrame, this, &DeviceService::onCustomAckFrame,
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
    connect(transport_, &infra::TcpTransport::bytesReceived,
            ingest_, &IngestWorker::onBytes, Qt::DirectConnection);

    // 8) 启动线程事件循环。此后 moveToThread 过去的对象才开始"活"在子线程。
    //    共享线程由线程池启动并常驻，这里不能重复 start。
    if (!borrowedThread_)
        thread_->start();

    // 9) Modbus TCP 主站：与自定义协议并存，按界面选择的模式使用。
    modbus_ = new infra::ModbusTcpClient();
    modbus_->moveToThread(thread_);
    connect(thread_, &QThread::finished, modbus_, &QObject::deleteLater);

    connect(modbus_, &infra::ModbusTcpClient::opened, this, [this] {
        connected_ = true;
        reconnectAttempt_ = 0;
        reconnectPending_ = false;
        ++reconnectToken_;
        emit connectedChanged(true, QStringLiteral("已连接（Modbus TCP）"));
        emit logMessage(QStringLiteral("Modbus TCP 连接建立"));
    }, Qt::QueuedConnection);

    connect(modbus_, &infra::ModbusTcpClient::closed, this, [this] {
        connected_ = false;
        flushIngestSummary();
        emit connectedChanged(false, QStringLiteral("未连接"));
        emit logMessage(QStringLiteral("Modbus TCP 连接断开"));
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(modbus_, &infra::ModbusTcpClient::failed, this, [this](const QString& reason) {
        emit logMessage(QStringLiteral("Modbus 错误：") + reason);
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(modbus_, &infra::ModbusTcpClient::registersUpdated,
            ingest_, &IngestWorker::onRegisters, Qt::DirectConnection);
    connect(modbus_, &infra::ModbusTcpClient::writeCompleted,
            this, &DeviceService::onWriteCompleted, Qt::QueuedConnection);
    connect(modbus_, &infra::ModbusTcpClient::readCompleted,
            this, &DeviceService::onModbusReadCompleted, Qt::QueuedConnection);

    // 10) Modbus RTU 主站（串口），结构与 TCP 版一致。
    rtu_ = new infra::ModbusRtuClient();
    rtu_->moveToThread(thread_);
    connect(thread_, &QThread::finished, rtu_, &QObject::deleteLater);

    connect(rtu_, &infra::ModbusRtuClient::opened, this, [this] {
        connected_ = true;
        reconnectAttempt_ = 0;
        reconnectPending_ = false;
        ++reconnectToken_;
        emit connectedChanged(true, QStringLiteral("已连接（Modbus RTU）"));
        emit logMessage(QStringLiteral("Modbus RTU 串口已打开"));
    }, Qt::QueuedConnection);

    connect(rtu_, &infra::ModbusRtuClient::closed, this, [this] {
        connected_ = false;
        flushIngestSummary();
        emit connectedChanged(false, QStringLiteral("未连接"));
        emit logMessage(QStringLiteral("Modbus RTU 连接关闭"));
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(rtu_, &infra::ModbusRtuClient::failed, this, [this](const QString& reason) {
        emit logMessage(QStringLiteral("Modbus RTU 错误：") + reason);
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(rtu_, &infra::ModbusRtuClient::registersUpdated,
            ingest_, &IngestWorker::onRegisters, Qt::DirectConnection);
    connect(rtu_, &infra::ModbusRtuClient::writeCompleted,
            this, &DeviceService::onWriteCompleted, Qt::QueuedConnection);
    connect(rtu_, &infra::ModbusRtuClient::readCompleted,
            this, &DeviceService::onModbusReadCompleted, Qt::QueuedConnection);

    // 11) OPC UA 客户端。
    opcua_ = new infra::OpcUaClient();
    opcua_->moveToThread(thread_);
    connect(thread_, &QThread::finished, opcua_, &QObject::deleteLater);

    connect(opcua_, &infra::OpcUaClient::opened, this, [this] {
        connected_ = true;
        reconnectAttempt_ = 0;
        reconnectPending_ = false;
        ++reconnectToken_;
        emit connectedChanged(true, QStringLiteral("已连接（OPC UA）"));
        emit logMessage(QStringLiteral("OPC UA 会话建立"));
    }, Qt::QueuedConnection);

    connect(opcua_, &infra::OpcUaClient::closed, this, [this] {
        connected_ = false;
        flushIngestSummary();
        emit connectedChanged(false, QStringLiteral("未连接"));
        emit logMessage(QStringLiteral("OPC UA 会话关闭"));
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(opcua_, &infra::OpcUaClient::failed, this, [this](const QString& reason) {
        emit logMessage(QStringLiteral("OPC UA 错误：") + reason);
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(opcua_, &infra::OpcUaClient::valuesUpdated,
            ingest_, &IngestWorker::onScalarValues, Qt::DirectConnection);
    connect(opcua_, &infra::OpcUaClient::writeCompleted,
            this, &DeviceService::onWriteCompleted, Qt::QueuedConnection);
    connect(opcua_, &infra::OpcUaClient::readCompleted,
            this, &DeviceService::onOpcUaReadCompleted, Qt::QueuedConnection);

    // 12) SCPI 仪器客户端（SCPI-RAW over TCP，默认端口 5025）。
    //     周期查询结果作为 CH0 的采样点，复用"寄存器值 → 采样块"的入库链路。
    scpi_ = new infra::ScpiClient();
    scpi_->moveToThread(thread_);
    connect(thread_, &QThread::finished, scpi_, &QObject::deleteLater);

    connect(scpi_, &infra::ScpiClient::opened, this, [this] {
        connected_ = true;
        reconnectAttempt_ = 0;
        reconnectPending_ = false;
        ++reconnectToken_;
        emit connectedChanged(true, QStringLiteral("已连接（SCPI）"));
        emit logMessage(QStringLiteral("SCPI 仪器连接建立"));
    }, Qt::QueuedConnection);

    connect(scpi_, &infra::ScpiClient::closed, this, [this] {
        connected_ = false;
        flushIngestSummary();
        emit connectedChanged(false, QStringLiteral("未连接"));
        emit logMessage(QStringLiteral("SCPI 仪器连接断开"));
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(scpi_, &infra::ScpiClient::failed, this, [this](const QString& reason) {
        emit logMessage(QStringLiteral("SCPI 错误：") + reason);
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(scpi_, &infra::ScpiClient::queryCompleted,
            this, &DeviceService::onScpiQueryCompleted, Qt::QueuedConnection);
    connect(scpi_, &infra::ScpiClient::measurement,
            ingest_, [this](double value) {
                if (ingest_ != nullptr)
                    ingest_->onScpiMeasurement(value, lastScpiScale_.load());
            }, Qt::DirectConnection);

    // 13) MQTT 3.1.1 客户端：订阅数据主题，把 JSON 字段映射成一行采样。
    mqtt_ = new infra::MqttClient();
    mqtt_->moveToThread(thread_);
    connect(thread_, &QThread::finished, mqtt_, &QObject::deleteLater);

    connect(mqtt_, &infra::MqttClient::opened, this, [this] {
        connected_ = true;
        reconnectAttempt_ = 0;
        reconnectPending_ = false;
        ++reconnectToken_;
        emit connectedChanged(true, QStringLiteral("已连接（MQTT）"));
        emit logMessage(QStringLiteral("MQTT 会话建立"));
    }, Qt::QueuedConnection);

    connect(mqtt_, &infra::MqttClient::closed, this, [this] {
        connected_ = false;
        flushIngestSummary();
        emit connectedChanged(false, QStringLiteral("未连接"));
        emit logMessage(QStringLiteral("MQTT 会话断开"));
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(mqtt_, &infra::MqttClient::failed, this, [this](const QString& reason) {
        emit logMessage(QStringLiteral("MQTT 错误：") + reason);
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(mqtt_, &infra::MqttClient::valuesUpdated,
            ingest_, &IngestWorker::onScalarValues, Qt::DirectConnection);
    connect(mqtt_, &infra::MqttClient::writeCompleted,
            this, &DeviceService::onWriteCompleted, Qt::QueuedConnection);
    connect(mqtt_, &infra::MqttClient::readCompleted,
            this, &DeviceService::onOpcUaReadCompleted, Qt::QueuedConnection);

    // 14) EtherNet/IP：周期 Read Tag，结果按标签顺序映射为一行采样。
    eip_ = new infra::EipClient();
    eip_->moveToThread(thread_);
    connect(thread_, &QThread::finished, eip_, &QObject::deleteLater);

    connect(eip_, &infra::EipClient::opened, this, [this] {
        connected_ = true;
        reconnectAttempt_ = 0;
        reconnectPending_ = false;
        ++reconnectToken_;
        emit connectedChanged(true, QStringLiteral("已连接（EtherNet/IP）"));
        emit logMessage(QStringLiteral("EtherNet/IP 会话建立"));
    }, Qt::QueuedConnection);

    connect(eip_, &infra::EipClient::closed, this, [this] {
        connected_ = false;
        flushIngestSummary();
        emit connectedChanged(false, QStringLiteral("未连接"));
        emit logMessage(QStringLiteral("EtherNet/IP 会话断开"));
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(eip_, &infra::EipClient::failed, this, [this](const QString& reason) {
        emit logMessage(QStringLiteral("EtherNet/IP 错误：") + reason);
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(eip_, &infra::EipClient::valuesUpdated,
            ingest_, &IngestWorker::onScalarValues, Qt::DirectConnection);
    connect(eip_, &infra::EipClient::writeCompleted,
            this, &DeviceService::onWriteCompleted, Qt::QueuedConnection);
    connect(eip_, &infra::EipClient::readCompleted,
            this, &DeviceService::onOpcUaReadCompleted, Qt::QueuedConnection);

    // 15) SECS/GEM（HSMS-SS）客户端：Select → S1F13 → S1F3 轮询，
    //     接收 S6F11 事件与 S5F1 报警；数值同样走标量入库链路。
    secs_ = new infra::SecsClient();
    secs_->moveToThread(thread_);
    connect(thread_, &QThread::finished, secs_, &QObject::deleteLater);

    connect(secs_, &infra::SecsClient::opened, this, [this] {
        connected_ = true;
        reconnectAttempt_ = 0;
        reconnectPending_ = false;
        ++reconnectToken_;
        emit connectedChanged(true, QStringLiteral("已连接（SECS/GEM）"));
        emit logMessage(QStringLiteral("SECS/GEM 会话建立"));
    }, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::closed, this, [this] {
        connected_ = false;
        flushIngestSummary();
        emit connectedChanged(false, QStringLiteral("未连接"));
        emit logMessage(QStringLiteral("SECS/GEM 会话断开"));
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::failed, this, [this](const QString& reason) {
        emit logMessage(QStringLiteral("SECS/GEM 错误：") + reason);
        scheduleReconnect();
    }, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::valuesUpdated,
            ingest_, &IngestWorker::onScalarValues, Qt::DirectConnection);

    // 探针台指标：按 probe_contract.h 的 SVID 下标取温度、接触电阻与点位。
    connect(secs_, &infra::SecsClient::valuesUpdated, this,
            [this](const QVector<double>& values, qint64) {
                if (values.size() <= protocol::probe::kWaferNo)
                    return;
                emit probeMetrics(values.at(protocol::probe::kChuckTemp),
                                  values.at(protocol::probe::kContactR),
                                  static_cast<int>(values.at(protocol::probe::kWaferNo)),
                                  static_cast<int>(values.at(protocol::probe::kDieX)),
                                  static_cast<int>(values.at(protocol::probe::kDieY)));
            }, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::statusValues, this,
            &DeviceService::probeStatus, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::alarmRaised, this,
            &DeviceService::probeAlarm, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::onlineRequestFinished, this,
            [this](bool accepted, quint8 ack) { emit probeOnlineResult(accepted, ack); },
            Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::remoteCommandFinished, this,
            [this](const QString& cpName, bool accepted, quint8, const QString& detail) {
                emit probeCommandResult(cpName, accepted, detail);
            }, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::recipeSendFinished, this,
            [this](const QString& ppid, bool accepted, quint8 ackc7) {
                emit probeRecipeResult(ppid, accepted, ackc7);
            }, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::recipeVerified, this,
            [this](const QString& ppid, bool match, const QString& detail) {
                emit probeRecipeVerified(ppid, match, detail);
            }, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::terminalMessage, this,
            &DeviceService::probeTerminalMessage, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::terminalMessageSent, this,
            &DeviceService::probeTerminalSent, Qt::QueuedConnection);

    // 通用 S6F11 事件：只有探针台的 CEID 才转成 probeEvent，其余由上层忽略/扩展。
    connect(secs_, &infra::SecsClient::eventReport, this,
            [this](quint32 ceid, const QVector<double>& values, const QStringList&, bool hasPass,
                   bool pass) {
                if (ceid != protocol::probe::kCeidDieDone
                    && ceid != protocol::probe::kCeidWaferDone) {
                    return;
                }
                if (values.size() <= protocol::probe::kWaferNo)
                    return;
                const int dieX = static_cast<int>(values.at(protocol::probe::kDieX));
                const int dieY = static_cast<int>(values.at(protocol::probe::kDieY));
                const int waferNo = static_cast<int>(values.at(protocol::probe::kWaferNo));
                emit probeEvent(waferNo, dieX, dieY, hasPass ? pass : true);
            }, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::alarmRaised, this,
            [this](quint32 alid, bool set, const QString& text) {
                emit logMessage(QStringLiteral("SECS 报警 ALID %1：%2 %3")
                                    .arg(alid)
                                    .arg(set ? QStringLiteral("发生") : QStringLiteral("清除"),
                                         text));
            }, Qt::QueuedConnection);

    connect(secs_, &infra::SecsClient::logMessage, this,
            &DeviceService::logMessage, Qt::QueuedConnection);

    // 16) 链路心跳：连接建立后按周期检查入站活性（默认 5 秒一次）。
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
// 顺序很重要：必须先停线程，否则子线程可能还在回调已销毁的对象。
DeviceService::~DeviceService()
{
    if (engineProxyMode_)
        return;
    flushIngestSummary(); // 退出前保存最后不完整的一秒
    delete motion_;       // 停掉实时控制线程（内部 join 后再释放）
    motion_ = nullptr;

    if (borrowedThread_) {
        shutdownSharedThread();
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
        thread_ = nullptr; // 成功退出后随基类析构释放
    }
}

// 共享线程析构：不能 quit 线程，但要保证 worker 不再写即将释放的环形缓冲，
// 且各通信对象在所属线程内被删除（不能跨线程 delete）。
void DeviceService::shutdownSharedThread()
{
    if (thread_ == nullptr || ingest_ == nullptr)
        return;

    QMetaObject::invokeMethod(ingest_, [this] {
        ringPtr_.store(nullptr, std::memory_order_release);
        const QList<QObject*> objects{
            transport_, modbus_, rtu_, opcua_, scpi_, mqtt_, eip_, secs_, ingest_};
        for (QObject* object : objects) {
            if (object != nullptr)
                object->deleteLater();
        }
    }, Qt::BlockingQueuedConnection);

    transport_ = nullptr;
    modbus_ = nullptr;
    rtu_ = nullptr;
    opcua_ = nullptr;
    scpi_ = nullptr;
    mqtt_ = nullptr;
    eip_ = nullptr;
    secs_ = nullptr;
    ingest_ = nullptr;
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
    if (engineProxyMode_)
        return ring_ != nullptr;
    return ring_ != nullptr;
}

int DeviceService::reconnectAttempts() const
{
    if (engineProxyMode_)
        return engineProxy_ != nullptr ? engineProxy_->reconnectAttempts(engineKey_) : 0;
    return reconnectAttempt_;
}

// 按需分配环形缓冲：界面观察/测试访问时才创建，后台链路只算摘要。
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
// connectTcp：把"打开连接"这个动作投递到子线程执行
//
// 为什么不能直接 transport_->open(...)？
//   因为 transport_ 属于子线程，QTcpSocket 不是线程安全的，
//   必须在它所属的线程里调用，否则行为未定义。
// =============================================================================
void DeviceService::connectTcp(const QString& host, quint16 port)
{
    if (engineProxyMode_)
        return;
    mode_ = ConnectionMode::CustomProtocol;
    lastHost_ = host;
    lastPort_ = port;
    manualDisconnect_ = false;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;
    if (!thread_->isRunning()) // 线程没起来就什么都不做，避免 invoke 失败
        return;

    // 切换协议前先关掉 Modbus，避免两条链路同时占用设备。
    QMetaObject::invokeMethod(modbus_, [client = modbus_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(scpi_, [client = scpi_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(mqtt_, [client = mqtt_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(eip_, [client = eip_] {
        client->close();
    }, Qt::QueuedConnection);
    // 串口 / OPC UA 也必须关闭，否则切换协议后两条链路会同时采集。
    QMetaObject::invokeMethod(rtu_, [client = rtu_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(opcua_, [client = opcua_] {
        client->close();
    }, Qt::QueuedConnection);

    // 使用 lambda 形式跨线程调用：捕获 transport_ 与参数，在子线程执行。
    QMetaObject::invokeMethod(transport_, [transport = transport_, host, port] {
        transport->open(host, port);
    }, Qt::QueuedConnection);
}

void DeviceService::connectModbusTcp(const QString& host, quint16 port, int unitId)
{
    if (engineProxyMode_)
        return;
    mode_ = ConnectionMode::ModbusTcp;
    lastHost_ = host;
    lastPort_ = port;
    lastUnitId_ = unitId;
    manualDisconnect_ = false;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;
    if (!thread_->isRunning())
        return;

    // 先断开其他链路（自定义协议 / RTU）。
    QMetaObject::invokeMethod(transport_, [transport = transport_] {
        transport->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(rtu_, [client = rtu_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(scpi_, [client = scpi_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(mqtt_, [client = mqtt_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(eip_, [client = eip_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(opcua_, [client = opcua_] {
        client->close();
    }, Qt::QueuedConnection);

    QMetaObject::invokeMethod(modbus_, [client = modbus_, host, port, unitId] {
        client->open(host, port, unitId);
    }, Qt::QueuedConnection);
}

void DeviceService::connectModbusRtu(const QString& portName, int baudRate, int unitId)
{
    if (engineProxyMode_)
        return;
    mode_ = ConnectionMode::ModbusRtu;
    lastSerialPort_ = portName;
    lastBaudRate_ = baudRate;
    lastUnitId_ = unitId;
    manualDisconnect_ = false;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;
    if (!thread_->isRunning())
        return;

    QMetaObject::invokeMethod(transport_, [transport = transport_] {
        transport->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(modbus_, [client = modbus_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(scpi_, [client = scpi_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(mqtt_, [client = mqtt_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(eip_, [client = eip_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(opcua_, [client = opcua_] {
        client->close();
    }, Qt::QueuedConnection);

    QMetaObject::invokeMethod(rtu_, [client = rtu_, portName, baudRate, unitId] {
        client->open(portName, baudRate, unitId);
    }, Qt::QueuedConnection);
}

// 断开连接：按当前协议投递到对应对象的线程。
void DeviceService::connectOpcUa(const QString& endpoint)
{
    if (engineProxyMode_)
        return;
    mode_ = ConnectionMode::OpcUa;
    lastEndpoint_ = endpoint;
    manualDisconnect_ = false;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;
    if (!thread_->isRunning())
        return;

    QMetaObject::invokeMethod(transport_, [transport = transport_] {
        transport->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(modbus_, [client = modbus_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(rtu_, [client = rtu_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(scpi_, [client = scpi_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(mqtt_, [client = mqtt_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(eip_, [client = eip_] {
        client->close();
    }, Qt::QueuedConnection);

    // 按设备配置生成节点列表：模拟器在同一端点上暴露 Channel0..ChannelN-1。
    QStringList nodes;
    nodes.reserve(config_.channelCount);
    for (int i = 0; i < config_.channelCount; ++i)
        nodes.append(QStringLiteral("ns=1;s=Channel%1").arg(i));

    QMetaObject::invokeMethod(opcua_, [client = opcua_, endpoint, nodes] {
        client->open(endpoint, nodes);
    }, Qt::QueuedConnection);
}

// =============================================================================
// connectScpi：以 SCPI 仪器模式连接（SCPI-RAW over TCP）
//
// 周期查询命令（默认 MEAS:VOLT:DC?）由 ScpiClient 自己按 pollMs 轮询，
// 解析出的数值乘以 scale 后写入 CH0，复用 Modbus/OPC UA 的采样入库链路。
// =============================================================================
void DeviceService::connectScpi(const QString& host, quint16 port,
                                const QString& measureCommand, int pollMs, double scale)
{
    if (engineProxyMode_)
        return;
    mode_ = ConnectionMode::Scpi;
    lastHost_ = host;
    lastPort_ = port;
    lastScpiQuery_ = measureCommand.trimmed().isEmpty()
                         ? QStringLiteral("MEAS:VOLT:DC?")
                         : measureCommand.trimmed();
    lastScpiPollMs_ = std::clamp(pollMs, 50, 5000);
    lastScpiScale_ = (std::isfinite(scale) && scale != 0.0) ? scale : 1.0;
    manualDisconnect_ = false;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;
    if (!thread_->isRunning())
        return;

    // 先断开其他链路，避免同一台仪器被两条通道占用。
    QMetaObject::invokeMethod(transport_, [transport = transport_] {
        transport->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(modbus_, [client = modbus_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(rtu_, [client = rtu_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(opcua_, [client = opcua_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(mqtt_, [client = mqtt_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(eip_, [client = eip_] {
        client->close();
    }, Qt::QueuedConnection);

    const QString query = lastScpiQuery_;
    const int interval = lastScpiPollMs_;
    QMetaObject::invokeMethod(scpi_, [client = scpi_, host, port, query, interval] {
        client->setPolling(query, interval);
        client->open(host, port);
    }, Qt::QueuedConnection);
}

// =============================================================================
// connectMqtt：MQTT 3.1.1 客户端
//
// 数据主题的 JSON 字段按 options.fields 顺序映射到 CH0..CHn；
// 命令主题发布 SET_VOUT/SET_IOUT/RESET，QoS1 PUBACK 作为写完成应答。
// =============================================================================
void DeviceService::connectMqtt(const QString& host, quint16 port,
                                const QJsonObject& options)
{
    if (engineProxyMode_)
        return;
    mode_ = ConnectionMode::Mqtt;
    lastHost_ = host;
    lastPort_ = port;
    lastMqttOptions_ = options;
    lastMqttRateHz_ = std::clamp(
        options.value(QStringLiteral("sampleHz")).toInt(10), 1, 1000);
    manualDisconnect_ = false;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;
    if (!thread_->isRunning())
        return;

    QMetaObject::invokeMethod(transport_, [transport = transport_] {
        transport->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(modbus_, [client = modbus_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(rtu_, [client = rtu_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(opcua_, [client = opcua_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(scpi_, [client = scpi_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(eip_, [client = eip_] {
        client->close();
    }, Qt::QueuedConnection);

    QMetaObject::invokeMethod(mqtt_, [client = mqtt_, host, port, options] {
        client->open(host, port, options);
    }, Qt::QueuedConnection);
}

// =============================================================================
// connectEip：EtherNet/IP（CIP 显式报文）
//
// 未配置 tags 时按通道数生成 CH0..CHn-1；Read Tag 结果按标签顺序入库。
// =============================================================================
void DeviceService::connectEip(const QString& host, quint16 port,
                               const QJsonObject& options)
{
    if (engineProxyMode_)
        return;
    mode_ = ConnectionMode::EthernetIp;
    lastHost_ = host;
    lastPort_ = port;
    manualDisconnect_ = false;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;

    QJsonObject effective = options;
    if (effective.value(QStringLiteral("tags")).toArray().isEmpty()) {
        QJsonArray tags;
        for (int i = 0; i < std::max(1, config_.channelCount); ++i)
            tags.append(QStringLiteral("CH%1").arg(i));
        effective.insert(QStringLiteral("tags"), tags);
    }
    const int pollMs = std::clamp(
        effective.value(QStringLiteral("pollMs")).toInt(100), 20, 5000);
    effective.insert(QStringLiteral("pollMs"), pollMs);
    lastEipOptions_ = effective;
    lastEipRateHz_ = std::max(1, 1000 / pollMs);

    if (!thread_->isRunning())
        return;

    QMetaObject::invokeMethod(transport_, [transport = transport_] {
        transport->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(modbus_, [client = modbus_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(rtu_, [client = rtu_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(opcua_, [client = opcua_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(scpi_, [client = scpi_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(mqtt_, [client = mqtt_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(eip_, [client = eip_] {
        client->close();
    }, Qt::QueuedConnection);

    QMetaObject::invokeMethod(eip_, [client = eip_, host, port, effective] {
        client->open(host, port, effective);
    }, Qt::QueuedConnection);
}

// =============================================================================
// connectSecs：SECS/GEM（HSMS-SS 主动模式）
//
// 连接成功后由 SecsClient 依次完成 Select、S1F13、S1F3 轮询与事件/报警接收；
// 采样值走 valuesUpdated → IngestWorker 的标量入库链路，与其他协议一致。
// =============================================================================
void DeviceService::connectSecs(const QString& host, quint16 port,
                                const QJsonObject& options)
{
    if (engineProxyMode_)
        return;
    mode_ = ConnectionMode::Secs;
    lastHost_ = host;
    lastPort_ = port;
    manualDisconnect_ = false;
    reconnectAttempt_ = 0;
    reconnectPending_ = false;
    ++reconnectToken_;

    QJsonObject effective = options;
    if (effective.value(QStringLiteral("svids")).toArray().isEmpty()) {
        QJsonArray svids;
        for (int i = 0; i < std::max(1, config_.channelCount); ++i)
            svids.append(1001 + i);
        effective.insert(QStringLiteral("svids"), svids);
    }
    const int pollMs = std::clamp(
        effective.value(QStringLiteral("pollMs")).toInt(1000), 100, 60000);
    effective.insert(QStringLiteral("pollMs"), pollMs);
    lastSecsOptions_ = effective;

    if (!thread_->isRunning())
        return;

    QMetaObject::invokeMethod(transport_, [transport = transport_] {
        transport->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(modbus_, [client = modbus_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(rtu_, [client = rtu_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(opcua_, [client = opcua_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(scpi_, [client = scpi_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(mqtt_, [client = mqtt_] {
        client->close();
    }, Qt::QueuedConnection);
    QMetaObject::invokeMethod(eip_, [client = eip_] {
        client->close();
    }, Qt::QueuedConnection);

    QMetaObject::invokeMethod(secs_, [client = secs_, host, port, effective] {
        client->open(host, port, effective);
    }, Qt::QueuedConnection);
}

void DeviceService::reportLinkUnavailable(const QString& reason)
{
    emit logMessage(reason);
    emit connectedChanged(false, reason);
}

// =============================================================================
// 探针台控制（P0）：请求 ONLINE 与安全类远程命令
// 只允许 SECS 链路；命令的实际互锁/权限在界面层判断，这里负责转发到通信线程。
// =============================================================================
void DeviceService::probeRequestOnline()
{
    if (mode_.load() != ConnectionMode::Secs || secs_ == nullptr) {
        emit probeOnlineResult(false, 0xFF);
        return;
    }
    QMetaObject::invokeMethod(secs_, [client = secs_] { client->requestOnline(); },
                              Qt::QueuedConnection);
}

void DeviceService::probeSendCommand(const QString& cpName,
                                     const QVector<QPair<QString, QString>>& params)
{
    if (mode_.load() != ConnectionMode::Secs || secs_ == nullptr) {
        emit probeCommandResult(cpName, false, QStringLiteral("当前链路不是 SECS"));
        return;
    }
    const QString name = cpName.trimmed().toUpper();
    QMetaObject::invokeMethod(secs_, [client = secs_, name, params] {
        client->sendRemoteCommand(name, params);
    }, Qt::QueuedConnection);
}

void DeviceService::probeDownloadRecipe(const QString& ppid, const QByteArray& content)
{
    if (mode_.load() != ConnectionMode::Secs || secs_ == nullptr) {
        emit probeRecipeResult(ppid, false, 0xFF);
        return;
    }
    QMetaObject::invokeMethod(secs_, [client = secs_, ppid, content] {
        client->sendRecipe(ppid, content);
    }, Qt::QueuedConnection);
}

void DeviceService::probeSendTerminalMessage(const QString& text)
{
    if (mode_.load() != ConnectionMode::Secs || secs_ == nullptr) {
        emit probeTerminalSent(false);
        return;
    }
    QMetaObject::invokeMethod(secs_, [client = secs_, text] {
        client->sendTerminalMessage(text);
    }, Qt::QueuedConnection);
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

    if (!thread_->isRunning())
        return;

    closeCurrentLink();
}

// 按当前协议关闭对应通信对象。
void DeviceService::closeCurrentLink()
{
    if (!thread_->isRunning())
        return;

    if (mode_.load() == ConnectionMode::ModbusTcp) {
        QMetaObject::invokeMethod(modbus_, [client = modbus_] {
            client->close();
        }, Qt::QueuedConnection);
        return;
    }

    if (mode_.load() == ConnectionMode::ModbusRtu) {
        QMetaObject::invokeMethod(rtu_, [client = rtu_] {
            client->close();
        }, Qt::QueuedConnection);
        return;
    }

    if (mode_.load() == ConnectionMode::OpcUa) {
        QMetaObject::invokeMethod(opcua_, [client = opcua_] {
            client->close();
        }, Qt::QueuedConnection);
        return;
    }

    if (mode_.load() == ConnectionMode::Scpi) {
        QMetaObject::invokeMethod(scpi_, [client = scpi_] {
            client->close();
        }, Qt::QueuedConnection);
        return;
    }

    if (mode_.load() == ConnectionMode::Mqtt) {
        QMetaObject::invokeMethod(mqtt_, [client = mqtt_] {
            client->close();
        }, Qt::QueuedConnection);
        return;
    }

    if (mode_.load() == ConnectionMode::EthernetIp) {
        QMetaObject::invokeMethod(eip_, [client = eip_] {
            client->close();
        }, Qt::QueuedConnection);
        return;
    }

    if (mode_.load() == ConnectionMode::Secs) {
        QMetaObject::invokeMethod(secs_, [client = secs_] {
            client->close();
        }, Qt::QueuedConnection);
        return;
    }

    QMetaObject::invokeMethod(transport_, [transport = transport_] {
        transport->close();
    }, Qt::QueuedConnection);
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

// 用最近一次连接参数重新打开链路（不重置重试计数）。
void DeviceService::reopen()
{
    if (!thread_->isRunning())
        return;

    switch (mode_.load()) {
    case ConnectionMode::CustomProtocol: {
        QMetaObject::invokeMethod(transport_,
                                  [transport = transport_, host = lastHost_,
                                   port = lastPort_] { transport->open(host, port); },
                                  Qt::QueuedConnection);
        break;
    }
    case ConnectionMode::ModbusTcp: {
        QMetaObject::invokeMethod(modbus_,
                                  [client = modbus_, host = lastHost_,
                                   port = lastPort_, unit = lastUnitId_] {
                                      client->open(host, port, unit);
                                  },
                                  Qt::QueuedConnection);
        break;
    }
    case ConnectionMode::ModbusRtu: {
        QMetaObject::invokeMethod(rtu_,
                                  [client = rtu_, port = lastSerialPort_,
                                   baud = lastBaudRate_, unit = lastUnitId_] {
                                      client->open(port, baud, unit);
                                  },
                                  Qt::QueuedConnection);
        break;
    }
    case ConnectionMode::OpcUa: {
        QStringList nodes;
        nodes.reserve(config_.channelCount);
        for (int i = 0; i < config_.channelCount; ++i)
            nodes.append(QStringLiteral("ns=1;s=Channel%1").arg(i));
        QMetaObject::invokeMethod(opcua_,
                                  [client = opcua_, endpoint = lastEndpoint_, nodes] {
                                      client->open(endpoint, nodes);
                                  },
                                  Qt::QueuedConnection);
        break;
    }
    case ConnectionMode::Scpi: {
        QMetaObject::invokeMethod(scpi_,
                                  [client = scpi_, host = lastHost_, port = lastPort_,
                                   query = lastScpiQuery_, interval = lastScpiPollMs_] {
                                      client->setPolling(query, interval);
                                      client->open(host, port);
                                  },
                                  Qt::QueuedConnection);
        break;
    }
    case ConnectionMode::Mqtt: {
        QMetaObject::invokeMethod(mqtt_,
                                  [client = mqtt_, host = lastHost_, port = lastPort_,
                                   options = lastMqttOptions_] {
                                      client->open(host, port, options);
                                  },
                                  Qt::QueuedConnection);
        break;
    }
    case ConnectionMode::EthernetIp: {
        QMetaObject::invokeMethod(eip_,
                                  [client = eip_, host = lastHost_, port = lastPort_,
                                   options = lastEipOptions_] {
                                      client->open(host, port, options);
                                  },
                                  Qt::QueuedConnection);
        break;
    }
    case ConnectionMode::Secs: {
        QMetaObject::invokeMethod(secs_,
                                  [client = secs_, host = lastHost_, port = lastPort_,
                                   options = lastSecsOptions_] {
                                      client->open(host, port, options);
                                  },
                                  Qt::QueuedConnection);
        break;
    }
    }
}

// =============================================================================
// 链路心跳（EQ-03）
//
// 目的：识别"TCP 看起来还连着、但对端已经假死"的链路。
//   - 自定义协议：每 5 秒主动发一帧 Ping，设备收到后回数据/应答即视为存活
//   - Modbus / OPC UA / SCPI：本身就有周期轮询或订阅流量，只做入站超时判定
//   - 超过 15 秒没有任何入站数据 → 判定假死，关闭链路并按退避策略重连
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
    if (mode_.load(std::memory_order_relaxed) == ConnectionMode::OpcUa)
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

    if (mode_.load() != ConnectionMode::CustomProtocol)
        return;

    protocol::Frame ping;
    ping.seq = nextSeq_.fetch_add(1);
    ping.type = protocol::FrameType::Ping;
    const std::vector<std::uint8_t> bytes = protocol::FrameCodec::encode(ping);
    const QByteArray data(reinterpret_cast<const char*>(bytes.data()),
                          static_cast<int>(bytes.size()));
    QMetaObject::invokeMethod(transport_, [transport = transport_, data] {
        transport->send(data);
    }, Qt::QueuedConnection);
}

// =============================================================================
// sendCommand：下发命令并同步等待应答（在引擎线程中阻塞）
//
// 线程交互：
//   引擎线程 -> 本函数 -> 投递到传输线程发送 -> 返回等待
//   收包 worker 收到 Ack -> 条件变量唤醒本函数
// 这样 UI 线程始终不被阻塞。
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

    // ---- OPC UA 模式：设定值映射为写节点 ----
    // 节点顺序与 connectOpcUa 里的约定一致：0 = 输出电压(mV)，1 = 输出电流(mA)。
    // 写操作在通信线程同步执行，结果通过 writeCompleted 回到主线程唤醒这里。
    if (mode_.load() == ConnectionMode::OpcUa) {
        int index = -1;
        switch (command) {
        case test::DeviceCommand::SetVout:
            index = 0;
            break;
        case test::DeviceCommand::SetIout:
            index = 1;
            break;
        default:
            return false; // READ_MEASURE / RESET 在 OPC UA 模式暂未实现
        }

        // 与 Modbus 写共用同一套应答等待机制；事务号同样放在 0x8000 段。
        const quint16 transaction = static_cast<quint16>(
            0x8000 | (nextSeq_.fetch_add(1) & 0x7FFF));

        registerAck(transaction);

        const int nodeValue = std::clamp(value, -32768, 32767);

        QMetaObject::invokeMethod(opcua_,
                                  [client = opcua_, transaction, index, nodeValue] {
                                      client->writeValue(transaction, index,
                                                         static_cast<double>(nodeValue));
                                  },
                                  Qt::QueuedConnection);

        return waitForAck(transaction, timeoutMs, &status, nullptr);
    }

    // ---- SCPI 模式：测试命令映射成 SCPI 指令 ----
    // SOUR:VOLT/SOUR:CURR 用仪器单位（V/A）下发；READ_MEASURE 复用周期查询命令。
    if (mode_.load() == ConnectionMode::Scpi) {
        QByteArray commandText;
        bool expectResponse = false;
        switch (command) {
        case test::DeviceCommand::SetVout:
            commandText = QStringLiteral("SOUR:VOLT %1")
                              .arg(static_cast<double>(value) / 1000.0, 0, 'f', 3)
                              .toLatin1();
            break;
        case test::DeviceCommand::SetIout:
            commandText = QStringLiteral("SOUR:CURR %1")
                              .arg(static_cast<double>(value) / 1000.0, 0, 'f', 3)
                              .toLatin1();
            break;
        case test::DeviceCommand::ReadMeasure:
            commandText = lastScpiQuery_.toLatin1();
            expectResponse = true;
            break;
        case test::DeviceCommand::Reset:
            commandText = QByteArrayLiteral("*RST");
            break;
        default:
            return false;
        }

        const quint16 transaction = static_cast<quint16>(
            0x8000 | (nextSeq_.fetch_add(1) & 0x7FFF));
        registerAck(transaction);

        if (hexLogging_)
            emit logMessage(QStringLiteral("SCPI TX: %1").arg(QString::fromLatin1(commandText)));

        if (expectResponse) {
            QMetaObject::invokeMethod(scpi_,
                                      [client = scpi_, transaction, commandText, timeoutMs] {
                                          client->query(transaction, commandText, timeoutMs);
                                      },
                                      Qt::QueuedConnection);
        } else {
            QMetaObject::invokeMethod(scpi_,
                                      [client = scpi_, transaction, commandText] {
                                          client->writeCommand(transaction, commandText);
                                      },
                                      Qt::QueuedConnection);
        }

        return waitForAck(transaction, timeoutMs, &status, nullptr);
    }

    // ---- MQTT：命令发布到命令主题，QoS1 PUBACK 唤醒这里 ----
    if (mode_.load() == ConnectionMode::Mqtt) {
        QJsonObject body;
        switch (command) {
        case test::DeviceCommand::SetVout:
            body.insert(QStringLiteral("cmd"), QStringLiteral("SET_VOUT"));
            body.insert(QStringLiteral("value"), std::clamp(value, -32768, 32767));
            break;
        case test::DeviceCommand::SetIout:
            body.insert(QStringLiteral("cmd"), QStringLiteral("SET_IOUT"));
            body.insert(QStringLiteral("value"), std::clamp(value, -32768, 32767));
            break;
        case test::DeviceCommand::Reset:
            body.insert(QStringLiteral("cmd"), QStringLiteral("RESET"));
            break;
        case test::DeviceCommand::ReadMeasure: {
            // 事件驱动协议：最近 5 秒有数据即视为可读；具体采样由 sampleWindow 获取。
            const qint64 age = lastInboundAgeMs();
            status = (age >= 0 && age <= 5000) ? 0 : 0xFF;
            return status == 0;
        }
        default:
            return false;
        }

        const quint16 transaction = static_cast<quint16>(
            0x8000 | (nextSeq_.fetch_add(1) & 0x7FFF));
        registerAck(transaction);

        const QString topic = lastMqttOptions_
                                  .value(QStringLiteral("cmdTopic"))
                                  .toString(QStringLiteral("aegis/cmd"));
        const int qos = qBound(0, lastMqttOptions_
                                      .value(QStringLiteral("qos"))
                                      .toInt(1), 1);
        const QByteArray payload =
            QJsonDocument(body).toJson(QJsonDocument::Compact);

        QMetaObject::invokeMethod(mqtt_,
                                  [client = mqtt_, transaction, topic, payload, qos] {
                                      client->publishCommand(transaction, topic.toUtf8(),
                                                             payload, qos);
                                  },
                                  Qt::QueuedConnection);

        return waitForAck(transaction, timeoutMs, &status, nullptr);
    }

    // ---- EtherNet/IP：CIP Write Tag，应答通过 writeCompleted 唤醒 ----
    if (mode_.load() == ConnectionMode::EthernetIp) {
        QString tag;
        int typeCode = protocol::eip::TypeReal;
        double writeValue = value;

        switch (command) {
        case test::DeviceCommand::SetVout:
            tag = lastEipOptions_.value(QStringLiteral("tagVout"))
                      .toString(QStringLiteral("Aegis.Vout"));
            break;
        case test::DeviceCommand::SetIout:
            tag = lastEipOptions_.value(QStringLiteral("tagIout"))
                      .toString(QStringLiteral("Aegis.Iout"));
            break;
        case test::DeviceCommand::Reset:
            tag = lastEipOptions_.value(QStringLiteral("tagReset"))
                      .toString(QStringLiteral("Aegis.Reset"));
            typeCode = protocol::eip::TypeBool;
            writeValue = 1.0;
            break;
        case test::DeviceCommand::ReadMeasure: {
            const qint64 age = lastInboundAgeMs();
            status = (age >= 0 && age <= 5000) ? 0 : 0xFF;
            return status == 0;
        }
        default:
            return false;
        }
        if (tag.isEmpty())
            return false;

        const quint16 transaction = static_cast<quint16>(
            0x8000 | (nextSeq_.fetch_add(1) & 0x7FFF));
        registerAck(transaction);

        QMetaObject::invokeMethod(eip_,
                                  [client = eip_, transaction, tag, typeCode, writeValue] {
                                      client->writeTag(transaction, tag, typeCode,
                                                       writeValue);
                                  },
                                  Qt::QueuedConnection);

        return waitForAck(transaction, timeoutMs, &status, nullptr);
    }

    // ---- Modbus 模式：测试命令映射成"写单个寄存器" ----
    if (mode_.load() != ConnectionMode::CustomProtocol) {
        quint16 address = 0;
        switch (command) {
        case test::DeviceCommand::SetVout:
            address = 0; // 寄存器 0 = 输出电压
            break;
        case test::DeviceCommand::SetIout:
            address = 1; // 寄存器 1 = 输出电流
            break;
        default:
            return false; // READ_MEASURE / RESET 在 Modbus 模式暂未实现
        }

        // 写事务号放在 0x8000 以上，避免与轮询事务号（1~0x7FFF）冲突。
        const std::uint16_t transaction = static_cast<std::uint16_t>(
            0x8000 | (nextSeq_.fetch_add(1) & 0x7FFF));

        registerAck(transaction);

        const auto registerValue = static_cast<quint16>(std::clamp(value, 0, 65535));

        if (mode_.load() == ConnectionMode::ModbusTcp) {
            QMetaObject::invokeMethod(modbus_,
                                      [client = modbus_, transaction, address, registerValue] {
                                          client->writeRegister(transaction, address, registerValue);
                                      },
                                      Qt::QueuedConnection);
        } else {
            QMetaObject::invokeMethod(rtu_,
                                      [client = rtu_, transaction, address, registerValue] {
                                          client->writeRegister(transaction, address, registerValue);
                                      },
                                      Qt::QueuedConnection);
        }

        return waitForAck(transaction, timeoutMs, &status, nullptr);
    }

    // 把测试引擎的命令枚举映射成协议命令字。
    protocol::CommandId commandId;
    switch (command) {
    case test::DeviceCommand::SetVout:
        commandId = protocol::CommandId::SetVout;
        break;
    case test::DeviceCommand::SetIout:
        commandId = protocol::CommandId::SetIout;
        break;
    case test::DeviceCommand::ReadMeasure:
        commandId = protocol::CommandId::ReadMeasure;
        break;
    case test::DeviceCommand::Reset:
        commandId = protocol::CommandId::Reset;
        break;
    default:
        return false; // Unknown：配置写错，直接失败
    }

    protocol::CommandPayload payload;
    payload.command = commandId;
    payload.channel = static_cast<std::uint8_t>(std::clamp(channel, 0, 255));
    payload.value = static_cast<std::int16_t>(std::clamp(value, -32768, 32767));

    const std::uint16_t seq = nextSeq_.fetch_add(1);

    protocol::Frame frame;
    frame.type = protocol::FrameType::Command;
    frame.seq = seq;
    frame.payload = protocol::encodeCommandPayload(payload);

    const auto bytes = protocol::FrameCodec::encode(frame);
    const QByteArray data(reinterpret_cast<const char*>(bytes.data()),
                          static_cast<int>(bytes.size()));

    // 先登记"我在等这个序号"，再发送，避免应答回得比登记还快。
    registerAck(seq);

    if (!thread_->isRunning())
        return false;

    // 投递到传输线程写 socket。
    if (hexLogging_) {
        emit logMessage(QStringLiteral("TX %1B: %2")
                            .arg(data.size())
                            .arg(QString::fromLatin1(data.left(96).toHex(' '))));
    }
    QMetaObject::invokeMethod(transport_, [transport = transport_, data] {
        transport->send(data);
    }, Qt::QueuedConnection);

    // 阻塞等待应答（带超时）。
    return waitForAck(seq, timeoutMs, &status, nullptr);
}

// =============================================================================
// queryText：读取设备版本号（固件/软件版本）
//
// SCPI：发查询命令（默认 *IDN?），取回一行文本；
// 自定义协议：发 ReadVersion 命令，设备以 Info 帧回同一序号的文本；
// Modbus：读保持寄存器 0x0100 起 12 个（24 字节 ASCII）；
// OPC UA：读字符串节点 ns=1;s=FirmwareVersion。
// =============================================================================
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

    const int waitMs = std::max(1, timeoutMs);
    const auto nextTransaction = [this] {
        return static_cast<quint16>(0x8000 | (nextSeq_.fetch_add(1) & 0x7FFF));
    };

    // ---- SCPI：查询命令 → 文本响应 ----
    if (mode_.load() == ConnectionMode::Scpi) {
        const QByteArray text =
            (cmd.trimmed().isEmpty() ? QStringLiteral("*IDN?") : cmd.trimmed()).toLatin1();
        const quint16 transaction = nextTransaction();

        registerAck(transaction);

        if (hexLogging_)
            emit logMessage(QStringLiteral("SCPI TX: %1").arg(QString::fromLatin1(text)));

        QMetaObject::invokeMethod(scpi_,
                                  [client = scpi_, transaction, text, waitMs] {
                                      client->query(transaction, text, waitMs);
                                  },
                                  Qt::QueuedConnection);

        quint8 status = 0xFF;
        QString replyText;
        if (!waitForAck(transaction, waitMs, &status, &replyText))
            return fail(QStringLiteral("读取版本超时"));
        if (status != 0)
            return fail(QStringLiteral("仪器未返回版本信息"));

        if (value)
            *value = replyText;
        return true;
    }

    // ---- MQTT：返回版本主题最近一次文本（retained 或设备主动上报） ----
    if (mode_.load() == ConnectionMode::Mqtt) {
        const quint16 transaction = nextTransaction();
        registerAck(transaction);

        QMetaObject::invokeMethod(mqtt_,
                                  [client = mqtt_, transaction, waitMs] {
                                      client->requestText(transaction, waitMs);
                                  },
                                  Qt::QueuedConnection);

        quint8 status = 0xFF;
        QString replyText;
        if (!waitForAck(transaction, waitMs, &status, &replyText))
            return fail(QStringLiteral("读取版本超时"));
        if (status != 0)
            return fail(QStringLiteral("设备未返回版本信息"));

        if (value)
            *value = replyText;
        return true;
    }

    // ---- EtherNet/IP：Read Tag 读取版本字符串标签 ----
    if (mode_.load() == ConnectionMode::EthernetIp) {
        const QString tag = lastEipOptions_.value(QStringLiteral("tagVersion"))
                                .toString(QStringLiteral("Aegis.Version"));
        if (tag.isEmpty())
            return fail(QStringLiteral("未配置版本标签"));

        const quint16 transaction = nextTransaction();
        registerAck(transaction);

        QMetaObject::invokeMethod(eip_, [client = eip_, transaction, tag] {
            client->readTag(transaction, tag);
        }, Qt::QueuedConnection);

        quint8 status = 0xFF;
        QString replyText;
        if (!waitForAck(transaction, waitMs, &status, &replyText))
            return fail(QStringLiteral("读取版本超时"));
        if (status != 0)
            return fail(QStringLiteral("设备未返回版本信息"));

        if (value)
            *value = replyText;
        return true;
    }

    // ---- 自定义协议：ReadVersion 命令 + Info 帧文本应答 ----
    if (mode_.load() == ConnectionMode::CustomProtocol) {
        protocol::CommandPayload payload;
        payload.command = protocol::CommandId::ReadVersion;
        payload.channel = 0;
        payload.value = 0;

        const std::uint16_t seq = nextSeq_.fetch_add(1);
        protocol::Frame frame;
        frame.type = protocol::FrameType::Command;
        frame.seq = seq;
        frame.payload = protocol::encodeCommandPayload(payload);

        const auto bytes = protocol::FrameCodec::encode(frame);
        const QByteArray data(reinterpret_cast<const char*>(bytes.data()),
                              static_cast<int>(bytes.size()));

        registerAck(seq);

        if (!thread_->isRunning())
            return fail(QStringLiteral("通信线程未运行"));

        if (hexLogging_) {
            emit logMessage(QStringLiteral("TX %1B: %2")
                                .arg(data.size())
                                .arg(QString::fromLatin1(data.left(96).toHex(' '))));
        }
        QMetaObject::invokeMethod(transport_, [transport = transport_, data] {
            transport->send(data);
        }, Qt::QueuedConnection);

        quint8 status = 0xFF;
        QString replyText;
        if (!waitForAck(seq, waitMs, &status, &replyText))
            return fail(QStringLiteral("读取版本超时"));

        if (value)
            *value = replyText;
        return true;
    }

    // ---- Modbus（TCP/RTU）：读版本保持寄存器 ----
    if (mode_.load() == ConnectionMode::ModbusTcp
        || mode_.load() == ConnectionMode::ModbusRtu) {
        const quint16 transaction = nextTransaction();

        registerAck(transaction);

        if (!thread_->isRunning())
            return fail(QStringLiteral("通信线程未运行"));

        if (mode_.load() == ConnectionMode::ModbusTcp) {
            QMetaObject::invokeMethod(modbus_,
                                      [client = modbus_, transaction] {
                                          client->readHoldingRegisters(
                                              transaction, kVersionRegisterAddress,
                                              kVersionRegisterCount);
                                      },
                                      Qt::QueuedConnection);
        } else {
            QMetaObject::invokeMethod(rtu_,
                                      [client = rtu_, transaction] {
                                          client->readHoldingRegisters(
                                              transaction, kVersionRegisterAddress,
                                              kVersionRegisterCount);
                                      },
                                      Qt::QueuedConnection);
        }

        quint8 status = 0xFF;
        QString replyText;
        if (!waitForAck(transaction, waitMs, &status, &replyText))
            return fail(QStringLiteral("读取版本超时"));
        if (status != 0 || replyText.isEmpty())
            return fail(QStringLiteral("设备未返回版本寄存器"));

        if (value)
            *value = replyText;
        return true;
    }

    // ---- OPC UA：读版本节点（流程里可用 cmd 覆盖默认节点） ----
    if (mode_.load() == ConnectionMode::OpcUa) {
        const QString trimmed = cmd.trimmed();
        const QString nodeId = trimmed.startsWith(QLatin1String("ns="))
            ? trimmed
            : QStringLiteral("ns=1;s=FirmwareVersion");
        const quint16 transaction = nextTransaction();

        registerAck(transaction);

        if (!thread_->isRunning())
            return fail(QStringLiteral("通信线程未运行"));

        QMetaObject::invokeMethod(opcua_,
                                  [client = opcua_, transaction, nodeId] {
                                      client->readString(transaction, nodeId);
                                  },
                                  Qt::QueuedConnection);

        quint8 status = 0xFF;
        QString replyText;
        if (!waitForAck(transaction, waitMs, &status, &replyText))
            return fail(QStringLiteral("读取版本超时"));
        if (status != 0 || replyText.isEmpty())
            return fail(QStringLiteral("设备未返回版本节点"));

        if (value)
            *value = replyText;
        return true;
    }

    return fail(QStringLiteral("当前协议不支持版本读取"));
}

// =============================================================================
// sampleWindow：同步采样（只允许测试引擎/测试线程调用）
//
// 采集由收包 worker 在通信线程完成；本函数只投递请求并等待结果，
// 不再用 msleep 占住调用线程之外的时间。界面改用异步接口。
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
    if (!thread_->isRunning() || ingest_ == nullptr)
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

// =============================================================================
// requestSampleWindow / cancelSampleWindow：界面使用的异步采样接口
// =============================================================================
quint64 DeviceService::requestSampleWindow(int channel, int windowMs)
{
    if (engineProxyMode_)
        return engineProxy_ != nullptr
            ? engineProxy_->requestSampleWindow(engineKey_, channel, windowMs) : 0;
    if (channel < 0 || channel >= config_.channelCount)
        return 0;
    if (!connected_ || !thread_->isRunning() || ingest_ == nullptr)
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

// =============================================================================
// 命令应答：按序号精确匹配的等待表
//
// 同一链路可能同时有测试命令、版本查询在途，必须按序号定位，
// 不能让后发起的请求覆盖先发起者的应答。
// =============================================================================
void DeviceService::registerAck(quint16 seq)
{
    std::lock_guard<std::mutex> lock(ackMutex_);
    AckSlot slot;
    slot.received = false;
    slot.status = 0xFF;
    pendingAcks_.insert(seq, slot);
}

bool DeviceService::waitForAck(quint16 seq, int timeoutMs, quint8* status, QString* text)
{
    std::unique_lock<std::mutex> lock(ackMutex_);
    const bool received = ackCv_.wait_for(
        lock, std::chrono::milliseconds(std::max(1, timeoutMs)),
        [this, seq] {
            const auto it = pendingAcks_.constFind(seq);
            return it != pendingAcks_.constEnd() && it->received;
        });

    const auto it = pendingAcks_.find(seq);
    if (it == pendingAcks_.end())
        return false;
    const AckSlot slot = it.value();
    pendingAcks_.erase(it); // 无论成功还是超时都回收，避免残留

    if (!received || !slot.received)
        return false;
    if (status != nullptr)
        *status = slot.status;
    if (text != nullptr)
        *text = slot.text;
    return true;
}

void DeviceService::deliverAck(quint16 seq, quint8 status, const QString& text)
{
    std::lock_guard<std::mutex> lock(ackMutex_);
    const auto it = pendingAcks_.find(seq);
    if (it == pendingAcks_.end() || it->received)
        return; // 无等待者/重复应答：直接丢弃
    it->received = true;
    it->status = status;
    it->text = text;
    ackCv_.notify_all();
}

// =============================================================================
// 自定义协议的 Info/Ack 帧：由收包 worker 解包后转发到主线程
// =============================================================================
void DeviceService::onCustomInfoFrame(quint16 seq, const QByteArray& text)
{
    deliverAck(seq, 0, QString::fromUtf8(text).trimmed());
}

void DeviceService::onCustomAckFrame(quint16 seq, quint8 status)
{
    deliverAck(seq, status, QString());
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
    if (ingest_ == nullptr || !thread_->isRunning())
        return;
    if (QThread::currentThread() == thread_)
        return; // 已经在通信线程内，避免自投递死锁

    QMetaObject::invokeMethod(ingest_, [worker = ingest_] { worker->flushSummary(); },
                              Qt::BlockingQueuedConnection);
}

// =============================================================================
// onScpiQueryCompleted：唤醒等待中的 sendCommand
//
// transaction == 0 是周期轮询，不参与命令应答，直接忽略。
// =============================================================================
void DeviceService::onScpiQueryCompleted(quint16 transaction, bool ok, const QString& response)
{
    if (transaction == 0)
        return;
    if (hexLogging_ && ok)
        emit logMessage(QStringLiteral("SCPI RX: %1").arg(response));

    deliverAck(transaction, ok ? 0 : 0xFF, ok ? response.trimmed() : QString());
}

int DeviceService::sampleRateHz(const QString& linkId) const
{
    Q_UNUSED(linkId)
    if (engineProxyMode_)
        return engineProxy_ != nullptr ? engineProxy_->sampleRateHz(engineKey_) : 0;
    switch (mode_.load()) {
    case ConnectionMode::ModbusTcp:
        return 50; // 20ms 轮询
    case ConnectionMode::ModbusRtu:
        return 20; // 50ms 轮询
    case ConnectionMode::OpcUa:
        return 10; // 订阅发布周期 100ms
    case ConnectionMode::Scpi:
        return std::max(1, 1000 / std::max(1, lastScpiPollMs_)); // 按轮询周期
    case ConnectionMode::Mqtt:
        return std::max(1, lastMqttRateHz_); // 事件驱动，取配置的上报频率
    case ConnectionMode::EthernetIp:
        return std::max(1, lastEipRateHz_); // 1 / pollMs
    case ConnectionMode::Secs: {
        const int pollMs = lastSecsOptions_.value(QStringLiteral("pollMs")).toInt(1000);
        return std::max(1, 1000 / std::max(1, pollMs));
    }
    case ConnectionMode::CustomProtocol:
        break;
    }
    return config_.sampleRateHz; // 自定义协议取设备配置
}

// =============================================================================
// runMotion —— 实时闭环运动控制（motion 步骤）
//
// 仅自定义帧协议支持（SetpointStream/FeedbackStream 流式帧）。
// MotionController 懒创建：只有真正跑运动流程才启动 1kHz 控制线程，
// 避免 DeviceManager 为 1000 台设备各开一个实时线程。
// 本函数在引擎线程同步等待；闭环由 MotionController 的独立线程完成。
// =============================================================================
test::MotionOutcome DeviceService::runMotion(const test::MotionSpec& spec,
                                             const QString& linkId)
{
    Q_UNUSED(linkId) // 运动走本服务自己的控制通道，不跨链路路由
    test::MotionOutcome outcome;

    if (engineProxyMode_) {
        outcome.error = QStringLiteral("v2 引擎暂不提供流式运动控制，请切换 AEGIS_ENGINE=legacy");
        return outcome;
    }

    if (mode_.load() != ConnectionMode::CustomProtocol) {
        outcome.error = QStringLiteral("运动控制仅支持自定义帧协议链路");
        return outcome;
    }
    if (lastHost_.isEmpty() || lastPort_ == 0) {
        outcome.error = QStringLiteral("尚未连接设备，无法发起运动");
        return outcome;
    }

    if (motion_ == nullptr) {
        motion_ = new control::MotionController();
        connect(motion_, &control::MotionController::logMessage,
                this, &DeviceService::logMessage);
    }

    motion_->connectTo(lastHost_, lastPort_);

    control::MotionRequest request;
    request.axis = spec.axis;
    request.target = spec.target;
    request.maxVelocity = spec.maxVelocity;
    request.maxAccel = spec.maxAccel;
    request.maxJerk = spec.maxJerk;
    request.tolerance = spec.tolerance;
    request.settleMs = spec.settleMs;
    request.timeoutMs = spec.timeoutMs > 0 ? spec.timeoutMs : 5000;
    request.torqueMode = spec.torqueMode;
    motion_->startMotion(request);

    // 控制线程每 1ms 消费一次命令，5ms 后快照必然反映本次运动
    //（避免把上一次的 Settled 误判为本次结果）。
    QThread::msleep(5);

    const qint64 deadline =
        QDateTime::currentMSecsSinceEpoch() + request.timeoutMs + 2000;
    for (;;) {
        const control::MotionSnapshot snapshot = motion_->snapshot();
        switch (snapshot.phase) {
        case control::MotionPhase::Settled:
            outcome.ok = true;
            outcome.finalError = snapshot.finalError;
            outcome.maxFollowingError = snapshot.maxFollowingError;
            outcome.rttMaxUs = snapshot.rttMaxUs;
            return outcome;
        case control::MotionPhase::Faulted:
            outcome.error = snapshot.fault.isEmpty() ? QStringLiteral("运动故障")
                                                     : snapshot.fault;
            return outcome;
        case control::MotionPhase::Stopped:
            outcome.error = QStringLiteral("运动已停止");
            return outcome;
        default:
            break;
        }
        if (QDateTime::currentMSecsSinceEpoch() > deadline) {
            outcome.error = QStringLiteral("运动等待超时");
            return outcome;
        }
        QThread::msleep(2);
    }
}

void DeviceService::abortMotion(const QString& linkId)
{
    Q_UNUSED(linkId)
    if (engineProxyMode_)
        return;
    if (motion_ != nullptr)
        motion_->stopMotion();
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

// =============================================================================
// onWriteCompleted：写操作完成，唤醒等待中的 sendCommand
//
// 同时服务于 Modbus（写寄存器）与 OPC UA（写节点）：两者都通过事务号匹配，
// 避免把过期的写结果当成当前命令的应答。
// =============================================================================
void DeviceService::onWriteCompleted(quint16 transaction, bool ok, quint8 status)
{
    deliverAck(transaction, ok ? status : 0xFF, QString());
}

// =============================================================================
// onModbusReadCompleted：Modbus 版本寄存器读取完成，唤醒等待中的 queryText
// =============================================================================
void DeviceService::onModbusReadCompleted(quint16 transaction, bool ok,
                                          const QVector<quint16>& registers)
{
    deliverAck(transaction, ok ? 0 : 0xFF,
               ok ? decodeVersionRegisters(registers) : QString());
}

// =============================================================================
// onOpcUaReadCompleted：OPC UA 版本节点读取完成，唤醒等待中的 queryText
// =============================================================================
void DeviceService::onOpcUaReadCompleted(quint16 transaction, bool ok, const QString& text)
{
    deliverAck(transaction, ok ? 0 : 0xFF, ok ? text.trimmed() : QString());
}

} // namespace aegis::service
