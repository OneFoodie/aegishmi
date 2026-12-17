#include "fleet_server.h"

#include "protocol/crc16.h"
#include "protocol/frame.h"
#include "protocol/frame_codec.h"
#include "protocol/modbus.h"
#include "servers/eip_server.h"
#include "servers/mqtt_broker.h"
#include "sim_model.h"

#include <QAbstractSocket>
#include <QDebug>
#include <QHostAddress>
#include <QMetaObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <functional>

namespace aegis::sim {

namespace {

constexpr int kTickMs = 100;        // 集群设备统一 10 Hz 上报
constexpr int kSamplesPerTick = 10; // 每批 10 点（等效 100 Hz 采样）
constexpr double kPi = 3.14159265358979323846;

// ---- 1ms 轴模型（与 src/control/motion_controller.cpp 的级联 PID 配套）----
constexpr double kAxisDt = 0.001;
constexpr double kAxisDamp = 2.0;
constexpr double kAxisVelTau = 0.010;
constexpr double kAxisPosKp = 20.0;
constexpr double kAxisVelLimit = 20000.0;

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

// =============================================================================
// FleetShard —— 单分片：独立事件循环/监听组/10Hz 定时发送
// =============================================================================
class FleetShard : public QObject {
public:
    explicit FleetShard(const aegis::core::DeviceConfig& config)
        : channelCount_(std::clamp(config.channelCount, 1,
                                   aegis::core::DeviceConfig::kMaxChannels))
    {
    }

    ~FleetShard() override { cleanup(); }

    void initInThread()
    {
        timer_ = new QTimer(this);
        timer_->setTimerType(Qt::PreciseTimer);
        timer_->setInterval(kTickMs);
        connect(timer_, &QTimer::timeout, this, [this] { onTick(); });
    }

