#include "engine/transport/connection_scheduler.h"

#include "engine/transport/io_engine.h"

#include <QDateTime>

namespace aegis::engine {

ConnectionScheduler::ConnectionScheduler(IoEngine* io, int perShardLimit, QObject* parent)
    : QObject(parent)
    , io_(io)
    , perShardLimit_(qMax(1, perShardLimit))
{
    pumpTimer_.setInterval(1);
    connect(&pumpTimer_, &QTimer::timeout, this, &ConnectionScheduler::pump);
}

void ConnectionScheduler::enqueue(quint32 key, int shard, const service::LinkSpec& spec)
{
    // 同一链路重复入队：先移除旧排队项。
    for (int i = queue_.size() - 1; i >= 0; --i) {
        if (queue_.at(i).key == key)
            queue_.removeAt(i);
    }
    if (!queue_.isEmpty() || !inFlight_.isEmpty()) {
        // 追加到已有批次。
    } else {
        total_ = 0;
        done_ = 0;
        failed_ = 0;
        finishing_ = false;
    }
    queue_.append(Job{key, shard, spec});
    ++total_;
    emit connectProgress(done_, total_, failed_);
    pumpTimer_.start();
}

void ConnectionScheduler::pump()
{
    if (io_ == nullptr) {
        pumpTimer_.stop();
        return;
    }

    // 按分片槽位批量放行：同一 tick 内填满所有可用槽位，剩余下一 tick（~1ms）继续。
    bool progressed = true;
    while (progressed && !queue_.isEmpty()) {
        progressed = false;
        for (int i = 0; i < queue_.size(); ++i) {
            const Job& job = queue_.at(i);
            const int load = shardLoad_.value(job.shard, 0);
            if (load >= perShardLimit_)
                continue;
            const Job fired = job;
            queue_.removeAt(i);
            shardLoad_[fired.shard] = load + 1;
            inFlight_.insert(fired.key, InFlight{fired.shard,
                                                 QDateTime::currentMSecsSinceEpoch()});
            io_->connectLink(fired.shard, fired.key, fired.spec);
            progressed = true;
            break;
        }
    }

    // 兜底超时：分片本身 2s 会回报失败，这里避免极端情况下槽位永久占用。
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QVector<quint32> expired;
    for (auto it = inFlight_.constBegin(); it != inFlight_.constEnd(); ++it) {
        if (now - it.value().startedMs > 2500)
            expired.append(it.key());
    }
    for (const quint32 key : expired)
        notifyConnectResult(key, false);

    if (queue_.isEmpty() && inFlight_.isEmpty()) {
        pumpTimer_.stop();
        if (!finishing_ && total_ > 0) {
            finishing_ = true;
            emit connectAllFinished(total_, failed_);
        }
    }
}

void ConnectionScheduler::notifyConnectResult(quint32 key, bool ok)
{
    const auto it = inFlight_.find(key);
    if (it == inFlight_.end())
        return;
    const int shard = it.value().shard;
    inFlight_.erase(it);
    const int load = qMax(0, shardLoad_.value(shard, 1) - 1);
    if (load <= 0)
        shardLoad_.remove(shard);
    else
        shardLoad_[shard] = load;

    ++done_;
    if (!ok)
        ++failed_;
    emit connectProgress(done_, total_, failed_);
    pump();
}

void ConnectionScheduler::cancel(quint32 key)
{
    for (int i = queue_.size() - 1; i >= 0; --i) {
        if (queue_.at(i).key == key) {
            queue_.removeAt(i);
            if (total_ > 0)
                --total_;
        }
    }
    const auto it = inFlight_.find(key);
    if (it != inFlight_.end()) {
        const int shard = it.value().shard;
        inFlight_.erase(it);
        const int load = qMax(0, shardLoad_.value(shard, 1) - 1);
        if (load <= 0)
            shardLoad_.remove(shard);
        else
            shardLoad_[shard] = load;
        if (io_ != nullptr)
            io_->disconnectLink(shard, key, true);
        ++done_;
        emit connectProgress(done_, total_, failed_);
    }
    if (queue_.isEmpty() && inFlight_.isEmpty()) {
        pumpTimer_.stop();
        if (!finishing_ && total_ > 0) {
            finishing_ = true;
            emit connectAllFinished(total_, failed_);
        }
    }
}

void ConnectionScheduler::cancelAll()
{
    const auto keys = inFlight_.keys();
    for (const quint32 key : keys)
        cancel(key);
    queue_.clear();
    inFlight_.clear();
    shardLoad_.clear();
    pumpTimer_.stop();
    if (!finishing_ && total_ > 0) {
        finishing_ = true;
        emit connectAllFinished(total_, failed_);
    }
    total_ = 0;
    done_ = 0;
    failed_ = 0;
    finishing_ = false;
}

} // namespace aegis::engine
