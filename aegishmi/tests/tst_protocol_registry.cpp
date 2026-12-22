#include <QtTest>

#include <QHash>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>

#include "service/device/device_manager.h" // LinkSpec
#include "service/protocol/protocol_registry.h"

#include <cmath>

using namespace aegis::service;

namespace {

// =============================================================================
// FakeScpiServer —— 极简 SCPI 仪器：按行接收，查询命令回固定读数
// =============================================================================
class FakeScpiServer : public QObject {
    Q_OBJECT

public:
    explicit FakeScpiServer(QObject* parent = nullptr)
        : QObject(parent)
    {
        connect(&server_, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* socket = server_.nextPendingConnection()) {
                sockets_.append(socket);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
                    QByteArray& buffer = buffers_[socket];
                    buffer.append(socket->readAll());
                    while (true) {
                        const int pos = buffer.indexOf('\n');
                        if (pos < 0)
                            break;
                        const QString command =
                            QString::fromLatin1(buffer.left(pos)).trimmed();
                        buffer.remove(0, pos + 1);
                        received_.append(command);
                        if (command.endsWith(QLatin1Char('?')))
                            socket->write(QByteArrayLiteral("5.000000E+00\n"));
                    }
                });
                connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
                    buffers_.remove(socket);
                    sockets_.removeAll(socket);
                    socket->deleteLater();
                });
            }
        });
    }

    ~FakeScpiServer() override
    {
        const QList<QTcpSocket*> sockets = sockets_;
        for (QTcpSocket* socket : sockets) {
            socket->disconnect(this);
            socket->abort();
            delete socket;
        }
    }

    bool listen() { return server_.listen(QHostAddress::LocalHost, 0); }
    quint16 port() const { return server_.serverPort(); }
    QStringList received() const { return received_; }

private:
    QTcpServer server_;
    QHash<QTcpSocket*, QByteArray> buffers_;
    QList<QTcpSocket*> sockets_;
    QStringList received_;
};

// 仅用于验证注册表逻辑的测试驱动。
class TestOnlyDriver final : public ProtocolDriver {
public:
    QString key() const override { return QStringLiteral("testOnly"); }

    ProtocolCapabilities capabilities() const override
    {
        ProtocolCapabilities caps;
        caps.writable = true;
        caps.defaultPort = 1234;
        return caps;
    }

    QJsonObject optionSchema() const override
    {
        return QJsonObject{{QStringLiteral("type"), QStringLiteral("object")}};
    }

    IProtocolClient* createClient(BackendKind, QObject*) override { return nullptr; }
    bool probe(const DiscoveryTarget&, DiscoveryResult*) const override { return false; }
};

} // namespace

// =============================================================================
// TstProtocolRegistry —— 协议驱动注册表与 SCPI 本地驱动
// =============================================================================
class TstProtocolRegistry : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void builtinDriversRegistered();
    void lookupIgnoresCase();
    void capabilitiesDeclared();
    void optionSchemaHasFields();
    void createClientByBackend();
    void registrationRejectsDuplicate();
    void scpiClientIsReadOnly();
    void scpiClientQueriesInstrument();
};

void TstProtocolRegistry::initTestCase()
{
    qRegisterMetaType<QVector<double>>("QVector<double>");
}

void TstProtocolRegistry::builtinDriversRegistered()
{
    ProtocolRegistry& registry = ProtocolRegistry::instance();
    QVERIFY(registry.find(QStringLiteral("scpi")) != nullptr);
    QVERIFY(registry.keys().contains(QStringLiteral("scpi")));
    QVERIFY(registry.find(QStringLiteral("nope")) == nullptr);
}

void TstProtocolRegistry::lookupIgnoresCase()
{
    ProtocolRegistry& registry = ProtocolRegistry::instance();
    QCOMPARE(registry.find(QStringLiteral("SCPI")),
             registry.find(QStringLiteral(" scpi ")));
}

void TstProtocolRegistry::capabilitiesDeclared()
{
    const ProtocolCapabilities caps =
        ProtocolRegistry::instance().capabilities(QStringLiteral("scpi"));
    QVERIFY(caps.readable);
    QVERIFY(!caps.writable);
    QVERIFY(caps.versionReadable);
    QVERIFY(caps.discoverable);
    QVERIFY(!caps.eventDriven);
    QCOMPARE(caps.defaultPort, 5025);

    // 未知协议不能误报为可读。
    QVERIFY(!ProtocolRegistry::instance().capabilities(QStringLiteral("nope")).readable);
}

