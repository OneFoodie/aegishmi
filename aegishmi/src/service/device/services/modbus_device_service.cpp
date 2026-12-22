#include "service/device/services/modbus_device_service.h"

#include "infra/modbus_rtu_client.h"
#include "infra/modbus_tcp_client.h"
#include "service/device/device_ack_registry.h"
#include "service/device/ingest_worker.h"

#include <QMetaObject>
#include <QString>
#include <QVector>

#include <algorithm>

namespace aegis::service {

namespace {
// 版本寄存器约定（详见 docs/07 4.1）：
// 保持寄存器 0x0100 起 12 个 = 24 字节，大端 ASCII，NUL 之后的内容忽略。
constexpr quint16 kVersionRegisterAddress = 0x0100;
constexpr quint16 kVersionRegisterCount = 12;

QString decodeVersionRegisters(const QVector<quint16>& registers)
{
    QByteArray raw;
    raw.reserve(registers.size() * 2);
    for (const quint16 value : registers) {
        raw.append(static_cast<char>((value >> 8) & 0xFF));
        raw.append(static_cast<char>(value & 0xFF));
    }

    const int nul = raw.indexOf('\0');
    if (nul >= 0)
        raw.truncate(nul);
    return QString::fromUtf8(raw).trimmed();
}
} // namespace

ModbusDeviceService::ModbusDeviceService(const DeviceServiceContext& ctx, bool rtu,
                                         QObject* parent)
    : DeviceProtocolService(ctx, parent)
    , rtu_(rtu)
{
    if (!rtu_) {
        tcp_ = new infra::ModbusTcpClient();
        prepareClient(tcp_);

        connect(tcp_, &infra::ModbusTcpClient::opened, this, [this] {
            emit opened(QStringLiteral("已连接（Modbus TCP）"),
                        QStringLiteral("Modbus TCP 连接建立"));
        }, Qt::QueuedConnection);
        connect(tcp_, &infra::ModbusTcpClient::closed, this, [this] {
            emit closed(QStringLiteral("Modbus TCP 连接断开"));
        }, Qt::QueuedConnection);
        connect(tcp_, &infra::ModbusTcpClient::failed, this, [this](const QString& reason) {
            emit errorOccurred(QStringLiteral("Modbus 错误：") + reason);
        }, Qt::QueuedConnection);

        if (ctx_.ingest != nullptr) {
            connect(tcp_, &infra::ModbusTcpClient::registersUpdated,
                    ctx_.ingest, &IngestWorker::onRegisters, Qt::DirectConnection);
        }
        connect(tcp_, &infra::ModbusTcpClient::writeCompleted, this,
                [this](quint16 transaction, bool ok, quint8 status) {
                    if (ctx_.acks != nullptr)
                        ctx_.acks->complete(transaction, ok ? status : 0xFF, QString());
                }, Qt::QueuedConnection);
        connect(tcp_, &infra::ModbusTcpClient::readCompleted, this,
                [this](quint16 transaction, bool ok, const QVector<quint16>& registers) {
                    if (ctx_.acks != nullptr)
                        ctx_.acks->complete(transaction, ok ? 0 : 0xFF,
                                            ok ? decodeVersionRegisters(registers) : QString());
                }, Qt::QueuedConnection);
        return;
    }

    serial_ = new infra::ModbusRtuClient();
    prepareClient(serial_);

    connect(serial_, &infra::ModbusRtuClient::opened, this, [this] {
        emit opened(QStringLiteral("已连接（Modbus RTU）"),
                    QStringLiteral("Modbus RTU 串口已打开"));
    }, Qt::QueuedConnection);
    connect(serial_, &infra::ModbusRtuClient::closed, this, [this] {
        emit closed(QStringLiteral("Modbus RTU 连接关闭"));
    }, Qt::QueuedConnection);
    connect(serial_, &infra::ModbusRtuClient::failed, this, [this](const QString& reason) {
        emit errorOccurred(QStringLiteral("Modbus RTU 错误：") + reason);
    }, Qt::QueuedConnection);

    if (ctx_.ingest != nullptr) {
        connect(serial_, &infra::ModbusRtuClient::registersUpdated,
                ctx_.ingest, &IngestWorker::onRegisters, Qt::DirectConnection);
    }
    connect(serial_, &infra::ModbusRtuClient::writeCompleted, this,
            [this](quint16 transaction, bool ok, quint8 status) {
                if (ctx_.acks != nullptr)
                    ctx_.acks->complete(transaction, ok ? status : 0xFF, QString());
            }, Qt::QueuedConnection);
    connect(serial_, &infra::ModbusRtuClient::readCompleted, this,
            [this](quint16 transaction, bool ok, const QVector<quint16>& registers) {
                if (ctx_.acks != nullptr)
                    ctx_.acks->complete(transaction, ok ? 0 : 0xFF,
                                        ok ? decodeVersionRegisters(registers) : QString());
            }, Qt::QueuedConnection);
}

void ModbusDeviceService::openTcp(const QString& host, quint16 port, int unitId)
{
    host_ = host;
    port_ = port;
    unitId_ = unitId;
    if (rtu_ || tcp_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(tcp_, [client = tcp_, host, port, unitId] {
        client->open(host, port, unitId);
    }, Qt::QueuedConnection);
}

void ModbusDeviceService::openRtu(const QString& portName, int baudRate, int unitId)
{
    serialPort_ = portName;
    baudRate_ = baudRate;
    unitId_ = unitId;
    if (!rtu_ || serial_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(serial_, [client = serial_, portName, baudRate, unitId] {
        client->open(portName, baudRate, unitId);
    }, Qt::QueuedConnection);
}

void ModbusDeviceService::close()
{
    if (ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    if (rtu_) {
        if (serial_ != nullptr) {
            QMetaObject::invokeMethod(serial_, [client = serial_] { client->close(); },
                                      Qt::QueuedConnection);
        }
    } else if (tcp_ != nullptr) {
        QMetaObject::invokeMethod(tcp_, [client = tcp_] { client->close(); },
                                  Qt::QueuedConnection);
    }
}

void ModbusDeviceService::reopen()
{
    if (ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    if (rtu_) {
        if (serial_ != nullptr) {
            QMetaObject::invokeMethod(serial_,
                                      [client = serial_, port = serialPort_,
                                       baud = baudRate_, unit = unitId_] {
                                          client->open(port, baud, unit);
                                      },
                                      Qt::QueuedConnection);
        }
    } else if (tcp_ != nullptr) {
        QMetaObject::invokeMethod(tcp_,
                                  [client = tcp_, host = host_, port = port_,
                                   unit = unitId_] { client->open(host, port, unit); },
                                  Qt::QueuedConnection);
    }
}

bool ModbusDeviceService::sendCommand(test::DeviceCommand command, int channel, int value,
                                      int timeoutMs, quint8& status)
{
    Q_UNUSED(channel)

    quint16 address = 0;
    switch (command) {
    case test::DeviceCommand::SetVout:
        address = 0; // 寄存器 0 = 输出电压
        break;
    case test::DeviceCommand::SetIout:
        address = 1; // 寄存器 1 = 输出电流
        break;
    default:
        return false; // READ_MEASURE / RESET 在 Modbus 模式暂未实现
    }

    if (ctx_.thread == nullptr || !ctx_.thread->isRunning() || ctx_.acks == nullptr)
        return false;
    if (rtu_ ? serial_ == nullptr : tcp_ == nullptr)
        return false;

    // 写事务号放在 0x8000 以上，避免与轮询事务号（1~0x7FFF）冲突。
    const std::uint16_t transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    const auto registerValue = static_cast<quint16>(std::clamp(value, 0, 65535));
    if (rtu_) {
        QMetaObject::invokeMethod(serial_,
                                  [client = serial_, transaction, address, registerValue] {
                                      client->writeRegister(transaction, address, registerValue);
                                  },
                                  Qt::QueuedConnection);
    } else {
        QMetaObject::invokeMethod(tcp_,
                                  [client = tcp_, transaction, address, registerValue] {
                                      client->writeRegister(transaction, address, registerValue);
                                  },
                                  Qt::QueuedConnection);
    }

    return ctx_.acks->wait(transaction, timeoutMs, &status, nullptr);
}

bool ModbusDeviceService::queryText(const QString&, int timeoutMs,
                                    QString* value, QString* errorMessage)
{
    auto fail = [errorMessage](const QString& reason) {
        if (errorMessage != nullptr)
            *errorMessage = reason;
        return false;
    };

    if (ctx_.thread == nullptr || !ctx_.thread->isRunning() || ctx_.acks == nullptr)
        return fail(QStringLiteral("通信线程未运行"));
    if (rtu_ ? serial_ == nullptr : tcp_ == nullptr)
        return fail(QStringLiteral("通信线程未运行"));

    const quint16 transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    if (rtu_) {
        QMetaObject::invokeMethod(serial_,
                                  [client = serial_, transaction] {
                                      client->readHoldingRegisters(
                                          transaction, kVersionRegisterAddress,
                                          kVersionRegisterCount);
                                  },
                                  Qt::QueuedConnection);
    } else {
        QMetaObject::invokeMethod(tcp_,
                                  [client = tcp_, transaction] {
                                      client->readHoldingRegisters(
                                          transaction, kVersionRegisterAddress,
                                          kVersionRegisterCount);
                                  },
                                  Qt::QueuedConnection);
    }

    quint8 status = 0xFF;
    QString replyText;
    if (!ctx_.acks->wait(transaction, std::max(1, timeoutMs), &status, &replyText))
        return fail(QStringLiteral("读取版本超时"));
    if (status != 0 || replyText.isEmpty())
        return fail(QStringLiteral("设备未返回版本寄存器"));

    if (value != nullptr)
        *value = replyText;
    return true;
}

int ModbusDeviceService::sampleRateHz() const
{
    return rtu_ ? 20 : 50; // RTU 50ms 轮询；TCP 20ms 轮询
}

void ModbusDeviceService::shutdownOnThread()
{
    destroyClientOnThread(tcp_);
    destroyClientOnThread(serial_);
}

} // namespace aegis::service
