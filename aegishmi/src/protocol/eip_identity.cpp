#include "protocol/eip_identity.h"

#include <QtEndian>

namespace aegis::protocol {

namespace {
constexpr quint16 kListIdentityCommand = 0x0063;
constexpr quint16 kIdentityItemType = 0x000C;

quint16 readU16(const QByteArray& data, int offset)
{
    if (offset < 0 || offset + 2 > data.size())
        return 0;
    return qFromLittleEndian<quint16>(
        reinterpret_cast<const uchar*>(data.constData() + offset));
}

quint32 readU32(const QByteArray& data, int offset)
{
    if (offset < 0 || offset + 4 > data.size())
        return 0;
    return qFromLittleEndian<quint32>(
        reinterpret_cast<const uchar*>(data.constData() + offset));
}
} // namespace

QByteArray buildListIdentityRequest()
{
    QByteArray request(24, '\0');
    request[0] = static_cast<char>(kListIdentityCommand & 0xFF);
    request[1] = static_cast<char>((kListIdentityCommand >> 8) & 0xFF);
    // length / session / status / options 均为 0；context 填 1..8 便于排查。
    for (int i = 0; i < 8; ++i)
        request[12 + i] = static_cast<char>(i + 1);
    return request;
}

bool parseListIdentityReply(const QByteArray& reply, EipIdentity* identity)
{
    if (identity == nullptr)
        return false;
    *identity = EipIdentity{};

    if (reply.size() < 26) // 24 字节封装头 + 至少 item count
        return false;
    if (readU16(reply, 0) != kListIdentityCommand)
        return false;
    const int commandLength = readU16(reply, 2);
    if (commandLength <= 0 || 24 + commandLength > reply.size())
        return false;

    const int itemCount = readU16(reply, 24);
    int offset = 26;
    for (int item = 0; item < itemCount && offset + 4 <= reply.size(); ++item) {
        const quint16 type = readU16(reply, offset);
        const quint16 length = readU16(reply, offset + 2);
        const int dataOffset = offset + 4;
        if (dataOffset + length > reply.size())
            return false;

        if (type == kIdentityItemType) {
            // identity item 最少 34 字节（不含产品名）。
            if (length < 34)
                return false;
            identity->vendorId = readU16(reply, dataOffset + 18);
            identity->deviceType = readU16(reply, dataOffset + 20);
            identity->productCode = readU16(reply, dataOffset + 22);
            identity->revisionMajor = static_cast<quint8>(reply.at(dataOffset + 24));
            identity->revisionMinor = static_cast<quint8>(reply.at(dataOffset + 25));
            identity->serial = readU32(reply, dataOffset + 28);

            // sockaddr 里的 IP 是网络序 4 字节（offset 2 为 family，6 起为地址）。
            const auto* address = reinterpret_cast<const uchar*>(
                reply.constData() + dataOffset + 6);
            identity->address = QStringLiteral("%1.%2.%3.%4")
                                    .arg(address[0])
                                    .arg(address[1])
                                    .arg(address[2])
                                    .arg(address[3]);

            const int nameOffset = dataOffset + 32;
            const int nameLength = static_cast<quint8>(reply.at(nameOffset));
            if (nameOffset + 1 + nameLength > dataOffset + length)
                return false;
            identity->productName =
                QString::fromLatin1(reply.constData() + nameOffset + 1, nameLength);
            identity->valid = true;
            return true;
        }
        offset = dataOffset + length;
    }
    return false;
}

} // namespace aegis::protocol
