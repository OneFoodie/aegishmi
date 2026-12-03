#ifndef AEGIS_INFRA_EIP_CLIENT_H
#define AEGIS_INFRA_EIP_CLIENT_H

#include "protocol/eip_cip.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QStringList>
#include <QVector>

class QTcpSocket;
class QTimer;

namespace aegis::infra {

// EtherNet/IP 客户端（CIP 显式报文）：
// - TCP 44818 注册会话；
// - 周期 Read Tag 读取配置的标签，按顺序映射成一行采样；
// - Write Tag 下发设定值，Read Tag 读取版本字符串。
// 不做 Class 1 隐式 IO。
class EipClient : public QObject {
    Q_OBJECT

public:
    explicit EipClient(QObject* parent = nullptr);
    ~EipClient() override;

public slots:
    void open(const QString& host, quint16 port, const QJsonObject& options);
    void close();
    void writeTag(quint16 transaction, const QString& tag, int typeCode,
                  double value);
    void readTag(quint16 transaction, const QString& tag);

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
    void onPollTick();

private:
    enum PendingKind {
        PollRead = 1,
        ExplicitRead = 2,
        WriteValue = 3,
        Register = 4,
    };

    struct Pending {
        int kind = 0;
        quint16 transaction = 0;
        QString tag;
    };

    void sendCip(quint16 transaction, quint8 kind, const QByteArray& cip);
    void handlePacket(const protocol::eip::Header& header, const QByteArray& body);
    void startPoll();
    quint16 nextPollTransaction();

    QTcpSocket* socket_ = nullptr;
    QTimer* pollTimer_ = nullptr;
    QByteArray buffer_;

    QStringList tags_;
    QString tagVout_ = QStringLiteral("Aegis.Vout");
    QString tagIout_ = QStringLiteral("Aegis.Iout");
    QString tagReset_ = QStringLiteral("Aegis.Reset");
    QString tagVersion_ = QStringLiteral("Aegis.Version");
    int pollMs_ = 100;

    quint32 session_ = 0;
    bool opened_ = false;
    bool closing_ = false;
    quint16 nextTransaction_ = 1;
    QHash<quint16, Pending> pending_;

    QHash<QString, double> cycleValues_;
    int cycleRemaining_ = 0;
    qint64 cycleStartedMs_ = 0; // 本轮轮询起始时刻（用于超时保护）
};

} // namespace aegis::infra

#endif // AEGIS_INFRA_EIP_CLIENT_H
