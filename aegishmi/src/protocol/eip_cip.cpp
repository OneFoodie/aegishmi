#include "protocol/eip_cip.h"

#include <cstring>

namespace aegis::protocol::eip {
namespace {

quint32 readU32(const QByteArray& data, int offset)
{
    const quint8 b0 = static_cast<quint8>(data.at(offset));
    const quint8 b1 = static_cast<quint8>(data.at(offset + 1));
    const quint8 b2 = static_cast<quint8>(data.at(offset + 2));
    const quint8 b3 = static_cast<quint8>(data.at(offset + 3));
    return static_cast<quint32>(b0) | (static_cast<quint32>(b1) << 8)
        | (static_cast<quint32>(b2) << 16) | (static_cast<quint32>(b3) << 24);
}

quint16 readU16Le(const QByteArray& data, int offset)
{
    return static_cast<quint16>(
        static_cast<quint8>(data.at(offset))
        | (static_cast<quint8>(data.at(offset + 1)) << 8));
}

void appendU16Le(QByteArray& out, quint16 value)
{
    out.append(static_cast<char>(value & 0xFF));
    out.append(static_cast<char>((value >> 8) & 0xFF));
}

void appendU32Le(QByteArray& out, quint32 value)
{
    out.append(static_cast<char>(value & 0xFF));
    out.append(static_cast<char>((value >> 8) & 0xFF));
    out.append(static_cast<char>((value >> 16) & 0xFF));
    out.append(static_cast<char>((value >> 24) & 0xFF));
}

} // namespace

QByteArray encodePacket(const Header& header, const QByteArray& body)
{
    QByteArray packet;
    packet.reserve(24 + body.size());
    appendU16Le(packet, header.command);
    appendU16Le(packet, static_cast<quint16>(body.size()));
    appendU32Le(packet, header.session);
    appendU32Le(packet, header.status);
    packet.append(reinterpret_cast<const char*>(header.context), 8);
    appendU32Le(packet, header.options);
    packet.append(body);
    return packet;
}

bool takePacket(QByteArray& buffer, Header& header, QByteArray& body)
{
    if (buffer.size() < 24)
        return false;

    const quint16 length = readU16Le(buffer, 2);
    if (buffer.size() < 24 + length)
        return false;

    header.command = readU16Le(buffer, 0);
    header.session = readU32(buffer, 4);
    header.status = readU32(buffer, 8);
    std::memcpy(header.context, buffer.constData() + 12, 8);
    header.options = readU32(buffer, 20);
    body = buffer.mid(24, length);
    buffer.remove(0, 24 + length);
    return true;
}

QByteArray registerSessionBody()
{
    QByteArray body;
    appendU16Le(body, 1); // 协议版本
    appendU16Le(body, 0); // 选项
    return body;
}

QByteArray symbolPath(const QString& tag)
{
    const QByteArray utf8 = tag.toUtf8();
    QByteArray path;
    path.append(static_cast<char>(0x91));
    path.append(static_cast<char>(utf8.size()));
    path.append(utf8);
    if ((utf8.size() & 1) != 0)
        path.append('\0');
    return path;
}

QByteArray encodeReadTag(const QString& tag, quint16 elements)
{
    const QByteArray path = symbolPath(tag);
    QByteArray cip;
    cip.append(static_cast<char>(0x4C));
    cip.append(static_cast<char>(path.size() / 2)); // 路径长度以字为单位
    cip.append(path);
    appendU16Le(cip, elements);
    return cip;
}

QByteArray encodeWriteTag(const QString& tag, quint16 typeCode,
                          const QByteArray& data, quint16 elements)
{
    const QByteArray path = symbolPath(tag);
    QByteArray cip;
    cip.append(static_cast<char>(0x4D));
    cip.append(static_cast<char>(path.size() / 2));
    cip.append(path);
    appendU16Le(cip, typeCode);
    appendU16Le(cip, elements);
    cip.append(data);
    return cip;
}

bool parseCipReply(const QByteArray& data, CipReply& reply)
{
    reply = CipReply{};
    if (data.size() < 4)
        return false;

    reply.status = static_cast<quint8>(data.at(1));
    reply.ok = (reply.status == 0);
    const int additionalSize = static_cast<quint8>(data.at(2));
    int offset = 3 + additionalSize;
    if (offset > data.size())
        return false;

    if (!reply.ok)
        return true;
    if (offset + 4 > data.size())
        return false;

    reply.typeCode = readU16Le(data, offset);
    reply.elements = readU16Le(data, offset + 2);
    offset += 4;

    // Write Tag 应答只有类型与元素个数，没有数据区。
    if (offset == data.size())
        return true;

    if (reply.typeCode == TypeString) {
        if (offset + 4 > data.size())
            return false;
        const quint32 length = readU32(data, offset);
        offset += 4;
        if (length > static_cast<quint32>(data.size() - offset))
            return false;
        reply.text = QString::fromUtf8(data.constData() + offset,
                                       static_cast<int>(length));
        return true;
    }

    reply.values.reserve(reply.elements);
    for (int i = 0; i < reply.elements; ++i) {
        switch (reply.typeCode) {
        case TypeReal: {
            if (offset + 4 > data.size())
                return false;
            float value = 0.0F;
            std::memcpy(&value, data.constData() + offset, 4);
            reply.values.append(static_cast<double>(value));
            offset += 4;
            break;
        }
        case TypeDint: {
            if (offset + 4 > data.size())
                return false;
            qint32 value = 0;
            std::memcpy(&value, data.constData() + offset, 4);
            reply.values.append(static_cast<double>(value));
            offset += 4;
            break;
        }
        case TypeInt: {
            if (offset + 2 > data.size())
                return false;
            qint16 value = 0;
            std::memcpy(&value, data.constData() + offset, 2);
            reply.values.append(static_cast<double>(value));
            offset += 2;
            break;
        }
        case TypeSint: {
            if (offset + 1 > data.size())
                return false;
            reply.values.append(static_cast<double>(
                static_cast<qint8>(data.at(offset))));
            offset += 1;
            break;
        }
        case TypeBool: {
            if (offset + 1 > data.size())
                return false;
            reply.values.append(static_cast<double>(
                static_cast<quint8>(data.at(offset)) & 0x01));
            offset += 1;
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

QByteArray encodeSendRRData(const QByteArray& cipMessage)
{
    QByteArray body;
    appendU32Le(body, 0); // interface handle
    appendU16Le(body, 0); // timeout
    appendU16Le(body, 2); // CPF item count

    appendU16Le(body, 0x0000); // Null Address
    appendU16Le(body, 0);

    appendU16Le(body, 0x00B2); // Unconnected Data
    appendU16Le(body, static_cast<quint16>(cipMessage.size()));
    body.append(cipMessage);
    return body;
}

QByteArray unconnectedDataFromCpf(const QByteArray& body)
{
    if (body.size() < 8)
        return {};

    int offset = 6; // interface handle(4) + timeout(2)
    const quint16 itemCount = readU16Le(body, offset);
    offset += 2;

    for (int i = 0; i < itemCount; ++i) {
        if (offset + 4 > body.size())
            return {};
        const quint16 typeId = readU16Le(body, offset);
        const quint16 length = readU16Le(body, offset + 2);
        offset += 4;
        if (offset + length > body.size())
            return {};
        if (typeId == 0x00B2)
            return body.mid(offset, length);
        offset += length;
    }
    return {};
}

QByteArray encodeReal(float value)
{
    QByteArray data;
    data.resize(4);
    std::memcpy(data.data(), &value, 4);
    return data;
}

QByteArray encodeDint(qint32 value)
{
    QByteArray data;
    data.resize(4);
    std::memcpy(data.data(), &value, 4);
    return data;
}

QByteArray encodeBool(bool value)
{
    QByteArray data;
    data.append(static_cast<char>(value ? 1 : 0));
    return data;
}

} // namespace aegis::protocol::eip
