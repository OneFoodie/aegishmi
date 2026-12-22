// =============================================================================
// tst_engine_handlers.cpp —— v2 协议处理器端到端测试
//
// 覆盖：自定义帧（含坏 CRC 帧）、Modbus TCP、SCPI、MQTT、EtherNet/IP 的
// 连接→解码入队→命令下发→版本读取闭环。
// =============================================================================
#include <QtTest>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QHash>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QTimer>

#include <atomic>
#include <functional>
#include <thread>

#include "core/device_config.h"
#include "engine/facade/engine_facade.h"
#include "protocol/frame.h"
#include "protocol/frame_codec.h"
#include "protocol/modbus.h"
#include "servers/eip_server.h"
#include "servers/mqtt_broker.h"

using namespace aegis;

namespace {

void pumpEvents(int ms)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        QThread::msleep(5);
    }
}

service::LinkSpec makeSpec(const QString& protocol, quint16 port,
                           const QString& query = QString())
{
    service::LinkSpec spec;
    spec.id = QStringLiteral("main");
    spec.role = QStringLiteral("main");
    spec.protocol = protocol;
    spec.host = QStringLiteral("127.0.0.1");
    spec.port = port;
    spec.scpiQuery = query.isEmpty() ? QStringLiteral("MEAS:VOLT:DC?") : query;
    spec.scpiPollMs = 80;
    spec.scpiScale = 1.0;
    spec.autoConnect = true;
    return spec;
}

// ---- 自定义帧假设备 ----
class CustomTestServer : public QObject {
public:
    explicit CustomTestServer(QObject* parent = nullptr)
        : QObject(parent)
    {
        server_.listen(QHostAddress::LocalHost, 0);
        connect(&server_, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* socket = server_.nextPendingConnection()) {
                codecs_.insert(socket, new protocol::FrameCodec());
                connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                    const QByteArray data = socket->readAll();
                    protocol::FrameCodec* codec = codecs_.value(socket);
                    if (codec == nullptr)
                        return;
                    codec->feed(reinterpret_cast<const std::uint8_t*>(data.constData()),
                                static_cast<std::size_t>(data.size()),
                                [this, socket](const protocol::Frame& frame) {
                                    handleFrame(socket, frame);
                                });
                });
                connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
                    delete codecs_.take(socket);
                    socket->deleteLater();
                });
            }
        });
        timer_.setInterval(60);
        connect(&timer_, &QTimer::timeout, this, [this] { sendData(); });
        timer_.start();
    }

    ~CustomTestServer() override
    {
        const auto sockets = codecs_.keys();
        for (QTcpSocket* socket : sockets)
            socket->disconnect(this);
        qDeleteAll(codecs_);
        codecs_.clear();
    }
    quint16 port() const { return server_.serverPort(); }

