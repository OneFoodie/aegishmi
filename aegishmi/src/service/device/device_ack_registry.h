#pragma once // 头文件保护

#include <QHash>
#include <QString>
#include <QtGlobal>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace aegis::service {

// 跨线程命令应答等待表：按事务号/序号精确匹配请求与应答。
// 协议服务在发送前 registerWait，收到应答（任意线程）调用 complete，
// 阻塞等待方通过 wait 唤醒；超时/成功都会回收槽位。
class DeviceAckRegistry {
public:
    void registerWait(quint16 sequence)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        Slot slot;
        slot.received = false;
        slot.status = 0xFF;
        pending_.insert(sequence, slot);
    }

    bool wait(quint16 sequence, int timeoutMs, quint8* status, QString* text)
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool received = cv_.wait_for(
            lock, std::chrono::milliseconds(std::max(1, timeoutMs)),
            [this, sequence] {
                const auto it = pending_.constFind(sequence);
                return it != pending_.constEnd() && it->received;
            });

        const auto it = pending_.find(sequence);
        if (it == pending_.end())
            return false;
        const Slot slot = it.value();
        pending_.erase(it); // 无论成功还是超时都回收，避免残留

        if (!received || !slot.received)
            return false;
        if (status != nullptr)
            *status = slot.status;
        if (text != nullptr)
            *text = slot.text;
        return true;
    }

    void complete(quint16 sequence, quint8 status, const QString& text = QString())
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = pending_.find(sequence);
        if (it == pending_.end() || it->received)
            return; // 无等待者/重复应答：直接丢弃
        it->received = true;
        it->status = status;
        it->text = text;
        cv_.notify_all();
    }

private:
    struct Slot {
        bool received = false;
        quint8 status = 0xFF;
        QString text;
    };

    std::mutex mutex_;
    std::condition_variable cv_;
    QHash<quint16, Slot> pending_;
};

} // namespace aegis::service
