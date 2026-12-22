#include <QtTest>

#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>

#include <memory>

#include "protocol/eip_identity.h"
#include "protocol/mqtt_packet.h"
#include "service/device/device_manager.h"
#include "service/discovery/discovery_service.h"

using namespace aegis;

namespace {

void writeLe16(QByteArray& data, int offset, quint16 value)
{
    data[offset] = static_cast<char>(value & 0xFF);
    data[offset + 1] = static_cast<char>((value >> 8) & 0xFF);
}

void writeLe32(QByteArray& data, int offset, quint32 value)
{
    for (int i = 0; i < 4; ++i)
        data[offset + i] = static_cast<char>((value >> (8 * i)) & 0xFF);
}

// 构造一份标准的 EtherNet/IP ListIdentity 应答。
QByteArray makeListIdentityReply()
{
    const QByteArray productName("AegisPSU1");
    const int itemLength = 32 + 1 + productName.size() + 1; // 固定区 + 名称长度 + 名称 + state
    const int payloadLength = 2 + 4 + itemLength;
    QByteArray reply(24 + payloadLength, '\0');

    writeLe16(reply, 0, 0x0063);                     // command
    writeLe16(reply, 2, static_cast<quint16>(payloadLength));
    writeLe16(reply, 24, 1);                         // item count
    writeLe16(reply, 26, 0x000C);                    // identity item type
    writeLe16(reply, 28, static_cast<quint16>(itemLength));

    const int item = 30;
    writeLe16(reply, item + 0, 1);                   // protocol version
    writeLe16(reply, item + 2, 2);                   // sin_family
    writeLe16(reply, item + 4, 0xAF12);              // sin_port 44818（网络序 0xAF12）
    reply[item + 6] = static_cast<char>(192);
    reply[item + 7] = static_cast<char>(168);
    reply[item + 8] = static_cast<char>(1);
    reply[item + 9] = static_cast<char>(10);
    writeLe16(reply, item + 18, 1);                  // vendor id（Rockwell）
    writeLe16(reply, item + 20, 12);                 // device type
    writeLe16(reply, item + 22, 0x1234);             // product code
    reply[item + 24] = 3;                            // revision major
    reply[item + 25] = 5;                            // revision minor
    writeLe32(reply, item + 28, 0x01020304u);        // serial
    reply[item + 32] = static_cast<char>(productName.size());
    for (int i = 0; i < productName.size(); ++i)
        reply[item + 33 + i] = productName.at(i);
    reply[item + 33 + productName.size()] = 0;       // state
    return reply;
}

// 进程内 SCPI 仪器：收到 *IDN? 后回复固定身份。
bool listenScpi(QTcpServer& server)
{
    if (!server.listen(QHostAddress::LocalHost, 0))
        return false;
    QObject::connect(&server, &QTcpServer::newConnection, &server, [&server] {
        QTcpSocket* socket = server.nextPendingConnection();
        QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket] {
            if (socket->readAll().contains('\n'))
                socket->write("Aegis,PSU-100,SN42,1.2.3\n");
        });
    });
    return true;
}

} // namespace

class TstDiscovery : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();

    void eipIdentityParsesReply();
    void scpiProbeIdentifiesInstrument();
    void modbusProbeReadsDeviceId();
    void mqttProbeReadsRetainedIdentity();
    void dedupReturnsSingleResult();
    void cancelFinishesWithCanceledFlag();
    void stressManyTargets();
    void makeSpecAndWriteFleetDevice();
};

void TstDiscovery::initTestCase()
{
    qRegisterMetaType<aegis::service::DiscoveryResult>();
}

void TstDiscovery::eipIdentityParsesReply()
{
    protocol::EipIdentity identity;
    QVERIFY(protocol::parseListIdentityReply(makeListIdentityReply(), &identity));
    QVERIFY(identity.valid);
    QCOMPARE(identity.productName, QStringLiteral("AegisPSU1"));
    QCOMPARE(identity.vendorId, quint16(1));
    QCOMPARE(identity.productCode, quint16(0x1234));
    QCOMPARE(identity.revisionMajor, quint8(3));
    QCOMPARE(identity.revisionMinor, quint8(5));
    QCOMPARE(identity.serial, quint32(0x01020304));
    QCOMPARE(identity.address, QStringLiteral("192.168.1.10"));

    // 非 ListIdentity 报文必须判为无效。
    QVERIFY(!protocol::parseListIdentityReply(QByteArray(64, '\0'), &identity));
    // 截断报文也无效。
    QVERIFY(!protocol::parseListIdentityReply(makeListIdentityReply().left(30), &identity));
}

