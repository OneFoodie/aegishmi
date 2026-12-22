#include "engine/protocol/handlers/modbus_tcp_handler.h"

#include "protocol/modbus.h"

#include <QDateTime>

using namespace aegis::protocol;

namespace aegis::engine {

void ModbusTcpHandler::reset()
{
    rx_.clear();
    writes_.clear();
    reads_.clear();
    pendingPollTx_ = 0;
    nextPollMs_ = 0;
}

void ModbusTcpHandler::onConnected()
{
    reset();
    unitId_ = ctx_->spec.unitId >= 1 && ctx_->spec.unitId <= 247 ? ctx_->spec.unitId : 1;
    nextPollMs_ = QDateTime::currentMSecsSinceEpoch();
}

quint16 ModbusTcpHandler::allocateTransaction(bool poll)
{
    for (int i = 0; i < 0x7000; ++i) {
        const quint16 start = poll ? 1 : 0x8001;
        const quint16 span = poll ? 0x7FFE : 0x7FFE;
        const quint16 tx = static_cast<quint16>(start
            + (nextTransaction_++ % span));
        if (!writes_.contains(tx) && !reads_.contains(tx) && tx != pendingPollTx_)
            return tx;
    }
    return poll ? 1 : 0x8001;
}

void ModbusTcpHandler::onTick(qint64 nowMs)
{
    if (pendingPollTx_ != 0) {
        if (nowMs - pollSentMs_ < 500)
            return;
        pendingPollTx_ = 0; // 超时允许重发
    }
    if (nowMs >= nextPollMs_)
        sendPoll();
}

void ModbusTcpHandler::sendPoll()
{
    const quint16 tx = allocateTransaction(true);
    pendingPollTx_ = tx;
    pollSentMs_ = QDateTime::currentMSecsSinceEpoch();
    nextPollMs_ = pollSentMs_ + 20;

    modbus::Request request;
    request.unitId = static_cast<std::uint8_t>(unitId_);
    request.function = modbus::FunctionCode::ReadInputRegisters;
    request.startAddress = 0;
    request.quantity = 6;
    const auto bytes = modbus::encodeTcpRequest(tx, request);
    ctx_->sendBytes(QByteArray(reinterpret_cast<const char*>(bytes.data()),
                               static_cast<int>(bytes.size())));
}

void ModbusTcpHandler::onBytes(const QByteArray& data)
{
    rx_.append(data);
    while (!rx_.isEmpty()) {
        const auto* raw = reinterpret_cast<const std::uint8_t*>(rx_.constData());
        const std::size_t frameLength =
            modbus::tcpFrameLength(raw, static_cast<std::size_t>(rx_.size()));
        if (frameLength == 0 || static_cast<std::size_t>(rx_.size()) < frameLength)
            break;

        const std::uint16_t tx = static_cast<std::uint16_t>((raw[0] << 8) | raw[1]);
        modbus::Response response;
        const bool ok = modbus::decodeTcpResponse(raw, frameLength, tx, response);
        rx_.remove(0, static_cast<int>(frameLength));
        if (!ok)
            continue;

        if (tx != 0 && writes_.contains(tx)) {
            const quint64 requestId = writes_.take(tx);
            ctx_->complete(requestId, !response.isException,
                           response.isException ? response.exceptionCode : 0);
            continue;
        }
        if (reads_.contains(tx)) {
            const quint64 requestId = reads_.take(tx);
            if (response.isException) {
                ctx_->complete(requestId, false, 0xFF);
                continue;
            }
            QByteArray ascii;
            for (const std::uint16_t reg : response.registers) {
                ascii.append(static_cast<char>((reg >> 8) & 0xFF));
                ascii.append(static_cast<char>(reg & 0xFF));
            }
            const int nul = ascii.indexOf('\0');
            if (nul >= 0)
                ascii.truncate(nul);
            ctx_->complete(requestId, true, 0, QString::fromLatin1(ascii).trimmed());
            continue;
        }
        if (tx == pendingPollTx_ && tx != 0) {
            pendingPollTx_ = 0;
            if (response.isException)
                continue;
            QVector<quint16> registers;
            registers.reserve(static_cast<int>(response.registers.size()));
            for (const std::uint16_t value : response.registers)
                registers.append(value);
            pushRegisters(registers);
        }
    }
    if (rx_.size() > 1024 * 1024)
        rx_.clear();
}

void ModbusTcpHandler::sendCommand(quint64 requestId, test::DeviceCommand command,
                                   int, int value)
{
    quint16 address = 0;
    switch (command) {
    case test::DeviceCommand::SetVout:
        address = 0;
        break;
    case test::DeviceCommand::SetIout:
        address = 1;
        break;
    default:
        ctx_->complete(requestId, false, 0xFF);
        return;
    }
    const quint16 tx = allocateTransaction(false);
    writes_.insert(tx, requestId);

    modbus::Request request;
    request.unitId = static_cast<std::uint8_t>(unitId_);
    request.function = modbus::FunctionCode::WriteSingleRegister;
    request.startAddress = address;
    request.writeValue = static_cast<std::uint16_t>(qBound(0, value, 65535));
    const auto bytes = modbus::encodeTcpRequest(tx, request);
    ctx_->sendBytes(QByteArray(reinterpret_cast<const char*>(bytes.data()),
                               static_cast<int>(bytes.size())));
}

void ModbusTcpHandler::queryText(quint64 requestId, const QString&, int)
{
    const quint16 tx = allocateTransaction(false);
    reads_.insert(tx, requestId);

    modbus::Request request;
    request.unitId = static_cast<std::uint8_t>(unitId_);
    request.function = modbus::FunctionCode::ReadHoldingRegisters;
    request.startAddress = 0x0100;
    request.quantity = 12;
    const auto bytes = modbus::encodeTcpRequest(tx, request);
    ctx_->sendBytes(QByteArray(reinterpret_cast<const char*>(bytes.data()),
                               static_cast<int>(bytes.size())));
}

} // namespace aegis::engine