    int listenRange(const QHostAddress& address, quint16 basePort, int count,
                    int shardIndex, int shardCount)
    {
        devices_.reserve(count / qMax(1, shardCount) + 1);
        for (int i = shardIndex; i < count; i += shardCount) {
            const int portNumber = static_cast<int>(basePort) + i;
            if (portNumber <= 0 || portNumber > 65535)
                break;

            const auto protocol = aegis::core::fleet::protocolAt(i);
            auto* device = new Device;
            device->port = static_cast<quint16>(portNumber);
            device->protocol = protocol;
            device->identity = QByteArrayLiteral("AegisSim,DMM,SN")
                + QByteArray::number(i + 1).rightJustified(4, '0')
                + QByteArrayLiteral(",1.0");

            if (protocol == aegis::core::fleet::Protocol::Mqtt) {
                auto* broker = new MqttBroker(nullptr);
                broker->setIdentity(QStringLiteral("AegisSim"),
                                    QStringLiteral("AegisSim MQTT"),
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
                auto* eip = new EipServer(nullptr);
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

            auto* server = new QTcpServer();
            if (!server->listen(address, device->port)) {
                delete server;
                delete device;
                continue;
            }
            device->server = server;
            devices_.append(device);
            Device* target = device;
            connect(server, &QTcpServer::newConnection, this, [this, target, server] {
                while (QTcpSocket* socket = server->nextPendingConnection())
                    attachSocket(target, socket);
            });
        }

        if (!devices_.isEmpty() && timer_ != nullptr && !timer_->isActive())
            timer_->start();
        return devices_.size();
    }

    int connectionCount() const
    {
        int count = 0;
        for (const Device* device : devices_)
            count += device->codecs.size() + device->buffers.size();
        return count;
    }

    void cleanup()
    {
        if (timer_ != nullptr) {
            timer_->stop();
            delete timer_;
            timer_ = nullptr;
        }
        for (Device* device : devices_) {
            for (aegis::protocol::FrameCodec* codec : device->codecs)
                delete codec;
            device->codecs.clear();
            if (device->server != nullptr) {
                device->server->disconnect(this);
                device->server->close();
                delete device->server;
                device->server = nullptr;
            }
            if (device->mqtt != nullptr) {
                device->mqtt->stop();
                delete device->mqtt;
                device->mqtt = nullptr;
            }
            if (device->eip != nullptr) {
                device->eip->stop();
                delete device->eip;
                device->eip = nullptr;
            }
            delete device;
        }
        devices_.clear();
    }

private:
    struct Device {
        quint16 port = 0;
        aegis::core::fleet::Protocol protocol = aegis::core::fleet::Protocol::Custom;
        QByteArray identity;
        std::int16_t voutMv = 5000;
        std::int16_t ioutMa = 1000;
        quint16 seq = 0;
        struct AxisState {
            double pos = 0.0;
            double vel = 0.0;
            bool enabled = false;
        };
        QHash<int, AxisState> axes;
        QTcpServer* server = nullptr;
        QHash<QTcpSocket*, aegis::protocol::FrameCodec*> codecs;
        QHash<QTcpSocket*, QByteArray> buffers;
        MqttBroker* mqtt = nullptr;
        EipServer* eip = nullptr;
        std::vector<std::int16_t> samples;   // 复用的采样缓冲
        std::vector<std::uint8_t> frame;     // 复用的发送帧缓冲
    };

    void attachSocket(Device* device, QTcpSocket* socket)
    {
        if (device == nullptr || socket == nullptr)
            return;
        switch (device->protocol) {
        case aegis::core::fleet::Protocol::Custom: {
            auto* codec = new aegis::protocol::FrameCodec();
            device->codecs.insert(socket, codec);
            connect(socket, &QTcpSocket::readyRead, this,
                    [this, device, socket] { onCustomReadyRead(device, socket); });
            break;
        }
        case aegis::core::fleet::Protocol::ModbusTcp:
            device->buffers.insert(socket, QByteArray());
            connect(socket, &QTcpSocket::readyRead, this,
                    [this, device, socket] { onModbusReadyRead(device, socket); });
            break;
        case aegis::core::fleet::Protocol::Scpi:
            device->buffers.insert(socket, QByteArray());
            connect(socket, &QTcpSocket::readyRead, this,
                    [this, device, socket] { onScpiReadyRead(device, socket); });
            break;
        default:
            return;
        }

        connect(socket, &QTcpSocket::disconnected, this, [device, socket] {
            delete device->codecs.take(socket);
            device->buffers.remove(socket);
            socket->deleteLater();
        });
    }

    void onCustomReadyRead(Device* device, QTcpSocket* socket)
    {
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

    void onModbusReadyRead(Device* device, QTcpSocket* socket)
    {
        QByteArray& buffer = device->buffers[socket];
        buffer.append(socket->readAll());
        while (!buffer.isEmpty()) {
            const auto* raw = reinterpret_cast<const std::uint8_t*>(buffer.constData());
            const std::size_t frameLength = aegis::protocol::modbus::tcpFrameLength(
                raw, static_cast<std::size_t>(buffer.size()));
            if (frameLength == 0 || static_cast<std::size_t>(buffer.size()) < frameLength)
                break;
            handleModbusFrame(*device, socket, buffer.left(static_cast<int>(frameLength)));
            buffer.remove(0, static_cast<int>(frameLength));
        }
    }

    void onScpiReadyRead(Device* device, QTcpSocket* socket)
    {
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

    void onTick()
    {
        const double frameTimestamp = elapsedSec_ * 1000.0;
        for (Device* device : devices_) {
            if (device->protocol != aegis::core::fleet::Protocol::Custom
                || device->codecs.isEmpty()) {
                continue;
            }

            const int channels = channelCount_;
            const std::size_t totalSamples =
                static_cast<std::size_t>(kSamplesPerTick) * channels;
            device->samples.resize(totalSamples);
            std::int16_t* out = device->samples.data();
            for (int i = 0; i < kSamplesPerTick; ++i) {
                const double t = elapsedSec_ + static_cast<double>(i) / (kSamplesPerTick / 0.1);
                for (int ch = 0; ch < channels; ++ch) {
                    double value = 0.0;
                    if (ch == 0) {
                        value = device->voutMv + std::sin(2.0 * kPi * 50.0 * t) * 20.0;
                    } else if (ch == 1) {
                        value = device->ioutMa + std::sin(2.0 * kPi * 10.0 * t) * 5.0;
                    } else {
                        value = std::sin(2.0 * kPi * (5.0 + 0.1 * ch) * t) * 6000.0;
                    }
                    out[static_cast<std::size_t>(i) * channels + ch] = clamp16(value);
                }
            }

            // 预分配复用缓冲：AA55 | len | seq | type | timestamp | samples | crc
            const std::size_t payloadLen = 4 + totalSamples * 2;
            const std::size_t totalLen = aegis::protocol::kFrameOverhead + payloadLen;
            device->frame.resize(totalLen);
            std::uint8_t* bytes = device->frame.data();
            bytes[0] = aegis::protocol::kHeader0;
            bytes[1] = aegis::protocol::kHeader1;
            bytes[2] = static_cast<std::uint8_t>(payloadLen & 0xFF);
            bytes[3] = static_cast<std::uint8_t>((payloadLen >> 8) & 0xFF);
            bytes[4] = static_cast<std::uint8_t>(device->seq & 0xFF);
            bytes[5] = static_cast<std::uint8_t>((device->seq >> 8) & 0xFF);
            bytes[6] = static_cast<std::uint8_t>(aegis::protocol::FrameType::Data);
            const auto ts = static_cast<std::uint32_t>(frameTimestamp);
            bytes[7] = static_cast<std::uint8_t>(ts & 0xFF);
            bytes[8] = static_cast<std::uint8_t>((ts >> 8) & 0xFF);
            bytes[9] = static_cast<std::uint8_t>((ts >> 16) & 0xFF);
            bytes[10] = static_cast<std::uint8_t>((ts >> 24) & 0xFF);
            std::uint8_t* dst = bytes + 11;
            for (std::size_t i = 0; i < totalSamples; ++i) {
                const auto v = static_cast<std::uint16_t>(device->samples[i]);
                dst[i * 2] = static_cast<std::uint8_t>(v & 0xFF);
                dst[i * 2 + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
            }
            const std::uint16_t crc = aegis::protocol::crc16(bytes + 2, totalLen - 4);
            bytes[totalLen - 2] = static_cast<std::uint8_t>(crc & 0xFF);
            bytes[totalLen - 1] = static_cast<std::uint8_t>((crc >> 8) & 0xFF);
            ++device->seq;

            const char* raw = reinterpret_cast<const char*>(device->frame.data());
            const qint64 size = static_cast<qint64>(device->frame.size());
            for (auto it = device->codecs.constBegin(); it != device->codecs.constEnd(); ++it) {
                QTcpSocket* socket = it.key();
                if (socket->state() == QAbstractSocket::ConnectedState)
                    socket->write(raw, size);
            }
        }
        elapsedSec_ += static_cast<double>(kTickMs) / 1000.0;
    }

    void writeCustomFrame(QTcpSocket* socket, aegis::protocol::FrameType type,
                          quint16 seq, const std::vector<std::uint8_t>& payload)
    {
        if (socket == nullptr || socket->state() != QAbstractSocket::ConnectedState)
            return;
        const auto bytes = aegis::protocol::FrameCodec::encode(
            aegis::protocol::Frame{seq, type, payload});
        socket->write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<qint64>(bytes.size()));
    }

    std::int16_t readChannel(const Device& device, int channel) const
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

    void handleCustomFrame(Device& device, QTcpSocket* socket,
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

        if (frame.type == FrameType::SetpointStream) {
            SetpointPayload setpoint;
            if (!decodeSetpointPayload(frame.payload, setpoint))
                return;
            Device::AxisState& axis = device.axes[setpoint.axis];
            double force = 0.0;
            switch (setpoint.mode) {
            case StreamMode::Torque: {
                const double acc = static_cast<double>(setpoint.value);
                axis.vel += (acc - kAxisDamp * axis.vel) * kAxisDt;
                force = acc - kAxisDamp * axis.vel;
                axis.enabled = true;
                break;
            }
            case StreamMode::Velocity: {
                const double target = static_cast<double>(setpoint.value);
                axis.vel += (target - axis.vel) * (kAxisDt / kAxisVelTau);
                force = (target - axis.vel) / kAxisVelTau;
                axis.enabled = true;
                break;
            }
            case StreamMode::Position: {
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
            feedback.tUs = setpoint.tUs;
            feedback.pos = toAxisI32(axis.pos);
            feedback.vel = toAxisI32(axis.vel);
            feedback.current = clamp16(force * 0.1);
            feedback.status = 0;
            if (axis.enabled)
                feedback.status |= 0x01;
            const bool inPosition =
                setpoint.mode == StreamMode::Position
                ? std::fabs(static_cast<double>(setpoint.value) - axis.pos) <= 10.0
                : std::fabs(axis.vel) <= 1.0;
            if (inPosition)
                feedback.status |= 0x04;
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
            const std::vector<std::uint8_t> payload(device.identity.begin(),
                                                    device.identity.end());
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
            ack.status = 3;
            break;
        }
        writeCustomFrame(socket, FrameType::Ack, frame.seq, encodeAckPayload(ack));
    }

    void handleModbusFrame(Device& device, QTcpSocket* socket, const QByteArray& frame)
    {
        const auto* d = reinterpret_cast<const std::uint8_t*>(frame.constData());
        const std::size_t size = static_cast<std::size_t>(frame.size());
        if (size < 9)
            return;
        const std::uint8_t function = d[7];
        QByteArray response;
        response.append(frame.left(7));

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
            if (size < 11)
                return;
            const std::uint8_t mei = d[8];
            const std::uint8_t readCode = d[9];
            if (mei != 0x0E || readCode != 0x01) {
                response.append(static_cast<char>(function | 0x80));
                response.append(static_cast<char>(0x01));
            } else {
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
                response.append(static_cast<char>(0x01));
                response.append(static_cast<char>(0x00));
                response.append(static_cast<char>(0x00));
                response.append(static_cast<char>(sizeof(objects) / sizeof(objects[0])));
                for (const Object& object : objects) {
                    response.append(static_cast<char>(object.id));
                    response.append(static_cast<char>(object.value.size()));
                    response.append(object.value);
                }
            }
        } else {
            response.append(static_cast<char>(function | 0x80));
            response.append(static_cast<char>(0x01));
        }

        const std::uint16_t mbapLength = static_cast<std::uint16_t>(response.size() - 6);
        response[4] = static_cast<char>((mbapLength >> 8) & 0xFF);
        response[5] = static_cast<char>(mbapLength & 0xFF);
        if (socket->state() == QAbstractSocket::ConnectedState)
            socket->write(response);
    }

    void handleScpiLine(Device& device, QTcpSocket* socket, const QByteArray& line)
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

    int channelCount_ = aegis::core::DeviceConfig::kDefaultChannelCount;
    QVector<Device*> devices_;
    QTimer* timer_ = nullptr;
    double elapsedSec_ = 0.0;
};

// =============================================================================
// FleetServer 门面
// =============================================================================
FleetServer::FleetServer(const aegis::core::DeviceConfig& config, QObject* parent)
    : QObject(parent)
    , config_(config)
{
}

FleetServer::~FleetServer()
{
    shutdownShards();
}

void FleetServer::shutdownShards()
{
    for (int i = 0; i < shards_.size(); ++i) {
        FleetShard* shard = shards_.at(i);
        QThread* thread = threads_.at(i);
        if (shard != nullptr && thread != nullptr && thread->isRunning()) {
            QMetaObject::invokeMethod(shard, [shard] { shard->cleanup(); },
                                      Qt::BlockingQueuedConnection);
        }
        if (thread != nullptr) {
            thread->quit();
            thread->wait(3000);
        }
        delete shard;
        delete thread;
    }
    shards_.clear();
    threads_.clear();
    deviceCount_ = 0;
}

int FleetServer::listen(const QHostAddress& address, quint16 basePort, int count)
{
    if (count <= 0)
        return 0;
    shutdownShards();

    const int cores = QThread::idealThreadCount();
    int shards = shardCount_ > 0 ? shardCount_ : qBound(2, qMax(1, cores) / 4, 4);
    shards = qBound(1, shards, count);

    int total = 0;
    for (int i = 0; i < shards; ++i) {
        auto* shard = new FleetShard(config_);
        auto* thread = new QThread();
        thread->setObjectName(QStringLiteral("AegisFleetShard-%1").arg(i));
        shard->moveToThread(thread);
        thread->start();

        int started = 0;
        QMetaObject::invokeMethod(shard, [&] {
            shard->initInThread();
            started = shard->listenRange(address, basePort, count, i, shards);
        }, Qt::BlockingQueuedConnection);
        shards_.append(shard);
        threads_.append(thread);
        total += started;
    }
    deviceCount_ = total;
    return total;
}

int FleetServer::connectionCount() const
{
    int count = 0;
    for (FleetShard* shard : shards_)
        if (shard != nullptr)
            count += shard->connectionCount();
    return count;
}

} // namespace aegis::sim
