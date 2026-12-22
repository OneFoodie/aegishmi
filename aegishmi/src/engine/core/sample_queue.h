#pragma once

#include "engine/core/link_runtime.h"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <vector>

namespace aegis::engine {

// 有界批量队列：分片线程（多生产者）写入，聚合器（单消费者）批量取走。
// 溢出时丢弃最旧数据块并计数，保证内存有界、采集不被阻塞。
class SampleQueue {
public:
    explicit SampleQueue(std::size_t capacity = 8192)
        : capacity_(capacity)
    {
    }

    void push(SampleChunk&& chunk)
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (queue_.size() >= capacity_) {
                queue_.pop_front();
                ++dropped_;
            }
            queue_.push_back(std::move(chunk));
        }
        cv_.notify_one();
    }

    // 最多等待 maxWaitMs 形成一个批窗口，取出当前全部数据块。
    // 首块到达后继续收集到窗口结束（或队列满/停止），避免逐块唤醒聚合线程。
    std::vector<SampleChunk> takeBatch(int maxWaitMs, bool* stopped = nullptr)
    {
        std::vector<SampleChunk> batch;
        std::unique_lock<std::mutex> lock(mutex_);
        const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(qMax(0, maxWaitMs));
        if (queue_.empty() && !stop_) {
            cv_.wait_until(lock, deadline, [this] { return !queue_.empty() || stop_; });
        }
        if (maxWaitMs > 0 && !stop_ && !queue_.empty()) {
            while (!stop_ && queue_.size() < capacity_
                   && std::chrono::steady_clock::now() < deadline) {
                cv_.wait_until(lock, deadline);
            }
        }
        if (stopped != nullptr)
            *stopped = stop_;
        if (queue_.empty())
            return batch;

        batch.reserve(queue_.size());
        while (!queue_.empty()) {
            batch.push_back(std::move(queue_.front()));
            queue_.pop_front();
        }
        return batch;
    }

    void stop()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
    }

    std::uint64_t dropped() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return dropped_;
    }

    std::size_t size() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }

private:
    std::size_t capacity_ = 8192;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<SampleChunk> queue_;
    std::uint64_t dropped_ = 0;
    bool stop_ = false;
};

} // namespace aegis::engine
