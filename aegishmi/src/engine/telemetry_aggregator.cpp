#include "engine/telemetry_aggregator.h"

#include <QDateTime>

#include <algorithm>
#include <utility>

namespace aegis::engine {

namespace {
constexpr int kBatchIntervalMs = 20;
constexpr qint64 kSnapshotIntervalMs = 200;

qint64 steadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

void TelemetryAggregator::SummaryAccum::reset(int channelCount)
{
    channels = channelCount;
    sum.fill(0.0, channelCount);
    count.fill(0, channelCount);
    min.fill(0, channelCount);
    max.fill(0, channelCount);
}

void TelemetryAggregator::WindowAccum::reset(int channelCount)
{
    channels = channelCount;
    sum.fill(0.0, channelCount);
    count.fill(0, channelCount);
    min.fill(0, channelCount);
    max.fill(0, channelCount);
}

QVector<service::ChannelSummary> TelemetryAggregator::WindowAccum::makeSummary() const
{
    QVector<service::ChannelSummary> result;
    result.resize(channels);
    for (int ch = 0; ch < channels; ++ch) {
        if (count.at(ch) <= 0)
            continue;
        service::ChannelSummary item;
        item.minValue = min.at(ch);
        item.maxValue = max.at(ch);
        item.avgValue = sum.at(ch) / count.at(ch);
        item.sampleCount = count.at(ch);
        result[ch] = item;
    }
    return result;
}

TelemetryAggregator::TelemetryAggregator(SampleQueue* queue)
    : queue_(queue)
{
}

TelemetryAggregator::~TelemetryAggregator()
{
    stop();
}

void TelemetryAggregator::start()
{
    if (started_)
        return;
    started_ = true;
    running_.store(true, std::memory_order_release);
    stopRequested_.store(false, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
}

void TelemetryAggregator::stop()
{
    if (!started_)
        return;
    stopRequested_.store(true, std::memory_order_release);
    if (thread_.joinable())
        thread_.join();
    running_.store(false, std::memory_order_release);
    started_ = false;
}

void TelemetryAggregator::configureLink(const LinkInfo& info)
{
    std::lock_guard<std::mutex> lock(linksMutex_);
    links_.insert(info.key, info);
}

void TelemetryAggregator::removeLink(quint32 key)
{
    std::lock_guard<std::mutex> lock(linksMutex_);
    links_.remove(key);
}

void TelemetryAggregator::setDbPath(const QString& dbPath)
{
    std::lock_guard<std::mutex> lock(linksMutex_);
    dbPath_ = dbPath;
}

void TelemetryAggregator::setCallbacks(SummaryCallback summaryCallback,
                                       AlarmCallback alarmCallback,
                                       SnapshotCallback snapshotCallback)
{
    summaryCallback_ = std::move(summaryCallback);
    alarmCallback_ = std::move(alarmCallback);
    snapshotCallback_ = std::move(snapshotCallback);
}

void TelemetryAggregator::subscribeWaveform(
    quint32 deviceKey, std::shared_ptr<core::ChunkRingBuffer> ring)
{
    std::lock_guard<std::mutex> lock(waveformMutex_);
    waveformRings_.insert(deviceKey, std::move(ring));
}

void TelemetryAggregator::unsubscribeWaveform(quint32 deviceKey)
{
    std::lock_guard<std::mutex> lock(waveformMutex_);
    waveformRings_.remove(deviceKey);
}

void TelemetryAggregator::requestCapture(quint64 id, quint32 linkKey, int channel,
                                         int windowMs, CaptureCallback done)
{
    std::lock_guard<std::mutex> lock(commandMutex_);
    captureCommands_.push_back(CaptureCommand{false, id, linkKey, channel, windowMs,
                                              std::move(done)});
}

void TelemetryAggregator::cancelCapture(quint64 id)
{
    std::lock_guard<std::mutex> lock(commandMutex_);
    CaptureCommand command;
    command.cancel = true;
    command.id = id;
    captureCommands_.push_back(std::move(command));
}

void TelemetryAggregator::shelve(const QString& deviceId, int channel, int minutes)
{
    std::lock_guard<std::mutex> lock(commandMutex_);
    shelveCommands_.push_back(ShelveCommand{deviceId, channel, minutes});
}

std::uint64_t TelemetryAggregator::droppedChunks() const
{
    return queue_ != nullptr ? queue_->dropped() : 0;
}

void TelemetryAggregator::run()
{
    QString openedDbPath;
    QVector<SummaryBatchItem> pendingSummaries;
    while (!stopRequested_.load(std::memory_order_acquire)) {
        {
            QString desired;
            {
                std::lock_guard<std::mutex> lock(linksMutex_);
                desired = dbPath_;
            }
            if (!desired.isEmpty() && desired != openedDbPath) {
                openedDbPath = desired;
                repository_.reset(new aegis::storage::SystemRepository());
                QString error;
                if (!repository_->open(desired, &error))
                    repository_.reset();
            }
        }
        std::vector<SampleChunk> batch = queue_->takeBatch(kBatchIntervalMs, nullptr);
        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

        // 控制命令：订阅/采集/搁置（低频）。
        processCaptureCommands();
        {
            std::lock_guard<std::mutex> lock(commandMutex_);
            for (const ShelveCommand& command : shelveCommands_)
                alarmEvaluator_.shelve(command.deviceId, command.channel, command.minutes, nowMs);
            shelveCommands_.clear();
        }

        if (!batch.empty())
            processBatch(batch);
        checkCaptures(steadyMs());

        if (nowMs - lastSnapshotMs_ >= kSnapshotIntervalMs) {
            lastSnapshotMs_ = nowMs;
            evaluateAlarms(nowMs);
            publishSnapshot(nowMs);
        }

        // 摘要按秒边界由 processChunk 触发收集，这里在每批末尾统一发布。
        if (!pendingSummaries.isEmpty()) {
            if (summaryCallback_)
                summaryCallback_(pendingSummaries);
            pendingSummaries.clear();
        }
        // processChunk 内部使用成员待发送缓冲（通过临时收集）：见下方处理。
        // 为避免每次 chunk 分配，把摘要收集放在 processBatch 内置回调。
        if (stopRequested_.load(std::memory_order_acquire))
            break;
    }

    // 退出前顺带处理控制命令与未完成采集。
    std::vector<SampleChunk> rest = queue_->takeBatch(0, nullptr);
    if (!rest.empty())
        processBatch(rest);
    checkCaptures(steadyMs() + 1000);
    QVector<SummaryBatchItem> tail;
    flushAllSummaries(&tail);
    if (!tail.isEmpty() && summaryCallback_)
        summaryCallback_(tail);
}

void TelemetryAggregator::processBatch(std::vector<SampleChunk>& batch)
{
    // 摘要回调在 processBatch 内统一收集，避免每 chunk 触发跨线程事件。
    QVector<SummaryBatchItem> pendingSummaries;
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

    for (SampleChunk& chunk : batch) {
        if (chunk.channelCount <= 0 || chunk.samples.empty())
            continue;
        const int validPoints = static_cast<int>(chunk.samples.size()) / chunk.channelCount;
        chunk.pointCount = qMin(chunk.pointCount <= 0 ? validPoints : chunk.pointCount,
                                validPoints);
        if (chunk.pointCount <= 0)
            continue;

        // 内联摘要累加，便于按秒收集。
        LinkInfo info;
        {
            std::lock_guard<std::mutex> lock(linksMutex_);
            info = links_.value(chunk.linkKey);
        }

        if (chunk.mainLink && info.config) {
            const int channels = qMax(1, info.config->channelCount);
            SummaryAccum& accum = summaries_[chunk.linkKey];
            if (accum.channels != channels || accum.sec != chunk.wallMs / 1000) {
                if (accum.sec >= 0) {
                    service::DeviceSummary summary;
                    summary.epochSec = accum.sec;
                    summary.channels.resize(accum.channels);
                    bool hasData = false;
                    for (int ch = 0; ch < accum.channels; ++ch) {
                        if (accum.count.at(ch) <= 0)
                            continue;
                        service::ChannelSummary item;
                        item.minValue = accum.min.at(ch);
                        item.maxValue = accum.max.at(ch);
                        item.avgValue = accum.sum.at(ch) / accum.count.at(ch);
                        item.sampleCount = accum.count.at(ch);
                        summary.channels[ch] = item;
                        hasData = true;
                    }
                    if (hasData)
                        pendingSummaries.append(SummaryBatchItem{info.deviceId, summary});
                }
                accum.reset(channels);
                accum.sec = chunk.wallMs / 1000;
            }
            const int chCount = chunk.channelCount;
            if (chCount > 0 && chunk.pointCount > 0) {
                const int useChannels = qMin(chCount, accum.channels);
                for (int i = 0; i < chunk.pointCount; ++i) {
                    const std::int16_t* point = chunk.samples.data()
                        + static_cast<std::size_t>(i) * chCount;
                    for (int ch = 0; ch < useChannels; ++ch) {
                        const int value = point[ch];
                        if (accum.count[ch] == 0) {
                            accum.min[ch] = value;
                            accum.max[ch] = value;
                        } else {
                            accum.min[ch] = std::min(accum.min[ch], value);
                            accum.max[ch] = std::max(accum.max[ch], value);
                        }
                        accum.sum[ch] += value;
                        ++accum.count[ch];
                    }
                }
            }
        }

        // 200ms 报警窗口累加
        if (chunk.mainLink && info.config) {
            const int channels = qMax(1, info.config->channelCount);
            WindowAccum& window = windows_[chunk.linkKey];
            if (window.channels != channels)
                window.reset(channels);
            const int chCount = chunk.channelCount;
            if (chCount > 0 && chunk.pointCount > 0) {
                const int useChannels = qMin(chCount, window.channels);
                for (int i = 0; i < chunk.pointCount; ++i) {
                    const std::int16_t* point = chunk.samples.data()
                        + static_cast<std::size_t>(i) * chCount;
                    for (int ch = 0; ch < useChannels; ++ch) {
                        const int value = point[ch];
                        if (window.count[ch] == 0) {
                            window.min[ch] = value;
                            window.max[ch] = value;
                        } else {
                            window.min[ch] = std::min(window.min[ch], value);
                            window.max[ch] = std::max(window.max[ch], value);
                        }
                        window.sum[ch] += value;
                        ++window.count[ch];
                    }
                }
            }
        }

        // 波形订阅：只服务当前查看/捕获设备的主链路。
        if (chunk.mainLink && !chunk.samples.empty()) {
            std::shared_ptr<core::ChunkRingBuffer> ring;
            {
                std::lock_guard<std::mutex> lock(waveformMutex_);
                ring = waveformRings_.value(chunk.deviceKey);
            }
            if (ring) {
                const int channels = chunk.channelCount;
                const int maxPoints = ring->maxPointsPerChunk();
                const double rate = info.config ? qMax(1, info.config->sampleRateHz) : 10;
                int offset = 0;
                while (offset < chunk.pointCount) {
                    const int count = std::min(maxPoints, chunk.pointCount - offset);
                    const auto msOffset = static_cast<quint32>(
                        static_cast<double>(offset) * 1000.0 / rate);
                    const float secOffset =
                        static_cast<float>(static_cast<double>(offset) / rate);
                    const std::int16_t* source = chunk.samples.data()
                        + static_cast<std::size_t>(offset) * channels;
                    if (!ring->push(chunk.timestampMs + msOffset,
                                    chunk.startSec + secOffset, source, count)) {
                        if (info.runtime) {
                            info.runtime->dropped.fetch_add(
                                static_cast<std::uint64_t>(count),
                                std::memory_order_relaxed);
                        }
                    }
                    offset += count;
                }
            }
        }

        // 采样窗口采集
        for (auto it = captures_.begin(); it != captures_.end(); ++it) {
            CaptureSession& session = it.value();
            if (session.done || session.linkKey != chunk.linkKey)
                continue;
            const int chCount = chunk.channelCount;
            if (session.channel < 0 || session.channel >= chCount)
                continue;
            for (int i = 0; i < chunk.pointCount; ++i) {
                session.samples.push_back(
                    chunk.samples[static_cast<std::size_t>(i) * chCount
                                  + static_cast<std::size_t>(session.channel)]);
            }
        }
    }

    if (!pendingSummaries.isEmpty() && summaryCallback_)
        summaryCallback_(pendingSummaries);
    Q_UNUSED(nowMs);
}

void TelemetryAggregator::flushSummary(quint32 linkKey, QVector<SummaryBatchItem>* batch)
{
    auto it = summaries_.find(linkKey);
    if (it == summaries_.end())
        return;
    SummaryAccum& accum = it.value();
    if (accum.sec >= 0) {
        LinkInfo info;
        {
            std::lock_guard<std::mutex> lock(linksMutex_);
            info = links_.value(linkKey);
        }
        service::DeviceSummary summary;
        summary.epochSec = accum.sec;
        summary.channels.resize(accum.channels);
        bool hasData = false;
        for (int ch = 0; ch < accum.channels; ++ch) {
            if (accum.count.at(ch) <= 0)
                continue;
            service::ChannelSummary item;
            item.minValue = accum.min.at(ch);
            item.maxValue = accum.max.at(ch);
            item.avgValue = accum.sum.at(ch) / accum.count.at(ch);
            item.sampleCount = accum.count.at(ch);
            summary.channels[ch] = item;
            hasData = true;
        }
        if (hasData && !info.deviceId.isEmpty())
            batch->append(SummaryBatchItem{info.deviceId, summary});
    }
    accum.reset(accum.channels);
    accum.sec = -1;
}

void TelemetryAggregator::flushAllSummaries(QVector<SummaryBatchItem>* batch)
{
    const auto keys = summaries_.keys();
    for (const quint32 key : keys)
        flushSummary(key, batch);
}

void TelemetryAggregator::evaluateAlarms(qint64 nowMs)
{
    QVector<AlarmEvalEvent> events;
    QHash<quint32, LinkInfo> mainInfos;
    {
        std::lock_guard<std::mutex> lock(linksMutex_);
        for (auto it = links_.constBegin(); it != links_.constEnd(); ++it) {
            if (it.value().mainLink)
                mainInfos.insert(it.key(), it.value());
        }
    }

    for (auto it = windows_.begin(); it != windows_.end(); ++it) {
        const LinkInfo info = mainInfos.value(it.key());
        if (!info.config || info.deviceId.isEmpty()) {
            it.value().reset(it.value().channels);
            continue;
        }
        const QVector<service::ChannelSummary> summary = it.value().makeSummary();
        it.value().reset(it.value().channels);
        bool hasData = false;
        for (const service::ChannelSummary& item : summary) {
            if (item.sampleCount > 0) {
                hasData = true;
                break;
            }
        }
        if (hasData) {
            alarmEvaluator_.evaluate(info.deviceId, info.deviceName, *info.config,
                                     summary, nowMs, &events);
        }
    }

    if (events.isEmpty())
        return;

    // 批量落库：补丁式处理 raise/clear。
    QVector<storage::AlarmRecord> raisedRecords;
    QVector<int> raisedEventIndex;
    QVector<QPair<int, qint64>> clears;
    for (int i = 0; i < events.size(); ++i) {
        if (events.at(i).raised) {
            raisedRecords.append(events.at(i).record);
            raisedEventIndex.append(i);
        } else if (events.at(i).alarmId > 0) {
            clears.append(qMakePair(events.at(i).alarmId, nowMs));
        }
    }

    QVector<int> ids(raisedRecords.size(), 0);
    if (repository_ != nullptr) {
        if (!raisedRecords.isEmpty())
            ids = repository_->saveAlarmsBatch(raisedRecords);
        if (!clears.isEmpty())
            repository_->clearAlarmsBatch(clears);
    }

    int raisedPos = 0;
    QVector<AlarmSignalItem> alarmSignals;
    alarmSignals.reserve(events.size());
    for (int i = 0; i < events.size(); ++i) {
        AlarmEvalEvent& event = events[i];
        if (event.raised) {
            const int id = raisedPos < ids.size() ? ids.at(raisedPos) : 0;
            ++raisedPos;
            event.record.id = id;
            alarmEvaluator_.confirmRaised(event.deviceId, event.channel,
                                          event.level, id);
            AlarmSignalItem item;
            item.raised = true;
            item.deviceId = event.deviceId;
            item.alarmId = id;
            item.record = event.record;
            alarmSignals.append(item);
        } else {
            AlarmSignalItem item;
            item.raised = false;
            item.deviceId = event.deviceId;
            item.alarmId = event.alarmId;
            alarmSignals.append(item);
        }
    }
    if (alarmCallback_ && !alarmSignals.isEmpty())
        alarmCallback_(alarmSignals);
}

void TelemetryAggregator::publishSnapshot(qint64 nowMs)
{
    TelemetrySnapshot snapshot;
    snapshot.sequence = ++snapshotSeq_;
    snapshot.timestampMs = nowMs;
    snapshot.droppedChunks = queue_ ? queue_->dropped() : 0;

    QVector<quint32> changed;
    {
        std::lock_guard<std::mutex> lock(linksMutex_);
        snapshot.totalLinks = links_.size();
        for (auto it = links_.constBegin(); it != links_.constEnd(); ++it) {
            const LinkInfo& info = it.value();
            if (!info.runtime)
                continue;
            const bool connected = info.runtime->connected.load(std::memory_order_relaxed);
            const std::uint64_t frames = info.runtime->frames.load(std::memory_order_relaxed);
            const bool hasData = frames > 0;
            if (connected)
                ++snapshot.onlineLinks;
            if (hasData)
                ++snapshot.withDataLinks;
            snapshot.totalFrames += frames;
            snapshot.totalBytes += info.runtime->bytes.load(std::memory_order_relaxed);

            const LinkSig sig = lastLinkSig_.value(info.key);
            if (!sig.valid || sig.connected != connected || sig.hasData != hasData) {
                if (!sig.valid || sig.connected != connected || sig.hasData != hasData)
                    changed.append(info.key);
                lastLinkSig_.insert(info.key, LinkSig{connected, hasData, true});
            }
        }
    }
    snapshot.changedLinks = changed;
    if (snapshotCallback_)
        snapshotCallback_(snapshot);
}

void TelemetryAggregator::processCaptureCommands()
{
    std::vector<CaptureCommand> commands;
    {
        std::lock_guard<std::mutex> lock(commandMutex_);
        commands.swap(captureCommands_);
    }
    const qint64 nowMs = steadyMs();
    for (CaptureCommand& command : commands) {
        if (command.cancel) {
            auto it = captures_.find(command.id);
            if (it != captures_.end() && !it->done) {
                it->done = true;
                it->ok = false;
                it->error = QStringLiteral("已取消");
                // 取消不回调界面（与旧语义一致）。
            }
            continue;
        }
        CaptureSession session;
        session.id = command.id;
        session.linkKey = command.linkKey;
        session.channel = command.channel;
        session.windowMs = qMax(1, command.windowMs);
        session.deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(session.windowMs);
        session.callback = std::move(command.callback);
        captures_.insert(session.id, std::move(session));
    }
    Q_UNUSED(nowMs);
}

void TelemetryAggregator::checkCaptures(qint64 nowMs)
{
    Q_UNUSED(nowMs);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = captures_.begin(); it != captures_.end();) {
        CaptureSession& session = it.value();
        if (session.done) {
            it = captures_.erase(it);
            continue;
        }
        if (now < session.deadline) {
            ++it;
            continue;
        }
        if (session.samples.empty() && !session.graceUsed) {
            session.graceUsed = true;
            const int graceMs = std::min(200, std::max(50, session.windowMs));
            session.deadline = std::chrono::steady_clock::now()
                + std::chrono::milliseconds(graceMs);
            ++it;
            continue;
        }
        const bool ok = !session.samples.empty();
        finishCapture(session, ok,
                      ok ? QString() : QStringLiteral("采样窗口内无数据"));
        it = captures_.erase(it);
    }
}

void TelemetryAggregator::finishCapture(CaptureSession& session, bool ok,
                                        const QString& error)
{
    session.done = true;
    session.ok = ok;
    session.error = error;
    if (session.callback) {
        CaptureCallback callback = session.callback;
        session.callback = nullptr;
        const std::vector<std::int16_t> samples = session.samples;
        callback(ok, error, samples);
    }
}

} // namespace aegis::engine
