#pragma once

#include "engine/protocol/protocol_handler.h"

#include <QByteArray>
#include <QVector>

namespace aegis::engine {

// SCPI 处理器：单请求在途队列 + 周期查询（CH0 标量入队）。
class ScpiHandler : public ProtocolHandler {
public:
    void onConnected() override;
    void onBytes(const QByteArray& data) override;
    void onTick(qint64 nowMs) override;
    void sendCommand(quint64 requestId, test::DeviceCommand command,
                     int channel, int value) override;
    void queryText(quint64 requestId, const QString& cmd, int timeoutMs) override;
    void reset() override;

private:
    struct Request {
        quint64 requestId = 0;
        QByteArray command;
        bool expectResponse = true;
        qint64 deadlineMs = 0;
    };

    void enqueue(const Request& request);
    void pump(qint64 nowMs);
    void finishCurrent(bool ok, const QString& text);

    QByteArray rx_;
    QVector<Request> queue_;
    Request current_;
    bool busy_ = false;
    bool waitingPoll_ = false;
    qint64 pollIntervalMs_ = 100;
    qint64 nextPollMs_ = 0;
    qint64 pollSentMs_ = 0;
};

} // namespace aegis::engine
