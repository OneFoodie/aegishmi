#include "engine/transport/io_shard.h"

#include "engine/core/command_broker.h"
#include "engine/core/sample_queue.h"
#include "engine/protocol/handlers/custom_handler.h"
#include "engine/protocol/handlers/eip_handler.h"
#include "engine/protocol/handlers/modbus_tcp_handler.h"
#include "engine/protocol/handlers/mqtt_handler.h"
#include "engine/protocol/handlers/scpi_handler.h"

#include <QDateTime>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace aegis::engine {

namespace {
constexpr int kConnectTimeoutMs = 2000;
constexpr int kHeartbeatTimeoutMs = 15000;
constexpr int kPollTimeoutMs = 10;
constexpr std::size_t kMaxSendBuffer = 4 * 1024 * 1024;
} // namespace

IoShard::IoShard(int index, SampleQueue* queue, CommandBroker* broker, QObject* parent)
    : QObject(parent)
    , index_(index)
    , queue_(queue)
    , broker_(broker)
{
    IocpTransport::ensureInitialized();
    iocp_ = IocpTransport::createCompletionPort();
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
}

IoShard::~IoShard()
{
    shutdown();
}

void IoShard::post(std::function<void()> fn)
{
    if (!accepting_.load(std::memory_order_acquire))
        return;
    {
        std::lock_guard<std::mutex> lock(commandMutex_);
        commands_.push_back(std::move(fn));
    }
    if (iocp_ != nullptr)
        IocpTransport::postWake(iocp_, &wakeSentinel_);
}

void IoShard::addLink(const LinkInit& init)
{
    post([this, init] { addLinkInternal(init); });
}

void IoShard::removeLink(quint32 key)
{
    post([this, key] { removeLinkInternal(key); });
}

void IoShard::connectLink(quint32 key, const service::LinkSpec& spec)
{
    post([this, key, spec] { connectLinkInternal(key, spec); });
}

void IoShard::disconnectLink(quint32 key, bool manual)
{
    post([this, key, manual] { disconnectLinkInternal(key, manual); });
}

void IoShard::closeAll()
{
    post([this] { closeAllInternal(); });
}

void IoShard::sendCommand(quint32 key, quint64 requestId, test::DeviceCommand command,
                          int channel, int value)
{
    post([this, key, requestId, command, channel, value] {
        sendCommandInternal(key, requestId, command, channel, value);
    });
}

void IoShard::queryText(quint32 key, quint64 requestId, const QString& cmd, int timeoutMs)
{
    post([this, key, requestId, cmd, timeoutMs] {
        queryTextInternal(key, requestId, cmd, timeoutMs);
    });
}

void IoShard::shutdown()
{
    if (shutdownStarted_.exchange(true))
        return;
    accepting_.store(false, std::memory_order_release);
    if (iocp_ != nullptr && running_.load(std::memory_order_acquire)) {
        {
            std::lock_guard<std::mutex> lock(commandMutex_);
            commands_.push_back([this] { performShutdown(); });
        }
        IocpTransport::postWake(iocp_, &wakeSentinel_);
    }
    if (thread_.joinable())
        thread_.join();
    running_.store(false, std::memory_order_release);
    if (iocp_ != nullptr) {
        IocpTransport::closeCompletionPort(iocp_);
        iocp_ = nullptr;
    }
}

void IoShard::processCommands()
{
    std::deque<std::function<void()>> local;
    {
        std::lock_guard<std::mutex> lock(commandMutex_);
        local.swap(commands_);
    }
    for (auto& fn : local) {
        if (fn)
            fn();
    }
}

void IoShard::run()
{
    if (iocp_ == nullptr) {
        running_.store(false, std::memory_order_release);
        return;
    }

    qint64 lastTickMs = 0;
    while (running_.load(std::memory_order_acquire)) {
        processCommands();
        if (!running_.load(std::memory_order_acquire))
            break;

        IocpCompletion completions[64];
        const int count = IocpTransport::poll(iocp_, completions, 64, kPollTimeoutMs);
        if (count > 0) {
            for (int i = 0; i < count; ++i)
                handleCompletion(completions[i]);
        } else if (count < 0) {
            // 端口异常时避免忙等。
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        processCommands();
        if (!running_.load(std::memory_order_acquire))
            break;

        // 定时器与协议轮询统一 10ms tick，避免每个完成包都遍历全部链路。
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - lastTickMs >= kPollTimeoutMs) {
            lastTickMs = now;
            tick(now);
        }
        processDeferredRemovals();
    }

    if (!shutdownPerformed_)
        performShutdown();
}