void TstProtocolRegistry::optionSchemaHasFields()
{
    const QJsonObject schema =
        ProtocolRegistry::instance().optionSchema(QStringLiteral("scpi"));
    QCOMPARE(schema.value(QStringLiteral("type")).toString(), QStringLiteral("object"));

    const QJsonObject props = schema.value(QStringLiteral("properties")).toObject();
    QVERIFY(props.contains(QStringLiteral("host")));
    QVERIFY(props.contains(QStringLiteral("scpiQuery")));
    QCOMPARE(props.value(QStringLiteral("port")).toObject()
                 .value(QStringLiteral("default")).toInt(),
             5025);
    QCOMPARE(props.value(QStringLiteral("scpiPollMs")).toObject()
                 .value(QStringLiteral("default")).toInt(),
             100);
}

void TstProtocolRegistry::createClientByBackend()
{
    ProtocolRegistry& registry = ProtocolRegistry::instance();
    QString error;

    IProtocolClient* local =
        registry.createClient(QStringLiteral("scpi"), BackendKind::Local, nullptr, &error);
    QVERIFY(local != nullptr);
    QVERIFY(error.isEmpty());
    delete local;

    // SCPI 是本地实现，不支持边车/进程内库。
    QVERIFY(registry.createClient(QStringLiteral("scpi"), BackendKind::Sidecar,
                                  nullptr, &error)
            == nullptr);
    QVERIFY(!error.isEmpty());

    QVERIFY(registry.createClient(QStringLiteral("nope"), BackendKind::Local,
                                  nullptr, &error)
            == nullptr);
    QVERIFY(error.contains(QStringLiteral("未知协议驱动")));
}

void TstProtocolRegistry::registrationRejectsDuplicate()
{
    ProtocolRegistry& registry = ProtocolRegistry::instance();
    QVERIFY(registry.registerDriver(std::make_unique<TestOnlyDriver>()));
    QVERIFY(registry.capabilities(QStringLiteral("testOnly")).writable);
    QVERIFY(!registry.registerDriver(std::make_unique<TestOnlyDriver>()));
    QVERIFY(!registry.registerDriver(nullptr));
}

void TstProtocolRegistry::scpiClientIsReadOnly()
{
    QString error;
    IProtocolClient* client = ProtocolRegistry::instance().createClient(
        QStringLiteral("scpi"), BackendKind::Local, nullptr, &error);
    QVERIFY(client != nullptr);

    CommandRequest command;
    command.command = aegis::test::DeviceCommand::SetVout;
    command.channel = 0;
    command.value = 5000;
    QVERIFY(!client->write(command, &error));
    QVERIFY(error.contains(QStringLiteral("只读")));

    // 未连接时查询直接失败，不阻塞到超时。
    QString reply;
    QVERIFY(!client->queryText(QStringLiteral("*IDN?"), &reply, &error, 100));
    QVERIFY(error.contains(QStringLiteral("未连接")));

    delete client;
}

void TstProtocolRegistry::scpiClientQueriesInstrument()
{
    FakeScpiServer server;
    QVERIFY(server.listen());

    QString error;
    IProtocolClient* client = ProtocolRegistry::instance().createClient(
        QStringLiteral("scpi"), BackendKind::Local, nullptr, &error);
    QVERIFY(client != nullptr);

    QSignalSpy opened(client, &IProtocolClient::opened);
    QSignalSpy values(client, &IProtocolClient::valuesUpdated);
    QSignalSpy closed(client, &IProtocolClient::closed);

    LinkSpec spec;
    spec.host = QStringLiteral("127.0.0.1");
    spec.port = server.port();
    spec.scpiQuery = QStringLiteral("MEAS:VOLT:DC?");
    spec.scpiPollMs = 100;
    spec.scpiScale = 1000.0; // 仪器单位 V → 通道单位 mV
    QVERIFY(client->open(spec, &error));
    QVERIFY(error.isEmpty());
    QVERIFY(opened.wait(3000));

    // 文本查询：*IDN? 走同一在途请求队列。
    QString reply;
    QVERIFY2(client->queryText(QStringLiteral("*IDN?"), &reply, &error),
             qPrintable(error));
    QCOMPARE(reply, QStringLiteral("5.000000E+00"));
    QVERIFY(server.received().contains(QStringLiteral("*IDN?")));

    // 周期轮询：解析值乘 scale 后作为一次采样发出，携带主机时标。
    QTRY_VERIFY_WITH_TIMEOUT(values.count() > 0, 3000);
    const QList<QVariant> args = values.takeFirst();
    const QVector<double> sample = args.at(0).value<QVector<double>>();
    QVERIFY(sample.size() == 1);
    QVERIFY(std::abs(sample.first() - 5000.0) < 1e-6);
    QVERIFY(args.at(1).toLongLong() > 0);

    client->close();
    QTRY_VERIFY_WITH_TIMEOUT(closed.count() > 0, 3000);
    delete client;
}

QTEST_GUILESS_MAIN(TstProtocolRegistry)
#include "tst_protocol_registry.moc"
