#pragma once

#include "engine/protocol/protocol_handler.h"

#include <QHash>
#include <QStringList>

namespace aegis::engine {

// MQTT 3.1.1 处理器：订阅数据主题、JSON 字段映射为通道采样，发布命令。
class MqttHandler : public ProtocolHandler {
public:
    void onConnected() override;
    void onBytes(const QByteArray& data) override;
    void onTick(qint64 nowMs) override;
    void sendCommand(quint64 requestId, test::DeviceCommand command,
                     int channel, int value) override;
    void queryText(quint64 requestId, const QString& cmd, int timeoutMs) override;
    void reset() override;

private:
    void handleFrame(quint8 type, quint8 flags, const QByteArray& payload);
    void publishCommand(quint64 requestId, const QByteArray& payload, int qos);

    QByteArray rx_;
    QString dataTopic_;
    QString cmdTopic_;
    QString ackTopic_;
    QString versionTopic_;
    QStringList fields_;
    double scale_ = 1.0;
    int qos_ = 1;
    int keepAliveSec_ = 30;
    QString clientId_;
    QString user_;
    QString password_;
    quint16 nextPacketId_ = 1;
    QHash<quint16, quint64> pendingPub_;
    quint64 pendingVersion_ = 0;
    qint64 versionDeadlineMs_ = 0;
    QString versionText_;
    qint64 nextKeepAliveMs_ = 0;
};

} // namespace aegis::engine