void IoShard::refreshContext(Link& link)
{
    link.context.key = link.init.key;
    link.context.deviceKey = link.init.deviceKey;
    link.context.mainLink = link.init.mainLink;
    link.context.deviceId = link.init.deviceId;
    link.context.linkId = link.init.linkId;
    link.context.deviceName = link.init.deviceName;
    link.context.spec = link.init.spec;
    link.context.config = link.init.config;
    link.context.runtime = link.init.runtime;
    link.context.queue = queue_;
    link.context.broker = broker_;
    link.context.transportConnected = link.connected && !link.aborting;
    const quint32 key = link.init.key;
    link.context.send = [this, key](const QByteArray& data) { sendData(key, data); };
    link.context.log = [this, key](const QString& message) {
        emit logMessage(key, message);
    };
}

void IoShard::createHandler(Link& link)
{
    const QString protocol = link.init.spec.protocol;
    if (protocol == QLatin1String("modbusTcp"))
        link.handler.reset(new ModbusTcpHandler());
    else if (protocol == QLatin1String("scpi"))
        link.handler.reset(new ScpiHandler());
    else if (protocol == QLatin1String("mqtt"))
        link.handler.reset(new MqttHandler());
    else if (protocol == QLatin1String("ethernetIp") || protocol == QLatin1String("eip"))
        link.handler.reset(new EipHandler());
    else
        link.handler.reset(new CustomHandler());
    link.handler->bind(&link.context);
}

void IoShard::emitLog(Link& link, const QString& message)
{
    emit logMessage(link.init.key, message);
}

void IoShard::addLinkInternal(const LinkInit& init)
{
    if (links_.contains(init.key))
        return;
    auto* link = new Link();
    link->init = init;
    refreshContext(*link);
    links_.insert(init.key, link);
    linkCount_.fetch_add(1, std::memory_order_relaxed);
}

void IoShard::removeLinkInternal(quint32 key)
{
    Link* link = links_.value(key);
    if (link == nullptr)
        return;
    link->pendingRemove = true;
    wheel_.cancel(link->connectTimer);
    wheel_.cancel(link->reconnectTimer);
    link->connectTimer = 0;
    link->reconnectTimer = 0;
    if (link->handler)
        link->handler->reset();
    link->connected = false;
    link->connecting = false;
    if (link->init.runtime) {
        link->init.runtime->connected.store(false, std::memory_order_relaxed);
        link->init.runtime->connecting.store(false, std::memory_order_relaxed);
    }
    link->context.transportConnected = false;
    abortSocket(*link);
    processDeferredRemovals();
}

void IoShard::connectLinkInternal(quint32 key, const service::LinkSpec& spec)
{
    Link* link = links_.value(key);
    if (link == nullptr)
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    wheel_.setNow(now);
    const bool protocolChanged = link->init.spec.protocol != spec.protocol;
    link->init.spec = spec;
    if (protocolChanged) {
        if (link->handler)
            link->handler->reset();
        link->handler.reset();
    }

    link->manual = false;
    if (link->init.runtime)
        link->init.runtime->manualDisconnect.store(false, std::memory_order_relaxed);
    link->reconnectAttempt = 0;
    if (link->init.runtime)
        link->init.runtime->reconnectAttempts.store(0, std::memory_order_relaxed);
    wheel_.cancel(link->reconnectTimer);
    link->reconnectTimer = 0;
    wheel_.cancel(link->connectTimer);
    link->connectTimer = 0;

    if (link->sock != 0 || link->pendingOps > 0) {
        link->connected = false;
        link->connecting = false;
        if (link->init.runtime) {
            link->init.runtime->connected.store(false, std::memory_order_relaxed);
            link->init.runtime->connecting.store(false, std::memory_order_relaxed);
        }
        link->context.transportConnected = false;
        if (link->handler)
            link->handler->reset();
        abortSocket(*link);
    }

    startConnect(*link, now);
}

