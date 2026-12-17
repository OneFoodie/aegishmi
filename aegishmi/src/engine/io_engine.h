#pragma once

#include "engine/io_shard.h"

#include <QObject>
#include <QThread>
#include <QVector>

#include <atomic>

namespace aegis::engine {

class CommandBroker;
class SampleQueue;

// I/O 分片引擎：按核数创建 N 个事件循环线程，按最少连接数分配链路。
class IoEngine : public QObject {
    Q_OBJECT

public:
    IoEngine(SampleQueue* queue, CommandBroker* broker, int shardCount = 0,
             QObject* parent = nullptr);
    ~IoEngine() override;

    int shardCount() const { return shards_.size(); }
    // 选择当前链路最少的 shard（返回下标）。
    int pickShard() const;
    void addLink(int shardIndex, const LinkInit& init);
    void removeLink(int shardIndex, quint32 key);
    void connectLink(int shardIndex, quint32 key, const service::LinkSpec& spec);
    void disconnectLink(int shardIndex, quint32 key, bool manual);
    void closeAll();
    void sendCommand(int shardIndex, quint32 key, quint64 requestId,
                     test::DeviceCommand command, int channel, int value);
    void queryText(int shardIndex, quint32 key, quint64 requestId,
                   const QString& cmd, int timeoutMs);
    void shutdown();

signals:
    void connectionChanged(quint32 key, bool connected, const QString& detail);
    void connectResult(quint32 key, bool ok, const QString& detail);
    void logMessage(quint32 key, const QString& message);

private:
    struct ShardSlot {
        IoShard* shard = nullptr;
        QThread* thread = nullptr;
        std::atomic<int> loads{0};
    };

    QVector<ShardSlot*> shards_;
    bool stopped_ = false;
};

} // namespace aegis::engine
