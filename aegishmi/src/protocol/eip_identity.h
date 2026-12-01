#pragma once // 头文件保护

#include <QByteArray>
#include <QString>

#include <cstdint>

namespace aegis::protocol {

// =============================================================================
// EtherNet/IP ListIdentity（UDP 44818）
//
// 发现阶段只读探测：发送 ListIdentity 广播/单播请求，解析设备自报身份。
// 报文结构（CIP Vol.2, Encapsulation）：
//   封装头 24 字节：command(0x0063) | length | session | status | context[8] | options
//   负载：item count(2) + [item type(0x000C) | item length | identity item]
//   identity：协议版本(2) | sockaddr(16) | vendor(2) | deviceType(2) |
//             productCode(2) | revision(2) | status(2) | serial(4) |
//             productName(len+bytes) | state(1)
// 所有多字节字段为小端（socket 地址中的端口为网络序）。
// =============================================================================
struct EipIdentity {
    bool valid = false;
    QString productName;   // 设备型号/产品名
    quint16 vendorId = 0;
    quint16 deviceType = 0;
    quint16 productCode = 0;
    quint8 revisionMajor = 0;
    quint8 revisionMinor = 0;
    quint32 serial = 0;
    QString address;       // 设备自报 IP（点分十进制）
};

// ListIdentity 请求（24 字节封装头，length=0）。
QByteArray buildListIdentityRequest();

// 解析 ListIdentity 应答；valid=false 表示不是有效应答。
bool parseListIdentityReply(const QByteArray& reply, EipIdentity* identity);

} // namespace aegis::protocol
