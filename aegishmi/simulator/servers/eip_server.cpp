#include "servers/eip_server.h"

#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>

#include <cstring>

namespace aegis::sim {

using namespace aegis::protocol::eip;

namespace {

quint16 readU16Le(const QByteArray& data, int offset)
{
    return static_cast<quint16>(
        static_cast<quint8>(data.at(offset))
        | (static_cast<quint8>(data.at(offset + 1)) << 8));
}

quint32 readU32Le(const QByteArray& data, int offset)
{
    return static_cast<quint32>(static_cast<quint8>(data.at(offset)))
        | (static_cast<quint32>(static_cast<quint8>(data.at(offset + 1))) << 8)
        | (static_cast<quint32>(static_cast<quint8>(data.at(offset + 2))) << 16)
        | (static_cast<quint32>(static_cast<quint8>(data.at(offset + 3))) << 24);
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

void appendU16Be(QByteArray& out, quint16 value)
{
    out.append(static_cast<char>((value >> 8) & 0xFF));
    out.append(static_cast<char>(value & 0xFF));
}

QString tagFromCipPath(const QByteArray& path)
{
    if (path.size() < 3 || static_cast<quint8>(path.at(0)) != 0x91)
        return {};
    const int length = static_cast<quint8>(path.at(1));
    if (2 + length > path.size())
        return {};
    return QString::fromUtf8(path.constData() + 2, length);
}

QByteArray buildCipReply(quint8 service, quint8 status, const QByteArray& data)
{
    QByteArray cip;
    cip.append(static_cast<char>(service | 0x80));
    cip.append(static_cast<char>(status));
    cip.append('\0'); // additional status size
    cip.append(data);
    return cip;
}

} // namespace

EipServer::EipServer(QObject* parent)
    : QObject(parent)
{
    tcpServer_ = new QTcpServer(this);
    udpSocket_ = new QUdpSocket(this);
    timer_ = new QTimer(this);

    connect(tcpServer_, &QTcpServer::newConnection, this, &EipServer::onNewConnection);
    connect(udpSocket_, &QUdpSocket::readyRead, this, &EipServer::onUdpReadyRead);
    connect(timer_, &QTimer::timeout, this, &EipServer::onTick);

    for (int i = 0; i < 32; ++i) {
        Tag tag;
        tag.type = TypeReal;
        tags_.insert(QStringLiteral("CH%1").arg(i), tag);
        tags_.insert(QStringLiteral("Aegis.Measure[%1]").arg(i), tag);
    }

    Tag vout;
    vout.type = TypeReal;
    tags_.insert(QStringLiteral("Aegis.Vout"), vout);
    Tag iout;
    iout.type = TypeReal;
    tags_.insert(QStringLiteral("Aegis.Iout"), iout);

    Tag reset;
    reset.type = TypeBool;
    tags_.insert(QStringLiteral("Aegis.Reset"), reset);

    Tag version;
    version.type = TypeString;
    version.text = QStringLiteral("AegisSim,EIP,1.0");
    tags_.insert(QStringLiteral("Aegis.Version"), version);
}

EipServer::~EipServer()
{
    stop();
}

bool EipServer::listen(quint16 port)
{
    const bool tcpOk = tcpServer_->listen(QHostAddress::Any, port);
    if (!tcpOk)
        return false;

    udpSocket_->bind(QHostAddress::Any, tcpServer_->serverPort());
    onTick(); // 先把 CH0/CH1 同步成当前模拟量，首个轮询就能读到有效值
    timer_->start(100);
    return true;
}

quint16 EipServer::port() const
{
    return tcpServer_->serverPort();
}

void EipServer::setIdentity(quint32 serial, const QString& productName)
{
    serial_ = serial;
    productName_ = productName;
    tags_[QStringLiteral("Aegis.Version")].text =
        QStringLiteral("AegisSim,EIP,%1").arg(serial);
}

void EipServer::stop()
{
    timer_->stop();
    const auto sockets = buffers_.keys();
    for (QTcpSocket* socket : sockets) {
        socket->abort();
        socket->deleteLater();
    }
    buffers_.clear();
    tcpServer_->close();
    udpSocket_->close();
}

void EipServer::onNewConnection()
{
    while (QTcpSocket* socket = tcpServer_->nextPendingConnection()) {
        buffers_.insert(socket, QByteArray());
        connect(socket, &QTcpSocket::readyRead, this,
                [this, socket] { onReadyRead(socket); });
        connect(socket, &QTcpSocket::disconnected, this,
                [this, socket] { onClientDisconnected(socket); });
    }
}

void EipServer::onReadyRead(QTcpSocket* socket)
{
    const auto it = buffers_.find(socket);
    if (it == buffers_.end())
        return;

    QByteArray data = it.value();
    data.append(socket->readAll());

    Header header;
    QByteArray body;
    while (takePacket(data, header, body)) {
        handlePacket(socket, header, body);
        // UnRegisterSession 会断开连接并从表里移除，后续不能再碰 it。
        if (!buffers_.contains(socket))
            return;
    }

    const auto current = buffers_.find(socket);
    if (current != buffers_.end()) {
        current.value() = data;
        if (current.value().size() > 1024 * 1024)
            current.value().clear();
    }
}

void EipServer::onClientDisconnected(QTcpSocket* socket)
{
    buffers_.remove(socket);
    socket->deleteLater();
}

void EipServer::onTick()
{
    if (model_.voutMv) {
        const double value = model_.voutMv();
        tags_[QStringLiteral("CH0")].real = value;
        tags_[QStringLiteral("Aegis.Vout")].real = value;
    }
    if (model_.ioutMa) {
        const double value = model_.ioutMa();
        tags_[QStringLiteral("CH1")].real = value;
        tags_[QStringLiteral("Aegis.Iout")].real = value;
    }
}

void EipServer::onUdpReadyRead()
{
    while (udpSocket_->hasPendingDatagrams()) {
        QByteArray request;
        request.resize(static_cast<int>(udpSocket_->pendingDatagramSize()));
        QHostAddress sender;
        quint16 senderPort = 0;
        udpSocket_->readDatagram(request.data(), request.size(), &sender, &senderPort);

        if (request.size() < 2 || readU16Le(request, 0) != ListIdentity)
            continue;

        Header header;
        header.command = ListIdentity;
        const QByteArray body = listIdentityBody();
        udpSocket_->writeDatagram(encodePacket(header, body), sender, senderPort);
    }
}

void EipServer::handlePacket(QTcpSocket* socket, const Header& header,
                             const QByteArray& body)
{
    switch (header.command) {
    case RegisterSession: {
        Header reply;
        reply.command = RegisterSession;
        reply.session = 0x12345678;
        std::memcpy(reply.context, header.context, 8);
        sendPacket(socket, reply, registerSessionBody());
        break;
    }
    case UnRegisterSession:
        socket->disconnectFromHost();
        break;
    case SendRRData: {
        const QByteArray cip = unconnectedDataFromCpf(body);
        const QByteArray cipReply = handleCip(cip);

        Header reply;
        reply.command = SendRRData;
        reply.session = header.session;
        std::memcpy(reply.context, header.context, 8);
        sendPacket(socket, reply, encodeSendRRData(cipReply));
        break;
    }
    default:
        break;
    }
}

void EipServer::sendPacket(QTcpSocket* socket, const Header& request,
                           const QByteArray& body)
{
    Header reply = request;
    reply.status = 0;
    reply.options = 0;
    if (socket != nullptr && socket->state() == QAbstractSocket::ConnectedState)
        socket->write(encodePacket(reply, body));
}

QByteArray EipServer::handleCip(const QByteArray& cip)
{
    if (cip.size() < 2)
        return buildCipReply(0, 0x13, {}); // 数据不足

    const quint8 service = static_cast<quint8>(cip.at(0));
    const int pathWords = static_cast<quint8>(cip.at(1));
    const int pathBytes = pathWords * 2;
    if (2 + pathBytes > cip.size())
        return buildCipReply(service, 0x13, {});

    const QByteArray path = cip.mid(2, pathBytes);
    const QString tagName = tagFromCipPath(path);
    int offset = 2 + pathBytes;

    if (service == 0x4C) { // Read Tag
        if (offset + 2 > cip.size())
            return buildCipReply(service, 0x13, {});
        const quint16 elements = readU16Le(cip, offset);
        return readTagReply(tagName, elements);
    }

    if (service == 0x4D) { // Write Tag
        if (offset + 4 > cip.size())
            return buildCipReply(service, 0x13, {});
        const quint16 type = readU16Le(cip, offset);
        const quint16 elements = readU16Le(cip, offset + 2);
        offset += 4;
        return writeTagReply(tagName, type, elements, cip.mid(offset));
    }

    return buildCipReply(service, 0x08, {}); // 服务不支持
}

QByteArray EipServer::readTagReply(const QString& tagName, quint16 elements)
{
    const auto it = tags_.constFind(tagName);
    if (it == tags_.constEnd())
        return buildCipReply(0x4C, 0x05, {}); // 路径目标不存在

    const Tag& tag = it.value();
    QByteArray data;
    appendU16Le(data, tag.type);
    appendU16Le(data, elements);

    switch (tag.type) {
    case TypeReal: {
        for (int i = 0; i < elements; ++i) {
            const float value = static_cast<float>(tag.real);
            data.append(reinterpret_cast<const char*>(&value), 4);
        }
        break;
    }
    case TypeDint: {
        for (int i = 0; i < elements; ++i)
            appendU32Le(data, static_cast<quint32>(tag.dint));
        break;
    }
    case TypeInt: {
        for (int i = 0; i < elements; ++i)
            appendU16Le(data, static_cast<quint16>(tag.dint));
        break;
    }
    case TypeBool: {
        for (int i = 0; i < elements; ++i)
            data.append(static_cast<char>(tag.boolean ? 1 : 0));
        break;
    }
    case TypeString: {
        const QByteArray utf8 = tag.text.toUtf8();
        appendU32Le(data, static_cast<quint32>(utf8.size()));
        data.append(utf8);
        break;
    }
    default:
        return buildCipReply(0x4C, 0x10, {});
    }

    return buildCipReply(0x4C, 0, data);
}

QByteArray EipServer::writeTagReply(const QString& tagName, quint16 type,
                                    quint16 elements, const QByteArray& data)
{
    auto it = tags_.find(tagName);
    if (it == tags_.end())
        return buildCipReply(0x4D, 0x05, {});

    Tag& tag = it.value();
    if (elements > 0) {
        switch (type) {
        case TypeReal: {
            if (data.size() >= 4) {
                float value = 0.0F;
                std::memcpy(&value, data.constData(), 4);
                tag.real = static_cast<double>(value);
                tag.type = TypeReal;
            }
            break;
        }
        case TypeDint: {
            if (data.size() >= 4) {
                qint32 value = 0;
                std::memcpy(&value, data.constData(), 4);
                tag.dint = value;
                tag.type = TypeDint;
            }
            break;
        }
        case TypeBool: {
            if (!data.isEmpty()) {
                tag.boolean = (data.at(0) != 0);
                tag.type = TypeBool;
            }
            break;
        }
        case TypeString: {
            if (data.size() >= 4) {
                const quint32 length = readU32Le(data, 0);
                if (4 + static_cast<int>(length) <= data.size())
                    tag.text = QString::fromUtf8(data.constData() + 4,
                                                 static_cast<int>(length));
            }
            break;
        }
        default:
            return buildCipReply(0x4D, 0x10, {});
        }
    }

    QByteArray reply;
    appendU16Le(reply, type);
    appendU16Le(reply, elements);

    // 把适配器标签的写入同步到模拟量，onTick 会再把它广播到其它服务端。
    if (tagName == QLatin1String("Aegis.Vout") && model_.setVoutMv)
        model_.setVoutMv(tag.real);
    else if (tagName == QLatin1String("Aegis.Iout") && model_.setIoutMa)
        model_.setIoutMa(tag.real);
    else if (tagName == QLatin1String("Aegis.Reset") && tag.boolean) {
        if (model_.setVoutMv)
            model_.setVoutMv(0.0);
        if (model_.setIoutMa)
            model_.setIoutMa(0.0);
    }

    return buildCipReply(0x4D, 0, reply);
}

QByteArray EipServer::listIdentityBody() const
{
    QByteArray identity;
    appendU16Le(identity, 1); // 封装协议版本

    // Socket Address（网络字节序）：sin_family, sin_port, sin_addr, zero。
    appendU16Be(identity, 2);
    appendU16Be(identity, tcpServer_->serverPort());
    identity.append(QByteArray::fromHex("7f000001"));
    identity.append(QByteArray(8, '\0'));

    appendU16Le(identity, 1);      // vendor id
    appendU16Le(identity, 12);     // device type
    appendU16Le(identity, 1);      // product code
    appendU16Le(identity, 0x0100); // revision 1.0
    appendU16Le(identity, 0);      // status
    appendU32Le(identity, serial_); // serial

    QByteArray product = productName_.toUtf8();
    product.resize(32);
    identity.append(product);
    identity.append('\0'); // state

    QByteArray body;
    appendU16Le(body, 1);      // item count
    appendU16Le(body, 0x000C); // Identity item
    appendU16Le(body, static_cast<quint16>(identity.size()));
    body.append(identity);
    return body;
}

} // namespace aegis::sim
