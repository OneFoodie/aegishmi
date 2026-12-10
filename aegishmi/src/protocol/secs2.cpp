#include "protocol/secs2.h"

#include <QtGlobal>

#include <cstring>

namespace aegis::protocol::secs2 {
namespace {

int elemSize(Format format)
{
    switch (format) {
    case Format::Boolean:
    case Format::I1:
    case Format::U1:
        return 1;
    case Format::I2:
    case Format::U2:
        return 2;
    case Format::I4:
    case Format::F4:
    case Format::U4:
        return 4;
    case Format::I8:
    case Format::F8:
    case Format::U8:
        return 8;
    default:
        return 0;
    }
}

// 长度字段字节数：1 / 2 / 3（仅列表允许 3 字节）。
int lengthBytes(int length, bool list)
{
    if (length < 256)
        return 1;
    if (length < 65536)
        return 2;
    return list ? 3 : 2;
}

void appendBigEndian(QByteArray& out, quint64 value, int bytes)
{
    for (int i = bytes - 1; i >= 0; --i)
        out.append(static_cast<char>((value >> (8 * i)) & 0xFF));
}

quint64 readBigEndian(const QByteArray& buffer, int offset, int bytes)
{
    quint64 value = 0;
    for (int i = 0; i < bytes; ++i)
        value = (value << 8) | static_cast<quint8>(buffer.at(offset + i));
    return value;
}

QByteArray encodeCommon(const Item& item, int length)
{
    QByteArray out;
    const auto format = static_cast<quint8>(item.format);
    const int count = lengthBytes(length, item.isList());
    out.append(static_cast<char>(format | (count - 1)));
    appendBigEndian(out, static_cast<quint64>(length), count);
    return out;
}

} // namespace

Item Item::list()
{
    Item item;
    item.format = Format::List;
    return item;
}

Item Item::list(const QVector<Item>& items)
{
    Item item;
    item.format = Format::List;
    item.children = items;
    return item;
}

Item Item::ascii(const QString& text)
{
    Item item;
    item.format = Format::Ascii;
    item.bytes = text.toLatin1();
    return item;
}

Item Item::binary(const QByteArray& data)
{
    Item item;
    item.format = Format::Binary;
    item.bytes = data;
    return item;
}

Item Item::u1(int value)
{
    Item item;
    item.format = Format::U1;
    item.ints = {value};
    return item;
}

Item Item::u2(int value)
{
    Item item;
    item.format = Format::U2;
    item.ints = {value};
    return item;
}

Item Item::u4(quint32 value)
{
    Item item;
    item.format = Format::U4;
    item.ints = {static_cast<qint64>(value)};
    return item;
}

Item Item::u8(quint64 value)
{
    Item item;
    item.format = Format::U8;
    item.ints = {static_cast<qint64>(value)};
    return item;
}

Item Item::i1(int value)
{
    Item item;
    item.format = Format::I1;
    item.ints = {value};
    return item;
}

Item Item::i2(int value)
{
    Item item;
    item.format = Format::I2;
    item.ints = {value};
    return item;
}

Item Item::i4(qint32 value)
{
    Item item;
    item.format = Format::I4;
    item.ints = {value};
    return item;
}

Item Item::f4(double value)
{
    Item item;
    item.format = Format::F4;
    item.reals = {value};
    return item;
}

Item Item::f8(double value)
{
    Item item;
    item.format = Format::F8;
    item.reals = {value};
    return item;
}

Item Item::boolean(bool value)
{
    Item item;
    item.format = Format::Boolean;
    item.ints = {value ? 1 : 0};
    return item;
}

bool Item::isNumeric() const
{
    return format != Format::List && format != Format::Ascii && format != Format::Jis8
           && format != Format::Binary;
}

bool Item::firstNumber(double* out) const
{
    if (out == nullptr)
        return false;
    if (!reals.isEmpty()) {
        *out = reals.first();
        return true;
    }
    if (!ints.isEmpty()) {
        *out = static_cast<double>(ints.first());
        return true;
    }
    for (const Item& child : children) {
        if (child.firstNumber(out))
            return true;
    }
    return false;
}

QString Item::text() const
{
    if (format == Format::Ascii || format == Format::Jis8)
        return QString::fromLatin1(bytes);
    if (!ints.isEmpty())
        return QString::number(ints.first());
    if (!reals.isEmpty())
        return QString::number(reals.first());
    return QString();
}

QByteArray encode(const Item& item)
{
    QByteArray out;

    if (item.format == Format::List) {
        const int count = item.children.size();
        out = encodeCommon(item, count);
        for (const Item& child : item.children)
            out.append(encode(child));
        return out;
    }

    if (item.format == Format::Ascii || item.format == Format::Jis8
        || item.format == Format::Binary) {
        out = encodeCommon(item, item.bytes.size());
        out.append(item.bytes);
        return out;
    }

    const int size = elemSize(item.format);
    if (size == 0)
        return out;

    if (item.format == Format::F4 || item.format == Format::F8) {
        out = encodeCommon(item, item.reals.size() * size);
        for (double value : item.reals) {
            if (item.format == Format::F4) {
                const float single = static_cast<float>(value);
                quint32 bits = 0;
                memcpy(&bits, &single, sizeof(bits));
                appendBigEndian(out, bits, 4);
            }
            else {
                quint64 bits = 0;
                memcpy(&bits, &value, sizeof(bits));
                appendBigEndian(out, bits, 8);
            }
        }
        return out;
    }

    out = encodeCommon(item, item.ints.size() * size);
    for (qint64 value : item.ints) {
        switch (item.format) {
        case Format::Boolean:
            out.append(static_cast<char>(value != 0 ? 1 : 0));
            break;
        case Format::U1:
        case Format::U2:
        case Format::U4:
        case Format::U8:
            appendBigEndian(out, static_cast<quint64>(value), size);
            break;
        default: // 有符号：截取低 size 字节，补码表示天然正确
            appendBigEndian(out, static_cast<quint64>(value), size);
            break;
        }
    }
    return out;
}

bool decode(const QByteArray& buffer, int& offset, Item& out, QString* error)
{
    const auto fail = [error](const QString& text) {
        if (error != nullptr)
            *error = text;
        return false;
    };

    if (offset < 0 || offset + 2 > buffer.size())
        return fail(QStringLiteral("SECS-II 数据不足（格式字节/长度缺失）"));

    const quint8 formatByte = static_cast<quint8>(buffer.at(offset));
    const quint8 formatCode = formatByte & 0xFC;
    const int countBytes = (formatByte & 0x03) + 1;
    if (countBytes == 3 && formatCode != 0x00)
        return fail(QStringLiteral("SECS-II 长度字段非法：非列表项使用了 3 字节长度"));

    out = Item();
    out.format = static_cast<Format>(formatCode);

    if (offset + 1 + countBytes > buffer.size())
        return fail(QStringLiteral("SECS-II 长度字段不完整"));

    const quint64 length = readBigEndian(buffer, offset + 1, countBytes);
    int body = offset + 1 + countBytes;

    if (length > static_cast<quint64>(buffer.size() - body))
        return fail(QStringLiteral("SECS-II 数据长度超出报文范围"));

    if (out.format == Format::List) {
        for (quint64 i = 0; i < length; ++i) {
            Item child;
            if (!decode(buffer, body, child, error))
                return false;
            out.children.append(child);
        }
        offset = body;
        return true;
    }

    if (out.format == Format::Ascii || out.format == Format::Jis8
        || out.format == Format::Binary) {
        out.bytes = buffer.mid(body, static_cast<int>(length));
        offset = body + static_cast<int>(length);
        return true;
    }

    const int size = elemSize(out.format);
    if (size == 0)
        return fail(QStringLiteral("SECS-II 未知格式码：0x%1")
                        .arg(formatCode, 2, 16, QLatin1Char('0')));
    if (length % static_cast<quint64>(size) != 0)
        return fail(QStringLiteral("SECS-II 数值长度不是元素大小整数倍"));

    const int count = static_cast<int>(length / static_cast<quint64>(size));
    if ((out.format == Format::F4 || out.format == Format::F8)) {
        for (int i = 0; i < count; ++i) {
            const quint64 raw = readBigEndian(buffer, body + i * size, size);
            if (out.format == Format::F4) {
                const quint32 bits = static_cast<quint32>(raw);
                float value = 0.0F;
                memcpy(&value, &bits, 4);
                out.reals.append(value);
            }
            else {
                double value = 0.0;
                memcpy(&value, &raw, 8);
                out.reals.append(value);
            }
        }
        offset = body + count * size;
        return true;
    }

    for (int i = 0; i < count; ++i) {
        const quint64 raw = readBigEndian(buffer, body + i * size, size);
        qint64 value = 0;
        switch (out.format) {
        case Format::Boolean:
        case Format::U1:
        case Format::U2:
        case Format::U4:
        case Format::U8:
            value = static_cast<qint64>(raw);
            break;
        default: {
            // 有符号：按元素字长做符号扩展
            const int shift = 64 - size * 8;
            value = static_cast<qint64>(raw << shift) >> shift;
            break;
        }
        }
        out.ints.append(value);
    }
    offset = body + count * size;
    return true;
}

} // namespace aegis::protocol::secs2
