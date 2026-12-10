#pragma once // 头文件保护

#include <QByteArray>
#include <QString>
#include <QVector>

#include <cstdint>

namespace aegis::protocol::secs2 {

// =============================================================================
// SECS-II 数据项（SEMI E5）
//
// 报文结构固定为：格式字节 + 长度字节数 + 长度 + 数据。
// 格式字节高 6 位是格式码，低 2 位表示长度字段占几个字节：
//   长度 < 256       → 1 字节
//   长度 < 65536     → 2 字节（低 2 位记 1）
//   仅列表允许 3 字节（低 2 位记 2）
//
// 本实现覆盖工控采集常用的类型：L / A / B / BOOLEAN / I1..I8 / U1..U4 / F4 / F8。
// 数字类型统一存进 ints（有符号/无符号）或 reals（浮点），编码时按 format 还原。
// =============================================================================
enum class Format : quint8 {
    List = 0x00,
    Binary = 0x20,
    Boolean = 0x24,
    Ascii = 0x40,
    Jis8 = 0x44,
    I8 = 0x60,
    I1 = 0x64,
    I2 = 0x68,
    I4 = 0x70,
    F8 = 0x80,
    F4 = 0x90,
    U8 = 0xA0,
    U1 = 0xA4,
    U2 = 0xA8,
    U4 = 0xB0,
};

struct Item {
    Format format = Format::List;
    QVector<Item> children; // List
    QByteArray bytes;       // Ascii / Binary / Jis8
    QVector<qint64> ints;   // I1..I8 / U1..U8 / Boolean
    QVector<double> reals;  // F4 / F8

    static Item list();
    static Item list(const QVector<Item>& items);
    static Item ascii(const QString& text);
    static Item binary(const QByteArray& data);
    static Item u1(int value);
    static Item u2(int value);
    static Item u4(quint32 value);
    static Item u8(quint64 value);
    static Item i1(int value);
    static Item i2(int value);
    static Item i4(qint32 value);
    static Item f4(double value);
    static Item f8(double value);
    static Item boolean(bool value);

    bool isList() const { return format == Format::List; }
    bool isNumeric() const;
    // 取第一个数值（列表取第一个数值元素），失败返回 false。
    bool firstNumber(double* out) const;
    // 文本视图：A 直接返回，数字返回十进制文本，列表返回空。
    QString text() const;
};

// 编码一个数据项（含格式字节与长度）。
QByteArray encode(const Item& item);

// 从 buffer[offset] 起解码一个数据项；成功时 offset 前进到下一项起点。
bool decode(const QByteArray& buffer, int& offset, Item& out, QString* error = nullptr);

} // namespace aegis::protocol::secs2
