#include "engine/facade/engine_facade.h"

#include "service/alarm/alarm_monitor.h"
#include "storage/summary_writer.h"

#include <QDateTime>
#include <QMetaObject>
#include <QMutexLocker>

#include <algorithm>
#include <condition_variable>

namespace aegis::engine {

EngineFacade::EngineFacade(QObject* parent)
    : QObject(parent)
{
    qRegisterMetaType<aegis::engine::TelemetrySnapshot>(
        "aegis::engine::TelemetrySnapshot");
}

EngineFacade::~EngineFacade()
{
    shutdown();
}

bool EngineFacade::start(int shards)
{
    if (running_)
        return true;
    running_ = true;

    queue_.reset(new SampleQueue(8192));
    aggregator_.reset(new TelemetryAggregator(queue_.get()));
    aggregator_->setCallbacks(
        [this](const QVector<SummaryBatchItem>& batch) { handleSummaryBatch(batch); },
        [this](const QVector<AlarmSignalItem>& batch) { handleAlarmBatch(batch); },
        [this](const TelemetrySnapshot& snapshot) {
            {
                QMutexLocker locker(&snapshotMutex_);
                pendingSnapshot_ = snapshot;
                if (snapshotQueued_)
                    return;
                snapshotQueued_ = true;
            }
            QMetaObject::invokeMethod(this, [this] { processSnapshot(); },
                                      Qt::QueuedConnection);
        });
    aggregator_->start();

    io_ = new IoEngine(queue_.get(), &broker_, shards, this);
    scheduler_ = new ConnectionScheduler(io_, 64, this);

    connect(io_, &IoEngine::connectionChanged, this,
            [this](quint32 key, bool connected, const QString& detail) {
                onConnectionChanged(key, connected, detail);
            });
    connect(io_, &IoEngine::connectResult, this,
            [this](quint32 key, bool ok, const QString& detail) {
                onConnectResult(key, ok, detail);
            });
    connect(io_, &IoEngine::logMessage, this,
            [this](quint32 key, const QString& message) {
                onLogMessage(key, message);
            });
    connect(scheduler_, &ConnectionScheduler::connectProgress, this,
            &EngineFacade::connectProgress);
    connect(scheduler_, &ConnectionScheduler::connectAllFinished, this,
            &EngineFacade::connectAllFinished);
    return true;
}

void EngineFacade::shutdown()
{
    if (!running_)
        return;
    running_ = false;
    if (scheduler_ != nullptr)
        scheduler_->cancelAll();
    if (io_ != nullptr)
        io_->shutdown();
    if (queue_ != nullptr)
        queue_->stop();
    if (aggregator_ != nullptr)
        aggregator_->stop();

    QMutexLocker locker(&metaMutex_);
    links_.clear();
    keyByPath_.clear();
    deviceKeys_.clear();
    rings_.clear();
    activeWaveformDevice_ = 0;
}

void EngineFacade::setSinks(storage::SummaryWriter* summaryWriter,
                            service::AlarmMonitor* alarmMonitor, const QString& dbPath)
{
    summaryWriter_ = summaryWriter;
    alarmMonitor_ = alarmMonitor;
    if (aggregator_ != nullptr)
        aggregator_->setDbPath(dbPath);
}

quint32 EngineFacade::registerLink(const QString& deviceId, const QString& linkId,
                                   const QString& deviceName, const QString& role,
                                   bool mainLink, const service::LinkSpec& spec,
                                   const core::DeviceConfig& config)
{
    if (!running_)
        start();

    auto meta = std::make_shared<LinkMeta>();
    {
        QMutexLocker locker(&metaMutex_);
        meta->key = nextKey_++;
        if (!deviceKeys_.contains(deviceId))
            deviceKeys_.insert(deviceId, nextDeviceKey_++);
        meta->deviceKey = deviceKeys_.value(deviceId);
        meta->deviceId = deviceId;
        meta->linkId = linkId;
        meta->deviceName = deviceName;
        meta->role = role;
        meta->mainLink = mainLink;
        meta->spec = spec;
        meta->config = std::make_shared<const core::DeviceConfig>(config);
        meta->runtime = std::make_shared<LinkRuntime>();
        meta->shard = io_ != nullptr ? io_->pickShard() : 0;
        links_.insert(meta->key, meta);
        keyByPath_.insert(deviceId + QLatin1Char('\x1f') + linkId, meta->key);
    }

    if (io_ != nullptr) {
        LinkInit init;
        init.key = meta->key;
        init.deviceKey = meta->deviceKey;
        init.mainLink = meta->mainLink;
        init.deviceId = meta->deviceId;
        init.linkId = meta->linkId;
        init.role = meta->role;
        init.deviceName = meta->deviceName;
        init.spec = meta->spec;
        init.config = meta->config;
        init.runtime = meta->runtime;
        io_->addLink(meta->shard, init);
    }
    if (aggregator_ != nullptr) {
        TelemetryAggregator::LinkInfo info;
        info.key = meta->key;
        info.deviceKey = meta->deviceKey;
        info.mainLink = meta->mainLink;
        info.deviceId = meta->deviceId;
        info.linkId = meta->linkId;
        info.deviceName = meta->deviceName;
        info.config = meta->config;
        info.runtime = meta->runtime;
        aggregator_->configureLink(info);
    }
    return meta->key;
}

void EngineFacade::updateLink(quint32 key, const QString& deviceName, const QString& role,
                              bool mainLink, const service::LinkSpec& spec,
                              const core::DeviceConfig& config)
{
    std::shared_ptr<LinkMeta> meta;
    {
        QMutexLocker locker(&metaMutex_);
        auto it = links_.find(key);
        if (it == links_.end())
            return;
        meta = it.value();
        meta->deviceName = deviceName;
        meta->role = role;
        meta->mainLink = mainLink;
        meta->spec = spec;
        meta->config = std::make_shared<const core::DeviceConfig>(config);
    }
    if (aggregator_ != nullptr) {
        TelemetryAggregator::LinkInfo info;
        info.key = meta->key;
        info.deviceKey = meta->deviceKey;
        info.mainLink = meta->mainLink;
        info.deviceId = meta->deviceId;
        info.linkId = meta->linkId;
        info.deviceName = meta->deviceName;
        info.config = meta->config;
        info.runtime = meta->runtime;
        aggregator_->configureLink(info);
    }
}

void EngineFacade::removeLink(quint32 key)
{
    std::shared_ptr<LinkMeta> meta;
    {
        QMutexLocker locker(&metaMutex_);
        auto it = links_.find(key);
        if (it == links_.end())
            return;
        meta = it.value();
        links_.erase(it);
        keyByPath_.remove(meta->deviceId + QLatin1Char('\x1f') + meta->linkId);
    }
    if (io_ != nullptr)
        io_->removeLink(meta->shard, key);
    if (aggregator_ != nullptr)
        aggregator_->removeLink(key);
    if (activeWaveformDevice_ == meta->deviceKey) {
        auto it = rings_.find(meta->deviceKey);
        if (it != rings_.end()) {
            if (aggregator_ != nullptr)
                aggregator_->unsubscribeWaveform(meta->deviceKey);
            rings_.erase(it);
        }
        activeWaveformDevice_ = 0;
    }
}

void EngineFacade::clearLinks()
{
    QVector<quint32> keys;
    {
        QMutexLocker locker(&metaMutex_);
        keys = links_.keys().toVector();
    }
    for (const quint32 key : keys)
        removeLink(key);
    QMutexLocker locker(&metaMutex_);
    links_.clear();
    keyByPath_.clear();
    deviceKeys_.clear();
    rings_.clear();
    activeWaveformDevice_ = 0;
}

bool EngineFacade::containsLink(quint32 key) const
{
    QMutexLocker locker(&metaMutex_);
    return links_.contains(key);
}

quint32 EngineFacade::keyFor(const QString& deviceId, const QString& linkId) const
{
    QMutexLocker locker(&metaMutex_);
    return keyByPath_.value(deviceId + QLatin1Char('\x1f') + linkId, 0);
}

std::shared_ptr<EngineFacade::LinkMeta> EngineFacade::findMeta(quint32 key) const
{
    QMutexLocker locker(&metaMutex_);
    return links_.value(key);
}

std::shared_ptr<EngineFacade::LinkMeta> EngineFacade::findByPath(const QString& deviceId,
                                                                 const QString& linkId) const
{
    QMutexLocker locker(&metaMutex_);
    const quint32 key = keyByPath_.value(deviceId + QLatin1Char('\x1f') + linkId, 0);
    return key != 0 ? links_.value(key) : std::shared_ptr<LinkMeta>();
}

void EngineFacade::connectLink(quint32 key, const service::LinkSpec& spec)
{
    auto meta = findMeta(key);
    if (!meta)
        return;
    {
        QMutexLocker locker(&metaMutex_);
        meta->spec = spec;
    }
    if (scheduler_ != nullptr)
        scheduler_->cancel(key);
    if (io_ != nullptr)
        io_->connectLink(meta->shard, key, spec);
}

void EngineFacade::connectAll()
{
    QVector<QPair<quint32, service::LinkSpec>> jobs;
    {
        QMutexLocker locker(&metaMutex_);
        for (auto it = links_.constBegin(); it != links_.constEnd(); ++it) {
            const auto& meta = it.value();
            if (meta->spec.autoConnect)
                jobs.append(qMakePair(meta->key, meta->spec));
        }
    }
    if (jobs.isEmpty()) {
        emit connectProgress(0, 0, 0);
        emit connectAllFinished(0, 0);
        return;
    }
    // 重置新一轮统计：通过 cancelAll 清理上一轮残余。
    if (scheduler_ != nullptr) {
        for (const auto& job : jobs) {
            auto meta = findMeta(job.first);
            if (meta)
                scheduler_->enqueue(job.first, meta->shard, job.second);
        }
    }
}

void EngineFacade::disconnectLink(quint32 key)
{
    auto meta = findMeta(key);
    if (!meta)
        return;
    if (scheduler_ != nullptr)
        scheduler_->cancel(key);
    if (io_ != nullptr)
        io_->disconnectLink(meta->shard, key, true);
}

void EngineFacade::disconnectAll()
{
    if (scheduler_ != nullptr)
        scheduler_->cancelAll();
    if (io_ != nullptr)
        io_->closeAll();
}

bool EngineFacade::isLinkConnected(quint32 key) const
{
    auto meta = findMeta(key);
    return meta && meta->runtime
        && meta->runtime->connected.load(std::memory_order_relaxed);
}

service::DeviceStats EngineFacade::linkStats(quint32 key) const
{
    service::DeviceStats stats;
    auto meta = findMeta(key);
    if (!meta || !meta->runtime)
        return stats;
    stats.frames = meta->runtime->frames.load(std::memory_order_relaxed);
    stats.crcErrors = meta->runtime->crcErrors.load(std::memory_order_relaxed);
    stats.blocks = meta->runtime->blocks.load(std::memory_order_relaxed);
    stats.dropped = meta->runtime->dropped.load(std::memory_order_relaxed);
    stats.bytes = meta->runtime->bytes.load(std::memory_order_relaxed);
    return stats;
}

qint64 EngineFacade::lastInboundAgeMs(quint32 key) const
{
    auto meta = findMeta(key);
    if (!meta || !meta->runtime)
        return -1;
    const qint64 last = meta->runtime->lastInboundMs.load(std::memory_order_relaxed);
    if (last <= 0)
        return -1;
    return qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - last);
}

