#include "service/device/ingest_worker.h"

#include "protocol/frame.h" // DataPayload / AckPayload

#include <QDateTime>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <utility>

namespace aegis::service {

namespace {
// 报文诊断日志限流：每秒最多 10 条，避免 10 kHz 数据把界面事件队列打爆。
constexpr qint64 kHexLogMinIntervalMs = 100;
// 数据帧与配置不匹配的告警限流。
constexpr qint64 kMismatchLogMinIntervalMs = 2000;
} // namespace

IngestWorker::IngestWorker(const core::DeviceConfig& config,
                           std::atomic<core::ChunkRingBuffer*>* ring,
                           std::atomic<qint64>* lastInboundMs,
                           std::atomic<bool>* hexLogging,
                           CaptureStore* captureStore,
                           QObject* parent)
    : QObject(parent)
    , config_(config)
    , ring_(ring)
    , lastInboundMs_(lastInboundMs)
    , hexLogging_(hexLogging)
    , captureStore_(captureStore)
{
    const int channels = std::max(1, config_.channelCount);
    summarySum_.assign(channels, 0.0);
    summaryCount_.assign(channels, 0);
    summaryMin_.assign(channels, 0);
    summaryMax_.assign(channels, 0);
}

void IngestWorker::touchInbound()
{
    if (lastInboundMs_ != nullptr)
        lastInboundMs_->store(QDateTime::currentMSecsSinceEpoch(), std::memory_order_relaxed);
}

void IngestWorker::appendHexLog(const char* prefix, const QByteArray& data)
{
    if (hexLogging_ == nullptr || !hexLogging_->load(std::memory_order_relaxed)
        || data.isEmpty()) {
        return;
    }

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - lastHexLogMs_ < kHexLogMinIntervalMs)
        return;
    lastHexLogMs_ = now;

    const QByteArray preview = data.left(96);
    emit logMessage(QStringLiteral("%1 %2B: %3%4")
                        .arg(QString::fromLatin1(prefix))
                        .arg(data.size())
                        .arg(QString::fromLatin1(preview.toHex(' ')))
                        .arg(data.size() > preview.size() ? QStringLiteral(" …")
                                                          : QString()));
}

// =============================================================================
// onBytes：自定义帧协议收包主干（运行在链路 I/O 线程）
// =============================================================================
void IngestWorker::onBytes(const QByteArray& data)
{
    appendHexLog("RX", data);

    stats_.bytes += static_cast<std::uint64_t>(data.size());
    touchInbound();

    codec_.feed(reinterpret_cast<const std::uint8_t*>(data.constData()),
                static_cast<std::size_t>(data.size()),
                [this](const protocol::Frame& frame) {
                    // 信息帧：文本应答（版本号等），交给 DeviceService 唤醒等待者。
                    if (frame.type == protocol::FrameType::Info) {
                        emit infoFrame(
                            frame.seq,
                            QByteArray(reinterpret_cast<const char*>(frame.payload.data()),
                                       static_cast<int>(frame.payload.size()))
                                .trimmed());
                        return;
                    }

                    // 应答帧：交给 DeviceService 唤醒 sendCommand。
                    if (frame.type == protocol::FrameType::Ack) {
                        protocol::AckPayload ack;
                        if (protocol::decodeAckPayload(frame.payload, ack))
                            emit ackFrame(frame.seq, ack.status);
                        return;
                    }

                    if (frame.type != protocol::FrameType::Data)
                        return;

                    protocol::DataPayload payload;
                    if (!protocol::decodeDataPayload(frame.payload, payload))
                        return;

                    const int channelCount = std::max(1, config_.channelCount);
                    if (payload.samples.size() % static_cast<std::size_t>(channelCount) != 0) {
                        const qint64 now = QDateTime::currentMSecsSinceEpoch();
                        if (now - lastMismatchLogMs_ >= kMismatchLogMinIntervalMs) {
                            lastMismatchLogMs_ = now;
                            emit logMessage(
                                QStringLiteral("数据帧与设备配置不匹配（通道数 %1），已丢弃")
                                    .arg(channelCount));
                        }
                        return;
                    }

                    const int points = static_cast<int>(payload.samples.size()) / channelCount;
                    const float startSec = static_cast<float>(payload.timestampMs) / 1000.0f;

                    applyCalibration(payload.samples);

                    pushChunk(payload.timestampMs, startSec, payload.samples.data(), points);
                    stats_.blocks += static_cast<std::uint64_t>(points);
                    accumulateSummary(payload.samples.data(), points);
                    collectCapture(payload.samples.data(), points);
                });

    stats_.frames = codec_.framesDecoded();
    stats_.crcErrors = codec_.crcErrors();
    maybePublishStats();
}

