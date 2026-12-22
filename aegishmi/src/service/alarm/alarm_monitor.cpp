#include "service/alarm/alarm_monitor.h"

#include "core/device_config.h"
#include "service/device/device_manager.h"

#include <QDateTime>
#include <QDebug>

namespace aegis::service {

AlarmMonitor::AlarmMonitor(DeviceManager* manager,
                           aegis::storage::SystemRepository* repository,
                           QObject* parent)
    : QObject(parent)
    , manager_(manager)
    , repository_(repository)
{
    // 上一次运行遗留的未恢复报警不属于本次监控会话：先标记恢复，
    // 避免重启后同一通道出现"两条未恢复记录"；若条件仍越限，下一秒会重新报警。
    if (repository_ != nullptr) {
        const QVector<aegis::storage::AlarmRecord> stale =
            repository_->recentAlarms(1000, true);
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (const aegis::storage::AlarmRecord& alarm : stale)
            repository_->clearAlarm(alarm.id, now);
        // 清理历史遗留的 20 秒内重复报警记录，避免界面继续显示重复数据。
        repository_->removeDuplicateAlarms(kDedupWindowMs);
    }
}

void AlarmMonitor::onSummary(const QString& deviceId,
                             const aegis::service::DeviceSummary& summary)
{
    if (manager_ == nullptr)
        return;

    const core::DeviceConfig config = manager_->config(deviceId);
    const QString deviceName = manager_->spec(deviceId).name;
    const int channelCount = config.channelCount;
    if (channelCount <= 0)
        return;

    QVector<ChannelState>& states = states_[deviceId];
    if (states.size() != channelCount)
        states.resize(channelCount);

    // 摘要与配置取较小值，防御配置热切换时的越界。
    const int count = qMin(summary.channels.size(), channelCount);
    for (int ch = 0; ch < count; ++ch) {
        const core::DeviceChannel& meta = config.channels.at(ch);
        if (!meta.hasHigh && !meta.hasLow)
            continue;

        const ChannelSummary& channel = summary.channels.at(ch);
        if (channel.sampleCount <= 0)
            continue;

        // 瞬时越限判定：窗口内任一点越限即触发（min/max 保留毛刺），
        // 而不是只看均值 —— 短时尖峰可能被均值抹平而漏报。
        // 恢复则用反向极端值判定，天然形成去抖，避免单点毛刺反复进出报警。
        const double peakHigh = channel.maxValue;
        const double peakLow = channel.minValue;
        ChannelState& state = states[ch];
        const int previous = state.level;
        int next = previous;

        if (previous == 0) {
            // 正常态：越过阈值才进入报警。
            if (meta.hasHigh && peakHigh > meta.high)
                next = 1;
            else if (meta.hasLow && peakLow < meta.low)
                next = -1;
        } else if (previous > 0) {
            // 高报警：整个窗口回落到 high - deadband 以内才恢复；恢复后允许直接转低报警。
            if (!meta.hasHigh || peakLow <= meta.high - meta.deadband) {
                next = 0;
                if (meta.hasLow && peakLow < meta.low)
                    next = -1;
            }
        } else {
            // 低报警：整个窗口回升到 low + deadband 以上才恢复。
            if (!meta.hasLow || peakHigh >= meta.low + meta.deadband) {
                next = 0;
                if (meta.hasHigh && peakHigh > meta.high)
                    next = 1;
            }
        }

        if (next == previous)
            continue;

        // 记录触发值：高报警取窗口峰值，低报警取窗口谷值，便于追溯真实越限量。
        const double value = next > 0 ? peakHigh : (next < 0 ? peakLow : channel.avgValue);
        if (previous != 0)
            clearChannel(deviceId, state);
        // 搁置期内只抑制"新报警"，恢复仍照常处理，避免留下悬挂的未恢复记录。
        if (next != 0 && !isShelved(deviceId, ch))
            raiseChannel(deviceId, deviceName, ch, meta, value, next, state);
    }
}

void AlarmMonitor::shelve(const QString& deviceId, int channel, int minutes)
{
    const qint64 until = QDateTime::currentMSecsSinceEpoch()
        + static_cast<qint64>(qMax(1, minutes)) * 60 * 1000;
    shelvedUntil_.insert(deviceId + QLatin1Char('#') + QString::number(channel), until);
    emit shelved(deviceId, channel, minutes);
}

void AlarmMonitor::ingestEngineAlarm(const aegis::storage::AlarmRecord& alarm)
{
    ++openCount_;
    emit alarmRaised(alarm);
}

void AlarmMonitor::ingestEngineCleared(int alarmId, const QString& deviceId)
{
    if (openCount_ > 0)
        --openCount_;
    emit alarmCleared(alarmId, deviceId);
}

bool AlarmMonitor::isShelved(const QString& deviceId, int channel) const
{
    const auto it = shelvedUntil_.constFind(deviceId + QLatin1Char('#')
                                            + QString::number(channel));
    return it != shelvedUntil_.constEnd()
        && it.value() > QDateTime::currentMSecsSinceEpoch();
}

void AlarmMonitor::raiseChannel(const QString& deviceId, const QString& deviceName,
                                int channel, const aegis::core::DeviceChannel& meta,
                                double value, int level, ChannelState& state)
{
    const QString levelName = level > 0 ? QStringLiteral("HIGH") : QStringLiteral("LOW");
    // 去重键包含设备 id：同一设备/通道/级别 20 秒内只保留一条报警数据。
    const QString key = deviceId + QLatin1Char('#') + QString::number(channel)
                        + QLatin1Char('#') + levelName;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const auto last = lastRaisedAt_.constFind(key);
    if (last != lastRaisedAt_.constEnd() && now - last.value() < kDedupWindowMs) {
        // 抑制重复报警：保持内部状态但不写库、不发信号，恢复时也无需清理。
        state.level = level;
        state.alarmId = 0;
        return;
    }
    lastRaisedAt_.insert(key, now);

    aegis::storage::AlarmRecord alarm;
    alarm.deviceId = deviceId;
    alarm.deviceName = deviceName;
    alarm.channel = channel;
    alarm.channelName = meta.name.isEmpty()
                             ? QStringLiteral("CH%1").arg(channel)
                             : meta.name;
    alarm.unit = meta.unit;
    alarm.level = levelName;
    alarm.value = value;
    alarm.threshold = level > 0 ? meta.high : meta.low;
    alarm.raisedAtMs = now;

    if (repository_ != nullptr) {
        alarm.id = repository_->saveAlarm(alarm);
        if (alarm.id <= 0) {
            // 落库失败不阻断现场报警提示，但必须留痕，便于排查数据库/磁盘问题。
            qWarning() << "AlarmMonitor: 报警记录落库失败" << deviceId << "CH" << channel
                       << alarm.level << alarm.value;
        }
    }

    state.level = level;
    state.alarmId = alarm.id;
    ++openCount_;
    emit alarmRaised(alarm);
}

void AlarmMonitor::clearChannel(const QString& deviceId, ChannelState& state)
{
    const int alarmId = state.alarmId;
    state.alarmId = 0;
    state.level = 0;

    if (alarmId <= 0)
        return; // 被 20 秒去重抑制的报警未落库，也没有计数与通知

    if (repository_ != nullptr)
        repository_->clearAlarm(alarmId, QDateTime::currentMSecsSinceEpoch());

    if (openCount_ > 0)
        --openCount_;
    emit alarmCleared(alarmId, deviceId);
}

} // namespace aegis::service
