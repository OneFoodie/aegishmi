#include "engine/transport/io_engine.h"

#include "engine/core/command_broker.h"
#include "engine/core/sample_queue.h"

#include <QThread>

#include <algorithm>

namespace aegis::engine {

namespace {
int defaultShardCount()
{
    const int cores = QThread::idealThreadCount();
    return qBound(2, qMax(1, cores) / 4, 8);
}
} // namespace

IoEngine::IoEngine(SampleQueue* queue, CommandBroker* broker, int shardCount,
                   QObject* parent)
    : QObject(parent)
{
    const int count = shardCount > 0 ? shardCount : defaultShardCount();
    shards_.reserve(count);
    for (int i = 0; i < count; ++i) {
        auto* slot = new ShardSlot();
        slot->shard = new IoShard(i, queue, broker);

        connect(slot->shard, &IoShard::connectionChanged, this,
                [this](quint32 key, bool connected, const QString& detail) {
                    emit connectionChanged(key, connected, detail);
                }, Qt::QueuedConnection);
        connect(slot->shard, &IoShard::connectResult, this,
                [this](quint32 key, bool ok, const QString& detail) {
                    emit connectResult(key, ok, detail);
                }, Qt::QueuedConnection);
        connect(slot->shard, &IoShard::logMessage, this,
                [this](quint32 key, const QString& message) {
                    emit logMessage(key, message);
                }, Qt::QueuedConnection);

        shards_.append(slot);
    }
}

IoEngine::~IoEngine()
{
    shutdown();
}

int IoEngine::pickShard() const
{
    if (shards_.isEmpty())
        return -1;
    int best = 0;
    int bestLoad = shards_.at(0)->loads.load(std::memory_order_relaxed);
    for (int i = 1; i < shards_.size(); ++i) {
        const int load = shards_.at(i)->loads.load(std::memory_order_relaxed);
        if (load < bestLoad) {
            best = i;
            bestLoad = load;
        }
    }
    return best;
}

void IoEngine::addLink(int shardIndex, const LinkInit& init)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    ShardSlot* slot = shards_.at(shardIndex);
    slot->loads.fetch_add(1, std::memory_order_relaxed);
    slot->shard->addLink(init);
}

void IoEngine::removeLink(int shardIndex, quint32 key)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    ShardSlot* slot = shards_.at(shardIndex);
    slot->loads.fetch_sub(1, std::memory_order_relaxed);
    slot->shard->removeLink(key);
}

void IoEngine::connectLink(int shardIndex, quint32 key, const service::LinkSpec& spec)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    shards_.at(shardIndex)->shard->connectLink(key, spec);
}

void IoEngine::disconnectLink(int shardIndex, quint32 key, bool manual)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    shards_.at(shardIndex)->shard->disconnectLink(key, manual);
}

void IoEngine::closeAll()
{
    for (ShardSlot* slot : shards_)
        slot->shard->closeAll();
}

void IoEngine::sendCommand(int shardIndex, quint32 key, quint64 requestId,
                           test::DeviceCommand command, int channel, int value)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    shards_.at(shardIndex)->shard->sendCommand(key, requestId, command, channel, value);
}

void IoEngine::queryText(int shardIndex, quint32 key, quint64 requestId,
                         const QString& cmd, int timeoutMs)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    shards_.at(shardIndex)->shard->queryText(key, requestId, cmd, timeoutMs);
}

void IoEngine::shutdown()
{
    if (stopped_)
        return;
    stopped_ = true;
    for (ShardSlot* slot : shards_) {
        if (slot->shard != nullptr)
            slot->shard->shutdown();
    }
    for (ShardSlot* slot : shards_) {
        delete slot->shard;
        slot->shard = nullptr;
        delete slot;
    }
    shards_.clear();
}

} // namespace aegis::engine
