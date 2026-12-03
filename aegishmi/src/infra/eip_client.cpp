#include "infra/eip_client.h"

#include <QAbstractSocket>
#include <QDateTime>
#include <QDebug>
#include <QJsonArray>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <cstring>

namespace aegis::infra {

using namespace aegis::protocol::eip;

EipClient::EipClient(QObject* parent)
    : QObject(parent)
{
    socket_ = new QTcpSocket(this);
    pollTimer_ = new QTimer(this);

    connect(socket_, &QTcpSocket::connected, this, &EipClient::onConnected);
    connect(socket_, &QTcpSocket::disconnected, this, &EipClient::onDisconnected);
    connect(socket_, &QTcpSocket::readyRead, this, &EipClient::onReadyRead);
    connect(socket_, &QTcpSocket::errorOccurred, this,
            [this](QAbstractSocket::SocketError) {
                if (!closing_)
                    emit failed(socket_->errorString());
            });
    connect(pollTimer_, &QTimer::timeout, this, &EipClient::onPollTick);
}

EipClient::~EipClient() = default;

void EipClient::open(const QString& host, quint16 port, const QJsonObject& options)
{
    pollTimer_->stop();
    opened_ = false;
    socket_->abort();

    session_ = 0;
    pending_.clear();
    cycleValues_.clear();
    cycleRemaining_ = 0;
    buffer_.clear();
    nextTransaction_ = 1;
    closing_ = false;

    pollMs_ = std::clamp(options.value(QStringLiteral("pollMs")).toInt(100),
                         20, 5000);
    tagVout_ = options.value(QStringLiteral("tagVout"))
                   .toString(QStringLiteral("Aegis.Vout"));
    tagIout_ = options.value(QStringLiteral("tagIout"))
                   .toString(QStringLiteral("Aegis.Iout"));
    tagReset_ = options.value(QStringLiteral("tagReset"))
                    .toString(QStringLiteral("Aegis.Reset"));
    tagVersion_ = options.value(QStringLiteral("tagVersion"))
                      .toString(QStringLiteral("Aegis.Version"));

    tags_.clear();
    const QJsonArray tags = options.value(QStringLiteral("tags")).toArray();
    for (const QJsonValue& value : tags) {
        if (value.isString() && !value.toString().isEmpty())
            tags_.append(value.toString());
    }
    if (tags_.isEmpty())
        tags_ = QStringList{tagVout_, tagIout_};

    socket_->connectToHost(host, port);
}

void EipClient::close()
{
    closing_ = true;
    pollTimer_->stop();

    if (opened_ && socket_->state() == QAbstractSocket::ConnectedState) {
        Header header;
        header.command = UnRegisterSession;
        header.session = session_;
        socket_->write(encodePacket(header, QByteArray()));
    }
    socket_->abort();

    const bool wasOpen = opened_;
    opened_ = false;
    session_ = 0;
    pending_.clear();
    cycleValues_.clear();
    cycleRemaining_ = 0;
    buffer_.clear();
    if (wasOpen)
        emit closed();
    closing_ = false;
}

void EipClient::writeTag(quint16 transaction, const QString& tag,
                         int typeCode, double value)
{
    if (!opened_) {
        emit writeCompleted(transaction, false, 0xFF);
        return;
    }

    QByteArray data;
    switch (typeCode) {
    case TypeReal:
        data = encodeReal(static_cast<float>(value));
        break;
    case TypeDint:
        data = encodeDint(static_cast<qint32>(value));
        break;
    case TypeBool:
        data = encodeBool(value != 0.0);
        break;
    default:
        emit writeCompleted(transaction, false, 0x10);
        return;
    }

    pending_.insert(transaction, Pending{WriteValue, transaction, tag});
    sendCip(transaction, WriteValue,
            encodeWriteTag(tag, static_cast<quint16>(typeCode), data));
}

void EipClient::readTag(quint16 transaction, const QString& tag)
{
    if (!opened_) {
        emit readCompleted(transaction, false, QString());
        return;
    }

    pending_.insert(transaction, Pending{ExplicitRead, transaction, tag});
    sendCip(transaction, ExplicitRead, encodeReadTag(tag));
}

void EipClient::onConnected()
{
    Header header;
    header.command = RegisterSession;
    header.session = 0;
    socket_->write(encodePacket(header, registerSessionBody()));
}

void EipClient::onDisconnected()
{
    pollTimer_->stop();
    pending_.clear();
    cycleValues_.clear();
    cycleRemaining_ = 0;
    buffer_.clear();

    const bool wasOpen = opened_;
    opened_ = false;
    session_ = 0;
    if (wasOpen)
        emit closed();
}

void EipClient::onReadyRead()
{
    buffer_.append(socket_->readAll());

    Header header;
    QByteArray body;
    while (takePacket(buffer_, header, body))
        handlePacket(header, body);

    if (buffer_.size() > 1024 * 1024)
        buffer_.clear();
}

void EipClient::onPollTick()
{
    if (!opened_ || tags_.isEmpty())
        return;
    // 上一轮还没收齐：先判断是否超时。对端丢包时 cycleRemaining_ 永远不会归零，
    // 若不设超时，轮询会永久卡死；超时后清掉未响应的轮询请求，重新发起本轮。
    if (cycleRemaining_ > 0) {
        constexpr qint64 kCycleTimeoutMs = 5000;
        if (cycleStartedMs_ > 0
            && QDateTime::currentMSecsSinceEpoch() - cycleStartedMs_ > kCycleTimeoutMs) {
            for (auto it = pending_.begin(); it != pending_.end();) {
                if (it.value().kind == PollRead)
                    it = pending_.erase(it);
                else
                    ++it;
            }
            cycleRemaining_ = 0;
            qWarning() << "EipClient: 轮询应答超时，已清理未响应请求";
        } else {
            return;
        }
    }
    startPoll();
}

void EipClient::startPoll()
{
    cycleValues_.clear();
    cycleRemaining_ = tags_.size();
    cycleStartedMs_ = QDateTime::currentMSecsSinceEpoch();
    for (const QString& tag : tags_) {
        const quint16 transaction = nextPollTransaction();
        pending_.insert(transaction, Pending{PollRead, transaction, tag});
        sendCip(transaction, PollRead, encodeReadTag(tag));
    }
}

quint16 EipClient::nextPollTransaction()
{
    for (int i = 0; i < 0x7FFE; ++i) {
        const quint16 transaction = nextTransaction_++;
        if (nextTransaction_ >= 0x8000)
            nextTransaction_ = 1;
        if (!pending_.contains(transaction))
            return transaction;
    }
    return 1;
}

void EipClient::sendCip(quint16 transaction, quint8 kind, const QByteArray& cip)
{
    Header header;
    header.command = SendRRData;
    header.session = session_;
    header.context[0] = static_cast<quint8>(transaction & 0xFF);
    header.context[1] = static_cast<quint8>((transaction >> 8) & 0xFF);
    header.context[2] = kind;
    socket_->write(encodePacket(header, encodeSendRRData(cip)));
}

void EipClient::handlePacket(const Header& header, const QByteArray& body)
{
    if (header.command == RegisterSession) {
        if (header.status != 0) {
            emit failed(QStringLiteral("EIP 注册会话失败，状态 0x%1")
                            .arg(header.status, 8, 16, QLatin1Char('0')));
            socket_->abort();
            return;
        }
        session_ = header.session;
        opened_ = true;
        pollTimer_->setInterval(pollMs_);
        pollTimer_->start();
        emit opened();
        startPoll();
        return;
    }

    if (header.command != SendRRData)
        return;

    const quint16 transaction = static_cast<quint16>(
        static_cast<quint8>(header.context[0])
        | (static_cast<quint8>(header.context[1]) << 8));
    const quint8 kind = static_cast<quint8>(header.context[2]);
    const auto it = pending_.find(transaction);
    if (it == pending_.end())
        return;

    const Pending pending = it.value();
    pending_.erase(it);

    CipReply reply;
    const QByteArray cip = unconnectedDataFromCpf(body);
    const bool parsed = !cip.isEmpty() && parseCipReply(cip, reply);
    if (header.status != 0) {
        reply.ok = false;
        reply.status = static_cast<quint8>(header.status);
    }

    switch (kind) {
    case PollRead: {
        const double value = (parsed && reply.ok && !reply.values.isEmpty())
            ? reply.values.first()
            : 0.0;
        cycleValues_.insert(pending.tag, value);
        if (cycleRemaining_ > 0)
            --cycleRemaining_;
        if (cycleRemaining_ == 0) {
            QVector<double> values;
            values.reserve(tags_.size());
            for (const QString& tag : tags_)
                values.append(cycleValues_.value(tag, 0.0));
            emit valuesUpdated(values);
        }
        break;
    }
    case ExplicitRead: {
        QString text = reply.text;
        if (text.isEmpty() && !reply.values.isEmpty())
            text = QString::number(reply.values.first());
        emit readCompleted(transaction, parsed && reply.ok, text);
        break;
    }
    case WriteValue:
        emit writeCompleted(transaction, parsed && reply.ok, reply.status);
        break;
    default:
        break;
    }
}

} // namespace aegis::infra
