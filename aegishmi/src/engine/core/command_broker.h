#pragma once

#include <QHash>
#include <QString>
#include <QtGlobal>

#include <atomic>
#include <condition_variable>
#include <mutex>

namespace aegis::engine {

// 跨线程命令应答中转：调用线程阻塞等待，分片线程收到设备应答后投递结果。
// 按请求 id 精确匹配，超时由调用方回收。
class CommandBroker {
public:
    quint64 allocate()
    {
        quint64 id = nextId_.fetch_add(1);
        if (id == 0)
            id = nextId_.fetch_add(1);
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.insert(id, Slot{});
        return id;
    }

    void complete(quint64 id, bool ok, quint8 status, const QString& text = QString())
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = pending_.find(id);
            if (it == pending_.end() || it->done)
                return;
            it->done = true;
            it->ok = ok;
            it->status = status;
            it->text = text;
        }
        cv_.notify_all();
    }

    bool wait(quint64 id, int timeoutMs, bool* ok, quint8* status, QString* text)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool received = cv_.wait_for(
            lock, std::chrono::milliseconds(qMax(1, timeoutMs)),
            [this, id] {
                const auto it = pending_.constFind(id);
                return it == pending_.constEnd() || it->done;
            });
        auto it = pending_.find(id);
        if (it == pending_.end())
            return false;
        const Slot slot = it.value();
        pending_.erase(it);
        if (!received || !slot.done)
            return false;
        if (ok != nullptr)
            *ok = slot.ok;
        if (status != nullptr)
            *status = slot.status;
        if (text != nullptr)
            *text = slot.text;
        return true;
    }

    void cancel(quint64 id)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_.remove(id);
    }

private:
    struct Slot {
        bool done = false;
        bool ok = false;
        quint8 status = 0xFF;
        QString text;
    };

    std::atomic<quint64> nextId_{1};
    std::mutex mutex_;
    std::condition_variable cv_;
    QHash<quint64, Slot> pending_;
};

} // namespace aegis::engine
