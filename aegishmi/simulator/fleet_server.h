#ifndef AEGIS_SIM_FLEET_SERVER_H
#define AEGIS_SIM_FLEET_SERVER_H

#include "core/device_config.h"
#include "core/fleet_layout.h"

#include <QHostAddress>
#include <QObject>
#include <QVector>

class QThread;

namespace aegis::sim {

class FleetShard;

// =============================================================================
// FleetServer —— 1000 台多协议虚拟设备集群（端口分配见 core/fleet_layout.h）
//
// M4 起按分片线程运行：设备按序号 i % M 均分到 M 个分片（M 默认
// clamp(核数/4, 2, 4)，可由 --fleet-shards 配置），每片独立事件循环、
// 监听组与 10Hz 定时发送，避免单线程承载 1000 端口与 7000 帧/秒。
// =============================================================================
class FleetServer : public QObject {
    Q_OBJECT

public:
    explicit FleetServer(const aegis::core::DeviceConfig& config, QObject* parent = nullptr);
    ~FleetServer() override;

    // 分片数（0 = 按 CPU 核数自动推导）。必须在 listen 前调用。
    void setShardCount(int count) { shardCount_ = count; }

    // 在 address 上依次监听 basePort .. basePort+count-1，返回成功监听的数量。
    int listen(const QHostAddress& address, quint16 basePort, int count);
    int deviceCount() const { return deviceCount_; }
    int connectionCount() const;

private:
    void shutdownShards();

    aegis::core::DeviceConfig config_;
    QVector<FleetShard*> shards_;
    QVector<QThread*> threads_;
    int shardCount_ = 0;
    int deviceCount_ = 0;
};

} // namespace aegis::sim

#endif // AEGIS_SIM_FLEET_SERVER_H
