#include "infra/mqtt_client.h"

#include <QAbstractSocket>
#include <QCoreApplication>
#include <QDebug>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QTcpSocket>
#include <QTimer>

namespace aegis::infra {

MqttClient::MqttClient(QObject* parent)
    : QObject(parent)
{
    socket_ = new QTcpSocket(this);

    keepAliveTimer_ = new QTimer(this);
    keepAliveTimer_->setInterval(30000);
    connect(keepAliveTimer_, &QTimer::timeout, this, &MqttClient::onKeepAlive);

    textTimer_ = new QTimer(this);
    textTimer_->setSingleShot(true);
    connect(textTimer_, &QTimer::timeout, this, &MqttClient::onTextTimeout);

    connect(socket_, &QTcpSocket::connected, this, &MqttClient::onConnected);
    connect(socket_, &QTcpSocket::disconnected, this, &MqttClient::onDisconnected);
    connect(socket_, &QTcpSocket::readyRead, this, &MqttClient::onReadyRead);
    connect(socket_, &QTcpSocket::errorOccurred, this,
            [this](QAbstractSocket::SocketError) {
                if (!closing_)
                    emit failed(socket_->errorString());
            });
}

MqttClient::~MqttClient() = default;

void MqttClient::open(const QString& host, quint16 port, const QJsonObject& options)
{
    parseOptions(options);
    if (clientId_.isEmpty()) {
        clientId_ = QStringLiteral("aegis-hmi-%1")
                        .arg(QCoreApplication::applicationPid());
    }

    resetSession();
    closing_ = false;

    // 同一个对象可能因自动重连再次 open，先清掉旧会话。
    socket_->abort();
    buffer_.clear();
    socket_->connectToHost(host, port);
}

void MqttClient::close()
{
    closing_ = true;
    keepAliveTimer_->stop();
    textTimer_->stop();

    if (socket_->state() == QAbstractSocket::ConnectedState) {
        sendPacket(protocol::mqtt::encodeDisconnect());
        socket_->flush();
    }
    socket_->abort();

    if (opened_) {
        opened_ = false;
        emit closed();
    }
    if (pendingTextTransaction_ != 0) {
        const quint16 transaction = pendingTextTransaction_;
        pendingTextTransaction_ = 0;
        emit readCompleted(transaction, false, QString());
    }
    packetToTransaction_.clear();
    buffer_.clear();
    closing_ = false;
}

void MqttClient::publishCommand(quint16 transaction, const QByteArray& topic,
                                const QByteArray& payload, int qos)
{
    if (!opened_) {
        emit writeCompleted(transaction, false, 0xFF);
        return;
    }

    protocol::mqtt::PublishMessage message;
    message.topic = QString::fromUtf8(topic);
    message.payload = payload;
    message.qos = qBound(0, qos, 1);

    if (message.qos > 0) {
        message.packetId = nextPacketId_++;
        if (nextPacketId_ == 0)
            nextPacketId_ = 1;
        packetToTransaction_.insert(message.packetId, transaction);
    }

    sendPacket(protocol::mqtt::encodePublish(message));

    // QoS0 没有 PUBACK，写出即视为成功；QoS1 等 broker 回 PUBACK。
    if (message.qos == 0)
        emit writeCompleted(transaction, true, 0);
}

void MqttClient::requestText(quint16 transaction, int timeoutMs)
{
    if (!opened_) {
        emit readCompleted(transaction, false, QString());
        return;
    }

    // 版本主题通常是 retained 消息，订阅后就已经缓存；否则等设备下一次上报。
    if (!versionText_.isEmpty()) {
        emit readCompleted(transaction, true, versionText_);
        return;
    }

    pendingTextTransaction_ = transaction;
    textTimer_->start(qMax(100, timeoutMs));
}

void MqttClient::onConnected()
{
    sendPacket(protocol::mqtt::encodeConnect(clientId_, user_, password_,
                                             keepAliveSec_, true));
}

void MqttClient::onDisconnected()
{
    keepAliveTimer_->stop();
    textTimer_->stop();
    packetToTransaction_.clear();
    buffer_.clear();

    const bool wasOpen = opened_;
    opened_ = false;
    if (pendingTextTransaction_ != 0) {
        const quint16 transaction = pendingTextTransaction_;
        pendingTextTransaction_ = 0;
        emit readCompleted(transaction, false, QString());
    }
    if (wasOpen)
        emit closed();
}

void MqttClient::onReadyRead()
{
    buffer_.append(socket_->readAll());

    protocol::mqtt::Frame frame;
    while (protocol::mqtt::takeFrame(buffer_, frame))
        handleFrame(frame);

    // 防御异常对端：单连接缓冲不允许无限增长（正常报文不会超过 1MB）。
    if (buffer_.size() > 1024 * 1024) {
        qWarning() << "MqttClient: 入站缓冲超过 1MB，丢弃残留字节";
        buffer_.clear();
    }
}

void MqttClient::onKeepAlive()
{
    if (opened_)
        sendPacket(protocol::mqtt::encodePingReq());
}

void MqttClient::onTextTimeout()
{
    if (pendingTextTransaction_ == 0)
        return;
    const quint16 transaction = pendingTextTransaction_;
    pendingTextTransaction_ = 0;
    emit readCompleted(transaction, false, QString());
}

void MqttClient::sendPacket(const QByteArray& packet)
{
    if (socket_ != nullptr)
        socket_->write(packet);
}

void MqttClient::handleFrame(const protocol::mqtt::Frame& frame)
{
    using namespace protocol::mqtt;

    switch (frame.type) {
    case ConnAck: {
        quint8 returnCode = 0xFF;
        if (!parseConnAck(frame.payload, returnCode) || returnCode != 0) {
            emit failed(QStringLiteral("MQTT CONNACK 拒绝，返回码 %1").arg(returnCode));
            socket_->abort();
            return;
        }
        opened_ = true;
        subscribeTopics();
        keepAliveTimer_->setInterval(keepAliveSec_ * 1000);
        keepAliveTimer_->start();
        emit opened();
        break;
    }
    case Publish: {
        PublishMessage message;
        if (!parsePublish(frame.flags, frame.payload, message))
            return;
        if (message.qos == 1)
            sendPacket(encodePubAck(message.packetId));
        processPublish(message);
        break;
    }
    case PubAck: {
        if (frame.payload.size() < 2)
            return;
        const quint16 packetId = static_cast<quint16>(
            (static_cast<quint8>(frame.payload.at(0)) << 8)
            | static_cast<quint8>(frame.payload.at(1)));
        const auto it = packetToTransaction_.find(packetId);
        if (it != packetToTransaction_.end()) {
            const quint16 transaction = it.value();
            packetToTransaction_.erase(it);
            emit writeCompleted(transaction, true, 0);
        }
        break;
    }
    default:
        break;
    }
}

void MqttClient::processPublish(const protocol::mqtt::PublishMessage& message)
{
    using protocol::mqtt::topicMatches;

    if (topicMatches(dataTopic_, message.topic)) {
        QJsonParseError error{};
        const QJsonDocument document =
            QJsonDocument::fromJson(message.payload, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject())
            return;

        const QJsonObject object = document.object();
        QVector<double> values;
        if (!fields_.isEmpty()) {
            values.reserve(fields_.size());
            for (const QString& field : fields_)
                values.append(object.value(field).toDouble() * scale_);
        } else if (object.value(QStringLiteral("values")).isArray()) {
            const QJsonArray array = object.value(QStringLiteral("values")).toArray();
            values.reserve(array.size());
            for (const QJsonValue& value : array)
                values.append(value.toDouble() * scale_);
        } else {
            // 约定：ch0/ch1/... 按顺序映射到通道；遇到缺号即停止。
            for (int channel = 0; channel < 64; ++channel) {
                const QString key = QStringLiteral("ch%1").arg(channel);
                if (!object.contains(key))
                    break;
                values.append(object.value(key).toDouble() * scale_);
            }
        }
        if (!values.isEmpty())
            emit valuesUpdated(values);
        return;
    }

    if (topicMatches(ackTopic_, message.topic)) {
        QJsonParseError error{};
        const QJsonDocument document =
            QJsonDocument::fromJson(message.payload, &error);
        if (error.error != QJsonParseError::NoError || !document.isObject())
            return;
        const QJsonObject object = document.object();
        const quint16 transaction = static_cast<quint16>(
            object.value(QStringLiteral("transaction")).toInt());
        const bool ok = object.value(QStringLiteral("ok")).toBool(true);
        if (transaction != 0)
            emit writeCompleted(transaction, ok, ok ? 0 : 1);
        return;
    }

    if (topicMatches(versionTopic_, message.topic)) {
        versionText_ = QString::fromUtf8(message.payload);
        if (pendingTextTransaction_ != 0) {
            const quint16 transaction = pendingTextTransaction_;
            pendingTextTransaction_ = 0;
            textTimer_->stop();
            emit readCompleted(transaction, true, versionText_);
        }
    }
}

void MqttClient::subscribeTopics()
{
    QStringList topics;
    for (const QString& topic : {dataTopic_, ackTopic_, versionTopic_}) {
        if (!topic.isEmpty() && !topics.contains(topic))
            topics.append(topic);
    }
    if (topics.isEmpty())
        return;

    quint16 packetId = nextPacketId_++;
    if (nextPacketId_ == 0)
        nextPacketId_ = 1;
    sendPacket(protocol::mqtt::encodeSubscribe(packetId, topics, qos_));
}

void MqttClient::resetSession()
{
    opened_ = false;
    keepAliveTimer_->stop();
    textTimer_->stop();
    packetToTransaction_.clear();
    buffer_.clear();
    versionText_.clear();
    pendingTextTransaction_ = 0;
}

void MqttClient::parseOptions(const QJsonObject& options)
{
    dataTopic_ = options.value(QStringLiteral("dataTopic"))
                     .toString(QStringLiteral("aegis/data"));
    cmdTopic_ = options.value(QStringLiteral("cmdTopic"))
                    .toString(QStringLiteral("aegis/cmd"));
    ackTopic_ = options.value(QStringLiteral("ackTopic"))
                    .toString(QStringLiteral("aegis/ack"));
    versionTopic_ = options.value(QStringLiteral("versionTopic"))
                        .toString(QStringLiteral("aegis/version"));

    fields_.clear();
    const QJsonArray fields = options.value(QStringLiteral("fields")).toArray();
    for (const QJsonValue& value : fields) {
        if (value.isString())
            fields_.append(value.toString());
    }

    scale_ = options.value(QStringLiteral("scale")).toDouble(1.0);
    if (scale_ == 0.0)
        scale_ = 1.0;
    qos_ = qBound(0, options.value(QStringLiteral("qos")).toInt(1), 1);
    keepAliveSec_ = qBound(5, options.value(QStringLiteral("keepAliveSec")).toInt(30),
                           3600);
    clientId_ = options.value(QStringLiteral("clientId")).toString();
    user_ = options.value(QStringLiteral("user")).toString();
    password_ = options.value(QStringLiteral("password")).toString();
}

} // namespace aegis::infra
