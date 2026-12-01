#ifndef AEGIS_PROTOCOL_EIP_CIP_H
#define AEGIS_PROTOCOL_EIP_CIP_H

#include <QByteArray>
#include <QString>
#include <QVector>

namespace aegis::protocol::eip {

// EtherNet/IP 封装层命令（小端）。
enum Command : quint16 {
    Nop = 0x0000,
    ListServices = 0x0004,
    ListIdentity = 0x0063,
    RegisterSession = 0x0065,
    UnRegisterSession = 0x0066,
    SendRRData = 0x006F,
    SendUnitData = 0x0070,
};

// CIP 数据类型。
enum DataType : quint16 {
    TypeBool = 0xC1,
    TypeSint = 0xC2,
    TypeInt = 0xC3,
    TypeDint = 0xC4,
    TypeReal = 0xCA,
    TypeString = 0xD0,
};

struct Header {
    quint16 command = 0;
    quint32 session = 0;
    quint32 status = 0;
    quint8 context[8] = {};
    quint32 options = 0;
};

// 编码一个完整封装报文（自动填长度字段）。
QByteArray encodePacket(const Header& header, const QByteArray& body);
// 从字节流头部取出一个完整封装报文；不足一帧返回 false。
bool takePacket(QByteArray& buffer, Header& header, QByteArray& body);

// 注册会话请求体：协议版本 1，选项 0。
QByteArray registerSessionBody();

// CIP 符号路径（ANSI Extended Symbol Segment 0x91）。
QByteArray symbolPath(const QString& tag);
// Read Tag(0x4C) / Write Tag(0x4D) 的 CIP 消息（不含封装头）。
QByteArray encodeReadTag(const QString& tag, quint16 elements = 1);
QByteArray encodeWriteTag(const QString& tag, quint16 typeCode,
                          const QByteArray& data, quint16 elements = 1);

struct CipReply {
    bool ok = false;
    quint8 status = 0;
    quint16 typeCode = 0;
    quint16 elements = 0;
    QVector<double> values;
    QString text;
};

// 解析 CIP 应答（跳过 additional status）。
bool parseCipReply(const QByteArray& data, CipReply& reply);

// 打包 SendRRData：Null Address + Unconnected Data。
QByteArray encodeSendRRData(const QByteArray& cipMessage);
// 从 SendRRData 请求体中取 Unconnected Data（找不到返回空）。
QByteArray unconnectedDataFromCpf(const QByteArray& body);

QByteArray encodeReal(float value);
QByteArray encodeDint(qint32 value);
QByteArray encodeBool(bool value);

} // namespace aegis::protocol::eip

#endif // AEGIS_PROTOCOL_EIP_CIP_H
