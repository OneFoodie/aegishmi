#pragma once

#include "engine/protocol/protocol_handler.h"
#include "protocol/eip_cip.h"

#include <QHash>
#include <QStringList>

namespace aegis::engine {

// EtherNet/IP 处理器：注册会话、周期 Read Tag、Write Tag 与版本读取。
class EipHandler : public ProtocolHandler {
public:
    void onConnected() override;
    void onBytes(const QByteArray& data) override;
    void onTick(qint64 nowMs) override;
    void sendCommand(quint64 requestId, test::DeviceCommand command,
                     int channel, int value) override;
    void queryText(quint64 requestId, const QString& cmd, int timeoutMs) override;
    void reset() override;

private:
    enum Kind { PollRead = 1, ExplicitRead = 2, WriteValue = 3 };
    struct Pending {
        int kind = 0;
        quint16 transaction = 0;
        QString tag;
        quint64 requestId = 0;
    };

    void sendCip(quint16 transaction, quint8 kind, const QByteArray& cip);
    void startPoll();
    void handlePacket(const protocol::eip::Header& header, const QByteArray& body);

    QByteArray rx_;
    QHash<quint16, Pending> pending_;
    QHash<QString, double> cycleValues_;
    QStringList tags_;
    quint16 nextTransaction_ = 1;
    quint32 session_ = 0;
    bool opened_ = false;
    int pollMs_ = 100;
    qint64 nextPollMs_ = 0;
    int cycleRemaining_ = 0;
    bool pollStarted_ = false;
    qint64 cycleStartedMs_ = 0;
    QString tagVout_;
    QString tagIout_;
    QString tagReset_;
    QString tagVersion_;
};

} // namespace aegis::engine
