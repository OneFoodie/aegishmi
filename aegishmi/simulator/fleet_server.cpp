#include "fleet_server.h"

#include "protocol/frame_codec.h"
#include "protocol/modbus.h"
#include "servers/eip_server.h"
#include "servers/mqtt_broker.h"
#include "sim_model.h"

#include <QDebug>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace aegis::sim {

namespace {

constexpr int kTickMs = 100;        // 集群设备统一 10 Hz 上报，保证 1000 台并发可控
constexpr int kSamplesPerTick = 10; // 每批 10 点（等效 100 Hz 采样）
constexpr double kPi = 3.14159265358979323846;

// ---- 1ms 轴模型（与 src/control/motion_controller.cpp 的级联 PID 配套）----
constexpr double kAxisDt = 0.001;         // 每个 SetpointStream 推进 1ms（控制器 1kHz）
constexpr double kAxisDamp = 2.0;         // 速度阻尼：dv/dt = acc - damp*v
constexpr double kAxisVelTau = 0.010;     // velocity 模式一阶跟随时间常数 10ms
constexpr double kAxisPosKp = 20.0;       // position 模式本地位置环增益（预留）
constexpr double kAxisVelLimit = 20000.0; // position 模式速度限幅

std::int32_t toAxisI32(double value)
{
    return static_cast<std::int32_t>(std::llround(std::clamp(value, -2.1e9, 2.1e9)));
}

std::int16_t clamp16(double value)
{
    if (value > 32767.0)
        return 32767;
    if (value < -32768.0)
        return -32768;
    return static_cast<std::int16_t>(value);
}

void appendU16Be(QByteArray& out, std::uint16_t value)
{
    out.append(static_cast<char>((value >> 8) & 0xFF));
    out.append(static_cast<char>(value & 0xFF));
}

SimModel makeModel(std::function<std::int16_t&()> vout,
                   std::function<std::int16_t&()> iout)
{
    SimModel model;
    model.voutMv = [vout] { return static_cast<double>(vout()); };
    model.ioutMa = [iout] { return static_cast<double>(iout()); };
    model.setVoutMv = [vout](double value) { vout() = clamp16(value); };
    model.setIoutMa = [iout](double value) { iout() = clamp16(value); };
    return model;
}

} // namespace

FleetServer::FleetServer(const aegis::core::DeviceConfig& config, QObject* parent)
    : QObject(parent)
    , channelCount_(std::clamp(config.channelCount, 1, aegis::core::DeviceConfig::kMaxChannels))
{
    timer_ = new QTimer(this);
    timer_->setTimerType(Qt::PreciseTimer);
    timer_->setInterval(kTickMs);
    connect(timer_, &QTimer::timeout, this, &FleetServer::onTick);
}

FleetServer::~FleetServer()
{
    for (Device* device : devices_) {
        qDeleteAll(device->codecs);
        delete device;
    }
    devices_.clear();
}

int FleetServer::listen(const QHostAddress& address, quint16 basePort, int count)
{
    if (count <= 0)
        return 0;

    devices_.reserve(count);
    for (int i = 0; i < count; ++i) {
        const int portNumber = static_cast<int>(basePort) + i;
        if (portNumber <= 0 || portNumber > 65535)
            break;

        const auto protocol = aegis::core::fleet::protocolAt(i);
        auto* device = new Device;
        device->port = static_cast<quint16>(portNumber);
        device->protocol = protocol;
        device->identity = QByteArrayLiteral("AegisSim,DMM,SN")
            + QByteArray::number(i + 1).rightJustified(4, '0') + QByteArrayLiteral(",1.0");

        if (protocol == aegis::core::fleet::Protocol::Mqtt) {
            auto* broker = new MqttBroker(this);
            broker->setIdentity(QStringLiteral("AegisSim"), QStringLiteral("AegisSim MQTT"),
                                QString::fromLatin1(device->identity.split(',').value(2)),
                                QStringLiteral("1.0"));
            broker->setModel(makeModel([device]() -> std::int16_t& { return device->voutMv; },
                                       [device]() -> std::int16_t& { return device->ioutMa; }));
            if (!broker->listen(device->port)) {
                delete broker;
                delete device;
                continue;
            }
            device->mqtt = broker;
            devices_.append(device);
            continue;
        }

        if (protocol == aegis::core::fleet::Protocol::EthernetIp) {
            auto* eip = new EipServer(this);
            eip->setIdentity(static_cast<quint32>(i + 1),
                             QStringLiteral("AegisSim EIP SN%1")
                                 .arg(i + 1, 4, 10, QLatin1Char('0')));
            eip->setModel(makeModel([device]() -> std::int16_t& { return device->voutMv; },
                                    [device]() -> std::int16_t& { return device->ioutMa; }));
            if (!eip->listen(device->port)) {
                delete eip;
                delete device;
                continue;
            }
            device->eip = eip;
            devices_.append(device);
            continue;
        }

        auto* server = new QTcpServer;
        if (!server->listen(address, device->port)) {
            delete server;
            delete device;
            continue;
        }
        server->setParent(this);
        device->server = server;

        const int index = devices_.size();
        devices_.append(device);
        connect(server, &QTcpServer::newConnection, this, [this, index, server] {
            while (QTcpSocket* socket = server->nextPendingConnection())
                attachSocket(index, socket);
        });
    }

    if (!devices_.isEmpty())
        timer_->start();
    return devices_.size();
}