void IoShard::disconnectLinkInternal(quint32 key, bool manual)
{
    Link* link = links_.value(key);
    if (link == nullptr)
        return;
    link->manual = manual;
    if (link->init.runtime)
        link->init.runtime->manualDisconnect.store(manual, std::memory_order_relaxed);
    wheel_.cancel(link->connectTimer);
    wheel_.cancel(link->reconnectTimer);
    link->connectTimer = 0;
    link->reconnectTimer = 0;

    const bool wasConnected = link->connected;
    link->connected = false;
    link->connecting = false;
    if (link->init.runtime) {
        link->init.runtime->connected.store(false, std::memory_order_relaxed);
        link->init.runtime->connecting.store(false, std::memory_order_relaxed);
    }
    link->context.transportConnected = false;
    if (link->handler)
        link->handler->reset();
    abortSocket(*link);
    if (manual && wasConnected)
        emit connectionChanged(key, false, QStringLiteral("已断开"));
}

void IoShard::closeAllInternal()
{
    const auto keys = links_.keys();
    for (const quint32 key : keys)
        disconnectLinkInternal(key, true);
}

void IoShard::sendCommandInternal(quint32 key, quint64 requestId, test::DeviceCommand command,
                                  int channel, int value)
{
    Link* link = links_.value(key);
    if (link == nullptr || !link->connected || !link->handler || link->aborting) {
        if (broker_ != nullptr)
            broker_->complete(requestId, false, 0xFF);
        return;
    }
    link->handler->sendCommand(requestId, command, channel, value);
}

void IoShard::queryTextInternal(quint32 key, quint64 requestId, const QString& cmd,
                                int timeoutMs)
{
    Link* link = links_.value(key);
    if (link == nullptr || !link->connected || !link->handler || link->aborting) {
        if (broker_ != nullptr)
            broker_->complete(requestId, false, 0xFF);
        return;
    }
    link->handler->queryText(requestId, cmd, timeoutMs);
}

void IoShard::sendData(quint32 key, const QByteArray& data)
{
    Link* link = links_.value(key);
    if (link == nullptr || !link->connected || link->aborting || link->pendingRemove
        || data.isEmpty()) {
        return;
    }
    const std::size_t total = link->sendActive.size() + link->sendQueue.size()
        + static_cast<std::size_t>(data.size());
    if (total > kMaxSendBuffer) {
        emitLog(*link, QStringLiteral("发送缓冲溢出，断开连接"));
        onDisconnected(*link, QStringLiteral("发送缓冲溢出"));
        return;
    }
    link->sendQueue.insert(link->sendQueue.end(), data.constData(),
                           data.constData() + data.size());
    flushSend(*link);
}

void IoShard::flushSend(Link& link)
{
    if (link.sendPending || !link.connected || link.aborting || link.sock == 0)
        return;
    if (link.sendActive.empty() || link.sendSent >= link.sendActive.size()) {
        link.sendActive.clear();
        link.sendSent = 0;
        if (link.sendQueue.empty())
            return;
        link.sendActive.swap(link.sendQueue);
    }

    const char* ptr = link.sendActive.data() + link.sendSent;
    const int length = static_cast<int>(link.sendActive.size() - link.sendSent);
    QString error;
    link.sendBytes = 0;
    if (!IocpTransport::sendAsync(link.sock, ptr, length, &link.sendOv,
                                  &link.sendBytes, &error)) {
        emitLog(link, QStringLiteral("发送失败：%1").arg(error));
        onDisconnected(link, error);
        return;
    }
    link.sendPending = true;
    ++link.pendingOps;
}

bool IoShard::startRecv(Link& link, QString* error)
{
    if (link.sock == 0 || !link.connected || link.aborting || link.recvPending)
        return false;
    link.recvFlags = 0;
    link.recvBytes = 0;
    if (!IocpTransport::recvAsync(link.sock, link.recvBuf, static_cast<int>(sizeof(link.recvBuf)),
                                  &link.recvOv, &link.recvFlags, &link.recvBytes, error)) {
        return false;
    }
    link.recvPending = true;
    ++link.pendingOps;
    return true;
}

