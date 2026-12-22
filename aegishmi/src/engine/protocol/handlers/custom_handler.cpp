#include "engine/protocol/handlers/custom_handler.h"

#include "protocol/frame.h"

#include <QDateTime>

using namespace aegis::protocol;

namespace aegis::engine {

void CustomHandler::reset()
{
    codec_.reset();
    pending_.clear();
    lastPingMs_ = 0;
}

void CustomHandler::onConnected()
{
    lastPingMs_ = QDateTime::currentMSecsSinceEpoch();
    if (ctx_ && ctx_->runtime) {
        ctx_->runtime->crcErrors.store(0, std::memory_order_relaxed);
    }
}

void CustomHandler::sendWireFrame(FrameType type, quint16 seq,
                                  const std::vector<std::uint8_t>& payload)
{
    Frame frame;
    frame.seq = seq;
    frame.type = type;
    frame.payload = payload;
    const auto bytes = FrameCodec::encode(frame);
    if (!bytes.empty()) {
        ctx_->sendBytes(QByteArray(reinterpret_cast<const char*>(bytes.data()),
                                   static_cast<int>(bytes.size())));
    }
}

void CustomHandler::onBytes(const QByteArray& data)
{
    codec_.feed(reinterpret_cast<const std::uint8_t*>(data.constData()),
                static_cast<std::size_t>(data.size()),
                [this](const Frame& frame) {
                    if (frame.type == FrameType::Info) {
                        const auto it = pending_.find(frame.seq);
                        if (it != pending_.end()) {
                            const QString text = QString::fromUtf8(
                                reinterpret_cast<const char*>(frame.payload.data()),
                                static_cast<int>(frame.payload.size())).trimmed();
                            const quint64 requestId = it.value();
                            pending_.erase(it);
                            ctx_->complete(requestId, true, 0, text);
                        }
                        return;
                    }
                    if (frame.type == FrameType::Ack) {
                        AckPayload ack;
                        if (!decodeAckPayload(frame.payload, ack))
                            return;
                        const auto it = pending_.find(frame.seq);
                        if (it != pending_.end()) {
                            const quint64 requestId = it.value();
                            pending_.erase(it);
                            ctx_->complete(requestId, true, ack.status, QString());
                        }
                        return;
                    }
                    if (frame.type != FrameType::Data)
                        return;

                    DataPayload payload;
                    if (!decodeDataPayload(frame.payload, payload))
                        return;
                    const int channels = ctx_->channelCount();
                    if (channels <= 0
                        || payload.samples.size() % static_cast<std::size_t>(channels) != 0) {
                        return;
                    }
                    const int points = static_cast<int>(payload.samples.size())
                        / channels;
                    const qint64 wallMs = QDateTime::currentMSecsSinceEpoch();
                    pushInterleaved(payload.samples.data(), points, channels,
                                    payload.timestampMs,
                                    static_cast<float>(payload.timestampMs) / 1000.0f,
                                    wallMs);
                });
    if (ctx_ && ctx_->runtime) {
        ctx_->runtime->crcErrors.store(codec_.crcErrors(), std::memory_order_relaxed);
    }
}

void CustomHandler::onTick(qint64 nowMs)
{
    if (nowMs - lastPingMs_ >= 5000) {
        lastPingMs_ = nowMs;
        const quint16 seq = ctx_->nextSeq++;
        sendWireFrame(FrameType::Ping, seq, {});
    }
}

void CustomHandler::sendCommand(quint64 requestId, test::DeviceCommand command,
                                int channel, int value)
{
    CommandId commandId = CommandId::Reset;
    switch (command) {
    case test::DeviceCommand::SetVout:
        commandId = CommandId::SetVout;
        break;
    case test::DeviceCommand::SetIout:
        commandId = CommandId::SetIout;
        break;
    case test::DeviceCommand::ReadMeasure:
        commandId = CommandId::ReadMeasure;
        break;
    case test::DeviceCommand::Reset:
        commandId = CommandId::Reset;
        break;
    default:
        ctx_->complete(requestId, false, 0xFF);
        return;
    }

    CommandPayload payload;
    payload.command = commandId;
    payload.channel = static_cast<std::uint8_t>(qBound(0, channel, 255));
    payload.value = static_cast<std::int16_t>(qBound(-32768, value, 32767));
    const quint16 seq = ctx_->nextSeq++;
    pending_.insert(seq, requestId);
    sendWireFrame(FrameType::Command, seq, encodeCommandPayload(payload));
}

void CustomHandler::queryText(quint64 requestId, const QString&, int)
{
    CommandPayload payload;
    payload.command = CommandId::ReadVersion;
    const quint16 seq = ctx_->nextSeq++;
    pending_.insert(seq, requestId);
    sendWireFrame(FrameType::Command, seq, encodeCommandPayload(payload));
}

} // namespace aegis::engine
