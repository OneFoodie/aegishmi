#pragma once

#include "engine/protocol/protocol_handler.h"
#include "protocol/frame_codec.h"

#include <QHash>

namespace aegis::engine {

// 自定义帧协议处理器：Data 解码入队，Command 下发，Info/Ack 唤醒等待。
class CustomHandler : public ProtocolHandler {
public:
    void onConnected() override;
    void onBytes(const QByteArray& data) override;
    void onTick(qint64 nowMs) override;
    void sendCommand(quint64 requestId, test::DeviceCommand command,
                     int channel, int value) override;
    void queryText(quint64 requestId, const QString& cmd, int timeoutMs) override;
    void reset() override;

private:
    void sendWireFrame(protocol::FrameType type, quint16 seq,
                       const std::vector<std::uint8_t>& payload);

    protocol::FrameCodec codec_;
    QHash<quint16, quint64> pending_;
    qint64 lastPingMs_ = 0;
};

} // namespace aegis::engine