private:
    void writeFrame(QTcpSocket* socket, protocol::FrameType type, quint16 seq,
                    const std::vector<std::uint8_t>& payload)
    {
        const auto bytes = protocol::FrameCodec::encode(
            protocol::Frame{seq, type, payload});
        socket->write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<qint64>(bytes.size()));
    }

    void sendData()
    {
        if (updates_++ == 1 && !codecs_.isEmpty()) {
            // 先发一帧 CRC 损坏的数据，验证处理器计数并丢弃坏帧。
            const auto bytes = protocol::FrameCodec::encode(protocol::Frame{
                1, protocol::FrameType::Data, std::vector<std::uint8_t>(10, 0)});
            QByteArray broken(reinterpret_cast<const char*>(bytes.data()),
                              static_cast<int>(bytes.size()));
            if (!broken.isEmpty())
                broken[broken.size() - 1] = static_cast<char>(broken.at(broken.size() - 1) ^ 0xFF);
            for (QTcpSocket* socket : codecs_.keys())
                socket->write(broken);
        }
        if (codecs_.isEmpty())
            return;
        std::vector<std::int16_t> samples;
        for (int i = 0; i < 2; ++i) {
            samples.insert(samples.end(), {5000, 1000, 250, 0, 0, 0});
        }
        const auto payload = protocol::encodeDataPayload(
            static_cast<std::uint32_t>(updates_ * 60), samples.data(), samples.size());
        for (QTcpSocket* socket : codecs_.keys())
            writeFrame(socket, protocol::FrameType::Data, seq_++, payload);
    }

    void handleFrame(QTcpSocket* socket, const protocol::Frame& frame)
    {
        using namespace aegis::protocol;
        if (frame.type == FrameType::Ping) {
            AckPayload ack;
            writeFrame(socket, FrameType::Ack, frame.seq, encodeAckPayload(ack));
            return;
        }
        if (frame.type != FrameType::Command)
            return;
        CommandPayload command;
        if (!decodeCommandPayload(frame.payload, command))
            return;
        if (command.command == CommandId::ReadVersion) {
            const QByteArray text = QByteArrayLiteral("AegisTest,Custom,1.0");
            writeFrame(socket, FrameType::Info, frame.seq,
                       std::vector<std::uint8_t>(text.begin(), text.end()));
            return;
        }
        AckPayload ack;
        ack.command = static_cast<std::uint8_t>(command.command);
        writeFrame(socket, FrameType::Ack, frame.seq, encodeAckPayload(ack));
    }

    QTcpServer server_;
    QHash<QTcpSocket*, protocol::FrameCodec*> codecs_;
    QTimer timer_;
    quint16 seq_ = 1;
    int updates_ = 0;
};

// ---- Modbus TCP 假设备 ----
class ModbusTestServer : public QObject {
public:
    explicit ModbusTestServer(QObject* parent = nullptr)
        : QObject(parent)
    {
        server_.listen(QHostAddress::LocalHost, 0);
        connect(&server_, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* socket = server_.nextPendingConnection()) {
                buffers_.insert(socket, QByteArray());
                connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                    QByteArray& buffer = buffers_[socket];
                    buffer.append(socket->readAll());
                    while (!buffer.isEmpty()) {
                        const auto* raw = reinterpret_cast<const std::uint8_t*>(buffer.constData());
                        const std::size_t len = protocol::modbus::tcpFrameLength(
                            raw, static_cast<std::size_t>(buffer.size()));
                        if (len == 0 || static_cast<std::size_t>(buffer.size()) < len)
                            break;
                        handleFrame(socket, buffer.left(static_cast<int>(len)));
                        buffer.remove(0, static_cast<int>(len));
                    }
                });
                connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
                    buffers_.remove(socket);
                    socket->deleteLater();
                });
            }
        });
    }

    quint16 port() const { return server_.serverPort(); }

    ~ModbusTestServer() override
    {
        const auto sockets = buffers_.keys();
        for (QTcpSocket* socket : sockets)
            socket->disconnect(this);
        buffers_.clear();
    }