// =============================================================================
// onRegisters：Modbus 一批寄存器 → 一个采样时刻
// =============================================================================
void IngestWorker::onRegisters(const QVector<quint16>& registers)
{
    if (registers.isEmpty())
        return;

    touchInbound();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (modbusStartMs_ == 0)
        modbusStartMs_ = now;

    const std::uint32_t timestampMs = static_cast<std::uint32_t>(now - modbusStartMs_);
    const float startSec = static_cast<float>(timestampMs) / 1000.0f;

    const int channelCount = std::max(1, config_.channelCount);
    std::vector<std::int16_t> values(static_cast<std::size_t>(channelCount), 0);
    for (int ch = 0; ch < channelCount && ch < registers.size(); ++ch)
        values[static_cast<std::size_t>(ch)] = static_cast<std::int16_t>(registers.at(ch));

    applyCalibration(values);

    pushChunk(timestampMs, startSec, values.data(), 1);
    ++stats_.blocks;
    ++stats_.frames;
    accumulateSummary(values.data(), 1);
    collectCapture(values.data(), 1);
    maybePublishStats();
}

// =============================================================================
// onScalarValues：OPC UA / SCPI / MQTT / EtherNet/IP 一行标量值
// =============================================================================
void IngestWorker::onScalarValues(const QVector<double>& values)
{
    if (values.isEmpty())
        return;

    touchInbound();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (modbusStartMs_ == 0)
        modbusStartMs_ = now;

    const std::uint32_t timestampMs = static_cast<std::uint32_t>(now - modbusStartMs_);
    const float startSec = static_cast<float>(timestampMs) / 1000.0f;

    const int channelCount = std::max(1, config_.channelCount);
    std::vector<std::int16_t> samples(static_cast<std::size_t>(channelCount), 0);
    for (int ch = 0; ch < channelCount; ++ch) {
        const double raw = ch < values.size() ? values.at(ch) : 0.0;
        samples[static_cast<std::size_t>(ch)] =
            static_cast<std::int16_t>(std::clamp(raw, -32768.0, 32767.0));
    }

    applyCalibration(samples);

    pushChunk(timestampMs, startSec, samples.data(), 1);
    ++stats_.blocks;
    ++stats_.frames;
    accumulateSummary(samples.data(), 1);
    collectCapture(samples.data(), 1);
    maybePublishStats();
}

void IngestWorker::onScpiMeasurement(double value, double scale)
{
    if (!std::isfinite(value))
        return;
    onScalarValues(QVector<double>{value * scale});
}

void IngestWorker::resetSession()
{
    modbusStartMs_ = 0;
    // 新连接从干净状态开始：清掉上次连接残留的半帧缓冲与统计，
    // 避免重连后解码器卡在旧半包上或界面继续显示旧连接的帧数。
    codec_.reset();
    stats_ = DeviceStats{};
    lastStatsPublishMs_ = 0;
    publishStats();
}

// =============================================================================
// pushChunk：按单块上限拆分后写入 SPSC 环形缓冲
// =============================================================================
bool IngestWorker::pushChunk(std::uint32_t timestampMs, float startSec,
                             const std::int16_t* interleaved, int pointCount)
{
    core::ChunkRingBuffer* ring =
        ring_ != nullptr ? ring_->load(std::memory_order_acquire) : nullptr;
    if (ring == nullptr)
        return true; // 背景链路不保留原始波形，只算摘要
    if (interleaved == nullptr || pointCount <= 0)
        return true;

    const int maxPoints = ring->maxPointsPerChunk();
    const int channelCount = std::max(1, config_.channelCount);
    const double rate = std::max(1, config_.sampleRateHz);

    bool allPushed = true;
    int offset = 0;
    while (offset < pointCount) {
        const int count = std::min(maxPoints, pointCount - offset);
        const auto msOffset = static_cast<std::uint32_t>(
            static_cast<double>(offset) * 1000.0 / rate);
        const float secOffset = static_cast<float>(static_cast<double>(offset) / rate);

        const std::int16_t* source =
            interleaved + static_cast<std::size_t>(offset) * channelCount;

        if (!ring->push(timestampMs + msOffset, startSec + secOffset, source, count)) {
            stats_.dropped += static_cast<std::uint64_t>(count);
            allPushed = false;
        }
        offset += count;
    }
    return allPushed;
}

