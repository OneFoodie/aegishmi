#include "engine/core/time_wheel.h"

#include <algorithm>

namespace aegis::engine {

TimeWheel::TimerId TimeWheel::addTimer(qint64 delayMs, Callback callback)
{
    Entry entry;
    entry.id = nextId_++;
    entry.dueMs = nowMs_ + (delayMs <= 0 ? 1 : delayMs);
    entry.callback = std::move(callback);
    timers_.push_back(std::move(entry));
    return timers_.back().id;
}

TimeWheel::TimerId TimeWheel::addPeriodic(qint64 intervalMs, Callback callback)
{
    Entry entry;
    entry.id = nextId_++;
    entry.intervalMs = std::max<qint64>(1, intervalMs);
    entry.dueMs = nowMs_ + entry.intervalMs;
    entry.callback = std::move(callback);
    timers_.push_back(std::move(entry));
    return timers_.back().id;
}

void TimeWheel::cancel(TimerId id)
{
    if (id == 0)
        return;
    for (Entry& entry : timers_) {
        if (entry.id == id) {
            entry.canceled = true;
            return;
        }
    }
}

void TimeWheel::advance(qint64 nowMs)
{
    nowMs_ = nowMs;
    if (timers_.empty())
        return;

    // 固定上限防止回调里递归新增定时器导致遍历异常。
    std::vector<Entry> due;
    for (Entry& entry : timers_) {
        if (!entry.canceled && entry.dueMs <= nowMs) {
            Entry fired = entry;
            if (entry.intervalMs > 0) {
                entry.dueMs = nowMs + entry.intervalMs;
            } else {
                entry.canceled = true;
            }
            due.push_back(std::move(fired));
        }
    }

    // 清理取消项。
    timers_.erase(std::remove_if(timers_.begin(), timers_.end(),
                                 [](const Entry& entry) { return entry.canceled; }),
                  timers_.end());

    for (Entry& entry : due) {
        if (entry.callback)
            entry.callback();
    }
}

void TimeWheel::clear()
{
    timers_.clear();
}

} // namespace aegis::engine