int FleetServer::connectionCount() const
{
    int count = 0;
    for (const Device* device : devices_)
        count += device->codecs.size() + device->buffers.size();
    return count;
}

void FleetServer::attachSocket(int index, QTcpSocket* socket)
{
    if (index < 0 || index >= devices_.size())
        return;

    Device* device = devices_.at(index);
    switch (device->protocol) {
    case aegis::core::fleet::Protocol::Custom: {
        auto* codec = new aegis::protocol::FrameCodec();
        device->codecs.insert(socket, codec);
        connect(socket, &QTcpSocket::readyRead, this,
                [this, index, socket] { onCustomReadyRead(index, socket); });
        break;
    }
    case aegis::core::fleet::Protocol::ModbusTcp:
        device->buffers.insert(socket, QByteArray());
        connect(socket, &QTcpSocket::readyRead, this,
                [this, index, socket] { onModbusReadyRead(index, socket); });
        break;
    case aegis::core::fleet::Protocol::Scpi:
        device->buffers.insert(socket, QByteArray());
        connect(socket, &QTcpSocket::readyRead, this,
                [this, index, socket] { onScpiReadyRead(index, socket); });
        break;
    default:
        return;
    }

    connect(socket, &QTcpSocket::disconnected, this, [this, index, socket] {
        if (index < 0 || index >= devices_.size())
            return;
        Device* owner = devices_.at(index);
        delete owner->codecs.take(socket);
        owner->buffers.remove(socket);
        socket->deleteLater();
    });
}

void FleetServer::onCustomReadyRead(int index, QTcpSocket* socket)
{
    if (index < 0 || index >= devices_.size())
        return;

    Device* device = devices_.at(index);
    auto* codec = device->codecs.value(socket);
    if (codec == nullptr)
        return;

    const QByteArray data = socket->readAll();
    codec->feed(reinterpret_cast<const std::uint8_t*>(data.constData()),
                static_cast<std::size_t>(data.size()),
                [this, device, socket](const aegis::protocol::Frame& frame) {
                    handleCustomFrame(*device, socket, frame);
                });
}

void FleetServer::onModbusReadyRead(int index, QTcpSocket* socket)
{
    if (index < 0 || index >= devices_.size())
        return;

    Device* device = devices_.at(index);
    QByteArray& buffer = device->buffers[socket];
    buffer.append(socket->readAll());

    while (!buffer.isEmpty()) {
        const auto* raw = reinterpret_cast<const std::uint8_t*>(buffer.constData());
        const std::size_t frameLength =
            aegis::protocol::modbus::tcpFrameLength(raw, static_cast<std::size_t>(buffer.size()));
        if (frameLength == 0 || static_cast<std::size_t>(buffer.size()) < frameLength)
            break;
        handleModbusFrame(*device, socket, buffer.left(static_cast<int>(frameLength)));
        buffer.remove(0, static_cast<int>(frameLength));
    }
}

void FleetServer::onScpiReadyRead(int index, QTcpSocket* socket)
{
    if (index < 0 || index >= devices_.size())
        return;

    Device* device = devices_.at(index);
    QByteArray& buffer = device->buffers[socket];
    buffer.append(socket->readAll());

    int newline = -1;
    while ((newline = buffer.indexOf('\n')) >= 0) {
        const QByteArray line = buffer.left(newline).trimmed();
        buffer.remove(0, newline + 1);
        if (!line.isEmpty())
            handleScpiLine(*device, socket, line);
    }
}