void IngestWorker::applyCalibration(std::vector<std::int16_t>& samples) const
{
    if (samples.empty() || !config_.hasCalibration())
        return;

    const int channelCount = std::max(1, config_.channelCount);
    if (static_cast<int>(config_.channels.size()) < channelCount)
        return;

    for (std::size_t i = 0; i < samples.size(); ++i) {
        const core::DeviceChannel& channel =
            config_.channels.at(static_cast<int>(i % static_cast<std::size_t>(channelCount)));
        if (std::abs(channel.gain - 1.0) < 1e-9 && std::abs(channel.offset) < 1e-9)
            continue;
        const double value = samples[i] * channel.gain + channel.offset;
        samples[i] = static_cast<std::int16_t>(std::clamp(value, -32768.0, 32767.0));
    }
}

// =============================================================================
// 1 秒摘要
// =============================================================================
void IngestWorker::accumulateSummary(const std::int16_t* interleaved, int pointCount)
{
    const int channels = std::max(1, config_.channelCount);
    if (interleaved == nullptr || pointCount <= 0)
        return;

    const qint64 sec = QDateTime::currentSecsSinceEpoch();
    if (sec != summarySec_) {
        flushSummary(); // 输出上一秒（如果已有数据）
        summarySec_ = sec;
    }

    for (int i = 0; i < pointCount; ++i) {
        const std::int16_t* point = interleaved + static_cast<std::size_t>(i) * channels;
        for (int ch = 0; ch < channels; ++ch) {
            const int value = point[ch];
            if (summaryCount_[ch] == 0) {
                summaryMin_[ch] = value;
                summaryMax_[ch] = value;
            } else {
                summaryMin_[ch] = std::min(summaryMin_[ch], value);
                summaryMax_[ch] = std::max(summaryMax_[ch], value);
            }
            summarySum_[ch] += value;
            ++summaryCount_[ch];
        }
    }
}

void IngestWorker::flushSummary()
{
    if (summarySec_ >= 0) {
        DeviceSummary summary;
        summary.epochSec = summarySec_;
        summary.channels.resize(std::max(1, config_.channelCount));

        bool hasData = false;
        for (int ch = 0; ch < summary.channels.size(); ++ch) {
            const int count = summaryCount_.at(ch);
            if (count <= 0)
                continue;

            ChannelSummary& channel = summary.channels[ch];
            channel.minValue = summaryMin_.at(ch);
            channel.maxValue = summaryMax_.at(ch);
            channel.avgValue = summarySum_.at(ch) / count;
            channel.sampleCount = count;

            summarySum_[ch] = 0.0;
            summaryCount_[ch] = 0;
            summaryMin_[ch] = 0;
            summaryMax_[ch] = 0;
            hasData = true;
        }

        summarySec_ = -1;
        if (hasData)
            emit summaryReady(summary);
    }

    publishStats();
}

void IngestWorker::publishStats()
{
    lastStatsPublishMs_ = QDateTime::currentMSecsSinceEpoch();
    emit statsSnapshot(stats_);
}

void IngestWorker::maybePublishStats()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - lastStatsPublishMs_ >= 1000)
        publishStats();
}

