#ifndef AEGIS_PROTOCOL_MQTT_PACKET_H
#define AEGIS_PROTOCOL_MQTT_PACKET_H

#include <QByteArray>
#include <QString>
#include <QStringList>
#include <QVector>

namespace aegis::protocol::mqtt {

// MQTT 3.1.1 控制报文类型（固定头高 4 位）。
enum PacketType : quint8 {
    Connect = 1,
    ConnAck = 2,
    Publish = 3,
    PubAck = 4,
    Subscribe = 8,
    SubAck = 9,
    PingReq = 12,
    PingResp = 13,
    Disconnect = 14,
};

// 一个已从字节流中切出的完整报文。
struct Frame {
    quint8 type = 0;      // PacketType
    quint8 flags = 0;     // 固定头低 4 位
    QByteArray payload;   // 可变头 + 消息体
};

struct PublishMessage {
    QString topic;
    QByteArray payload;
    int qos = 0;
    bool retain = false;
    bool dup = false;
    quint16 packetId = 0;
};

// 把 Remaining Length 追加到 out（1~4 字节变长整数）。
void appendRemainingLength(QByteArray& out, int length);
// 解析 Remaining Length；数据不足时返回 false。
bool decodeRemainingLength(const QByteArray& data, int offset,
                           int& length, int& bytesUsed);

// 从缓冲区头部取出一个完整报文；不足一帧时返回 false 且不修改 buffer。
bool takeFrame(QByteArray& buffer, Frame& frame);

QByteArray encodeConnect(const QString& clientId, const QString& user,
                         const QString& password, int keepAliveSec,
                         bool cleanSession = true);
QByteArray encodeSubscribe(quint16 packetId, const QStringList& topics,
                           int qos = 0);
QByteArray encodePublish(const PublishMessage& message);
QByteArray encodePubAck(quint16 packetId);
QByteArray encodePingReq();
QByteArray encodeDisconnect();

bool parseConnAck(const QByteArray& payload, quint8& returnCode);
bool parsePublish(quint8 flags, const QByteArray& payload, PublishMessage& message);
bool parseSubAck(const QByteArray& payload, quint16& packetId,
                 QVector<quint8>& grantedQos);

// MQTT 通配符匹配：+ 匹配一层，# 匹配剩余所有层。
bool topicMatches(const QString& filter, const QString& topic);

} // namespace aegis::protocol::mqtt

#endif // AEGIS_PROTOCOL_MQTT_PACKET_H
