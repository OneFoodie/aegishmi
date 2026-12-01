#ifndef AEGIS_INFRA_MQTT_CLIENT_H
#define AEGIS_INFRA_MQTT_CLIENT_H

#include "protocol/mqtt_packet.h"

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QStringList>
#include <QVector>

class QTcpSocket;
class QTimer;

namespace aegis::infra {

// MQTT 3.1.1 客户端（仅 TCP，无 TLS/遗嘱）。
// - 订阅数据主题，把 JSON 负载按字段顺序映射成 CH0..CHn；
// - 向命令主题发布 SET_VOUT/SET_IOUT/RESET，QoS1 PUBACK 作为写完成；
// - 订阅版本主题，queryText 直接返回最近一次 retained/收到的文本。
class MqttClient : public QObject {
    Q_OBJECT

public:
    explicit MqttClient(QObject* parent = nullptr);
    ~MqttClient() override;

public slots:
    void open(const QString& host, quint16 port, const QJsonObject& options);
    void close();
    void publishCommand(quint16 transaction, const QByteArray& topic,
                        const QByteArray& payload, int qos);
    void requestText(quint16 transaction, int timeoutMs);

signals:
    void opened();
    void closed();
    void failed(const QString& reason);
    void valuesUpdated(const QVector<double>& values);
    void writeCompleted(quint16 transaction, bool ok, quint8 status);
    void readCompleted(quint16 transaction, bool ok, const QString& value);

private slots:
    void onConnected();
    void onDisconnected();
    void onReadyRead();
    void onKeepAlive();
    void onTextTimeout();

private:
    void sendPacket(const QByteArray& packet);
    void handleFrame(const protocol::mqtt::Frame& frame);
    void processPublish(const protocol::mqtt::PublishMessage& message);
    void subscribeTopics();
    void resetSession();
    void parseOptions(const QJsonObject& options);

    QTcpSocket* socket_ = nullptr;
    QTimer* keepAliveTimer_ = nullptr;
    QTimer* textTimer_ = nullptr;

    QByteArray buffer_;
    QString dataTopic_ = QStringLiteral("aegis/data");
    QString cmdTopic_ = QStringLiteral("aegis/cmd");
    QString ackTopic_ = QStringLiteral("aegis/ack");
    QString versionTopic_ = QStringLiteral("aegis/version");
    QStringList fields_;
    double scale_ = 1.0;
    int qos_ = 1;
    int keepAliveSec_ = 30;
    QString clientId_;
    QString user_;
    QString password_;

    bool opened_ = false;
    bool closing_ = false;
    quint16 nextPacketId_ = 1;
    QHash<quint16, quint16> packetToTransaction_;

    QString versionText_;
    quint16 pendingTextTransaction_ = 0;
};

} // namespace aegis::infra

#endif // AEGIS_INFRA_MQTT_CLIENT_H
