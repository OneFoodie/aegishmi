#pragma once

#include "core/chunk_ring_buffer.h"
#include "core/device_config.h"
#include "engine/core/link_runtime.h"
#include "engine/core/sample_queue.h"
#include "engine/telemetry/channel_alarm_evaluator.h"
#include "engine/telemetry/telemetry_snapshot.h"
#include "service/device/device_summary.h"
#include "storage/system_repository.h"

#include <QHash>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace aegis::engine {

// 遥测聚合器：独立线程批量消费分片数据块，完成统计、秒级摘要、报警判定、
// 按需波形缓存与每 200ms 的 UI 快照发布。
class TelemetryAggregator {
public:
    struct LinkInfo {
        quint32 key = 0;
        quint32 deviceKey = 0;
        bool mainLink = true;
        QString deviceId;
        QString linkId;
        QString deviceName;
        std::shared_ptr<const core::DeviceConfig> config;
        std::shared_ptr<LinkRuntime> runtime;
    };

    using SummaryCallback =
        std::function<void(const QVector<SummaryBatchItem>&)>;
    using AlarmCallback =
        std::function<void(const QVector<AlarmSignalItem>&)>;
    using SnapshotCallback = std::function<void(const TelemetrySnapshot&)>;
    using CaptureCallback =
        std::function<void(bool ok, const QString& error, const std::vector<std::int16_t>&)>;

    explicit TelemetryAggregator(SampleQueue* queue);
    ~TelemetryAggregator();

    void start();
    void stop();

    void configureLink(const LinkInfo& info);
    void removeLink(quint32 key);
    void setDbPath(const QString& dbPath);
    void setCallbacks(SummaryCallback summaryCallback, AlarmCallback alarmCallback,
                      SnapshotCallback snapshotCallback);

    void subscribeWaveform(quint32 deviceKey, std::shared_ptr<core::ChunkRingBuffer> ring);
    void unsubscribeWaveform(quint32 deviceKey);

    void requestCapture(quint64 id, quint32 linkKey, int channel, int windowMs,
                        CaptureCallback done);
    void cancelCapture(quint64 id);

    void shelve(const QString& deviceId, int channel, int minutes);

    std::uint64_t droppedChunks() const;

private:
    struct SummaryAccum {
        qint64 sec = -1;
        int channels = 0;
        QVector<double> sum;
        QVector<int> count;
        QVector<int> min;
        QVector<int> max;
        void reset(int channelCount);
    };
    struct WindowAccum {
        int channels = 0;
        QVector<double> sum;
        QVector<int> count;
        QVector<int> min;
        QVector<int> max;
        void reset(int channelCount);
        QVector<service::ChannelSummary> makeSummary() const;
    };
    struct CaptureSession {
        quint64 id = 0;
        quint32 linkKey = 0;
        int channel = -1;
        int windowMs = 1;
        bool graceUsed = false;
        std::chrono::steady_clock::time_point deadline;
        std::vector<std::int16_t> samples;
        bool done = false;
        bool ok = false;
        QString error;
        CaptureCallback callback;
    };
    struct CaptureCommand {
        bool cancel = false;
        quint64 id = 0;
        quint32 linkKey = 0;
        int channel = 0;
        int windowMs = 0;
        CaptureCallback callback;
    };
    struct ShelveCommand {
        QString deviceId;
        int channel = 0;
        int minutes = 1;
    };
    struct LinkSig {
        bool connected = false;
        bool hasData = false;
        bool valid = false;
    };

    void run();
    void processBatch(std::vector<SampleChunk>& batch);
    void processChunk(const SampleChunk& chunk, qint64 nowMs);
    void flushSummary(quint32 linkKey, QVector<SummaryBatchItem>* batch);
    void flushAllSummaries(QVector<SummaryBatchItem>* batch);
    void evaluateAlarms(qint64 nowMs);
    void publishSnapshot(qint64 nowMs);
    void processCaptureCommands();
    void checkCaptures(qint64 nowMs);
    void finishCapture(CaptureSession& session, bool ok, const QString& error);

    SampleQueue* queue_ = nullptr;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopRequested_{false};

    mutable std::mutex linksMutex_;
    QHash<quint32, LinkInfo> links_;
    QHash<quint32, WindowAccum> windows_;

    std::mutex waveformMutex_;
    QHash<quint32, std::shared_ptr<core::ChunkRingBuffer>> waveformRings_;

    std::mutex commandMutex_;
    std::vector<CaptureCommand> captureCommands_;
    std::vector<ShelveCommand> shelveCommands_;

    QHash<quint64, CaptureSession> captures_; // 聚合器线程私有
    QHash<quint32, SummaryAccum> summaries_;  // 聚合器线程私有
    QVector<SummaryBatchItem> pendingSummaryBatch_; // 聚合器线程私有，按 200ms 批次发布

    ChannelAlarmEvaluator alarmEvaluator_;
    std::unique_ptr<aegis::storage::SystemRepository> repository_;
    QString dbPath_;
    SummaryCallback summaryCallback_;
    AlarmCallback alarmCallback_;
    SnapshotCallback snapshotCallback_;

    QHash<quint32, LinkSig> lastLinkSig_;
    quint64 snapshotSeq_ = 0;
    qint64 lastSnapshotMs_ = 0;
    bool started_ = false;
};

} // namespace aegis::engine
