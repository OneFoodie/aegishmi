#include "engine/protocol/handlers/eip_handler.h"

#include <QDateTime>
#include <QJsonArray>

#include <algorithm>

namespace aegis::engine {

using namespace aegis::protocol::eip;

void EipHandler::reset()
{
    rx_.clear();
    pending_.clear();
    cycleValues_.clear();
    cycleRemaining_ = 0;
    pollStarted_ = false;
    opened_ = false;
    session_ = 0;
    nextTransaction_ = 1;
    nextPollMs_ = 0;
}

void EipHandler::onConnected()
{
    reset();
    const QJsonObject& options = ctx_->spec.options;
    pollMs_ = std::clamp(options.value(QStringLiteral("pollMs")).toInt(100), 20, 5000);
    tagVout_ = options.value(QStringLiteral("tagVout")).toString(QStringLiteral("Aegis.Vout"));
    tagIout_ = options.value(QStringLiteral("tagIout")).toString(QStringLiteral("Aegis.Iout"));
    tagReset_ = options.value(QStringLiteral("tagReset")).toString(QStringLiteral("Aegis.Reset"));
    tagVersion_ = options.value(QStringLiteral("tagVersion"))
                      .toString(QStringLiteral("Aegis.Version"));
    tags_.clear();
    for (const QJsonValue& value : options.value(QStringLiteral("tags")).toArray()) {
        if (value.isString() && !value.toString().isEmpty())
            tags_.append(value.toString());
    }
    if (tags_.isEmpty())
        tags_ = QStringList{tagVout_, tagIout_};

    Header header;
    header.command = RegisterSession;
    header.session = 0;
    ctx_->sendBytes(encodePacket(header, registerSessionBody()));
}

void EipHandler::onTick(qint64 nowMs)
{
    if (!opened_)
        return;
    if (cycleRemaining_ > 0) {
        if (cycleStartedMs_ > 0 && nowMs - cycleStartedMs_ > 5000) {
            for (auto it = pending_.begin(); it != pending_.end();) {
                if (it.value().kind == PollRead)
                    it = pending_.erase(it);
                else
                    ++it;
            }
            cycleRemaining_ = 0;
            pollStarted_ = false;
        }
        return;
    }
    if (nowMs >= nextPollMs_) {
        nextPollMs_ = nowMs + pollMs_;
        startPoll();
    }
}

void EipHandler::onBytes(const QByteArray& data)
{
    rx_.append(data);
    Header header;
    QByteArray body;
    while (takePacket(rx_, header, body))
        handlePacket(header, body);
    if (rx_.size() > 1024 * 1024)
        rx_.clear();
}

void EipHandler::sendCip(quint16 transaction, quint8 kind, const QByteArray& cip)
{
    Header header;
    header.command = SendRRData;
    header.session = session_;
    header.context[0] = static_cast<quint8>(transaction & 0xFF);
    header.context[1] = static_cast<quint8>((transaction >> 8) & 0xFF);
    header.context[2] = kind;
    ctx_->sendBytes(encodePacket(header, encodeSendRRData(cip)));
}

void EipHandler::startPoll()
{
    if (tags_.isEmpty())
        return;
    cycleValues_.clear();
    cycleRemaining_ = tags_.size();
    pollStarted_ = true;
    cycleStartedMs_ = QDateTime::currentMSecsSinceEpoch();
    for (const QString& tag : tags_) {
        const quint16 tx = nextTransaction_++;
        if (nextTransaction_ >= 0x8000)
            nextTransaction_ = 1;
        pending_.insert(tx, Pending{PollRead, tx, tag, 0});
        sendCip(tx, PollRead, encodeReadTag(tag));
    }
}

void EipHandler::handlePacket(const Header& header, const QByteArray& body)
{
    if (header.command == RegisterSession) {
        if (header.status != 0) {
            ctx_->logLine(QStringLiteral("EIP 注册会话失败"));
            return;
        }
        session_ = header.session;
        opened_ = true;
        nextPollMs_ = QDateTime::currentMSecsSinceEpoch();
        return;
    }
    if (header.command != SendRRData)
        return;

    const quint16 tx = static_cast<quint16>(
        static_cast<quint8>(header.context[0])
        | (static_cast<quint8>(header.context[1]) << 8));
    const auto it = pending_.find(tx);
    if (it == pending_.end())
        return;
    const Pending item = it.value();
    pending_.erase(it);

    CipReply reply;
    const QByteArray cip = unconnectedDataFromCpf(body);
    const bool parsed = !cip.isEmpty() && parseCipReply(cip, reply);
    if (header.status != 0) {
        reply.ok = false;
        reply.status = static_cast<quint8>(header.status);
    }

    switch (item.kind) {
    case PollRead: {
        const double value = (parsed && reply.ok && !reply.values.isEmpty())
            ? reply.values.first() : 0.0;
        cycleValues_.insert(item.tag, value);
        if (cycleRemaining_ > 0)
            --cycleRemaining_;
        if (cycleRemaining_ == 0) {
            QVector<double> values;
            values.reserve(tags_.size());
            for (const QString& tag : tags_)
                values.append(cycleValues_.value(tag, 0.0));
            pushScalars(values);
            pollStarted_ = false;
        }
        break;
    }
    case ExplicitRead: {
        QString text = reply.text;
        if (text.isEmpty() && !reply.values.isEmpty())
            text = QString::number(reply.values.first());
        ctx_->complete(item.requestId, parsed && reply.ok, parsed && reply.ok ? 0 : 0xFF, text);
        break;
    }
    case WriteValue:
        ctx_->complete(item.requestId, parsed && reply.ok, parsed && reply.ok ? 0 : reply.status);
        break;
    default:
        break;
    }
}

void EipHandler::sendCommand(quint64 requestId, test::DeviceCommand command,
                             int, int value)
{
    if (!opened_) {
        ctx_->complete(requestId, false, 0xFF);
        return;
    }
    QString tag;
    int typeCode = TypeReal;
    double writeValue = value;
    switch (command) {
    case test::DeviceCommand::SetVout:
        tag = tagVout_;
        break;
    case test::DeviceCommand::SetIout:
        tag = tagIout_;
        break;
    case test::DeviceCommand::Reset:
        tag = tagReset_;
        typeCode = TypeBool;
        writeValue = 1.0;
        break;
    case test::DeviceCommand::ReadMeasure: {
        const qint64 last = ctx_->runtime
            ? ctx_->runtime->lastInboundMs.load(std::memory_order_relaxed) : 0;
        const bool ok = last > 0 && QDateTime::currentMSecsSinceEpoch() - last <= 5000;
        ctx_->complete(requestId, ok, ok ? 0 : 0xFF);
        return;
    }
    default:
        ctx_->complete(requestId, false, 0xFF);
        return;
    }
    if (tag.isEmpty()) {
        ctx_->complete(requestId, false, 0xFF);
        return;
    }

    QByteArray cipData;
    if (typeCode == TypeReal)
        cipData = encodeReal(static_cast<float>(writeValue));
    else
        cipData = encodeBool(writeValue != 0.0);

    const quint16 tx = nextTransaction_++;
    if (nextTransaction_ >= 0x8000)
        nextTransaction_ = 1;
    pending_.insert(tx, Pending{WriteValue, tx, tag, requestId});
    sendCip(tx, WriteValue, encodeWriteTag(tag, static_cast<quint16>(typeCode), cipData));
}

void EipHandler::queryText(quint64 requestId, const QString&, int)
{
    if (!opened_) {
        ctx_->complete(requestId, false, 0xFF);
        return;
    }
    const quint16 tx = nextTransaction_++;
    if (nextTransaction_ >= 0x8000)
        nextTransaction_ = 1;
    pending_.insert(tx, Pending{ExplicitRead, tx, tagVersion_, requestId});
    sendCip(tx, ExplicitRead, encodeReadTag(tagVersion_));
}

} // namespace aegis::engine