int EngineFacade::reconnectAttempts(quint32 key) const
{
    auto meta = findMeta(key);
    return meta && meta->runtime
        ? meta->runtime->reconnectAttempts.load(std::memory_order_relaxed) : 0;
}

service::LinkSpec EngineFacade::linkSpec(quint32 key) const
{
    auto meta = findMeta(key);
    return meta ? meta->spec : service::LinkSpec{};
}

QVector<service::LinkHealth> EngineFacade::linkHealth(const QString& deviceId) const
{
    QVector<service::LinkHealth> result;
    QVector<std::shared_ptr<LinkMeta>> metas;
    {
        QMutexLocker locker(&metaMutex_);
        if (deviceId.isEmpty())
            metas = links_.values().toVector();
        else
            for (const auto& meta : links_)
                if (meta->deviceId == deviceId)
                    metas.append(meta);
    }
    result.reserve(metas.size());
    for (const auto& meta : metas) {
        service::LinkHealth health;
        health.deviceId = meta->deviceId;
        health.linkId = meta->linkId;
        health.role = meta->role;
        health.protocol = meta->spec.protocol;
        if (meta->runtime) {
            health.connected = meta->runtime->connected.load(std::memory_order_relaxed);
            const qint64 last = meta->runtime->lastInboundMs.load(std::memory_order_relaxed);
            health.lastInboundAgeMs = last > 0
                ? qMax<qint64>(0, QDateTime::currentMSecsSinceEpoch() - last) : -1;
            health.frames = meta->runtime->frames.load(std::memory_order_relaxed);
            health.crcErrors = meta->runtime->crcErrors.load(std::memory_order_relaxed);
            health.bytes = meta->runtime->bytes.load(std::memory_order_relaxed);
            health.reconnectAttempts =
                meta->runtime->reconnectAttempts.load(std::memory_order_relaxed);
        }
        result.append(health);
    }
    return result;
}