private:
    void handleFrame(QTcpSocket* socket, const QByteArray& frame)
    {
        const auto* d = reinterpret_cast<const std::uint8_t*>(frame.constData());
        const quint16 tx = static_cast<quint16>((d[0] << 8) | d[1]);
        const quint8 unit = d[6];
        const quint8 func = d[7];

        QByteArray response;
        auto putU16 = [&response](quint16 v) {
            response.append(static_cast<char>((v >> 8) & 0xFF));
            response.append(static_cast<char>(v & 0xFF));
        };
        putU16(tx);
        putU16(0);
        putU16(0); // 占位长度
        response.append(static_cast<char>(unit));

        if (func == 0x03 || func == 0x04) {
            const quint16 start = static_cast<quint16>((d[8] << 8) | d[9]);
            const quint16 qty = static_cast<quint16>((d[10] << 8) | d[11]);
            QVector<quint16> regs;
            if (start == 0x0100) {
                const QByteArray text = QByteArrayLiteral("AegisTest,MB,1.0");
                QByteArray padded = text;
                padded.resize(24, '\0');
                for (int i = 0; i < 12; ++i) {
                    regs.append(static_cast<quint16>(
                        (static_cast<quint8>(padded.at(i * 2)) << 8)
                        | static_cast<quint8>(padded.at(i * 2 + 1))));
                }
            } else {
                regs = {5000, 1000, 250, 0, 0, 0};
            }
            response.append(static_cast<char>(func));
            response.append(static_cast<char>(qty * 2));
            for (quint16 i = 0; i < qty; ++i)
                putU16(i < regs.size() ? regs.at(i) : 0);
        } else if (func == 0x06) {
            response.append(static_cast<char>(func));
            response.append(frame.mid(8, 4));
        } else {
            response.append(static_cast<char>(func | 0x80));
            response.append(static_cast<char>(0x01));
        }

        const quint16 length = static_cast<quint16>(response.size() - 6);
        response[4] = static_cast<char>((length >> 8) & 0xFF);
        response[5] = static_cast<char>(length & 0xFF);
        socket->write(response);
    }

    QTcpServer server_;
    QHash<QTcpSocket*, QByteArray> buffers_;
};

// ---- SCPI 假仪器 ----
class ScpiTestServer : public QObject {
public:
    explicit ScpiTestServer(QObject* parent = nullptr)
        : QObject(parent)
    {
        server_.listen(QHostAddress::LocalHost, 0);
        connect(&server_, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* socket = server_.nextPendingConnection()) {
                buffers_.insert(socket, QByteArray());
                connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                    QByteArray& buffer = buffers_[socket];
                    buffer.append(socket->readAll());
                    int pos = -1;
                    while ((pos = buffer.indexOf('\n')) >= 0) {
                        const QString line = QString::fromLatin1(buffer.left(pos)).trimmed();
                        buffer.remove(0, pos + 1);
                        const QString upper = line.toUpper();
                        if (upper == QLatin1String("*IDN?"))
                            socket->write("AegisTest,SCPI,1.0\n");
                        else if (upper.startsWith(QLatin1String("MEAS")))
                            socket->write("5.000000\n");
                        else if (upper.endsWith(QLatin1Char('?')))
                            socket->write("0\n");
                    }
                });
                connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
                    buffers_.remove(socket);
                    socket->deleteLater();
                });
            }
        });
    }

    quint16 port() const { return server_.serverPort(); }

    ~ScpiTestServer() override
    {
        const auto sockets = buffers_.keys();
        for (QTcpSocket* socket : sockets)
            socket->disconnect(this);
        buffers_.clear();
    }

private:
    QTcpServer server_;
    QHash<QTcpSocket*, QByteArray> buffers_;
};

} // namespace

class TstEngineHandlers : public QObject {
    Q_OBJECT

private slots:
    void allProtocolsConnectDecodeAndRespond();
};

