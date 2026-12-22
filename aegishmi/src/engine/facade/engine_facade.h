#pragma once

#include "core/chunk_ring_buffer.h"
#include "core/device_config.h"
#include "engine/core/command_broker.h"
#include "engine/core/sample_queue.h"
#include "engine/telemetry/telemetry_aggregator.h"
#include "engine/telemetry/telemetry_snapshot.h"
#include "engine/transport/connection_scheduler.h"
#include "engine/transport/io_engine.h"
#include "service/device/device_manager.h"
#include "service/device/device_stats.h"
#include "test/device_command.h"

#include <QMutex>
#include <QObject>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <atomic>
#include <memory>
#include <vector>

namespace aegis::storage {
class SummaryWriter;
}
namespace aegis::service {
class AlarmMonitor;
}

namespace aegis::engine {

// 新引擎统一门面：向上层提供连接/查询/命令/波形/摘要/报警接口，
// 内部由 I/O 分片、连接调度器与遥测聚合器协作。
class EngineFacade : public QObject {
    Q_OBJECT

public:
    explicit EngineFacade(QObject* parent = nullptr);
    ~EngineFacade() override;

    bool start(int shards = 0);
    void shutdown();
    bool isRunning() const { return running_; }

    // 注入摘要/报警落库与界面通知目标（数据库路径传空则只计算不落库）。
    void setSinks(storage::SummaryWriter* summaryWriter,
                  service::AlarmMonitor* alarmMonitor, const QString& dbPath);

    // ---- 链路注册与控制 ----
    quint32 registerLink(const QString& deviceId, const QString& linkId,
                         const QString& deviceName, const QString& role,
                         bool mainLink, const service::LinkSpec& spec,
                         const core::DeviceConfig& config);
    void updateLink(quint32 key, const QString& deviceName, const QString& role,
                    bool mainLink, const service::LinkSpec& spec,
                    const core::DeviceConfig& config);
    void removeLink(quint32 key);
    void clearLinks();
    bool containsLink(quint32 key) const;
    quint32 keyFor(const QString& deviceId, const QString& linkId) const;

    void connectLink(quint32 key, const service::LinkSpec& spec);
    void connectAll();
    void disconnectLink(quint32 key);
    void disconnectAll();

    bool isLinkConnected(quint32 key) const;
    service::DeviceStats linkStats(quint32 key) const;
    qint64 lastInboundAgeMs(quint32 key) const;
    int reconnectAttempts(quint32 key) const;
    service::LinkSpec linkSpec(quint32 key) const;
    QVector<service::LinkHealth> linkHealth(const QString& deviceId = QString()) const;

    // ---- 命令 / 文本 / 采样 ----
    bool sendCommand(quint32 key, test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status);
    bool queryText(quint32 key, const QString& cmd, int timeoutMs, QString* value,
                   QString* errorMessage);
    std::vector<std::int16_t> sampleWindow(quint32 key, int channel, int windowMs);
    quint64 requestSampleWindow(quint32 key, int channel, int windowMs);
    void cancelSampleWindow(quint64 captureId);
    int sampleRateHz(quint32 key) const;

    // ---- 波形订阅（只服务当前查看设备的主链路）----
    core::ChunkRingBuffer* ring(quint32 key);
    void unsubscribeWaveform(quint32 key);
    void shelve(const QString& deviceId, int channel, int minutes);

signals:
    void linkConnectionChanged(quint32 key, const QString& deviceId, const QString& linkId,
                               bool connected, const QString& detail);
    void connectProgress(int done, int total, int failed);
    void connectAllFinished(int total, int failed);
    void deviceLog(const QString& deviceId, const QString& linkId, const QString& message);
    void snapshotReady(const aegis::engine::TelemetrySnapshot& snapshot);
    void alarmRaised(const aegis::storage::AlarmRecord& alarm);
    void alarmCleared(int alarmId, const QString& deviceId);
    void sampleWindowReady(const QString& deviceId, const QString& linkId,
                           quint64 captureId, int channel, const QVector<qint16>& samples);
    void sampleWindowFailed(const QString& deviceId, const QString& linkId,
                            quint64 captureId, const QString& reason);

private:
    struct LinkMeta {
        quint32 key = 0;
        quint32 deviceKey = 0;
        QString deviceId;
        QString linkId;
        QString deviceName;
        QString role;
        bool mainLink = true;
        service::LinkSpec spec;
        std::shared_ptr<const core::DeviceConfig> config;
        std::shared_ptr<LinkRuntime> runtime;
        int shard = 0;
    };

    std::shared_ptr<LinkMeta> findMeta(quint32 key) const;
    std::shared_ptr<LinkMeta> findByPath(const QString& deviceId, const QString& linkId) const;
    void onConnectionChanged(quint32 key, bool connected, const QString& detail);
    void onConnectResult(quint32 key, bool ok, const QString& detail);
    void onLogMessage(quint32 key, const QString& message);
    void processSnapshot();
    void handleSummaryBatch(const QVector<SummaryBatchItem>& batch);
    void handleAlarmBatch(const QVector<AlarmSignalItem>& batch);

    bool running_ = false;
    std::unique_ptr<SampleQueue> queue_;
    CommandBroker broker_;
    std::unique_ptr<TelemetryAggregator> aggregator_;
    IoEngine* io_ = nullptr;
    ConnectionScheduler* scheduler_ = nullptr;

    mutable QMutex metaMutex_;
    QHash<quint32, std::shared_ptr<LinkMeta>> links_;
    QHash<QString, quint32> keyByPath_;
    QHash<QString, quint32> deviceKeys_;
    quint32 nextKey_ = 1;
    quint32 nextDeviceKey_ = 1;

    storage::SummaryWriter* summaryWriter_ = nullptr;
    service::AlarmMonitor* alarmMonitor_ = nullptr;

    QMutex snapshotMutex_;
    TelemetrySnapshot pendingSnapshot_;
    bool snapshotQueued_ = false;

    QHash<quint32, std::shared_ptr<core::ChunkRingBuffer>> rings_;
    quint32 activeWaveformDevice_ = 0;
    std::atomic<quint64> nextCaptureId_{1};
};

} // namespace aegis::engine