void FleetServer::onTick()
{
    const double frameTimestamp = elapsedSec_ * 1000.0;

    for (Device* device : devices_) {
        if (device->protocol != aegis::core::fleet::Protocol::Custom || device->codecs.isEmpty())
            continue; // 仅自定义协议需要主动上报；无连接时不产生数据

        std::vector<std::int16_t> interleaved;
        interleaved.reserve(static_cast<std::size_t>(kSamplesPerTick) * channelCount_);

        for (int i = 0; i < kSamplesPerTick; ++i) {
            const double t = elapsedSec_ + static_cast<double>(i) / (kSamplesPerTick / 0.1);
            for (int ch = 0; ch < channelCount_; ++ch) {
                double value = 0.0;
                if (ch == 0) {
                    value = device->voutMv + std::sin(2.0 * kPi * 50.0 * t) * 20.0;
                } else if (ch == 1) {
                    value = device->ioutMa + std::sin(2.0 * kPi * 10.0 * t) * 5.0;
                } else {
                    value = std::sin(2.0 * kPi * (5.0 + 0.1 * ch) * t) * 6000.0;
                }
                interleaved.push_back(clamp16(value));
            }
        }

        const auto payload = aegis::protocol::encodeDataPayload(
            static_cast<std::uint32_t>(frameTimestamp),
            interleaved.data(), interleaved.size());
        const auto bytes = aegis::protocol::FrameCodec::encode(
            aegis::protocol::Frame{device->seq++, aegis::protocol::FrameType::Data, payload});

        for (QTcpSocket* socket : device->codecs.keys()) {
            if (socket->state() == QAbstractSocket::ConnectedState) {
                socket->write(reinterpret_cast<const char*>(bytes.data()),
                              static_cast<qint64>(bytes.size()));
            }
        }
    }

    elapsedSec_ += static_cast<double>(kTickMs) / 1000.0;
}

