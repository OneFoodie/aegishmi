#include "protocol/hsms.h"

namespace aegis::protocol::hsms {
namespace {

constexpr int kHeaderSize = 10;
constexpr quint32 kMaxMessageSize = 4 * 1024 * 1024; // 防御异常长度字段

void appendU16(QByteArray& out, quint16 value)
{
    out.append(static_cast<char>((value >> 8) & 0xFF));
    out.append(static_cast<char>(value & 0xFF));
}

void appendU32(QByteArray& out, quint32 value)
{
    appendU16(out, static_cast<quint16>((value >> 16) & 0xFFFF));
    appendU16(out, static_cast<quint16>(value & 0xFFFF));
}

quint16 readU16(const QByteArray& buffer, int offset)
{
    return static_cast<quint16>((static_cast<quint8>(buffer.at(offset)) << 8)
                                | static_cast<quint8>(buffer.at(offset + 1)));
}

quint32 readU32(const QByteArray& buffer, int offset)
{
    return (static_cast<quint32>(readU16(buffer, offset)) << 16)
           | readU16(buffer, offset + 2);
}

} // namespace

Message Message::data(quint16 session, quint8 stream, quint8 function, bool wBit,
                      quint32 systemBytes, const QByteArray& body)
{
    Message message;
    message.sessionId = session;
    message.stream = stream;
    message.function = function;
    message.wBit = wBit;
    message.systemBytes = systemBytes;
    message.body = body;
    return message;
}

Message Message::control(quint16 session, SType type, quint32 systemBytes,
                         const QByteArray& body)
{
    Message message;
    message.sessionId = session;
    message.sType = static_cast<quint8>(type);
    message.systemBytes = systemBytes;
    message.body = body;
    return message;
}

QByteArray encode(const Message& message)
{
    QByteArray out;
    appendU32(out, static_cast<quint32>(kHeaderSize + message.body.size()));
    appendU16(out, message.sessionId);
    const quint8 byte2 = message.isControl()
                             ? 0
                             : static_cast<quint8>((message.wBit ? 0x80 : 0x00)
                                                   | (message.stream & 0x7F));
    const quint8 byte3 = message.isControl() ? 0 : message.function;
    out.append(static_cast<char>(byte2));
    out.append(static_cast<char>(byte3));
    out.append(static_cast<char>(0)); // PType = 0（SECS-II）
    out.append(static_cast<char>(message.sType));
    appendU32(out, message.systemBytes);
    out.append(message.body);
    return out;
}

bool decode(const QByteArray& buffer, int& offset, Message& out, QString* error)
{
    const auto fail = [error](const QString& text) {
        if (error != nullptr)
            *error = text;
        return false;
    };

    if (offset < 0 || offset + 4 > buffer.size())
        return fail(QStringLiteral("HSMS 长度字段不完整"));

    const quint32 length = readU32(buffer, offset);
    if (length < static_cast<quint32>(kHeaderSize))
        return fail(QStringLiteral("HSMS 长度字段非法：%1").arg(length));
    if (length > kMaxMessageSize)
        return fail(QStringLiteral("HSMS 报文过大：%1").arg(length));
    if (offset + 4 + static_cast<int>(length) > buffer.size())
        return fail(QStringLiteral("HSMS 报文不完整，等待后续字节"));

    const int header = offset + 4;
    out = Message();
    out.sessionId = readU16(buffer, header);
    const quint8 byte2 = static_cast<quint8>(buffer.at(header + 2));
    out.stream = static_cast<quint8>(byte2 & 0x7F);
    out.wBit = (byte2 & 0x80) != 0;
    out.function = static_cast<quint8>(buffer.at(header + 3));
    out.sType = static_cast<quint8>(buffer.at(header + 5));
    out.systemBytes = readU32(buffer, header + 6);
    const int bodySize = static_cast<int>(length) - kHeaderSize;
    out.body = buffer.mid(header + kHeaderSize, bodySize);
    offset = header + static_cast<int>(length);
    return true;
}

} // namespace aegis::protocol::hsms