bool EngineFacade::sendCommand(quint32 key, test::DeviceCommand command, int channel,
                               int value, int timeoutMs, quint8& status)
{
    auto meta = findMeta(key);
    if (!meta || !meta->runtime
        || !meta->runtime->connected.load(std::memory_order_relaxed)) {
        return false;
    }
    const quint64 requestId = broker_.allocate();
    if (io_ != nullptr)
        io_->sendCommand(meta->shard, key, requestId, command, channel, value);
    bool ok = false;
    quint8 st = 0xFF;
    QString text;
    if (!broker_.wait(requestId, timeoutMs, &ok, &st, &text)) {
        broker_.cancel(requestId);
        return false;
    }
    status = st;
    return true;
}

bool EngineFacade::queryText(quint32 key, const QString& cmd, int timeoutMs,
                             QString* value, QString* errorMessage)
{
    auto fail = [errorMessage](const QString& reason) {
        if (errorMessage)
            *errorMessage = reason;
        return false;
    };
    auto meta = findMeta(key);
    if (!meta || !meta->runtime
        || !meta->runtime->connected.load(std::memory_order_relaxed)) {
        return fail(QStringLiteral("设备未连接"));
    }
    const int waitMs = qMax(1, timeoutMs);
    const quint64 requestId = broker_.allocate();
    if (io_ != nullptr)
        io_->queryText(meta->shard, key, requestId, cmd, waitMs);
    bool ok = false;
    quint8 st = 0xFF;
    QString text;
    if (!broker_.wait(requestId, waitMs, &ok, &st, &text)) {
        broker_.cancel(requestId);
        return fail(QStringLiteral("读取版本超时"));
    }
    if (!ok || text.isEmpty())
        return fail(QStringLiteral("设备未返回版本信息"));
    if (value)
        *value = text;
    return true;
}

