#pragma once

#include <atomic>
#include <cstdint>
#include <vector>
#include <QtGlobal>

namespace aegis::engine {

// 单条链路的跨线程运行状态：分片线程更新，界面/统计线程读取。
// 全部字段为原子变量，避免高频锁竞争；大块业务数据走 SampleQueue。
struct LinkRuntime {
    std::atomic<bool> connected{false};
    std::atomic<bool> connecting{false};
    std::atomic<bool> manualDisconnect{false};
    std::atomic<std::uint64_t> frames{0};
    std::atomic<std::uint64_t> bytes{0};
    std::atomic<std::uint64_t> crcErrors{0};
    std::atomic<std::uint64_t> dropped{0};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<qint64> lastInboundMs{0};
    std::atomic<int> reconnectAttempts{0};
};

// 分片 -> 聚合器的紧凑数据块（避免逐帧跨线程信号）。
struct SampleChunk {
    quint32 linkKey = 0;
    quint32 deviceKey = 0;
    bool mainLink = true;
    quint32 timestampMs = 0;
    float startSec = 0.0f;
    qint64 wallMs = 0;
    int channelCount = 1;
    int pointCount = 0;
    std::vector<std::int16_t> samples;
};

} // namespace aegis::engine
