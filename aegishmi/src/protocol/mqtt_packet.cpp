#include "protocol/mqtt_packet.h"

#include <QVector>

namespace aegis::protocol::mqtt {
namespace {

void appendString(QByteArray& out, const QString& text)
{
    const QByteArray utf8 = text.toUtf8();
    const int length = qMin(utf8.size(), 65535);
    out.append(static_cast<char>((length >> 8) & 0xFF));
    out.append(static_cast<char>(length & 0xFF));
    out.append(utf8.constData(), length);
}

QByteArray withFixedHeader(quint8 firstByte, const QByteArray& body)
{
    QByteArray packet;
    packet.reserve(body.size() + 5);
    packet.append(static_cast<char>(firstByte));
    appendRemainingLength(packet, body.size());
    packet.append(body);
    return packet;
}

} // namespace

void appendRemainingLength(QByteArray& out, int length)
{
    if (length < 0)
        length = 0;
    do {
        quint8 byte = static_cast<quint8>(length % 128);
        length /= 128;
        if (length > 0)
            byte |= 0x80;
        out.append(static_cast<char>(byte));
    } while (length > 0);
}

bool decodeRemainingLength(const QByteArray& data, int offset,
                           int& length, int& bytesUsed)
{
    length = 0;
    bytesUsed = 0;
    int multiplier = 1;
    for (int i = 0; i < 4; ++i) {
        if (offset + i >= data.size())
            return false;
        const quint8 byte = static_cast<quint8>(data.at(offset + i));
        length += static_cast<int>(byte & 0x7F) * multiplier;
        multiplier *= 128;
        if ((byte & 0x80) == 0) {
            bytesUsed = i + 1;
            return true;
        }
    }
    return false;
}

bool takeFrame(QByteArray& buffer, Frame& frame)
{
    if (buffer.size() < 2)
        return false;

    int remaining = 0;
    int lengthBytes = 0;
    if (!decodeRemainingLength(buffer, 1, remaining, lengthBytes))
        return false;

    const int headerBytes = 1 + lengthBytes;
    // 防御恶意/异常长度字段：单帧上限 16MB，超限直接丢弃缓冲，避免内存耗尽。
    constexpr int kMaxFrameBytes = 16 * 1024 * 1024;
    if (remaining < 0 || remaining > kMaxFrameBytes) {
        buffer.clear();
        return false;
    }
    if (buffer.size() < headerBytes + remaining)
        return false;

    const quint8 firstByte = static_cast<quint8>(buffer.at(0));
    frame.type = static_cast<quint8>(firstByte >> 4);
    frame.flags = static_cast<quint8>(firstByte & 0x0F);
    frame.payload = buffer.mid(headerBytes, remaining);
    buffer.remove(0, headerBytes + remaining);
    return true;
}

QByteArray encodeConnect(const QString& clientId, const QString& user,
                         const QString& password, int keepAliveSec,
                         bool cleanSession)
{
    QByteArray body;
    appendString(body, QStringLiteral("MQTT"));
    body.append(static_cast<char>(4)); // 协议级别 3.1.1

    quint8 flags = cleanSession ? 0x02 : 0x00;
    if (!user.isEmpty())
        flags |= 0x80;
    if (!password.isEmpty())
        flags |= 0x40;
    body.append(static_cast<char>(flags));

    const int keepAlive = qBound(0, keepAliveSec, 65535);
    body.append(static_cast<char>((keepAlive >> 8) & 0xFF));
    body.append(static_cast<char>(keepAlive & 0xFF));

    appendString(body, clientId);
    if (!user.isEmpty())
        appendString(body, user);
    if (!password.isEmpty())
        appendString(body, password);

    return withFixedHeader(static_cast<quint8>(Connect << 4), body);
}

QByteArray encodeSubscribe(quint16 packetId, const QStringList& topics, int qos)
{
    QByteArray body;
    body.append(static_cast<char>((packetId >> 8) & 0xFF));
    body.append(static_cast<char>(packetId & 0xFF));
    const int granted = qBound(0, qos, 1);
    for (const QString& topic : topics) {
        appendString(body, topic);
        body.append(static_cast<char>(granted));
    }
    return withFixedHeader(0x82, body);
}

QByteArray encodePublish(const PublishMessage& message)
{
    QByteArray body;
    appendString(body, message.topic);
    if (message.qos > 0) {
        body.append(static_cast<char>((message.packetId >> 8) & 0xFF));
        body.append(static_cast<char>(message.packetId & 0xFF));
    }
    body.append(message.payload);

    quint8 first = static_cast<quint8>(Publish << 4);
    if (message.dup)
        first |= 0x08;
    first |= static_cast<quint8>((qBound(0, message.qos, 1) & 0x03) << 1);
    if (message.retain)
        first |= 0x01;
    return withFixedHeader(first, body);
}

QByteArray encodePubAck(quint16 packetId)
{
    QByteArray body;
    body.append(static_cast<char>((packetId >> 8) & 0xFF));
    body.append(static_cast<char>(packetId & 0xFF));
    return withFixedHeader(static_cast<quint8>(PubAck << 4), body);
}

QByteArray encodePingReq()
{
    return QByteArray::fromHex("c000");
}

QByteArray encodeDisconnect()
{
    return QByteArray::fromHex("e000");
}

bool parseConnAck(const QByteArray& payload, quint8& returnCode)
{
    if (payload.size() < 2)
        return false;
    returnCode = static_cast<quint8>(payload.at(1));
    return true;
}

bool parsePublish(quint8 flags, const QByteArray& payload, PublishMessage& message)
{
    if (payload.size() < 2)
        return false;

    const int topicLength = (static_cast<quint8>(payload.at(0)) << 8)
        | static_cast<quint8>(payload.at(1));
    if (topicLength <= 0 || payload.size() < 2 + topicLength)
        return false;

    message.topic = QString::fromUtf8(payload.constData() + 2, topicLength);
    int offset = 2 + topicLength;
    message.qos = (flags >> 1) & 0x03;
    message.retain = (flags & 0x01) != 0;
    message.dup = (flags & 0x08) != 0;
    message.packetId = 0;
    if (message.qos > 0) {
        if (payload.size() < offset + 2)
            return false;
        message.packetId = static_cast<quint16>(
            (static_cast<quint8>(payload.at(offset)) << 8)
            | static_cast<quint8>(payload.at(offset + 1)));
        offset += 2;
    }
    message.payload = payload.mid(offset);
    return true;
}

bool parseSubAck(const QByteArray& payload, quint16& packetId,
                 QVector<quint8>& grantedQos)
{
    if (payload.size() < 2)
        return false;
    packetId = static_cast<quint16>(
        (static_cast<quint8>(payload.at(0)) << 8)
        | static_cast<quint8>(payload.at(1)));
    grantedQos.clear();
    for (int i = 2; i < payload.size(); ++i)
        grantedQos.append(static_cast<quint8>(payload.at(i)));
    return true;
}

bool topicMatches(const QString& filter, const QString& topic)
{
    if (filter == topic)
        return true;

    const QStringList filterLevels = filter.split(QLatin1Char('/'));
    const QStringList topicLevels = topic.split(QLatin1Char('/'));

    int index = 0;
    for (; index < filterLevels.size(); ++index) {
        const QString& level = filterLevels.at(index);
        if (level == QLatin1String("#"))
            return true;
        if (index >= topicLevels.size())
            return false;
        if (level != QLatin1String("+") && level != topicLevels.at(index))
            return false;
    }
    return index == topicLevels.size();
}

} // namespace aegis::protocol::mqtt
