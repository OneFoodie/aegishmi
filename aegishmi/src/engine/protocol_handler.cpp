#include "engine/protocol_handler.h"

#include "engine/command_broker.h"
#include "engine/sample_queue.h"

#include <QAbstractSocket>
#include <QDateTime>
#include <QTcpSocket>

#include <algorithm>
#include <cmath>

namespace aegis::engine {

void LinkContext::sendBytes(const QByteArray& data)
{
    if (socket != nullptr && socket->state() == QAbstractSocket::ConnectedState && !data.isEmpty())
        socket->write(data);
}

void LinkContext::complete(quint64 requestId, bool ok, quint8 status, const QString& text)
{
    if (broker != nullptr)
        broker->complete(requestId, ok, status, text);
}

void LinkContext::logLine(const QString& message)
{
    if (log)
        log(message);
}

void ProtocolHandler::sendCommand(quint64 requestId, test::DeviceCommand,
                                  int, int)
{
    ctx_->complete(requestId, false, 0xFF, QString());
}

void ProtocolHandler::queryText(quint64 requestId, const QString&, int)
{
    ctx_->complete(requestId, false, 0xFF, QString());
}

void ProtocolHandler::pushScalars(const QVector<double>& values, const QVector<int>*)
{
    if (!ctx_ || !ctx_->queue || values.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (ctx_->lastDataMs == 0)
        ctx_->lastDataMs = now;
    const int channels = ctx_->channelCount();
    std::vector<std::int16_t> samples(static_cast<std::size_t>(channels), 0);
    for (int ch = 0; ch < channels; ++ch) {
        const double raw = ch < values.size() ? values.at(ch) : 0.0;
        samples[static_cast<std::size_t>(ch)] =
            static_cast<std::int16_t>(std::clamp(raw, -32768.0, 32767.0));
    }
    applyCalibration(samples);
    const quint32 ts = static_cast<quint32>(now - ctx_->lastDataMs);
    pushSample(samples.data(), 1, ts, static_cast<float>(ts) / 1000.0f, now);
}

void ProtocolHandler::pushRegisters(const QVector<quint16>& registers)
{
    if (!ctx_ || !ctx_->queue || registers.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (ctx_->lastDataMs == 0)
        ctx_->lastDataMs = now;
    const int channels = ctx_->channelCount();
    std::vector<std::int16_t> samples(static_cast<std::size_t>(channels), 0);
    for (int ch = 0; ch < channels && ch < registers.size(); ++ch)
        samples[static_cast<std::size_t>(ch)] =
            static_cast<std::int16_t>(registers.at(ch));
    applyCalibration(samples);
    const quint32 ts = static_cast<quint32>(now - ctx_->lastDataMs);
    pushSample(samples.data(), 1, ts, static_cast<float>(ts) / 1000.0f, now);
}

void ProtocolHandler::pushInterleaved(const std::int16_t* data, int points, int channels,
                                      quint32 timestampMs, float startSec, qint64 wallMs)
{
    if (!ctx_ || !ctx_->queue || data == nullptr || points <= 0 || channels <= 0)
        return;
    std::vector<std::int16_t> samples(data,
                                      data + static_cast<std::size_t>(points) * channels);
    applyCalibration(samples);
    pushSample(samples.data(), points, timestampMs, startSec, wallMs);
}

void ProtocolHandler::pushSample(const std::int16_t* data, int points, quint32 timestampMs,
                                 float startSec, qint64 wallMs)
{
    SampleChunk chunk;
    chunk.linkKey = ctx_->key;
    chunk.deviceKey = ctx_->deviceKey;
    chunk.mainLink = ctx_->mainLink;
    chunk.timestampMs = timestampMs;
    chunk.startSec = startSec;
    chunk.wallMs = wallMs;
    chunk.channelCount = ctx_->channelCount();
    chunk.pointCount = points;
    const std::size_t total = static_cast<std::size_t>(points) * chunk.channelCount;
    chunk.samples.assign(data, data + total);
    ctx_->queue->push(std::move(chunk));
    if (ctx_->runtime) {
        ctx_->runtime->frames.fetch_add(1, std::memory_order_relaxed);
        ctx_->runtime->blocks.fetch_add(static_cast<std::uint64_t>(points),
                                        std::memory_order_relaxed);
        ctx_->runtime->lastInboundMs.store(wallMs, std::memory_order_relaxed);
    }
}

void ProtocolHandler::applyCalibration(std::vector<std::int16_t>& samples) const
{
    if (!ctx_ || !ctx_->config || samples.empty() || !ctx_->config->hasCalibration())
        return;
    const core::DeviceConfig& cfg = *ctx_->config;
    const int channels = qMax(1, cfg.channelCount);
    if (cfg.channels.size() < channels)
        return;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const core::DeviceChannel& channel = cfg.channels.at(static_cast<int>(i % channels));
        if (std::abs(channel.gain - 1.0) < 1e-9 && std::abs(channel.offset) < 1e-9)
            continue;
        const double value = samples[i] * channel.gain + channel.offset;
        samples[i] = static_cast<std::int16_t>(std::clamp(value, -32768.0, 32767.0));
    }
}

} // namespace aegis::engine
