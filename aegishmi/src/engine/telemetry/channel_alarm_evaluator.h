#pragma once

#include "core/device_config.h"
#include "service/device/device_summary.h"
#include "storage/system_repository.h"

#include <QHash>
#include <QString>
#include <QVector>

namespace aegis::engine {

// 报警状态机事件：raised=true 携带待落库记录；cleared 携带已落库 id。
struct AlarmEvalEvent {
    bool raised = false;
    QString deviceId;
    int channel = 0;
    int level = 0; // +1 高 / -1 低 / 0 恢复
    int alarmId = 0;
    aegis::storage::AlarmRecord record;
};

// 通道阈值报警状态机（与旧 AlarmMonitor 行为一致）：
//   - 以窗口 min/max 判定越限；
//   - 回差恢复；
//   - 同设备/通道/级别 20 秒去重；
//   - 支持搁置（shelve）。
class ChannelAlarmEvaluator {
public:
    void evaluate(const QString& deviceId, const QString& deviceName,
                  const core::DeviceConfig& config,
                  const QVector<service::ChannelSummary>& window,
                  qint64 nowMs, QVector<AlarmEvalEvent>* events);
    // 记录落库后的真实 id，供后续恢复事件使用。
    void confirmRaised(const QString& deviceId, int channel, int level, int dbId);
    void shelve(const QString& deviceId, int channel, int minutes, qint64 nowMs);
    bool isShelved(const QString& deviceId, int channel, qint64 nowMs) const;
    void clearState();

private:
    static constexpr qint64 kDedupWindowMs = 20000;

    struct ChannelState {
        int level = 0;
        int alarmId = 0;
    };

    QHash<QString, QVector<ChannelState>> states_;
    QHash<QString, qint64> lastRaisedAt_;
    QHash<QString, qint64> shelvedUntil_;
};

} // namespace aegis::engine
