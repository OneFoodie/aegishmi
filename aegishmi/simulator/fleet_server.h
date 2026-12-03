#ifndef AEGIS_SIM_FLEET_SERVER_H
#define AEGIS_SIM_FLEET_SERVER_H

#include "core/device_config.h"
#include "core/fleet_layout.h"
#include "protocol/frame.h" // Frame / FrameType（命令与应答的公共定义）

#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QVector>

#include <cstdint>
#include <vector>

class QTcpServer;
class QTcpSocket;
class QTimer;

namespace aegis::protocol {
class FrameCodec;
} // namespace aegis::protocol

namespace aegis::sim {

class MqttBroker;
class EipServer;
struct SimModel;

// =============================================================================
// FleetServer —— 1000 台多协议虚拟设备集群（端口分配见 core/fleet_layout.h）
//
//   - 自定义 700 台：帧协议，DATA 低速率（10 Hz）上报，支持命令/版本读取；
//   - Modbus TCP 100 台：FC03/04/06 + FC43 设备识别；
//   - SCPI 100 台：*IDN? / MEAS / SOUR / *RST；
//   - MQTT 60 台：每台一个最小 Broker，retained 发现消息带唯一序列号；
//   - EtherNet/IP 40 台：每台一个适配器，ListIdentity 返回唯一序列号。
//
// 每台设备身份串/序列号唯一，HMI 扫描后可按序列号生成唯一设备 id。
// =============================================================================
class FleetServer : public QObject {
    Q_OBJECT

public:
    explicit FleetServer(const aegis::core::DeviceConfig& config, QObject* parent = nullptr);
    ~FleetServer() override;

    // 在 address 上依次监听 basePort .. basePort+count-1，返回成功监听的数量。
    int listen(const QHostAddress& address, quint16 basePort, int count);
    int deviceCount() const { return devices_.size(); }
    int connectionCount() const;

private:
    struct Device {
        quint16 port = 0;
        aegis::core::fleet::Protocol protocol = aegis::core::fleet::Protocol::Custom;
        QByteArray identity;        // "AegisSim,DMM,SN0001,1.0"
        std::int16_t voutMv = 5000; // 当前设定输出电压
        std::int16_t ioutMa = 1000; // 当前设定输出电流
        quint16 seq = 0;            // 自定义协议 DATA 帧序号
        // 1ms 轴模型（SetpointStream 流式控制）：收到设定值帧即推进 1ms 并回发反馈。
        struct AxisState {
            double pos = 0.0;       // 位置（协议单位）
            double vel = 0.0;       // 速度（单位/秒）
            bool enabled = false;   // 是否处于受控状态（收到 Stop 后清零）
        };
        QHash<int, AxisState> axes; // 轴号 → 状态
        QTcpServer* server = nullptr;
        QHash<QTcpSocket*, aegis::protocol::FrameCodec*> codecs; // 自定义协议解码器
        QHash<QTcpSocket*, QByteArray> buffers;                  // Modbus/SCPI 接收缓冲
        MqttBroker* mqtt = nullptr;
        EipServer* eip = nullptr;
    };

    void attachSocket(int index, QTcpSocket* socket);
    void onCustomReadyRead(int index, QTcpSocket* socket);
    void onModbusReadyRead(int index, QTcpSocket* socket);
    void onScpiReadyRead(int index, QTcpSocket* socket);
    void onTick();

    void handleCustomFrame(Device& device, QTcpSocket* socket,
                           const aegis::protocol::Frame& frame);
    void handleModbusFrame(Device& device, QTcpSocket* socket, const QByteArray& frame);
    void handleScpiLine(Device& device, QTcpSocket* socket, const QByteArray& line);
    void writeCustomFrame(QTcpSocket* socket, aegis::protocol::FrameType type, quint16 seq,
                          const std::vector<std::uint8_t>& payload);
    std::int16_t readChannel(const Device& device, int channel) const;

    int channelCount_ = aegis::core::DeviceConfig::kDefaultChannelCount;
    QVector<Device*> devices_;
    QTimer* timer_ = nullptr;
    double elapsedSec_ = 0.0;
};

} // namespace aegis::sim

#endif // AEGIS_SIM_FLEET_SERVER_H
