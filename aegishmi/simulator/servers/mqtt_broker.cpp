#include "servers/mqtt_broker.h"

#include "protocol/mqtt_packet.h"

#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

namespace aegis::sim {

using namespace aegis::protocol::mqtt;

MqttBroker::MqttBroker(QObject* parent)
    : QObject(parent)
{
    server_ = new QTcpServer(this);
    connect(server_, &QTcpServer::newConnection, this, &MqttBroker::onNewConnection);

    publishTimer_ = new QTimer(this);
    publishTimer_->setInterval(100);
    connect(publishTimer_, &QTimer::timeout, this, &MqttBroker::onPublishTick);
}

MqttBroker::~MqttBroker()
{
    stop();
}

bool MqttBroker::listen(quint16 port)
{
    if (!server_->listen(QHostAddress::Any, port))
        return false;

    retained_.insert(QStringLiteral("aegis/version"),
                     QByteArrayLiteral("AegisSim,MQTT,1.0"));
    // 发现扫描订阅 aegis/discovery/+：保留一条设备自报，使 Broker 可被扫描识别。
    const QString discovery =
        QStringLiteral("{\"vendor\":\"%1\",\"model\":\"%2\",\"serial\":\"%3\","
                       "\"version\":\"%4\"}")
            .arg(vendor_, modelName_, serial_, version_);
    retained_.insert(QStringLiteral("aegis/discovery/aegis-sim"), discovery.toUtf8());
    publishTimer_->start();
    return true;
}

void MqttBroker::setIdentity(const QString& vendor, const QString& model,
                             const QString& serial, const QString& version)
{
    vendor_ = vendor;
    modelName_ = model;
    serial_ = serial;
    version_ = version;
}

quint16 MqttBroker::port() const
{
    return server_->serverPort();
}

void MqttBroker::stop()
{
    publishTimer_->stop();
    const auto sockets = clients_.keys();
    for (QTcpSocket* socket : sockets) {
        socket->abort();
        socket->deleteLater();
    }
    clients_.clear();
    server_->close();
}

void MqttBroker::publish(const QString& topic, const QByteArray& payload, bool retain)
{
    if (retain)
        retained_.insert(topic, payload);

    PublishMessage message;
    message.topic = topic;
    message.payload = payload;
    message.qos = 0;
    message.retain = retain;
    const QByteArray packet = encodePublish(message);

    for (auto it = clients_.begin(); it != clients_.end(); ++it) {
        bool matched = false;
        for (const QString& filter : it.value().filters) {
            if (topicMatches(filter, topic)) {
                matched = true;
                break;
            }
        }
        if (matched)
            sendTo(it.key(), packet);
    }
}

void MqttBroker::onNewConnection()
{
    while (QTcpSocket* socket = server_->nextPendingConnection()) {
        clients_.insert(socket, Client{});
        connect(socket, &QTcpSocket::readyRead, this,
                [this, socket] { onReadyRead(socket); });
        connect(socket, &QTcpSocket::disconnected, this,
                [this, socket] { onClientDisconnected(socket); });
    }
}

void MqttBroker::onReadyRead(QTcpSocket* socket)
{
    const auto it = clients_.find(socket);
    if (it == clients_.end())
        return;

    QByteArray data = it.value().buffer;
    data.append(socket->readAll());

    Frame frame;
    while (takeFrame(data, frame)) {
        handlePacket(socket, frame.type, frame.flags, frame.payload);
        // DISCONNECT 会关闭并从表里移除，后续不能再碰 it。
        if (!clients_.contains(socket))
            return;
    }

    const auto current = clients_.find(socket);
    if (current != clients_.end()) {
        current.value().buffer = data;
        if (current.value().buffer.size() > 1024 * 1024)
            current.value().buffer.clear();
    }
}

void MqttBroker::onClientDisconnected(QTcpSocket* socket)
{
    clients_.remove(socket);
    socket->deleteLater();
}

void MqttBroker::onPublishTick()
{
    publish(QStringLiteral("aegis/data"), dataPayload(), false);
}

void MqttBroker::handlePacket(QTcpSocket* socket, quint8 type, quint8 flags,
                              const QByteArray& payload)
{
    switch (type) {
    case Connect:
        sendTo(socket, QByteArray::fromHex("20020000"));
        break;
    case Subscribe:
        handleSubscribe(socket, payload);
        break;
    case Publish: {
        PublishMessage message;
        if (!parsePublish(flags, payload, message))
            return;
        if (message.qos == 1)
            sendTo(socket, encodePubAck(message.packetId));
        if (message.topic.endsWith(QLatin1String("/cmd")))
            handleCommand(message.payload);
        publish(message.topic, message.payload, message.retain);
        break;
    }
    case PingReq:
        sendTo(socket, QByteArray::fromHex("d000"));
        break;
    case Disconnect:
        socket->disconnectFromHost();
        break;
    default:
        break;
    }
}

void MqttBroker::sendTo(QTcpSocket* socket, const QByteArray& packet)
{
    if (socket != nullptr && socket->state() == QAbstractSocket::ConnectedState)
        socket->write(packet);
}

void MqttBroker::handleSubscribe(QTcpSocket* socket, const QByteArray& payload)
{
    if (payload.size() < 2)
        return;

    const quint16 packetId = static_cast<quint16>(
        (static_cast<quint8>(payload.at(0)) << 8)
        | static_cast<quint8>(payload.at(1)));

    QByteArray body;
    body.append(static_cast<char>((packetId >> 8) & 0xFF));
    body.append(static_cast<char>(packetId & 0xFF));

    const auto it = clients_.find(socket);
    if (it == clients_.end())
        return;
    Client& client = it.value();

    int offset = 2;
    while (offset + 3 <= payload.size()) {
        const int topicLength = (static_cast<quint8>(payload.at(offset)) << 8)
            | static_cast<quint8>(payload.at(offset + 1));
        if (topicLength <= 0 || offset + 2 + topicLength + 1 > payload.size())
            break;

        const QString filter = QString::fromUtf8(
            payload.constData() + offset + 2, topicLength);
        const quint8 requestedQos = static_cast<quint8>(
            payload.at(offset + 2 + topicLength));
        if (!client.filters.contains(filter))
            client.filters.append(filter);

        body.append(static_cast<char>(qBound<quint8>(0, requestedQos, 1)));
        offset += 2 + topicLength + 1;
    }

    QByteArray subAck;
    subAck.append(static_cast<char>(SubAck << 4));
    appendRemainingLength(subAck, body.size());
    subAck.append(body);
    sendTo(socket, subAck);

    // 订阅成功后补发匹配的 retained 消息（版本号等）。
    for (auto retained = retained_.constBegin(); retained != retained_.constEnd();
         ++retained) {
        for (const QString& filter : client.filters) {
            if (topicMatches(filter, retained.key())) {
                PublishMessage message;
                message.topic = retained.key();
                message.payload = retained.value();
                message.qos = 0;
                message.retain = true;
                sendTo(socket, encodePublish(message));
                break;
            }
        }
    }
}

void MqttBroker::handleCommand(const QByteArray& payload)
{
    const QJsonDocument document = QJsonDocument::fromJson(payload);
    if (!document.isObject())
        return;

    const QJsonObject object = document.object();
    const QString command = object.value(QStringLiteral("cmd")).toString();
    const double value = object.value(QStringLiteral("value")).toDouble();

    if (command == QLatin1String("SET_VOUT") && model_.setVoutMv)
        model_.setVoutMv(value);
    else if (command == QLatin1String("SET_IOUT") && model_.setIoutMa)
        model_.setIoutMa(value);
    else if (command == QLatin1String("RESET")) {
        if (model_.setVoutMv)
            model_.setVoutMv(0.0);
        if (model_.setIoutMa)
            model_.setIoutMa(0.0);
    }
}

QByteArray MqttBroker::dataPayload() const
{
    QJsonObject object;
    object.insert(QStringLiteral("ch0"), model_.voutMv ? model_.voutMv() : 0.0);
    object.insert(QStringLiteral("ch1"), model_.ioutMa ? model_.ioutMa() : 0.0);
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

} // namespace aegis::sim
