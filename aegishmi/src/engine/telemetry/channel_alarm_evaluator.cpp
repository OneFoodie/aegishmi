#include "engine/telemetry/channel_alarm_evaluator.h"

#include <algorithm>

namespace aegis::engine {

using aegis::service::ChannelSummary;

void ChannelAlarmEvaluator::clearState()
{
    states_.clear();
    lastRaisedAt_.clear();
    shelvedUntil_.clear();
}

void ChannelAlarmEvaluator::evaluate(const QString& deviceId, const QString& deviceName,
                                     const core::DeviceConfig& config,
                                     const QVector<ChannelSummary>& window,
                                     qint64 nowMs, QVector<AlarmEvalEvent>* events)
{
    const int channelCount = config.channelCount;
    if (channelCount <= 0 || events == nullptr)
        return;

    QVector<ChannelState>& states = states_[deviceId];
    if (states.size() != channelCount)
        states.resize(channelCount);

    const int count = qMin(window.size(), channelCount);
    for (int ch = 0; ch < count; ++ch) {
        const core::DeviceChannel& meta = config.channels.at(ch);
        if (!meta.hasHigh && !meta.hasLow)
            continue;

        const ChannelSummary& channel = window.at(ch);
        if (channel.sampleCount <= 0)
            continue;

        const double peakHigh = channel.maxValue;
        const double peakLow = channel.minValue;
        ChannelState& state = states[ch];
        const int previous = state.level;
        int next = previous;

        if (previous == 0) {
            if (meta.hasHigh && peakHigh > meta.high)
                next = 1;
            else if (meta.hasLow && peakLow < meta.low)
                next = -1;
        } else if (previous > 0) {
            if (!meta.hasHigh || peakLow <= meta.high - meta.deadband) {
                next = 0;
                if (meta.hasLow && peakLow < meta.low)
                    next = -1;
            }
        } else {
            if (!meta.hasLow || peakHigh >= meta.low + meta.deadband) {
                next = 0;
                if (meta.hasHigh && peakHigh > meta.high)
                    next = 1;
            }
        }

        if (next == previous)
            continue;

        const double value = next > 0 ? peakHigh
            : (next < 0 ? peakLow : channel.avgValue);

        if (previous != 0) {
            const int alarmId = state.alarmId;
            state.alarmId = 0;
            state.level = 0;
            if (alarmId > 0) {
                AlarmEvalEvent event;
                event.raised = false;
                event.deviceId = deviceId;
                event.channel = ch;
                event.level = 0;
                event.alarmId = alarmId;
                events->append(event);
            }
        }

        if (next != 0) {
            if (isShelved(deviceId, ch, nowMs)) {
                // 搁置期内抑制新报警，但保留恢复处理；不更新状态以保持“未进入”。
                continue;
            }
            const QString levelName = next > 0 ? QStringLiteral("HIGH")
                                               : QStringLiteral("LOW");
            const QString key = deviceId + QLatin1Char('#') + QString::number(ch)
                                + QLatin1Char('#') + levelName;
            const auto last = lastRaisedAt_.constFind(key);
            if (last != lastRaisedAt_.constEnd()
                && nowMs - last.value() < kDedupWindowMs) {
                state.level = next;
                state.alarmId = 0;
                continue;
            }
            lastRaisedAt_.insert(key, nowMs);

            aegis::storage::AlarmRecord alarm;
            alarm.deviceId = deviceId;
            alarm.deviceName = deviceName;
            alarm.channel = ch;
            alarm.channelName = meta.name.isEmpty()
                ? QStringLiteral("CH%1").arg(ch) : meta.name;
            alarm.unit = meta.unit;
            alarm.level = levelName;
            alarm.value = value;
            alarm.threshold = next > 0 ? meta.high : meta.low;
            alarm.raisedAtMs = nowMs;

            state.level = next;
            state.alarmId = 0; // 落库后 confirmRaised 回填

            AlarmEvalEvent event;
            event.raised = true;
            event.deviceId = deviceId;
            event.channel = ch;
            event.level = next;
            event.record = alarm;
            events->append(event);
        }
    }
}

void ChannelAlarmEvaluator::confirmRaised(const QString& deviceId, int channel, int level,
                                          int dbId)
{
    auto it = states_.find(deviceId);
    if (it == states_.end() || channel < 0 || channel >= it->size())
        return;
    ChannelState& state = (*it)[channel];
    if (state.level == level)
        state.alarmId = dbId;
}

void ChannelAlarmEvaluator::shelve(const QString& deviceId, int channel, int minutes,
                                   qint64 nowMs)
{
    const qint64 until = nowMs + static_cast<qint64>(qMax(1, minutes)) * 60 * 1000;
    shelvedUntil_.insert(deviceId + QLatin1Char('#') + QString::number(channel), until);
}

bool ChannelAlarmEvaluator::isShelved(const QString& deviceId, int channel,
                                      qint64 nowMs) const
{
    const auto it = shelvedUntil_.constFind(deviceId + QLatin1Char('#')
                                            + QString::number(channel));
    return it != shelvedUntil_.constEnd() && it.value() > nowMs;
}

} // namespace aegis::engine
