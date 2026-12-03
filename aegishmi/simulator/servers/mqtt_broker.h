#ifndef AEGIS_SIM_MQTT_BROKER_H
#define AEGIS_SIM_MQTT_BROKER_H

#include "sim_model.h"

#include <QByteArray>
#include <QHash>
#include <QMap>
#include <QObject>
#include <QStringList>

class QTcpServer;
class QTcpSocket;
class QTimer;

namespace aegis::sim {

// 最小 MQTT 3.1.1 Broker：只服务本项目的模拟演示。
// 支持 CONNECT/SUBSCRIBE/PUBLISH(QoS0/1)/PING/DISCONNECT 与 retained 消息。
class MqttBroker : public QObject {
    Q_OBJECT

public:
    explicit MqttBroker(QObject* parent = nullptr);
    ~MqttBroker() override;

    bool listen(quint16 port);
    quint16 port() const;
    void setModel(const SimModel& model) { model_ = model; }
    // 集群设备身份：保留发现消息里自报厂商/型号/序列号/版本。
    void setIdentity(const QString& vendor, const QString& model, const QString& serial,
                     const QString& version);
    void stop();

    // 测试/演示用：直接向所有匹配订阅者发布一条消息。
    void publish(const QString& topic, const QByteArray& payload, bool retain = false);

private slots:
    void onNewConnection();
    void onReadyRead(QTcpSocket* socket);
    void onClientDisconnected(QTcpSocket* socket);
    void onPublishTick();

private:
    struct Client {
        QByteArray buffer;
        QStringList filters;
    };

    void handlePacket(QTcpSocket* socket, quint8 type, quint8 flags,
                      const QByteArray& payload);
    void sendTo(QTcpSocket* socket, const QByteArray& packet);
    void handleSubscribe(QTcpSocket* socket, const QByteArray& payload);
    void handleCommand(const QByteArray& payload);
    QByteArray dataPayload() const;

    QTcpServer* server_ = nullptr;
    QTimer* publishTimer_ = nullptr;
    QHash<QTcpSocket*, Client> clients_;
    QMap<QString, QByteArray> retained_;
    SimModel model_;
    QString vendor_ = QStringLiteral("AegisSim");
    QString modelName_ = QStringLiteral("AegisSim MQTT");
    QString serial_ = QStringLiteral("MQTT-0001");
    QString version_ = QStringLiteral("1.0");
};

} // namespace aegis::sim

#endif // AEGIS_SIM_MQTT_BROKER_H