void IoShard::startConnect(Link& link, qint64 nowMs)
{
    if (shuttingDown_.load(std::memory_order_acquire))
        return;
    wheel_.setNow(nowMs);
    if (link.sock != 0 || link.pendingOps > 0) {
        // 等待旧 socket 的取消完成包回收后再发起连接，避免 OVERLAPPED 复用冲突。
        const quint32 key = link.init.key;
        wheel_.addTimer(20, [this, key] {
            Link* target = links_.value(key);
            if (target != nullptr && !target->manual && !target->connected
                && !target->connecting && !shuttingDown_.load(std::memory_order_acquire)) {
                startConnect(*target, QDateTime::currentMSecsSinceEpoch());
            }
        });
        return;
    }

    refreshContext(link);
    if (!link.handler)
        createHandler(link);

    ++link.attemptToken;
    const quint64 token = link.attemptToken;
    link.connecting = true;
    link.connected = false;
    link.aborting = false;
    link.recvPending = false;
    link.sendPending = false;
    link.connectOv.reset();
    link.context.transportConnected = false;
    if (link.init.runtime) {
        link.init.runtime->connecting.store(true, std::memory_order_relaxed);
        link.init.runtime->connected.store(false, std::memory_order_relaxed);
    }

    QString error;
    const quintptr sock = IocpTransport::createSocket(&error);
    if (sock == 0) {
        failConnect(link, error.isEmpty() ? QStringLiteral("创建 socket 失败") : error);
        return;
    }
    link.sock = sock;
    if (!IocpTransport::associate(iocp_, sock, &link, &error)) {
        IocpTransport::closeSocket(sock);
        link.sock = 0;
        failConnect(link, error);
        return;
    }
    link.connectBytes = 0;
    if (!IocpTransport::connectAsync(sock, link.init.spec.host,
                                     static_cast<quint16>(link.init.spec.port),
                                     &link.connectOv, &link.connectBytes, &error)) {
        IocpTransport::closeSocket(sock);
        link.sock = 0;
        failConnect(link, error);
        return;
    }
    ++link.pendingOps;

    const quint32 key = link.init.key;
    wheel_.cancel(link.connectTimer);
    link.connectTimer = wheel_.addTimer(kConnectTimeoutMs, [this, key, token] {
        Link* target = links_.value(key);
        if (target == nullptr || target->attemptToken != token || !target->connecting)
            return;
        target->connectTimer = 0;
        failConnect(*target, QStringLiteral("连接超时"));
    });
}

