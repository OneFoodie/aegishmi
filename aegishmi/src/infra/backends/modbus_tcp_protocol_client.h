#pragma once // 头文件保护

#include "service/protocol/protocol_driver.h"

#include <memory>

namespace aegis::infra {

// =============================================================================
// Modbus TCP 协议驱动的创建入口（libmodbus 进程内实现，LGPL 动态链接）
//
// libmodbus 头文件只出现在 modbus_tcp_protocol_client.cpp，注册表与界面层
// 只依赖 IProtocolClient。仅在 AEGIS_HAS_LIBMODBUS 时由 ProtocolRegistry 调用。
// =============================================================================
std::unique_ptr<aegis::service::ProtocolDriver> createModbusTcpDriver();

} // namespace aegis::infra