void TstDiscovery::scpiProbeIdentifiesInstrument()
{
    QTcpServer server;
    QVERIFY(listenScpi(server));

    service::DiscoveryService discovery;
    QSignalSpy results(&discovery, &service::DiscoveryService::resultReady);
    QSignalSpy finished(&discovery, &service::DiscoveryService::finished);

    service::DiscoveryTarget target;
    target.protocol = QStringLiteral("scpi");
    target.host = QStringLiteral("127.0.0.1");
    target.port = server.serverPort();
    discovery.scan({target});

    if (finished.isEmpty())
        QVERIFY(finished.wait(5000));
    QCOMPARE(finished.first().at(1).toBool(), false);
    QCOMPARE(results.count(), 1);

    const auto result = results.first().at(0).value<service::DiscoveryResult>();
    QVERIFY(result.reachable);
    QCOMPARE(result.vendor, QStringLiteral("Aegis"));
    QCOMPARE(result.model, QStringLiteral("PSU-100"));
    QCOMPARE(result.serial, QStringLiteral("SN42"));
    QCOMPARE(result.version, QStringLiteral("1.2.3"));
}

void TstDiscovery::modbusProbeReadsDeviceId()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    connect(&server, &QTcpServer::newConnection, &server, [&server] {
        QTcpSocket* socket = server.nextPendingConnection();
        connect(socket, &QTcpSocket::readyRead, socket, [socket] {
            const QByteArray request = socket->readAll();
            // 正确请求为 11 字节：MBAP(7) + FC43/MEI/ReadDevId/ObjectId(4)
            if (request.size() < 11 || static_cast<quint8>(request.at(7)) != 0x2B)
                return;
            // MBAP 长度字段 = 单元号(1) + PDU(4) = 5
            if (static_cast<quint8>(request.at(5)) != 0x05)
                return;

            QByteArray pdu;
            pdu.append(static_cast<char>(0x2B)); // FC43
            pdu.append(static_cast<char>(0x0E)); // MEI
            pdu.append(static_cast<char>(0x01)); // Read Device ID
            pdu.append(static_cast<char>(0x01)); // conformity
            pdu.append(static_cast<char>(0x00)); // more follows
            pdu.append(static_cast<char>(0x00)); // next object id
            pdu.append(static_cast<char>(0x03)); // object count
            const auto appendObject = [&pdu](int id, const QByteArray& text) {
                pdu.append(static_cast<char>(id));
                pdu.append(static_cast<char>(text.size()));
                pdu.append(text);
            };
            appendObject(0x00, QByteArrayLiteral("Aegis"));
            appendObject(0x05, QByteArrayLiteral("PSU-100"));
            pdu.append(static_cast<char>(0x02)); // revision
            pdu.append(static_cast<char>(2));
            pdu.append(static_cast<char>(1));
            pdu.append(static_cast<char>(4));

            QByteArray response = request.left(2); // transaction id
            response.append(static_cast<char>(0));
            response.append(static_cast<char>(0)); // protocol id
            const int length = 1 + pdu.size();
            response.append(static_cast<char>((length >> 8) & 0xFF));
            response.append(static_cast<char>(length & 0xFF));
            response.append(static_cast<char>(0xFF)); // unit id
            response.append(pdu);
            socket->write(response);
        });
    });

    service::DiscoveryService discovery;
    QSignalSpy results(&discovery, &service::DiscoveryService::resultReady);
    QSignalSpy finished(&discovery, &service::DiscoveryService::finished);

    service::DiscoveryTarget target;
    target.protocol = QStringLiteral("modbusTcp");
    target.host = QStringLiteral("127.0.0.1");
    target.port = server.serverPort();
    discovery.scan({target});

    if (finished.isEmpty())
        QVERIFY(finished.wait(5000));
    QCOMPARE(results.count(), 1);

    const auto result = results.first().at(0).value<service::DiscoveryResult>();
    QVERIFY(result.reachable);
    QCOMPARE(result.vendor, QStringLiteral("Aegis"));
    QCOMPARE(result.model, QStringLiteral("PSU-100"));
    QCOMPARE(result.version, QStringLiteral("1.4"));
}

void TstDiscovery::mqttProbeReadsRetainedIdentity()
{
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    connect(&server, &QTcpServer::newConnection, &server, [&server] {
        QTcpSocket* socket = server.nextPendingConnection();
        auto buffer = std::make_shared<QByteArray>();
        connect(socket, &QTcpSocket::readyRead, socket, [socket, buffer] {
            buffer->append(socket->readAll());
            protocol::mqtt::Frame frame;
            while (protocol::mqtt::takeFrame(*buffer, frame)) {
                if (frame.type == protocol::mqtt::Connect) {
                    socket->write(QByteArray::fromHex("20020000")); // CONNACK 成功
                } else if (frame.type == protocol::mqtt::Subscribe) {
                    socket->write(QByteArray::fromHex("9003000100")); // SUBACK
                    protocol::mqtt::PublishMessage message;
                    message.topic = QStringLiteral("aegis/discovery/dev7");
                    message.payload = QByteArrayLiteral(
                        R"({"model":"PSU-MQTT","serial":"MQ7","version":"2.0"})");
                    message.retain = true;
                    socket->write(protocol::mqtt::encodePublish(message));
                }
            }
        });
    });

    service::DiscoveryService discovery;
    QSignalSpy results(&discovery, &service::DiscoveryService::resultReady);
    QSignalSpy finished(&discovery, &service::DiscoveryService::finished);

    service::DiscoveryTarget target;
    target.protocol = QStringLiteral("mqtt");
    target.host = QStringLiteral("127.0.0.1");
    target.port = server.serverPort();
    discovery.scan({target});

    if (finished.isEmpty())
        QVERIFY(finished.wait(5000));
    QCOMPARE(results.count(), 1);

    const auto result = results.first().at(0).value<service::DiscoveryResult>();
    QVERIFY(result.reachable);
    QCOMPARE(result.model, QStringLiteral("PSU-MQTT"));
    QCOMPARE(result.serial, QStringLiteral("MQ7"));
    QCOMPARE(result.version, QStringLiteral("2.0"));
}