// =============================================================================
// 采样窗口
// =============================================================================
void IngestWorker::beginCapture(quint64 id, int channel, int windowMs)
{
    // 先清掉长期未消费的历史结果。
    if (captureStore_ != nullptr)
        captureStore_->prune(QDateTime::currentMSecsSinceEpoch(), 30000);

    if (channel < 0 || channel >= config_.channelCount) {
        const QString error = QStringLiteral("通道号超出配置");
        CaptureResult result;
        result.id = id;
        result.channel = channel;
        result.ok = false;
        result.error = error;
        result.createdMs = QDateTime::currentMSecsSinceEpoch();
        if (captureStore_ != nullptr) {
            {
                std::lock_guard<std::mutex> lock(captureStore_->mutex);
                captureStore_->results[id] = std::move(result);
            }
            captureStore_->cv.notify_all();
        }
        emit captureFinished(id, channel, false, error);
        return;
    }

    // 同一时刻只允许一个采集会话；新请求覆盖旧会话。
    if (capture_.active)
        finishCapture(capture_.id, false, QStringLiteral("被新的采样请求替换"));

    capture_.id = id;
    capture_.channel = channel;
    capture_.active = true;
    capture_.graceUsed = false;
    capture_.samples.clear();

    const int ms = std::max(1, windowMs);
    capture_.windowMs = ms;
    capture_.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);

    // 低采样率设备窗口内可能没有新帧，用定时器兜底收尾；
    // 若窗口内一帧都没有，finishCapture 会给一次宽限，避免因调度抖动误报"无数据"。
    QTimer::singleShot(ms, this, [this, id] { finishCapture(id, true, QString(), true); });
}

void IngestWorker::cancelCapture(quint64 id)
{
    if (capture_.active && capture_.id == id) {
        finishCapture(id, false, QStringLiteral("已取消"));
        return;
    }

    if (captureStore_ != nullptr) {
        std::lock_guard<std::mutex> lock(captureStore_->mutex);
        captureStore_->results.erase(id);
    }
}

void IngestWorker::collectCapture(const std::int16_t* interleaved, int pointCount)
{
    if (!capture_.active || interleaved == nullptr || pointCount <= 0)
        return;

    const int channel = capture_.channel;
    const int channelCount = std::max(1, config_.channelCount);
    if (channel < 0 || channel >= channelCount)
        return;

    // 直接 push_back：vector 按几何级数扩容，均摊 O(1)；
    // 若每帧按 size+pointCount 精确 reserve，会退化成 O(n²) 拷贝。
    for (int i = 0; i < pointCount; ++i) {
        capture_.samples.push_back(
            interleaved[static_cast<std::size_t>(i) * channelCount
                        + static_cast<std::size_t>(channel)]);
    }

    if (std::chrono::steady_clock::now() >= capture_.deadline)
        finishCapture(capture_.id, true, QString());
}

void IngestWorker::finishCapture(quint64 id, bool ok, const QString& error, bool allowGrace)
{
    if (!capture_.active || capture_.id != id)
        return;

    // 窗口内一帧都没收到时，给一次短宽限（50~200ms），
    // 避免 Windows 定时器抖动或线程调度导致 20ms 窗口空采。
    if (allowGrace && ok && capture_.samples.empty() && !capture_.graceUsed) {
        capture_.graceUsed = true;
        const int graceMs = std::min(200, std::max(50, capture_.windowMs));
        capture_.deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(graceMs);
        QTimer::singleShot(graceMs, this,
                           [this, id] { finishCapture(id, true, QString(), true); });
        return;
    }

    capture_.active = false;
    const int channel = capture_.channel;
    const std::size_t count = capture_.samples.size();

    const bool effectiveOk = ok && count > 0;
    const QString effectiveError =
        effectiveOk ? QString()
                    : (error.isEmpty() ? QStringLiteral("采样窗口内无数据") : error);

    CaptureResult result;
    result.id = id;
    result.channel = channel;
    result.ok = effectiveOk;
    result.error = effectiveError;
    result.createdMs = QDateTime::currentMSecsSinceEpoch();
    result.samples = std::move(capture_.samples);

    capture_.samples.clear();
    capture_.channel = -1;
    capture_.id = 0;

    if (captureStore_ != nullptr) {
        {
            std::lock_guard<std::mutex> lock(captureStore_->mutex);
            captureStore_->results[id] = std::move(result);
        }
        captureStore_->cv.notify_all();
    }

    emit captureFinished(id, channel, effectiveOk, effectiveError);
}

} // namespace aegis::service
