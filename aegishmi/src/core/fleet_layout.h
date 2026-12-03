#pragma once // 头文件保护

#include <QtGlobal>

// =============================================================================
// fleet_layout.h —— 模拟器 1000 台虚拟设备的端口与协议分配（模拟器/HMI 共用）
//
// 每台设备独占一个回环端口，端口段 10000-10999：
//   10000-10699  自定义帧协议   700 台
//   10700-10799  Modbus TCP     100 台
//   10800-10899  SCPI           100 台
//   10900-10959  MQTT           60 台
//   10960-10999  EtherNet/IP    40 台
//
// HMI 发现扫描按同一张表把端口映射到协议，保证扫描目标与模拟器监听一致。
// =============================================================================
namespace aegis::core::fleet {

enum class Protocol {
    Custom,
    ModbusTcp,
    Scpi,
    Mqtt,
    EthernetIp,
};

constexpr int kCustomCount = 700;
constexpr int kModbusTcpCount = 100;
constexpr int kScpiCount = 100;
constexpr int kMqttCount = 60;
constexpr int kEthernetIpCount = 40;
constexpr int kTotalCount = kCustomCount + kModbusTcpCount + kScpiCount
    + kMqttCount + kEthernetIpCount; // 1000

constexpr quint16 kBasePort = 10000;

constexpr int kCustomFirst = 0;
constexpr int kModbusTcpFirst = kCustomFirst + kCustomCount;   // 700
constexpr int kScpiFirst = kModbusTcpFirst + kModbusTcpCount;  // 800
constexpr int kMqttFirst = kScpiFirst + kScpiCount;            // 900
constexpr int kEthernetIpFirst = kMqttFirst + kMqttCount;      // 960

// 设备序号（0 起）→ 协议。
inline Protocol protocolAt(int index)
{
    if (index < kModbusTcpFirst)
        return Protocol::Custom;
    if (index < kScpiFirst)
        return Protocol::ModbusTcp;
    if (index < kMqttFirst)
        return Protocol::Scpi;
    if (index < kEthernetIpFirst)
        return Protocol::Mqtt;
    return Protocol::EthernetIp;
}

// 协议 → 配置/发现使用的协议键（与 DeviceSpec::protocol 一致）。
inline const char* protocolKey(Protocol protocol)
{
    switch (protocol) {
    case Protocol::ModbusTcp:
        return "modbusTcp";
    case Protocol::Scpi:
        return "scpi";
    case Protocol::Mqtt:
        return "mqtt";
    case Protocol::EthernetIp:
        return "ethernetIp";
    case Protocol::Custom:
        break;
    }
    return "custom";
}

// 端口 → 协议（端口不在集群范围内时按自定义协议处理）。
inline Protocol protocolForPort(quint16 port)
{
    const int index = static_cast<int>(port) - static_cast<int>(kBasePort);
    return protocolAt(index < 0 ? 0 : index);
}

} // namespace aegis::core::fleet
