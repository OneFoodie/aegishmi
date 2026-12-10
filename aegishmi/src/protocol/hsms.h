#pragma once // 头文件保护

#include <QByteArray>
#include <QString>

#include <cstdint>

namespace aegis::protocol::hsms {

// =============================================================================
// HSMS（SEMI E37）报文
//
// 线上格式（大端）：
//   [4 字节 长度 = 10 字节头 + 消息体]
//   [2 字节 SessionID] [1 字节 HeaderByte2] [1 字节 HeaderByte3]
//   [1 字节 PType=0]   [1 字节 SType]        [4 字节 SystemBytes]
//
// 数据消息：HeaderByte2 = W 位(0x80) | Stream，HeaderByte3 = Function，SType = 0。
// 控制消息：HeaderByte2/3 = 0，SType = Select.req(1) / Select.rsp(2) / ...
//
// 本文件只做编解码，不含状态机；状态机在 infra/secs_client 与模拟器里。
// =============================================================================
enum class SType : quint8 {
    SelectReq = 1,
    SelectRsp = 2,
    DeselectReq = 3,
    DeselectRsp = 4,
    LinktestReq = 5,
    LinktestRsp = 6,
    RejectReq = 7,
    SeparateReq = 9,
};

struct Message {
    quint16 sessionId = 0;
    bool wBit = false;      // 数据消息：是否要求回复
    quint8 stream = 0;      // 数据消息：Stream
    quint8 function = 0;    // 数据消息：Function
    quint8 sType = 0;       // 控制消息：SType；0 表示数据消息
    quint32 systemBytes = 0;
    QByteArray body;        // SECS-II 编码后的字节

    bool isControl() const { return sType != 0; }

    static Message data(quint16 session, quint8 stream, quint8 function, bool wBit,
                        quint32 systemBytes, const QByteArray& body = QByteArray());
    static Message control(quint16 session, SType type, quint32 systemBytes,
                           const QByteArray& body = QByteArray());
};

// 编码一条完整报文（含 4 字节长度前缀）。
QByteArray encode(const Message& message);

// 从 buffer[offset] 起解出一条报文；数据不足时返回 false 且不推进 offset
// （调用方保留缓冲，等更多字节到达）。
bool decode(const QByteArray& buffer, int& offset, Message& out, QString* error = nullptr);

} // namespace aegis::protocol::hsms
