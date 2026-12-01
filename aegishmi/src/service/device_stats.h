#pragma once // 头文件保护

#include <QMetaType>
#include <cstdint>

namespace aegis::service {

// 运行统计：界面每秒刷新一次，用来展示链路健康度。
// 采集线程（IngestWorker）负责写入，界面线程通过 DeviceService::stats() 读取快照。
struct DeviceStats {
    std::uint64_t frames = 0;    // 已解析的数据帧数
    std::uint64_t crcErrors = 0; // CRC 校验错误次数
    std::uint64_t blocks = 0;    // 已写入缓冲的采样点数
    std::uint64_t dropped = 0;   // 环形缓冲满导致丢弃的采样点数
    std::uint64_t bytes = 0;     // 累计接收字节数
};

} // namespace aegis::service

// 跨线程队列信号需要注册类型。
Q_DECLARE_METATYPE(aegis::service::DeviceStats)
