#include "engine/io_engine.h"

#include "engine/command_broker.h"
#include "engine/sample_queue.h"

#include <QMetaObject>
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
        slot->thread = new QThread();
        slot->thread->setObjectName(QStringLiteral("AegisIoShard-%1").arg(i));
        slot->shard = new IoShard(i, queue, broker);
        slot->shard->moveToThread(slot->thread);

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

        slot->thread->start();
        QMetaObject::invokeMethod(slot->shard, [shard = slot->shard] { shard->start(); },
                                  Qt::QueuedConnection);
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
    QMetaObject::invokeMethod(slot->shard, [shard = slot->shard, init] {
        shard->addLink(init);
    }, Qt::QueuedConnection);
}

void IoEngine::removeLink(int shardIndex, quint32 key)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    ShardSlot* slot = shards_.at(shardIndex);
    slot->loads.fetch_sub(1, std::memory_order_relaxed);
    QMetaObject::invokeMethod(slot->shard, [shard = slot->shard, key] {
        shard->removeLink(key);
    }, Qt::QueuedConnection);
}

void IoEngine::connectLink(int shardIndex, quint32 key, const service::LinkSpec& spec)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    IoShard* shard = shards_.at(shardIndex)->shard;
    QMetaObject::invokeMethod(shard, [shard, key, spec] { shard->connectLink(key, spec); },
                              Qt::QueuedConnection);
}

void IoEngine::disconnectLink(int shardIndex, quint32 key, bool manual)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    IoShard* shard = shards_.at(shardIndex)->shard;
    QMetaObject::invokeMethod(shard, [shard, key, manual] {
        shard->disconnectLink(key, manual);
    }, Qt::QueuedConnection);
}

void IoEngine::closeAll()
{
    for (ShardSlot* slot : shards_) {
        QMetaObject::invokeMethod(slot->shard, [shard = slot->shard] { shard->closeAll(); },
                                  Qt::QueuedConnection);
    }
}

void IoEngine::sendCommand(int shardIndex, quint32 key, quint64 requestId,
                           test::DeviceCommand command, int channel, int value)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    IoShard* shard = shards_.at(shardIndex)->shard;
    QMetaObject::invokeMethod(shard, [shard, key, requestId, command, channel, value] {
        shard->sendCommand(key, requestId, command, channel, value);
    }, Qt::QueuedConnection);
}

void IoEngine::queryText(int shardIndex, quint32 key, quint64 requestId,
                         const QString& cmd, int timeoutMs)
{
    if (stopped_ || shardIndex < 0 || shardIndex >= shards_.size())
        return;
    IoShard* shard = shards_.at(shardIndex)->shard;
    QMetaObject::invokeMethod(shard, [shard, key, requestId, cmd, timeoutMs] {
        shard->queryText(key, requestId, cmd, timeoutMs);
    }, Qt::QueuedConnection);
}

void IoEngine::shutdown()
{
    if (stopped_)
        return;
    stopped_ = true;
    for (ShardSlot* slot : shards_) {
        if (slot->shard != nullptr && slot->thread != nullptr && slot->thread->isRunning()) {
            QMetaObject::invokeMethod(slot->shard, [shard = slot->shard] { shard->shutdown(); },
                                      Qt::BlockingQueuedConnection);
        }
    }
    for (ShardSlot* slot : shards_) {
        if (slot->thread != nullptr) {
            slot->thread->quit();
            slot->thread->wait(3000);
            delete slot->shard;
            slot->shard = nullptr;
            delete slot->thread;
            slot->thread = nullptr;
        }
        delete slot;
    }
    shards_.clear();
}

} // namespace aegis::engine