void FleetServer::handleCustomFrame(Device& device, QTcpSocket* socket,
                                    const aegis::protocol::Frame& frame)
{
    using namespace aegis::protocol;

    if (frame.type == FrameType::Ping) {
        AckPayload ack;
        ack.command = 0x00;
        ack.status = 0;
        ack.measured = 0;
        writeCustomFrame(socket, FrameType::Ack, frame.seq, encodeAckPayload(ack));
        return;
    }

    // ---- 实时流式控制：设定值 → 1ms 轴模型推进 → 立即回发反馈 ----
    if (frame.type == FrameType::SetpointStream) {
        SetpointPayload setpoint;
        if (!decodeSetpointPayload(frame.payload, setpoint))
            return;

        Device::AxisState& axis = device.axes[setpoint.axis];
        double force = 0.0; // 净力（归一化，用于电流显示）

        switch (setpoint.mode) {
        case StreamMode::Torque: {
            // 上位机闭环：加速度指令，物理对象 dv/dt = acc - damp*v。
            const double acc = static_cast<double>(setpoint.value);
            axis.vel += (acc - kAxisDamp * axis.vel) * kAxisDt;
            force = acc - kAxisDamp * axis.vel;
            axis.enabled = true;
            break;
        }
        case StreamMode::Velocity: {
            // 设备本地一阶跟随（tau = 10ms）。
            const double target = static_cast<double>(setpoint.value);
            axis.vel += (target - axis.vel) * (kAxisDt / kAxisVelTau);
            force = (target - axis.vel) / kAxisVelTau;
            axis.enabled = true;
            break;
        }
        case StreamMode::Position: {
            // 预留：设备本地位置 P 闭环。
            const double error = static_cast<double>(setpoint.value) - axis.pos;
            const double velTarget =
                std::clamp(error * kAxisPosKp, -kAxisVelLimit, kAxisVelLimit);
            axis.vel += (velTarget - axis.vel) * (kAxisDt / kAxisVelTau);
            force = (velTarget - axis.vel) / kAxisVelTau;
            axis.enabled = true;
            break;
        }
        case StreamMode::Stop:
            axis.vel += (-kAxisDamp * axis.vel) * kAxisDt;
            force = -kAxisDamp * axis.vel;
            axis.enabled = false;
            break;
        }
        axis.pos += axis.vel * kAxisDt;

        FeedbackPayload feedback;
        feedback.streamSeq = setpoint.streamSeq;
        feedback.tUs = setpoint.tUs; // 回显设定值时间戳：上位机据此计算往返延迟
        feedback.pos = toAxisI32(axis.pos);
        feedback.vel = toAxisI32(axis.vel);
        feedback.current = clamp16(force * 0.1);
        feedback.status = 0;
        if (axis.enabled)
            feedback.status |= 0x01; // bit0 使能
        const bool inPosition =
            setpoint.mode == StreamMode::Position
            ? std::fabs(static_cast<double>(setpoint.value) - axis.pos) <= 10.0
            : std::fabs(axis.vel) <= 1.0; // 其余模式：已静止视为到位
        if (inPosition)
            feedback.status |= 0x04; // bit2 到位

        writeCustomFrame(socket, FrameType::FeedbackStream, frame.seq,
                         encodeFeedbackPayload(feedback));
        return;
    }

    if (frame.type != FrameType::Command)
        return;

    CommandPayload command;
    if (!decodeCommandPayload(frame.payload, command))
        return;

    if (command.command == CommandId::ReadVersion) {
        const std::vector<std::uint8_t> payload(device.identity.begin(), device.identity.end());
        writeCustomFrame(socket, FrameType::Info, frame.seq, payload);
        return;
    }

    AckPayload ack;
    ack.command = static_cast<std::uint8_t>(command.command);
    ack.status = 0;
    ack.measured = 0;

    switch (command.command) {
    case CommandId::SetVout:
        if (command.value < 0 || command.value > 15000)
            ack.status = 1;
        else
            device.voutMv = command.value;
        break;
    case CommandId::SetIout:
        if (command.value < 0 || command.value > 5000)
            ack.status = 1;
        else
            device.ioutMa = command.value;
        break;
    case CommandId::ReadMeasure:
        ack.measured = readChannel(device, command.channel);
        break;
    case CommandId::Reset:
        device.voutMv = 5000;
        device.ioutMa = 1000;
        break;
    default:
        ack.status = 3; // 不支持的命令
        break;
    }

    writeCustomFrame(socket, FrameType::Ack, frame.seq, encodeAckPayload(ack));
}