void TstEngineHandlers::allProtocolsConnectDecodeAndRespond()
{
    CustomTestServer custom;
    ModbusTestServer modbus;
    ScpiTestServer scpi;
    sim::MqttBroker mqtt;
    mqtt.setIdentity(QStringLiteral("AegisTest"), QStringLiteral("MQTT"),
                     QStringLiteral("123"), QStringLiteral("1.0"));
    QVERIFY(mqtt.listen(0));
    sim::EipServer eip;
    eip.setIdentity(4321, QStringLiteral("AegisTest EIP 4321"));
    QVERIFY(eip.listen(0));

    engine::EngineFacade facade;
    facade.start(2);
    facade.setSinks(nullptr, nullptr, QString());
    const core::DeviceConfig config = core::DeviceConfig::make(6, 100);

    const quint32 kCustom = facade.registerLink(
        QStringLiteral("custom"), QStringLiteral("main"), QStringLiteral("Custom"),
        QStringLiteral("main"), true, makeSpec(QStringLiteral("custom"), custom.port()),
        config);
    const quint32 kModbus = facade.registerLink(
        QStringLiteral("modbus"), QStringLiteral("main"), QStringLiteral("Modbus"),
        QStringLiteral("main"), true, makeSpec(QStringLiteral("modbusTcp"), modbus.port()),
        config);
    const quint32 kScpi = facade.registerLink(
        QStringLiteral("scpi"), QStringLiteral("main"), QStringLiteral("SCPI"),
        QStringLiteral("main"), true, makeSpec(QStringLiteral("scpi"), scpi.port()),
        config);
    const quint32 kMqtt = facade.registerLink(
        QStringLiteral("mqtt"), QStringLiteral("main"), QStringLiteral("MQTT"),
        QStringLiteral("main"), true, makeSpec(QStringLiteral("mqtt"), mqtt.port()),
        config);
    const quint32 kEip = facade.registerLink(
        QStringLiteral("eip"), QStringLiteral("main"), QStringLiteral("EIP"),
        QStringLiteral("main"), true,
        makeSpec(QStringLiteral("ethernetIp"), eip.port()), config);

    facade.connectAll();
    const QVector<quint32> keys{kCustom, kModbus, kScpi, kMqtt, kEip};
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
        for (const quint32 key : keys) {
            if (!facade.isLinkConnected(key) || facade.linkStats(key).frames == 0)
                return false;
        }
        return true;
    })(), 6000);

    // 自定义协议坏 CRC 帧应计数并丢弃，同时正常数据继续解析。
    QVERIFY(facade.linkStats(kCustom).crcErrors >= 1);
    QVERIFY(facade.linkStats(kCustom).frames > 0);

    // 命令/查询会阻塞等待应答；假设备运行在测试主线程，因此在工作线程阻塞、主线程继续泵事件。
    auto runBlocking = [&](const std::function<bool()>& fn) {
        std::atomic<bool> done{false};
        bool result = false;
        std::thread worker([&] {
            result = fn();
            done.store(true);
        });
        QElapsedTimer timer;
        timer.start();
        while (!done.load() && timer.elapsed() < 5000) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            QThread::msleep(2);
        }
        worker.join();
        return result;
    };

    // 各协议版本读取。
    auto query = [&](quint32 key, const QString& cmd, const QString& prefix) {
        QString value;
        QString error;
        bool ok = false;
        const bool returned = runBlocking([&] {
            ok = facade.queryText(key, cmd, 1500, &value, &error);
            return ok;
        });
        QVERIFY2(returned && ok,
                 qPrintable(error.isEmpty() ? QStringLiteral("query timeout") : error));
        QVERIFY2(value.startsWith(prefix),
                 qPrintable(QStringLiteral("%1 != %2").arg(value, prefix)));
    };
    query(kCustom, QString(), QStringLiteral("AegisTest,Custom"));
    query(kModbus, QString(), QStringLiteral("AegisTest,MB"));
    query(kScpi, QStringLiteral("*IDN?"), QStringLiteral("AegisTest,SCPI"));
    query(kMqtt, QString(), QStringLiteral("AegisSim,MQTT"));
    query(kEip, QString(), QStringLiteral("AegisSim,EIP,4321"));

    // 各协议下发设定值命令。
    for (const quint32 key : keys) {
        quint8 status = 0xFF;
        bool ok = false;
        const bool returned = runBlocking([&] {
            ok = facade.sendCommand(key, test::DeviceCommand::SetVout, 0,
                                    5200, 1500, status);
            return ok;
        });
        QVERIFY2(returned && ok, qPrintable(QStringLiteral("key %1 命令无应答").arg(key)));
        QCOMPARE(status, quint8(0));
    }

    facade.disconnectAll();
    facade.shutdown();
    mqtt.stop();
    eip.stop();
}

QTEST_GUILESS_MAIN(TstEngineHandlers)
#include "tst_engine_handlers.moc"
