#ifndef AEGIS_SIM_EIP_SERVER_H
#define AEGIS_SIM_EIP_SERVER_H

#include "sim_model.h"

#include "protocol/eip_cip.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QString>

class QTcpServer;
class QTcpSocket;
class QUdpSocket;
class QTimer;

namespace aegis::sim {

// 最小 EtherNet/IP 适配器：TCP 44818 处理会话注册与 CIP 显式读写，
// UDP 44818 响应 ListIdentity。仅用于本项目的模拟演示。
class EipServer : public QObject {
    Q_OBJECT

public:
    explicit EipServer(QObject* parent = nullptr);
    ~EipServer() override;

    bool listen(quint16 port);
    quint16 port() const;
    void setModel(const SimModel& model) { model_ = model; }
    // 集群设备身份：ListIdentity 返回唯一序列号与产品名，供扫描区分不同设备。
    void setIdentity(quint32 serial, const QString& productName);
    void stop();

private slots:
    void onNewConnection();
    void onReadyRead(QTcpSocket* socket);
    void onClientDisconnected(QTcpSocket* socket);
    void onTick();
    void onUdpReadyRead();

private:
    struct Tag {
        quint16 type = 0;
        double real = 0.0;
        qint32 dint = 0;
        bool boolean = false;
        QString text;
    };

    void handlePacket(QTcpSocket* socket, const protocol::eip::Header& header,
                      const QByteArray& body);
    QByteArray handleCip(const QByteArray& cip);
    QByteArray readTagReply(const QString& tag, quint16 elements);
    QByteArray writeTagReply(const QString& tag, quint16 type, quint16 elements,
                             const QByteArray& data);
    QByteArray listIdentityBody() const;
    void sendPacket(QTcpSocket* socket, const protocol::eip::Header& request,
                    const QByteArray& body);

    QTcpServer* tcpServer_ = nullptr;
    QUdpSocket* udpSocket_ = nullptr;
    QTimer* timer_ = nullptr;
    QHash<QTcpSocket*, QByteArray> buffers_;
    QHash<QString, Tag> tags_;
    SimModel model_;
    quint32 serial_ = 0x1234;
    QString productName_ = QStringLiteral("AegisSim EtherNet/IP");
};

} // namespace aegis::sim

#endif // AEGIS_SIM_EIP_SERVER_H