void IoShard::handleCompletion(const IocpCompletion& completion)
{
    if (completion.key == nullptr || completion.key == &wakeSentinel_
        || completion.overlapped == nullptr) {
        return;
    }
    Link* link = static_cast<Link*>(completion.key);
    if (link == nullptr)
        return;
    if (link->pendingOps > 0)
        --link->pendingOps;
    void* overlapped = completion.overlapped;

    if (link->pendingRemove || shuttingDown_.load(std::memory_order_acquire)) {
        maybeFinalizeSocket(*link);
        return;
    }

    if (overlapped == static_cast<void*>(&link->connectOv)) {
        if (!link->connecting) {
            maybeFinalizeSocket(*link);
            return;
        }
        quint32 bytes = 0;
        int err = 0;
        const bool ok = IocpTransport::overlappedResult(link->sock, overlapped, &bytes, &err);
        if (!ok) {
            failConnect(*link, IocpTransport::errorText(err));
            maybeFinalizeSocket(*link);
            return;
        }
        IocpTransport::finishConnect(link->sock);
        link->connecting = false;
        link->connected = true;
        link->aborting = false;
        link->lastInboundMs = QDateTime::currentMSecsSinceEpoch();
        link->reconnectAttempt = 0;
        if (link->init.runtime) {
            link->init.runtime->connected.store(true, std::memory_order_relaxed);
            link->init.runtime->connecting.store(false, std::memory_order_relaxed);
            link->init.runtime->lastInboundMs.store(link->lastInboundMs,
                                                     std::memory_order_relaxed);
            link->init.runtime->reconnectAttempts.store(0, std::memory_order_relaxed);
        }
        wheel_.cancel(link->connectTimer);
        link->connectTimer = 0;
        refreshContext(*link);
        if (!link->handler)
            createHandler(*link);

        QString recvError;
        const bool recvStarted = startRecv(*link, &recvError);
        if (!recvStarted) {
            failConnect(*link, recvError.isEmpty() ? QStringLiteral("启动接收失败") : recvError);
            maybeFinalizeSocket(*link);
            return;
        }
        if (link->handler)
            link->handler->onConnected();
        emit connectionChanged(link->init.key, true, QStringLiteral("已连接"));
        emit connectResult(link->init.key, true, QStringLiteral("已连接"));
        maybeFinalizeSocket(*link);
        return;
    }

    if (link->aborting || !link->connected) {
        maybeFinalizeSocket(*link);
        return;
    }

    if (overlapped == static_cast<void*>(&link->recvOv)) {
        link->recvPending = false;
        if (link->aborting || !link->connected) {
            maybeFinalizeSocket(*link);
            return;
        }
        quint32 bytes = completion.bytes;
        int err = 0;
        const bool ok = IocpTransport::overlappedResult(link->sock, overlapped, &bytes, &err);
        if (!ok) {
            onDisconnected(*link, IocpTransport::errorText(err));
            maybeFinalizeSocket(*link);
            return;
        }
        if (bytes == 0) {
            emitLog(*link, QStringLiteral("连接已关闭"));
            onDisconnected(*link, QStringLiteral("连接已关闭"));
            maybeFinalizeSocket(*link);
            return;
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        link->lastInboundMs = now;
        if (link->init.runtime) {
            link->init.runtime->bytes.fetch_add(bytes, std::memory_order_relaxed);
            link->init.runtime->lastInboundMs.store(now, std::memory_order_relaxed);
        }
        if (link->handler) {
            const QByteArray data(link->recvBuf, static_cast<int>(bytes));
            link->handler->onBytes(data);
        }
        if (link->connected && !link->aborting) {
            QString recvError;
            if (!startRecv(*link, &recvError)) {
                onDisconnected(*link, recvError.isEmpty() ? QStringLiteral("重启接收失败")
                                                          : recvError);
            }
        }
        maybeFinalizeSocket(*link);
        return;
    }

    if (overlapped == static_cast<void*>(&link->sendOv)) {
        link->sendPending = false;
        if (link->aborting || !link->connected) {
            maybeFinalizeSocket(*link);
            return;
        }
        quint32 bytes = completion.bytes;
        int err = 0;
        const bool ok = IocpTransport::overlappedResult(link->sock, overlapped, &bytes, &err);
        if (!ok) {
            onDisconnected(*link, IocpTransport::errorText(err));
            maybeFinalizeSocket(*link);
            return;
        }
        link->sendSent += bytes;
        if (link->sendSent >= link->sendActive.size()) {
            link->sendActive.clear();
            link->sendSent = 0;
        }
        if (link->connected && !link->aborting)
            flushSend(*link);
        maybeFinalizeSocket(*link);
        return;
    }

    maybeFinalizeSocket(*link);
}

void IoShard::failConnect(Link& link, const QString& detail)
{
    if (!link.connecting && !link.connected)
        return;
    const bool wasConnecting = link.connecting;
    const bool wasConnected = link.connected;
    link.connecting = false;
    link.connected = false;
    if (link.init.runtime) {
        link.init.runtime->connecting.store(false, std::memory_order_relaxed);
        link.init.runtime->connected.store(false, std::memory_order_relaxed);
    }
    wheel_.cancel(link.connectTimer);
    link.connectTimer = 0;
    link.context.transportConnected = false;
    if (link.handler)
        link.handler->reset();
    abortSocket(link);

    if (wasConnecting) {
        emit connectResult(link.init.key, false, detail);
        emit connectionChanged(link.init.key, false, detail);
    } else if (wasConnected) {
        emit connectionChanged(link.init.key, false, detail);
    }
    if (!link.manual && !shuttingDown_.load(std::memory_order_acquire))
        scheduleReconnect(link, QDateTime::currentMSecsSinceEpoch());
}

void IoShard::onDisconnected(Link& link, const QString& detail)
{
    failConnect(link, detail);
}

void IoShard::abortSocket(Link& link)
{
    if (link.sock == 0) {
        maybeFinalizeSocket(link);
        return;
    }
    if (!link.aborting) {
        link.aborting = true;
        IocpTransport::cancelIo(link.sock);
    }
    maybeFinalizeSocket(link);
}

void IoShard::maybeFinalizeSocket(Link& link)
{
    if (!link.aborting || link.pendingOps > 0)
        return;
    if (link.sock != 0) {
        IocpTransport::closeSocket(link.sock);
        link.sock = 0;
    }
    link.aborting = false;
    link.recvPending = false;
    link.sendPending = false;
    link.sendActive.clear();
    link.sendQueue.clear();
    link.sendSent = 0;
}

void IoShard::scheduleReconnect(Link& link, qint64 nowMs)
{
    wheel_.setNow(nowMs);
    if (link.reconnectTimer != 0)
        return;
    const int attempt = link.reconnectAttempt++;
    const int delaySec = std::min(4, 1 << std::min(attempt, 2)); // 1s -> 2s -> 4s
    if (link.init.runtime) {
        link.init.runtime->reconnectAttempts.store(link.reconnectAttempt,
                                                   std::memory_order_relaxed);
    }
    const quint32 key = link.init.key;
    link.reconnectTimer = wheel_.addTimer(delaySec * 1000, [this, key] {
        Link* target = links_.value(key);
        if (target == nullptr || target->manual
            || shuttingDown_.load(std::memory_order_acquire)) {
            return;
        }
        target->reconnectTimer = 0;
        startConnect(*target, QDateTime::currentMSecsSinceEpoch());
    });
}

void IoShard::tick(qint64 nowMs)
{
    wheel_.advance(nowMs);
    for (auto it = links_.begin(); it != links_.end(); ++it) {
        Link* link = it.value();
        if (link == nullptr || !link->connected || link->aborting)
            continue;
        if (link->handler)
            link->handler->onTick(nowMs);
        if (link->lastInboundMs > 0 && nowMs - link->lastInboundMs > kHeartbeatTimeoutMs) {
            emitLog(*link, QStringLiteral("链路超时，准备重连"));
            failConnect(*link, QStringLiteral("心跳超时"));
        }
    }
}

void IoShard::processDeferredRemovals()
{
    for (auto it = links_.begin(); it != links_.end();) {
        Link* link = it.value();
        if (link != nullptr && link->pendingRemove && link->pendingOps == 0
            && link->sock == 0) {
            link->handler.reset();
            delete link;
            it = links_.erase(it);
            linkCount_.fetch_sub(1, std::memory_order_relaxed);
        } else {
            ++it;
        }
    }
}

void IoShard::performShutdown()
{
    if (shutdownPerformed_)
        return;
    shutdownPerformed_ = true;
    shuttingDown_.store(true, std::memory_order_release);
    wheel_.clear();

    for (auto it = links_.begin(); it != links_.end(); ++it) {
        Link* link = it.value();
        if (link == nullptr)
            continue;
        wheel_.cancel(link->connectTimer);
        wheel_.cancel(link->reconnectTimer);
        link->connectTimer = 0;
        link->reconnectTimer = 0;
        link->connected = false;
        link->connecting = false;
        if (link->init.runtime) {
            link->init.runtime->connected.store(false, std::memory_order_relaxed);
            link->init.runtime->connecting.store(false, std::memory_order_relaxed);
        }
        link->context.transportConnected = false;
        if (link->handler)
            link->handler->reset();
        if (link->sock != 0)
            abortSocket(*link);
    }

    // 等待 CancelIoEx 的完成包全部回收，避免释放含 OVERLAPPED 的 Link。
    const qint64 startMs = QDateTime::currentMSecsSinceEpoch();
    while (QDateTime::currentMSecsSinceEpoch() - startMs < 2000) {
        bool anyPending = false;
        for (auto it = links_.constBegin(); it != links_.constEnd(); ++it) {
            if (it.value() != nullptr && it.value()->pendingOps > 0) {
                anyPending = true;
                break;
            }
        }
        if (!anyPending)
            break;
        IocpCompletion completions[64];
        const int count = IocpTransport::poll(iocp_, completions, 64, 10);
        if (count <= 0)
            continue;
        for (int i = 0; i < count; ++i) {
            const IocpCompletion& completion = completions[i];
            if (completion.key == nullptr || completion.key == &wakeSentinel_)
                continue;
            Link* link = static_cast<Link*>(completion.key);
            if (link == nullptr)
                continue;
            if (link->pendingOps > 0)
                --link->pendingOps;
            maybeFinalizeSocket(*link);
        }
    }

    const auto keys = links_.keys();
    for (const quint32 key : keys) {
        Link* link = links_.value(key);
        if (link == nullptr)
            continue;
        if (link->sock != 0) {
            IocpTransport::closeSocket(link->sock);
            link->sock = 0;
        }
        link->handler.reset();
        delete link;
    }
    links_.clear();
    linkCount_.store(0, std::memory_order_relaxed);
    running_.store(false, std::memory_order_release);
}

} // namespace aegis::engine