std::vector<std::int16_t> EngineFacade::sampleWindow(quint32 key, int channel, int windowMs)
{
    auto meta = findMeta(key);
    if (!meta || !meta->config || channel < 0 || channel >= meta->config->channelCount)
        return {};
    if (!meta->runtime || !meta->runtime->connected.load(std::memory_order_relaxed))
        return {};
    if (aggregator_ == nullptr)
        return {};

    struct State {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        bool ok = false;
        std::vector<std::int16_t> samples;
    };
    auto state = std::make_shared<State>();
    const quint64 id = nextCaptureId_.fetch_add(1);
    aggregator_->requestCapture(id, key, channel, windowMs,
        [state](bool ok, const QString&, const std::vector<std::int16_t>& samples) {
            {
                std::lock_guard<std::mutex> lock(state->mutex);
                state->done = true;
                state->ok = ok;
                state->samples = samples;
            }
            state->cv.notify_all();
        });
    std::unique_lock<std::mutex> lock(state->mutex);
    state->cv.wait_for(lock, std::chrono::milliseconds(qMax(1, windowMs) + 600),
                       [state] { return state->done; });
    if (!state->done || !state->ok)
        return {};
    return state->samples;
}

quint64 EngineFacade::requestSampleWindow(quint32 key, int channel, int windowMs)
{
    auto meta = findMeta(key);
    if (!meta || !meta->config || channel < 0 || channel >= meta->config->channelCount)
        return 0;
    if (!meta->runtime || !meta->runtime->connected.load(std::memory_order_relaxed))
        return 0;
    if (aggregator_ == nullptr)
        return 0;

    const quint64 captureId = nextCaptureId_.fetch_add(1);
    const QString deviceId = meta->deviceId;
    const QString linkId = meta->linkId;
    aggregator_->requestCapture(captureId, key, channel, windowMs,
        [this, deviceId, linkId, captureId, channel](bool ok, const QString& error,
                                                     const std::vector<std::int16_t>& samples) {
            QVector<qint16> converted;
            converted.reserve(static_cast<int>(samples.size()));
            for (const std::int16_t value : samples)
                converted.append(static_cast<qint16>(value));
            const QString reason = error;
            QMetaObject::invokeMethod(this, [this, deviceId, linkId, captureId,
                                             channel, ok, converted, reason] {
                if (ok) {
                    emit sampleWindowReady(deviceId, linkId, captureId, channel, converted);
                } else {
                    emit sampleWindowFailed(deviceId, linkId, captureId, reason);
                }
            }, Qt::QueuedConnection);
        });
    return captureId;
}

void EngineFacade::cancelSampleWindow(quint64 captureId)
{
    if (captureId == 0 || aggregator_ == nullptr)
        return;
    aggregator_->cancelCapture(captureId);
}

