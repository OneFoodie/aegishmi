#include "service/device/io_thread_pool.h"

#include <QThread>

#include <algorithm> // std::clamp

namespace aegis::service {

IoThreadPool::IoThreadPool()
{
    const int ideal = std::max(1, QThread::idealThreadCount());
    light_.maxThreads = std::clamp(ideal / 2, 4, 12);
    light_.softCap = 16;
    light_.name = "aegis-io-shared";
    heavy_.maxThreads = std::clamp(ideal / 4, 2, 8);
    heavy_.softCap = 1; // 重载链路优先独占，超出上限后才复用
    heavy_.name = "aegis-io-heavy";
}

IoThreadPool& IoThreadPool::instance()
{
    static IoThreadPool pool;
    return pool;
}

QThread* IoThreadPool::acquire(bool heavy)
{
    return acquireFrom(heavy ? heavy_ : light_);
}

QThread* IoThreadPool::acquireFrom(Pool& pool)
{
    // 选当前负载最轻且未到软上限的线程；都到上限就选负载最轻的复用，
    // 避免为了"不超标"无限创建线程。
    int best = -1;
    for (int index = 0; index < pool.threads.size(); ++index) {
        if (pool.refs.at(index) >= pool.softCap)
            continue;
        if (best < 0 || pool.refs.at(index) < pool.refs.at(best))
            best = index;
    }

    if (best < 0 && pool.threads.size() < pool.maxThreads) {
        auto* thread = new QThread();
        thread->setObjectName(QString::fromLatin1(pool.name));
        thread->start();
        pool.threads.append(thread);
        pool.refs.append(0);
        best = pool.threads.size() - 1;
    }

    if (best < 0) {
        best = 0;
        for (int index = 1; index < pool.threads.size(); ++index) {
            if (pool.refs.at(index) < pool.refs.at(best))
                best = index;
        }
    }

    ++pool.refs[best];
    return pool.threads.at(best);
}

void IoThreadPool::release(QThread* thread)
{
    if (thread == nullptr)
        return;

    Pool* pool = poolOf(thread);
    if (pool == nullptr)
        return;

    const int index = pool->threads.indexOf(thread);
    if (index >= 0 && pool->refs.at(index) > 0)
        --pool->refs[index];
}

IoThreadPool::Pool* IoThreadPool::poolOf(QThread* thread)
{
    if (light_.threads.contains(thread))
        return &light_;
    if (heavy_.threads.contains(thread))
        return &heavy_;
    return nullptr;
}

bool IoThreadPool::prefersExclusive(const QString& protocol, int sampleRateHz)
{
    if (protocol.compare(QLatin1String("opcUa"), Qt::CaseInsensitive) == 0)
        return true;
    if (protocol.compare(QLatin1String("modbusRtu"), Qt::CaseInsensitive) == 0)
        return true;
    if (protocol.compare(QLatin1String("customSerial"), Qt::CaseInsensitive) == 0)
        return true;
    if (protocol.compare(QLatin1String("custom"), Qt::CaseInsensitive) == 0)
        return sampleRateHz >= 1000; // 高频波形链路独占，避免被低速率链路拖慢
    return false;
}

IoThreadPool::~IoThreadPool()
{
    // 池内线程常驻到进程退出；先请求退出再等待，避免 QThread 运行中被析构。
    const auto stop = [](Pool& pool) {
        for (QThread* thread : pool.threads) {
            if (thread == nullptr)
                continue;
            thread->quit();
            thread->wait(2000);
            delete thread;
        }
        pool.threads.clear();
        pool.refs.clear();
    };
    stop(light_);
    stop(heavy_);
}

} // namespace aegis::service
