#include "service/device/services/custom_device_service.h"

#include "control/motion_controller.h"
#include "infra/serial_transport.h"
#include "infra/tcp_transport.h"
#include "protocol/frame.h"
#include "protocol/frame_codec.h"
#include "service/device/device_ack_registry.h"
#include "service/device/ingest_worker.h"

#include <QDateTime>
#include <QMetaObject>
#include <QThread>

#include <algorithm>
#include <utility>

namespace aegis::service {

CustomDeviceService::CustomDeviceService(const DeviceServiceContext& ctx, QObject* parent)
    : DeviceProtocolService(ctx, parent)
{
    transport_ = new infra::TcpTransport();
    prepareClient(transport_);

    connect(transport_, &infra::TcpTransport::opened, this, [this] {
        emit opened(QStringLiteral("已连接"), QStringLiteral("TCP 连接建立"));
    }, Qt::QueuedConnection);

    connect(transport_, &infra::TcpTransport::closed, this, [this] {
        emit closed(QStringLiteral("TCP 连接断开"));
    }, Qt::QueuedConnection);

    connect(transport_, &infra::TcpTransport::failed, this, [this](const QString& reason) {
        emit errorOccurred(QStringLiteral("网络错误: ") + reason);
    }, Qt::QueuedConnection);

    serial_ = new infra::SerialTransport();
    prepareClient(serial_);

    connect(serial_, &infra::SerialTransport::opened, this, [this] {
        emit opened(QStringLiteral("已连接"), QStringLiteral("串口连接建立"));
    }, Qt::QueuedConnection);

    connect(serial_, &infra::SerialTransport::closed, this, [this] {
        emit closed(QStringLiteral("串口连接断开"));
    }, Qt::QueuedConnection);

    connect(serial_, &infra::SerialTransport::failed, this, [this](const QString& reason) {
        emit errorOccurred(QStringLiteral("串口错误: ") + reason);
    }, Qt::QueuedConnection);

    if (ctx_.ingest != nullptr) {
        connect(transport_, &infra::TcpTransport::bytesReceived,
                ctx_.ingest, &IngestWorker::onBytes, Qt::DirectConnection);
        connect(serial_, &infra::SerialTransport::bytesReceived,
                ctx_.ingest, &IngestWorker::onBytes, Qt::DirectConnection);

        // 自定义协议 Info/Ack 帧由收包 worker 产出，用于唤醒等待中的命令。
        connect(ctx_.ingest, &IngestWorker::infoFrame, this,
                [this](quint16 seq, const QByteArray& text) {
                    if (ctx_.acks != nullptr)
                        ctx_.acks->complete(seq, 0, QString::fromUtf8(text).trimmed());
                }, Qt::QueuedConnection);
        connect(ctx_.ingest, &IngestWorker::ackFrame, this,
                [this](quint16 seq, quint8 status) {
                    if (ctx_.acks != nullptr)
                        ctx_.acks->complete(seq, status, QString());
                }, Qt::QueuedConnection);
    }
}

CustomDeviceService::~CustomDeviceService()
{
    delete motion_;
    motion_ = nullptr;
}

void CustomDeviceService::open(const QString& host, quint16 port)
{
    serialMode_ = false;
    host_ = host;
    port_ = port;
    serialPort_.clear();
    baudRate_ = 0;
    if (ctx_.thread == nullptr || !ctx_.thread->isRunning() || transport_ == nullptr)
        return;
    if (serial_ != nullptr) {
        QMetaObject::invokeMethod(serial_, [serial = serial_] { serial->close(); },
                                  Qt::QueuedConnection);
    }
    QMetaObject::invokeMethod(transport_, [transport = transport_, host, port] {
        transport->open(host, port);
    }, Qt::QueuedConnection);
}

void CustomDeviceService::openSerial(const QString& portName, int baudRate)
{
    serialMode_ = true;
    serialPort_ = portName;
    baudRate_ = baudRate;
    host_.clear();
    port_ = 0;
    if (ctx_.thread == nullptr || !ctx_.thread->isRunning() || serial_ == nullptr)
        return;
    if (transport_ != nullptr) {
        QMetaObject::invokeMethod(transport_, [transport = transport_] { transport->close(); },
                                  Qt::QueuedConnection);
    }
    QMetaObject::invokeMethod(serial_, [serial = serial_, portName, baudRate] {
        serial->open(portName, baudRate);
    }, Qt::QueuedConnection);
}

void CustomDeviceService::close()
{
    if (ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    if (transport_ != nullptr) {
        QMetaObject::invokeMethod(transport_, [transport = transport_] {
            transport->close();
        }, Qt::QueuedConnection);
    }
    if (serial_ != nullptr) {
        QMetaObject::invokeMethod(serial_, [serial = serial_] {
            serial->close();
        }, Qt::QueuedConnection);
    }
}

void CustomDeviceService::reopen()
{
    if (ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    if (serialMode_) {
        if (serial_ == nullptr)
            return;
        QMetaObject::invokeMethod(serial_, [serial = serial_, port = serialPort_,
                                              baud = baudRate_] {
            serial->open(port, baud);
        }, Qt::QueuedConnection);
        return;
    }
    if (transport_ == nullptr)
        return;
    QMetaObject::invokeMethod(transport_, [transport = transport_, host = host_, port = port_] {
        transport->open(host, port);
    }, Qt::QueuedConnection);
}

void CustomDeviceService::sendBytes(const QByteArray& data)
{
    if (ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    if (serialMode_) {
        if (serial_ != nullptr) {
            QMetaObject::invokeMethod(serial_, [serial = serial_, data] {
                serial->send(data);
            }, Qt::QueuedConnection);
        }
        return;
    }
    if (transport_ != nullptr) {
        QMetaObject::invokeMethod(transport_, [transport = transport_, data] {
            transport->send(data);
        }, Qt::QueuedConnection);
    }
}

bool CustomDeviceService::sendCommand(test::DeviceCommand command, int channel, int value,
                                      int timeoutMs, quint8& status)
{
    protocol::CommandId commandId;
    switch (command) {
    case test::DeviceCommand::SetVout:
        commandId = protocol::CommandId::SetVout;
        break;
    case test::DeviceCommand::SetIout:
        commandId = protocol::CommandId::SetIout;
        break;
    case test::DeviceCommand::ReadMeasure:
        commandId = protocol::CommandId::ReadMeasure;
        break;
    case test::DeviceCommand::Reset:
        commandId = protocol::CommandId::Reset;
        break;
    default:
        return false;
    }

    protocol::CommandPayload payload;
    payload.command = commandId;
    payload.channel = static_cast<std::uint8_t>(std::clamp(channel, 0, 255));
    payload.value = static_cast<std::int16_t>(std::clamp(value, -32768, 32767));

    const std::uint16_t seq = nextSeq();
    protocol::Frame frame;
    frame.type = protocol::FrameType::Command;
    frame.seq = seq;
    frame.payload = protocol::encodeCommandPayload(payload);

    const auto bytes = protocol::FrameCodec::encode(frame);
    const QByteArray data(reinterpret_cast<const char*>(bytes.data()),
                          static_cast<int>(bytes.size()));

    if (ctx_.thread == nullptr || !ctx_.thread->isRunning() || ctx_.acks == nullptr)
        return false;
    if ((serialMode_ && serial_ == nullptr) || (!serialMode_ && transport_ == nullptr))
        return false;

    ctx_.acks->registerWait(seq);

    if (isHexLogging()) {
        emit logMessage(QStringLiteral("TX %1B: %2")
                            .arg(data.size())
                            .arg(QString::fromLatin1(data.left(96).toHex(' '))));
    }
    sendBytes(data);

    return ctx_.acks->wait(seq, timeoutMs, &status, nullptr);
}

bool CustomDeviceService::queryText(const QString&, int timeoutMs,
                                    QString* value, QString* errorMessage)
{
    auto fail = [errorMessage](const QString& reason) {
        if (errorMessage != nullptr)
            *errorMessage = reason;
        return false;
    };

    if (ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return fail(QStringLiteral("通信线程未运行"));
    if ((serialMode_ && serial_ == nullptr) || (!serialMode_ && transport_ == nullptr))
        return fail(QStringLiteral("通信对象未初始化"));
    if (ctx_.acks == nullptr)
        return fail(QStringLiteral("通信线程未运行"));

    protocol::CommandPayload payload;
    payload.command = protocol::CommandId::ReadVersion;
    payload.channel = 0;
    payload.value = 0;

    const std::uint16_t seq = nextSeq();
    protocol::Frame frame;
    frame.type = protocol::FrameType::Command;
    frame.seq = seq;
    frame.payload = protocol::encodeCommandPayload(payload);

    const auto bytes = protocol::FrameCodec::encode(frame);
    const QByteArray data(reinterpret_cast<const char*>(bytes.data()),
                          static_cast<int>(bytes.size()));

    ctx_.acks->registerWait(seq);

    if (isHexLogging()) {
        emit logMessage(QStringLiteral("TX %1B: %2")
                            .arg(data.size())
                            .arg(QString::fromLatin1(data.left(96).toHex(' '))));
    }
    sendBytes(data);

    quint8 status = 0xFF;
    QString replyText;
    if (!ctx_.acks->wait(seq, std::max(1, timeoutMs), &status, &replyText))
        return fail(QStringLiteral("读取版本超时"));

    if (value != nullptr)
        *value = replyText;
    return true;
}

int CustomDeviceService::sampleRateHz() const
{
    return ctx_.config != nullptr ? ctx_.config->sampleRateHz : 0;
}

void CustomDeviceService::sendHeartbeat()
{
    if (ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    if ((serialMode_ && serial_ == nullptr) || (!serialMode_ && transport_ == nullptr))
        return;

    protocol::Frame ping;
    ping.seq = nextSeq();
    ping.type = protocol::FrameType::Ping;
    const std::vector<std::uint8_t> bytes = protocol::FrameCodec::encode(ping);
    const QByteArray data(reinterpret_cast<const char*>(bytes.data()),
                          static_cast<int>(bytes.size()));
    sendBytes(data);
}

test::MotionOutcome CustomDeviceService::runMotion(const test::MotionSpec& spec)
{
    test::MotionOutcome outcome;
    if (serialMode_) {
        outcome.error = QStringLiteral("运动控制仅支持 TCP 自定义协议链路");
        return outcome;
    }
    if (host_.isEmpty() || port_ == 0) {
        outcome.error = QStringLiteral("尚未连接设备，无法发起运动");
        return outcome;
    }

    if (motion_ == nullptr) {
        motion_ = new control::MotionController();
        connect(motion_, &control::MotionController::logMessage,
                this, &DeviceProtocolService::logMessage);
    }

    motion_->connectTo(host_, port_);

    control::MotionRequest request;
    request.axis = spec.axis;
    request.target = spec.target;
    request.maxVelocity = spec.maxVelocity;
    request.maxAccel = spec.maxAccel;
    request.maxJerk = spec.maxJerk;
    request.tolerance = spec.tolerance;
    request.settleMs = spec.settleMs;
    request.timeoutMs = spec.timeoutMs > 0 ? spec.timeoutMs : 5000;
    request.torqueMode = spec.torqueMode;
    motion_->startMotion(request);

    // 控制线程每 1ms 消费一次命令，5ms 后快照必然反映本次运动
    //（避免把上一次的 Settled 误判为本次结果）。
    QThread::msleep(5);

    const qint64 deadline =
        QDateTime::currentMSecsSinceEpoch() + request.timeoutMs + 2000;
    for (;;) {
        const control::MotionSnapshot snapshot = motion_->snapshot();
        switch (snapshot.phase) {
        case control::MotionPhase::Settled:
            outcome.ok = true;
            outcome.finalError = snapshot.finalError;
            outcome.maxFollowingError = snapshot.maxFollowingError;
            outcome.rttMaxUs = snapshot.rttMaxUs;
            return outcome;
        case control::MotionPhase::Faulted:
            outcome.error = snapshot.fault.isEmpty() ? QStringLiteral("运动故障")
                                                     : snapshot.fault;
            return outcome;
        case control::MotionPhase::Stopped:
            outcome.error = QStringLiteral("运动已停止");
            return outcome;
        default:
            break;
        }
        if (QDateTime::currentMSecsSinceEpoch() > deadline) {
            outcome.error = QStringLiteral("运动等待超时");
            return outcome;
        }
        QThread::msleep(2);
    }
}

void CustomDeviceService::abortMotion()
{
    if (motion_ != nullptr)
        motion_->stopMotion();
}

void CustomDeviceService::shutdownOnThread()
{
    destroyClientOnThread(transport_);
    destroyClientOnThread(serial_);
}

} // namespace aegis::service
