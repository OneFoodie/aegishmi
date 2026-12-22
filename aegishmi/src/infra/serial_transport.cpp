#include "infra/serial_transport.h"

#include <QSerialPort> // QSerialPort：Qt 提供的跨平台串口类
#include <QTimer>

namespace aegis::infra {

SerialTransport::SerialTransport(QObject* parent)
    : QObject(parent)
{
}

SerialTransport::~SerialTransport()
{
    // 析构前主动关闭，避免串口句柄泄漏（Windows 下会导致下次无法打开同一端口）。
    if (port_ != nullptr && port_->isOpen())
        port_->close();
}

void SerialTransport::ensurePort()
{
    if (port_ != nullptr)
        return;

    // 必须在使用该对象的通信线程中创建 QSerialPort，
    // 否则 Windows 串口内部事件通知器会绑定到构造线程，readyRead 无法送达。
    port_ = new QSerialPort(this);

    // 串口有数据可读：一次性取走缓冲区内容并发给上层解码。
    connect(port_, &QSerialPort::readyRead, this, [this] {
        const QByteArray data = port_->readAll();
        if (!data.isEmpty())
            emit bytesReceived(data);
    });

    // 串口错误回调。NoError 属于"正常状态通知"，不是错误，直接忽略。
    connect(port_, &QSerialPort::errorOccurred, this, [this](QSerialPort::SerialPortError error) {
        if (error == QSerialPort::NoError)
            return;
        emit failed(port_->errorString());
    });
}

void SerialTransport::open(const QString& portName, int baudRate)
{
    if (port_ == nullptr) {
        // 兼容在调用线程直接 open 的场景（通常是对象所属线程）。
        ensurePort();
    }

    // 若已打开，先关闭再重新配置。
    if (port_->isOpen())
        port_->close();

    port_->setPortName(portName);   // 端口名，例如 "COM3"
    port_->setBaudRate(baudRate);   // 波特率必须与设备一致，否则收到乱码
    port_->setDataBits(QSerialPort::Data8);   // 8 位数据位（最常用）
    port_->setParity(QSerialPort::NoParity);  // 无校验；工业设备也常见偶校验 Even
    port_->setStopBits(QSerialPort::OneStop); // 1 位停止位
    port_->setFlowControl(QSerialPort::NoFlowControl); // 无流控（不用 RTS/CTS）
    port_->clearError(); // 清除上次断开/打开失败留下的错误状态，避免影响重连

    // open 成功返回 true；失败时用 errorString() 给出原因（端口被占用/不存在等）。
    if (port_->open(QIODevice::ReadWrite)) {
        emit opened();
        // 对端可能在本端打开前就已经在发送（例如虚拟串口对端先启动、或断线重连），
        // 此时串口里已有存量字节。部分驱动不会为存量数据再触发 readyRead，
        // 打开后主动排空一次，避免上层心跳一直收不到入站数据而反复超时重连。
        QTimer::singleShot(0, this, [this] {
            if (port_ == nullptr || !port_->isOpen())
                return;
            const QByteArray pending = port_->readAll();
            if (!pending.isEmpty())
                emit bytesReceived(pending);
        });
    } else {
        emit failed(port_->errorString());
    }
}

void SerialTransport::close()
{
    if (port_ == nullptr || !port_->isOpen())
        return;
    port_->close();
    emit closed();
}

void SerialTransport::send(const QByteArray& data)
{
    if (data.isEmpty())
        return;
    if (port_ == nullptr || !port_->isOpen()) {
        emit failed(QStringLiteral("串口未打开"));
        return;
    }
    if (port_->write(data) < 0)
        emit failed(port_->errorString());
}

} // namespace aegis::infra
