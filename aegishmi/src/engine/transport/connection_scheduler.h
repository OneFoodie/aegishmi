#pragma once

#include "service/device/device_manager.h"

#include <QHash>
#include <QObject>
#include <QTimer>
#include <QVector>

namespace aegis::engine {

class IoEngine;

// 批量并发连接调度：按分片并发槽批量放行（默认每分片 64），
// 连接结果立即释放槽位补下一条；失败的重连退避由分片处理。
class ConnectionScheduler : public QObject {
    Q_OBJECT

public:
    ConnectionScheduler(IoEngine* io, int perShardLimit = 64, QObject* parent = nullptr);

    void enqueue(quint32 key, int shard, const service::LinkSpec& spec);
    void cancel(quint32 key);
    void cancelAll();
    void notifyConnectResult(quint32 key, bool ok);
    int pendingCount() const { return queue_.size() + inFlight_.size(); }
    int total() const { return total_; }

signals:
    void connectProgress(int done, int total, int failed);
    void connectAllFinished(int total, int failed);

private slots:
    void pump();

private:
    struct Job {
        quint32 key = 0;
        int shard = 0;
        service::LinkSpec spec;
    };
    struct InFlight {
        int shard = 0;
        qint64 startedMs = 0;
    };

    IoEngine* io_ = nullptr;
    int perShardLimit_ = 64;
    QVector<Job> queue_;
    QHash<quint32, InFlight> inFlight_;
    QHash<int, int> shardLoad_;
    QTimer pumpTimer_;
    int total_ = 0;
    int done_ = 0;
    int failed_ = 0;
    bool finishing_ = false;
};

} // namespace aegis::engine
