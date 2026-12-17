#pragma once

#include <QtGlobal>

#include <functional>
#include <vector>

namespace aegis::engine {

// 分片内轻量定时器轮：按毫秒到期时间管理一次性/周期任务，
// 替代"每条链路多个 QTimer"的实现，所有链路共享分片 tick。
class TimeWheel {
public:
    using TimerId = quint64;
    using Callback = std::function<void()>;

    TimeWheel() = default;

    // 设置当前时刻（毫秒）：addTimer 的到期时间基于该值计算。
    void setNow(qint64 nowMs) { nowMs_ = nowMs; }

    TimerId addTimer(qint64 delayMs, Callback callback);
    TimerId addPeriodic(qint64 intervalMs, Callback callback);
    void cancel(TimerId id);
    void advance(qint64 nowMs);
    void clear();
    bool isEmpty() const { return timers_.empty(); }

private:
    struct Entry {
        TimerId id = 0;
        qint64 dueMs = 0;
        qint64 intervalMs = 0; // 0 表示一次性
        bool canceled = false;
        Callback callback;
    };

    TimerId nextId_ = 1;
    qint64 nowMs_ = 0;
    std::vector<Entry> timers_;
};

} // namespace aegis::engine
