#include "engine/protocol/handlers/mqtt_handler.h"

#include "protocol/mqtt_packet.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>

#include <algorithm>
#include <cmath>

namespace aegis::engine {

using namespace aegis::protocol::mqtt;

void MqttHandler::reset()
{
    rx_.clear();
    pendingPub_.clear();
    pendingVersion_ = 0;
    nextPacketId_ = 1;
    versionText_.clear();
    nextKeepAliveMs_ = 0;
}

void MqttHandler::onConnected()
{
    reset();
    const QJsonObject& options = ctx_->spec.options;
    dataTopic_ = options.value(QStringLiteral("dataTopic"))
                     .toString(QStringLiteral("aegis/data"));
    cmdTopic_ = options.value(QStringLiteral("cmdTopic"))
                    .toString(QStringLiteral("aegis/cmd"));
    ackTopic_ = options.value(QStringLiteral("ackTopic"))
                    .toString(QStringLiteral("aegis/ack"));
    versionTopic_ = options.value(QStringLiteral("versionTopic"))
                        .toString(QStringLiteral("aegis/version"));
    fields_.clear();
    for (const QJsonValue& value : options.value(QStringLiteral("fields")).toArray()) {
        if (value.isString())
            fields_.append(value.toString());
    }
    scale_ = options.value(QStringLiteral("scale")).toDouble(1.0);
    if (scale_ == 0.0)
        scale_ = 1.0;
    qos_ = qBound(0, options.value(QStringLiteral("qos")).toInt(1), 1);
    keepAliveSec_ = qBound(5, options.value(QStringLiteral("keepAliveSec")).toInt(30), 3600);
    clientId_ = options.value(QStringLiteral("clientId")).toString();
    if (clientId_.isEmpty())
        clientId_ = QStringLiteral("aegis-v2-%1").arg(ctx_->key);
    user_ = options.value(QStringLiteral("user")).toString();
    password_ = options.value(QStringLiteral("password")).toString();

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    nextKeepAliveMs_ = now + keepAliveSec_ * 1000;
    ctx_->sendBytes(encodeConnect(clientId_, user_, password_, keepAliveSec_, true));
}

void MqttHandler::onTick(qint64 nowMs)
{
    if (nowMs >= nextKeepAliveMs_) {
        nextKeepAliveMs_ = nowMs + keepAliveSec_ * 1000;
        ctx_->sendBytes(encodePingReq());
    }
    if (pendingVersion_ != 0 && nowMs >= versionDeadlineMs_) {
        const quint64 id = pendingVersion_;
        pendingVersion_ = 0;
        ctx_->complete(id, false, 0xFF);
    }
}

void MqttHandler::onBytes(const QByteArray& data)
{
    rx_.append(data);
    Frame frame;
    while (takeFrame(rx_, frame))
        handleFrame(frame.type, frame.flags, frame.payload);
    if (rx_.size() > 1024 * 1024)
        rx_.clear();
}

void MqttHandler::handleFrame(quint8 type, quint8 flags, const QByteArray& payload)
{
    switch (type) {
    case ConnAck: {
        quint8 returnCode = 0xFF;
        if (!parseConnAck(payload, returnCode) || returnCode != 0)
            return;
        QStringList topics;
        for (const QString& topic : {dataTopic_, ackTopic_, versionTopic_}) {
            if (!topic.isEmpty() && !topics.contains(topic))
                topics.append(topic);
        }
        if (!topics.isEmpty()) {
            const quint16 packetId = nextPacketId_++;
            if (nextPacketId_ == 0)
                nextPacketId_ = 1;
            ctx_->sendBytes(encodeSubscribe(packetId, topics, qos_));
        }
        break;
    }
    case Publish: {
        PublishMessage message;
        if (!parsePublish(flags, payload, message))
            return;
        if (message.qos == 1)
            ctx_->sendBytes(encodePubAck(message.packetId));

        if (topicMatches(dataTopic_, message.topic)) {
            QJsonParseError error{};
            const QJsonDocument document = QJsonDocument::fromJson(message.payload, &error);
            if (error.error != QJsonParseError::NoError || !document.isObject())
                return;
            const QJsonObject object = document.object();
            QVector<double> values;
            if (!fields_.isEmpty()) {
                for (const QString& field : fields_)
                    values.append(object.value(field).toDouble() * scale_);
            } else if (object.value(QStringLiteral("values")).isArray()) {
                for (const QJsonValue& value : object.value(QStringLiteral("values")).toArray())
                    values.append(value.toDouble() * scale_);
            } else {
                for (int ch = 0; ch < 64; ++ch) {
                    const QString key = QStringLiteral("ch%1").arg(ch);
                    if (!object.contains(key))
                        break;
                    values.append(object.value(key).toDouble() * scale_);
                }
            }
            if (!values.isEmpty())
                pushScalars(values);
        } else if (topicMatches(versionTopic_, message.topic)) {
            versionText_ = QString::fromUtf8(message.payload);
            if (pendingVersion_ != 0) {
                const quint64 id = pendingVersion_;
                pendingVersion_ = 0;
                ctx_->complete(id, true, 0, versionText_);
            }
        }
        break;
    }
    case PubAck: {
        if (payload.size() < 2)
            return;
        const quint16 packetId = static_cast<quint16>(
            (static_cast<quint8>(payload.at(0)) << 8)
            | static_cast<quint8>(payload.at(1)));
        const auto it = pendingPub_.find(packetId);
        if (it != pendingPub_.end()) {
            const quint64 id = it.value();
            pendingPub_.erase(it);
            ctx_->complete(id, true, 0);
        }
        break;
    }
    default:
        break;
    }
}

void MqttHandler::publishCommand(quint64 requestId, const QByteArray& payload, int qos)
{
    PublishMessage message;
    message.topic = cmdTopic_;
    message.payload = payload;
    message.qos = qBound(0, qos, 1);
    if (message.qos > 0) {
        message.packetId = nextPacketId_++;
        if (nextPacketId_ == 0)
            nextPacketId_ = 1;
        pendingPub_.insert(message.packetId, requestId);
    }
    ctx_->sendBytes(encodePublish(message));
    if (message.qos == 0)
        ctx_->complete(requestId, true, 0);
}

void MqttHandler::sendCommand(quint64 requestId, test::DeviceCommand command,
                              int, int value)
{
    QJsonObject body;
    switch (command) {
    case test::DeviceCommand::SetVout:
        body.insert(QStringLiteral("cmd"), QStringLiteral("SET_VOUT"));
        body.insert(QStringLiteral("value"), qBound(-32768, value, 32767));
        break;
    case test::DeviceCommand::SetIout:
        body.insert(QStringLiteral("cmd"), QStringLiteral("SET_IOUT"));
        body.insert(QStringLiteral("value"), qBound(-32768, value, 32767));
        break;
    case test::DeviceCommand::Reset:
        body.insert(QStringLiteral("cmd"), QStringLiteral("RESET"));
        break;
    case test::DeviceCommand::ReadMeasure: {
        const qint64 last = ctx_->runtime
            ? ctx_->runtime->lastInboundMs.load(std::memory_order_relaxed) : 0;
        const bool ok = last > 0 && QDateTime::currentMSecsSinceEpoch() - last <= 5000;
        ctx_->complete(requestId, ok, ok ? 0 : 0xFF);
        return;
    }
    default:
        ctx_->complete(requestId, false, 0xFF);
        return;
    }
    publishCommand(requestId, QJsonDocument(body).toJson(QJsonDocument::Compact), qos_);
}

void MqttHandler::queryText(quint64 requestId, const QString&, int timeoutMs)
{
    if (!versionText_.isEmpty()) {
        ctx_->complete(requestId, true, 0, versionText_);
        return;
    }
    pendingVersion_ = requestId;
    versionDeadlineMs_ = QDateTime::currentMSecsSinceEpoch() + qMax(100, timeoutMs);
}

} // namespace aegis::engine