void TstDiscovery::dedupReturnsSingleResult()
{
    QTcpServer server;
    QVERIFY(listenScpi(server));

    service::DiscoveryService discovery;
    QSignalSpy results(&discovery, &service::DiscoveryService::resultReady);
    QSignalSpy finished(&discovery, &service::DiscoveryService::finished);

    service::DiscoveryTarget target;
    target.protocol = QStringLiteral("scpi");
    target.host = QStringLiteral("127.0.0.1");
    target.port = server.serverPort();
    // 同一个设备同一身份探测两次，按 protocol+host+port+serial 去重。
    discovery.scan({target, target});

    if (finished.isEmpty())
        QVERIFY(finished.wait(5000));
    QCOMPARE(results.count(), 1);
    QCOMPARE(finished.first().at(0).toInt(), 1); // found
}

void TstDiscovery::cancelFinishesWithCanceledFlag()
{
    service::DiscoveryService discovery;
    discovery.setMaxConnectionsPerSecond(1000);
    QSignalSpy finished(&discovery, &service::DiscoveryService::finished);

    QVector<service::DiscoveryTarget> targets;
    for (int i = 1; i <= 12; ++i) {
        service::DiscoveryTarget target;
        target.protocol = QStringLiteral("custom");
        target.host = QStringLiteral("192.0.2.%1").arg(i); // TEST-NET，不可达
        target.port = 9;
        targets.append(target);
    }

    discovery.scan(targets);
    discovery.cancel();

    if (finished.isEmpty())
        QVERIFY(finished.wait(5000));
    QCOMPARE(finished.first().at(1).toBool(), true); // canceled
    QCOMPARE(finished.first().at(0).toInt(), 0);     // 未发现设备
}

void TstDiscovery::stressManyTargets()
{
    // 模拟界面一次 /24 × 6 协议 + 串口的大批量扫描（1524 目标）。
    service::DiscoveryService discovery;
    QSignalSpy finished(&discovery, &service::DiscoveryService::finished);
    QSignalSpy progress(&discovery, &service::DiscoveryService::progress);

    QVector<service::DiscoveryTarget> targets;
    for (int i = 0; i < 1524; ++i) {
        service::DiscoveryTarget target;
        target.protocol = QStringLiteral("custom");
        target.host = QStringLiteral("127.0.0.1");
        target.port = static_cast<quint16>(60000 + (i % 200)); // 关闭端口，立即拒绝
        targets.append(target);
    }

    discovery.scan(targets);
    QVERIFY(finished.wait(60000));
    QCOMPARE(finished.first().at(0).toInt(), 0);
    QVERIFY(!progress.isEmpty());
    QCOMPARE(progress.last().at(0).toInt(), targets.size());
}

void TstDiscovery::makeSpecAndWriteFleetDevice()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    service::DiscoveryResult result;
    result.protocol = QStringLiteral("scpi");
    result.host = QStringLiteral("10.0.0.8");
    result.port = 5025;
    result.vendor = QStringLiteral("Aegis");
    result.model = QStringLiteral("PSU-100");
    result.serial = QStringLiteral("SN-42");
    result.version = QStringLiteral("1.2.3");
    result.reachable = true;

    const service::DeviceSpec spec = service::DiscoveryService::makeSpec(result);
    QCOMPARE(spec.id, QStringLiteral("scpi_SN-42"));
    QCOMPARE(spec.protocol, QStringLiteral("scpi"));
    QCOMPARE(spec.host, QStringLiteral("10.0.0.8"));
    QCOMPARE(spec.port, quint16(5025));
    QVERIFY(spec.autoConnect);

    QString error;
    QVERIFY2(service::DiscoveryService::writeFleetDevice(dir.path(), spec, &error),
             qPrintable(error));

    // 写出的单设备文件应能被 DeviceManager 当作 fleet.d 目录加载。
    service::DeviceManager manager;
    QVERIFY(manager.loadFleet(dir.path()));
    QCOMPARE(manager.ids(), QStringList({QStringLiteral("scpi_SN-42")}));
    QCOMPARE(manager.spec(QStringLiteral("scpi_SN-42")).protocol, QStringLiteral("scpi"));
    QCOMPARE(manager.spec(QStringLiteral("scpi_SN-42")).host, QStringLiteral("10.0.0.8"));
}

QTEST_GUILESS_MAIN(TstDiscovery)
#include "tst_discovery.moc"
