#pragma once

#include "engine/protocol/protocol_handler.h"

#include <QHash>

namespace aegis::engine {

// Modbus TCP 处理器：20ms 轮询输入寄存器，FC06 写寄存器，FC03 读版本。
class ModbusTcpHandler : public ProtocolHandler {
public:
    void onConnected() override;
    void onBytes(const QByteArray& data) override;
    void onTick(qint64 nowMs) override;
    void sendCommand(quint64 requestId, test::DeviceCommand command,
                     int channel, int value) override;
    void queryText(quint64 requestId, const QString& cmd, int timeoutMs) override;
    void reset() override;

private:
    void sendPoll();
    quint16 allocateTransaction(bool poll);

    QByteArray rx_;
    QHash<quint16, quint64> writes_;
    QHash<quint16, quint64> reads_;
    quint16 nextTransaction_ = 1;
    quint16 pendingPollTx_ = 0;
    qint64 nextPollMs_ = 0;
    qint64 pollSentMs_ = 0;
    int unitId_ = 1;
};

} // namespace aegis::engine