void FleetServer::handleModbusFrame(Device& device, QTcpSocket* socket, const QByteArray& frame)
{
    const auto* d = reinterpret_cast<const std::uint8_t*>(frame.constData());
    const std::size_t size = static_cast<std::size_t>(frame.size());
    if (size < 9)
        return;

    const std::uint8_t function = d[7];
    QByteArray response;
    response.append(frame.left(7)); // 事务号 + 协议号 + 长度（稍后回填）+ 单元号

    if (function == 0x03 || function == 0x04) {
        if (size < 12)
            return;
        const std::uint16_t start = static_cast<std::uint16_t>((d[8] << 8) | d[9]);
        const std::uint16_t quantity = static_cast<std::uint16_t>((d[10] << 8) | d[11]);
        if (quantity == 0 || quantity > 125) {
            response.append(static_cast<char>(function | 0x80));
            response.append(static_cast<char>(0x03));
        } else {
            const auto valueAt = [&device](int address) -> std::uint16_t {
                switch (address) {
                case 0:
                    return static_cast<std::uint16_t>(device.voutMv);
                case 1:
                    return static_cast<std::uint16_t>(device.ioutMa);
                case 2:
                    return 250;
                default:
                    return 0;
                }
            };
            response.append(static_cast<char>(function));
            response.append(static_cast<char>(quantity * 2));
            for (std::uint16_t offset = 0; offset < quantity; ++offset)
                appendU16Be(response, valueAt(start + offset));
        }
    } else if (function == 0x06) {
        if (size < 12)
            return;
        const std::uint16_t address = static_cast<std::uint16_t>((d[8] << 8) | d[9]);
        const std::uint16_t value = static_cast<std::uint16_t>((d[10] << 8) | d[11]);
        if (address == 0)
            device.voutMv = static_cast<std::int16_t>(value);
        else if (address == 1)
            device.ioutMa = static_cast<std::int16_t>(value);
        response.append(static_cast<char>(function));
        appendU16Be(response, address);
        appendU16Be(response, value);
    } else if (function == 0x2B) {
        // FC43/MEI 14：Read Device Identification（发现扫描用，只读）。
        if (size < 11)
            return;
        const std::uint8_t mei = d[8];
        const std::uint8_t readCode = d[9];
        if (mei != 0x0E || readCode != 0x01) {
            response.append(static_cast<char>(function | 0x80));
            response.append(static_cast<char>(0x01));
        } else {
            // 产品代码使用设备序列号，保证 100 台 Modbus 设备可被区分。
            const QByteArray productCode = device.identity.split(',').value(2);
            const QByteArray revision = QByteArray::fromHex("0100");
            struct Object {
                std::uint8_t id;
                QByteArray value;
            };
            const Object objects[] = {
                {0x00, QByteArrayLiteral("AegisSim")},
                {0x01, productCode},
                {0x02, revision},
                {0x04, QByteArrayLiteral("AegisSim Modbus")},
                {0x05, QByteArrayLiteral("AegisSim MB-TCP")},
            };
            response.append(static_cast<char>(0x2B));
            response.append(static_cast<char>(0x0E));
            response.append(static_cast<char>(0x01));
            response.append(static_cast<char>(0x01)); // conformity：basic
            response.append(static_cast<char>(0x00)); // more follows
            response.append(static_cast<char>(0x00)); // next object id
            response.append(static_cast<char>(sizeof(objects) / sizeof(objects[0])));
            for (const Object& object : objects) {
                response.append(static_cast<char>(object.id));
                response.append(static_cast<char>(object.value.size()));
                response.append(object.value);
            }
        }
    } else {
        response.append(static_cast<char>(function | 0x80));
        response.append(static_cast<char>(0x01)); // 非法功能码
    }

    // 回填 MBAP 长度（单元号 + PDU，不含前 6 字节）。
    const std::uint16_t mbapLength = static_cast<std::uint16_t>(response.size() - 6);
    response[4] = static_cast<char>((mbapLength >> 8) & 0xFF);
    response[5] = static_cast<char>(mbapLength & 0xFF);

    if (socket->state() == QAbstractSocket::ConnectedState)
        socket->write(response);
}

void FleetServer::handleScpiLine(Device& device, QTcpSocket* socket, const QByteArray& line)
{
    const QString command = QString::fromLatin1(line).trimmed().toUpper();
    if (command.isEmpty())
        return;

    auto reply = [socket](const QString& text) {
        if (socket->state() == QAbstractSocket::ConnectedState)
            socket->write(text.toLatin1() + '\n');
    };

    if (command == QLatin1String("*IDN?")) {
        reply(QString::fromLatin1(device.identity));
    } else if (command == QLatin1String("*RST")) {
        device.voutMv = 5000;
        device.ioutMa = 1000;
    } else if (command.startsWith(QLatin1String("MEAS:VOLT"))) {
        reply(QString::number(device.voutMv / 1000.0, 'f', 6));
    } else if (command.startsWith(QLatin1String("MEAS:CURR"))) {
        reply(QString::number(device.ioutMa / 1000.0, 'f', 6));
    } else if (command.startsWith(QLatin1String("SOUR:VOLT"))) {
        device.voutMv = clamp16(command.section(QLatin1Char(' '), 1).toDouble() * 1000.0);
    } else if (command.startsWith(QLatin1String("SOUR:CURR"))) {
        device.ioutMa = clamp16(command.section(QLatin1Char(' '), 1).toDouble() * 1000.0);
    } else if (command.endsWith(QLatin1Char('?'))) {
        reply(QStringLiteral("0"));
    }
}

void FleetServer::writeCustomFrame(QTcpSocket* socket, aegis::protocol::FrameType type,
                                   quint16 seq, const std::vector<std::uint8_t>& payload)
{
    if (socket == nullptr || socket->state() != QAbstractSocket::ConnectedState)
        return;

    const auto bytes = aegis::protocol::FrameCodec::encode(
        aegis::protocol::Frame{seq, type, payload});
    socket->write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<qint64>(bytes.size()));
}

std::int16_t FleetServer::readChannel(const Device& device, int channel) const
{
    switch (channel) {
    case 0:
        return device.voutMv;
    case 1:
        return device.ioutMa;
    default:
        return 0;
    }
}

} // namespace aegis::sim
