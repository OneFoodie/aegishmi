#include "engine/io_shard.h"

#include "engine/command_broker.h"
#include "engine/handlers/custom_handler.h"
#include "engine/handlers/eip_handler.h"
#include "engine/handlers/modbus_tcp_handler.h"
#include "engine/handlers/mqtt_handler.h"
#include "engine/handlers/scpi_handler.h"
#include "engine/sample_queue.h"

#include <QAbstractSocket>
#include <QDateTime>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>

namespace aegis::engine {

namespace {
constexpr int kTickMs = 10;
constexpr int kConnectTimeoutMs = 2000;
constexpr int kHeartbeatTimeoutMs = 15000;
} // namespace

IoShard::IoShard(int index, SampleQueue* queue, CommandBroker* broker, QObject* parent)
    : QObject(parent)
    , index_(index)
    , queue_(queue)
    , broker_(broker)
{
    tickTimer_ = new QTimer(this);
    tickTimer_->setTimerType(Qt::CoarseTimer);
    tickTimer_->setInterval(kTickMs);
    connect(tickTimer_, &QTimer::timeout, this, &IoShard::onTick);
}

void IoShard::start()
{
    if (tickTimer_ != nullptr && !tickTimer_->isActive())
        tickTimer_->start();
}

IoShard::~IoShard()
{
    shutdown();
}

void IoShard::addLink(const LinkInit& init)
{
    if (links_.contains(init.key))
        return;

    Link* link = new Link();
    link->init = init;
    link->socket = new QTcpSocket(this);

    const quint32 key = init.key;
    QTcpSocket* socket = link->socket;
    connect(socket, &QTcpSocket::connected, this, [this, key] { onSocketConnected(key); });
    connect(socket, &QTcpSocket::readyRead, this, [this, key] { onSocketReadyRead(key); });
    connect(socket, &QTcpSocket::disconnected, this, [this, key] {
        onSocketDisconnected(key);
    });
    connect(socket, &QTcpSocket::errorOccurred, this,
            [this, key](QAbstractSocket::SocketError) { onSocketError(key); });

    refreshContext(*link);
    links_.insert(key, link);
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
    link.context.socket = link.socket;
    link.context.queue = queue_;
    link.context.broker = broker_;
    const quint32 key = link.init.key;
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

void IoShard::removeLink(quint32 key)
{
    auto it = links_.find(key);
    if (it == links_.end())
        return;
    Link* link = it.value();
    if (link != nullptr) {
        wheel_.cancel(link->connectTimer);
        wheel_.cancel(link->reconnectTimer);
        if (link->socket != nullptr) {
            link->socket->disconnect(this);
            link->socket->abort();
            delete link->socket;
            link->socket = nullptr;
        }
        link->handler.reset();
        delete link;
    }
    links_.erase(it);
}

void IoShard::emitLog(Link& link, const QString& message)
{
    emit logMessage(link.init.key, message);
}

void IoShard::connectLink(quint32 key, const service::LinkSpec& spec)
{
    Link* link = links_.value(key);
    if (link == nullptr)
        return;

    const bool protocolChanged = link->init.spec.protocol != spec.protocol;
    link->init.spec = spec;
    if (protocolChanged) {
        if (link->handler != nullptr)
            link->handler->reset();
        link->handler.reset();
    }

    wheel_.setNow(QDateTime::currentMSecsSinceEpoch());
    link->manual = false;
    link->init.runtime->manualDisconnect.store(false, std::memory_order_relaxed);
    link->reconnectAttempt = 0;
    link->init.runtime->reconnectAttempts.store(0, std::memory_order_relaxed);
    wheel_.cancel(link->reconnectTimer);
    link->reconnectTimer = 0;
    wheel_.cancel(link->connectTimer);
    link->connectTimer = 0;

    if (link->socket != nullptr) {
        link->socket->disconnect(this);
        link->socket->abort();
        const quint32 k = key;
        QTcpSocket* socket = link->socket;
        connect(socket, &QTcpSocket::connected, this, [this, k] { onSocketConnected(k); });
        connect(socket, &QTcpSocket::readyRead, this, [this, k] { onSocketReadyRead(k); });
        connect(socket, &QTcpSocket::disconnected, this, [this, k] {
            onSocketDisconnected(k);
        });
        connect(socket, &QTcpSocket::errorOccurred, this,
                [this, k](QAbstractSocket::SocketError) { onSocketError(k); });
    }

    startConnect(*link, QDateTime::currentMSecsSinceEpoch());
}

void IoShard::startConnect(Link& link, qint64 nowMs)
{
    if (shuttingDown_ || link.socket == nullptr)
        return;

    wheel_.setNow(nowMs);
    refreshContext(link);
    if (!link.handler)
        createHandler(link);

    ++link.attemptToken;
    const quint64 token = link.attemptToken;
    const quint32 key = link.init.key;
    link.connecting = true;
    link.connected = false;
    link.init.runtime->connecting.store(true, std::memory_order_relaxed);
    link.init.runtime->connected.store(false, std::memory_order_relaxed);

    wheel_.cancel(link.connectTimer);
    link.connectTimer = wheel_.addTimer(kConnectTimeoutMs, [this, key, token] {
        Link* target = links_.value(key);
        if (target == nullptr || target->attemptToken != token || !target->connecting)
            return;
        target->connectTimer = 0;
        failConnect(*target, QStringLiteral("连接超时"));
    });

    link.socket->connectToHost(link.init.spec.host, link.init.spec.port);
    Q_UNUSED(nowMs);
}

void IoShard::onSocketConnected(quint32 key)
{
    Link* link = links_.value(key);
    if (link == nullptr || !link->connecting)
        return;

    link->connecting = false;
    link->connected = true;
    link->lastInboundMs = QDateTime::currentMSecsSinceEpoch();
    link->reconnectAttempt = 0;
    link->init.runtime->connected.store(true, std::memory_order_relaxed);
    link->init.runtime->connecting.store(false, std::memory_order_relaxed);
    link->init.runtime->lastInboundMs.store(link->lastInboundMs, std::memory_order_relaxed);
    link->init.runtime->reconnectAttempts.store(0, std::memory_order_relaxed);
    wheel_.cancel(link->connectTimer);
    link->connectTimer = 0;

    refreshContext(*link);
    if (!link->handler)
        createHandler(*link);
    if (link->handler)
        link->handler->onConnected();

    emit connectionChanged(key, true, QStringLiteral("已连接"));
    emit connectResult(key, true, QStringLiteral("已连接"));
}

void IoShard::onSocketReadyRead(quint32 key)
{
    Link* link = links_.value(key);
    if (link == nullptr || link->socket == nullptr)
        return;
    const QByteArray data = link->socket->readAll();
    if (data.isEmpty())
        return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    link->lastInboundMs = now;
    if (link->init.runtime) {
        link->init.runtime->bytes.fetch_add(static_cast<std::uint64_t>(data.size()),
                                            std::memory_order_relaxed);
        link->init.runtime->lastInboundMs.store(now, std::memory_order_relaxed);
    }
    if (link->handler)
        link->handler->onBytes(data);
}

void IoShard::onSocketError(quint32 key)
{
    Link* link = links_.value(key);
    if (link == nullptr || link->socket == nullptr)
        return;
    const QString detail = link->socket->errorString();
    if (link->connecting) {
        failConnect(*link, detail);
    } else if (link->connected) {
        emitLog(*link, QStringLiteral("网络错误：") + detail);
    }
}

void IoShard::failConnect(Link& link, const QString& detail)
{
    if (!link.connecting && !link.connected)
        return;

    const bool wasConnecting = link.connecting;
    const bool wasConnected = link.connected;
    link.connecting = false;
    link.connected = false;
    link.init.runtime->connecting.store(false, std::memory_order_relaxed);
    link.init.runtime->connected.store(false, std::memory_order_relaxed);
    wheel_.cancel(link.connectTimer);
    link.connectTimer = 0;
    if (link.socket != nullptr)
        link.socket->abort();
    if (link.handler)
        link.handler->reset();

    if (wasConnecting) {
        emit connectResult(link.init.key, false, detail);
        emit connectionChanged(link.init.key, false, detail);
    } else if (wasConnected) {
        emit connectionChanged(link.init.key, false, detail);
    }
    if (!link.manual && !shuttingDown_)
        scheduleReconnect(link, QDateTime::currentMSecsSinceEpoch());
}

void IoShard::onSocketDisconnected(quint32 key)
{
    Link* link = links_.value(key);
    if (link == nullptr)
        return;
    if (link->connecting) {
        failConnect(*link, QStringLiteral("连接中断"));
        return;
    }
    if (!link->connected)
        return;

    link->connected = false;
    link->init.runtime->connected.store(false, std::memory_order_relaxed);
    if (link->handler)
        link->handler->reset();
    emit connectionChanged(key, false, QStringLiteral("未连接"));
    if (!link->manual && !shuttingDown_)
        scheduleReconnect(*link, QDateTime::currentMSecsSinceEpoch());
}

void IoShard::scheduleReconnect(Link& link, qint64 nowMs)
{
    wheel_.setNow(nowMs);
    if (link.reconnectTimer != 0)
        return;
    const int attempt = link.reconnectAttempt++;
    const int delaySec = std::min(4, 1 << std::min(attempt, 2)); // 1s -> 2s -> 4s
    link.init.runtime->reconnectAttempts.store(link.reconnectAttempt,
                                               std::memory_order_relaxed);
    const quint32 key = link.init.key;
    link.reconnectTimer = wheel_.addTimer(delaySec * 1000, [this, key] {
        Link* target = links_.value(key);
        if (target == nullptr || target->manual || shuttingDown_)
            return;
        target->reconnectTimer = 0;
        startConnect(*target, QDateTime::currentMSecsSinceEpoch());
    });
}

void IoShard::disconnectLink(quint32 key, bool manual)
{
    Link* link = links_.value(key);
    if (link == nullptr)
        return;
    link->manual = manual;
    link->init.runtime->manualDisconnect.store(manual, std::memory_order_relaxed);
    wheel_.cancel(link->reconnectTimer);
    link->reconnectTimer = 0;
    wheel_.cancel(link->connectTimer);
    link->connectTimer = 0;

    const bool wasOnline = link->connected;
    link->connecting = false;
    link->connected = false;
    link->init.runtime->connecting.store(false, std::memory_order_relaxed);
    link->init.runtime->connected.store(false, std::memory_order_relaxed);
    if (link->socket != nullptr) {
        link->socket->disconnect(this);
        link->socket->abort();
        const quint32 k = key;
        QTcpSocket* socket = link->socket;
        connect(socket, &QTcpSocket::connected, this, [this, k] { onSocketConnected(k); });
        connect(socket, &QTcpSocket::readyRead, this, [this, k] { onSocketReadyRead(k); });
        connect(socket, &QTcpSocket::disconnected, this, [this, k] {
            onSocketDisconnected(k);
        });
        connect(socket, &QTcpSocket::errorOccurred, this,
                [this, k](QAbstractSocket::SocketError) { onSocketError(k); });
    }
    if (link->handler)
        link->handler->reset();
    if (wasOnline)
        emit connectionChanged(key, false, QStringLiteral("已断开"));
}

void IoShard::closeAll()
{
    const auto keys = links_.keys();
    for (const quint32 key : keys)
        disconnectLink(key, true);
}

void IoShard::sendCommand(quint32 key, quint64 requestId, test::DeviceCommand command,
                          int channel, int value)
{
    Link* link = links_.value(key);
    if (link == nullptr || !link->connected || !link->handler) {
        if (broker_ != nullptr)
            broker_->complete(requestId, false, 0xFF);
        return;
    }
    link->handler->sendCommand(requestId, command, channel, value);
}

void IoShard::queryText(quint32 key, quint64 requestId, const QString& cmd, int timeoutMs)
{
    Link* link = links_.value(key);
    if (link == nullptr || !link->connected || !link->handler) {
        if (broker_ != nullptr)
            broker_->complete(requestId, false, 0xFF);
        return;
    }
    link->handler->queryText(requestId, cmd, timeoutMs);
}

void IoShard::shutdown()
{
    if (shuttingDown_)
        return;
    shuttingDown_ = true;
    if (tickTimer_ != nullptr) {
        tickTimer_->stop();
        delete tickTimer_;
        tickTimer_ = nullptr;
    }
    wheel_.clear();

    const auto keys = links_.keys();
    for (const quint32 key : keys) {
        Link* link = links_.value(key);
        if (link == nullptr)
            continue;
        wheel_.cancel(link->connectTimer);
        wheel_.cancel(link->reconnectTimer);
        if (link->socket != nullptr) {
            link->socket->disconnect(this);
            link->socket->abort();
            delete link->socket;
            link->socket = nullptr;
        }
        link->handler.reset();
        delete link;
    }
    links_.clear();
}

void IoShard::onTick()
{
    if (shuttingDown_)
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    wheel_.advance(now);

    for (auto it = links_.begin(); it != links_.end(); ++it) {
        Link* link = it.value();
        if (link == nullptr || !link->connected)
            continue;
        if (link->handler)
            link->handler->onTick(now);
        if (link->lastInboundMs > 0 && now - link->lastInboundMs > kHeartbeatTimeoutMs) {
            emitLog(*link, QStringLiteral("链路超时，准备重连"));
            failConnect(*link, QStringLiteral("心跳超时"));
        }
    }
}

} // namespace aegis::engine