int EngineFacade::sampleRateHz(quint32 key) const
{
    auto meta = findMeta(key);
    if (!meta)
        return 0;
    const QString protocol = meta->spec.protocol;
    if (protocol == QLatin1String("modbusTcp"))
        return 50;
    if (protocol == QLatin1String("scpi"))
        return qMax(1, 1000 / qMax(1, meta->spec.scpiPollMs));
    if (protocol == QLatin1String("mqtt")) {
        const int rate = meta->spec.options.value(QStringLiteral("sampleHz")).toInt(10);
        return qBound(1, rate, 1000);
    }
    if (protocol == QLatin1String("ethernetIp") || protocol == QLatin1String("eip")) {
        const int pollMs = qBound(20, meta->spec.options.value(QStringLiteral("pollMs"))
                                          .toInt(100), 5000);
        return qMax(1, 1000 / pollMs);
    }
    return meta->config ? meta->config->sampleRateHz : 0;
}

core::ChunkRingBuffer* EngineFacade::ring(quint32 key)
{
    auto meta = findMeta(key);
    if (!meta || !meta->config)
        return nullptr;
    auto it = rings_.find(meta->deviceKey);
    if (it != rings_.end())
        return it.value().get();

    // 按需为被观察设备分配波形缓冲（与旧实现一致：未访问的设备不分配）。
    auto ring = std::make_shared<core::ChunkRingBuffer>(
        qMax(1, meta->config->channelCount), 512, 256);
    rings_.insert(meta->deviceKey, ring);
    activeWaveformDevice_ = meta->deviceKey;
    if (aggregator_ != nullptr)
        aggregator_->subscribeWaveform(meta->deviceKey, ring);
    return ring.get();
}

void EngineFacade::unsubscribeWaveform(quint32 key)
{
    auto meta = findMeta(key);
    if (!meta)
        return;
    if (activeWaveformDevice_ != meta->deviceKey)
        return;
    auto it = rings_.find(meta->deviceKey);
    if (it != rings_.end()) {
        if (aggregator_ != nullptr)
            aggregator_->unsubscribeWaveform(meta->deviceKey);
        rings_.erase(it);
    }
    activeWaveformDevice_ = 0;
}

void EngineFacade::shelve(const QString& deviceId, int channel, int minutes)
{
    if (aggregator_ != nullptr)
        aggregator_->shelve(deviceId, channel, minutes);
}

void EngineFacade::onConnectionChanged(quint32 key, bool connected, const QString& detail)
{
    auto meta = findMeta(key);
    if (!meta)
        return;
    emit linkConnectionChanged(key, meta->deviceId, meta->linkId, connected, detail);
}

void EngineFacade::onConnectResult(quint32 key, bool ok, const QString& detail)
{
    Q_UNUSED(detail);
    if (scheduler_ != nullptr)
        scheduler_->notifyConnectResult(key, ok);
}

void EngineFacade::onLogMessage(quint32 key, const QString& message)
{
    auto meta = findMeta(key);
    if (!meta)
        return;
    emit deviceLog(meta->deviceId, meta->linkId, message);
}

void EngineFacade::processSnapshot()
{
    TelemetrySnapshot snapshot;
    {
        QMutexLocker locker(&snapshotMutex_);
        snapshot = pendingSnapshot_;
        snapshotQueued_ = false;
    }
    emit snapshotReady(snapshot);
}

void EngineFacade::handleSummaryBatch(const QVector<SummaryBatchItem>& batch)
{
    QVector<SummaryBatchItem> copy = batch;
    QMetaObject::invokeMethod(this, [this, copy] {
        if (summaryWriter_ != nullptr) {
            QVector<QPair<QString, service::DeviceSummary>> items;
            items.reserve(copy.size());
            for (const SummaryBatchItem& item : copy)
                items.append(qMakePair(item.deviceId, item.summary));
            summaryWriter_->enqueueBatch(items);
        }
    }, Qt::QueuedConnection);
}

void EngineFacade::handleAlarmBatch(const QVector<AlarmSignalItem>& batch)
{
    QVector<AlarmSignalItem> copy = batch;
    QMetaObject::invokeMethod(this, [this, copy] {
        for (const AlarmSignalItem& item : copy) {
            if (item.raised) {
                if (alarmMonitor_ != nullptr)
                    alarmMonitor_->ingestEngineAlarm(item.record);
                emit alarmRaised(item.record);
            } else {
                if (alarmMonitor_ != nullptr)
                    alarmMonitor_->ingestEngineCleared(item.alarmId, item.deviceId);
                emit alarmCleared(item.alarmId, item.deviceId);
            }
        }
    }, Qt::QueuedConnection);
}

} // namespace aegis::engine
