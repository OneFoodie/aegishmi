#include <QtTest>

#include <QHash>
#include <QJsonObject>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>

#include "service/device/device_manager.h" // LinkSpec
#include "service/protocol/protocol_registry.h"

using namespace aegis::service;

namespace {

// =============================================================================
// FakeModbusServer —— 极简 Modbus TCP 从站：FC04 读输入寄存器 / FC06 写单寄存器
// =============================================================================
class FakeModbusServer : public QObject {
    Q_OBJECT

public:
    explicit FakeModbusServer(QObject* parent = nullptr)
        : QObject(parent)
    {
    }

    ~FakeModbusServer() override
    {
        const QList<QTcpSocket*> sockets = sockets_;
        for (QTcpSocket* socket : sockets) {
            socket->disconnect(this);
            socket->abort();
            delete socket;
        }
    }

    // 必须在目标线程内调用：libmodbus 的读写是阻塞的，
    // 假从站要运行在独立线程才能及时响应（否则同线程事件循环被阻塞）。
    bool listen()
    {
        server_ = new QTcpServer(this);
        connect(server_, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* socket = server_->nextPendingConnection()) {
                sockets_.append(socket);
                connect(socket, &QTcpSocket::readyRead, this,
                        [this, socket] { onReadyRead(socket); });
                connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
                    buffers_.remove(socket);
                    sockets_.removeAll(socket);
                    socket->deleteLater();
                });
            }
        });
        return server_->listen(QHostAddress::LocalHost, 0);
    }
    quint16 port() const { return server_ != nullptr ? server_->serverPort() : 0; }
    quint16 reg(int index) const
    {
        return index >= 0 && index < kRegisterCount ? registers_[index] : 0;
    }

private:
    static constexpr int kRegisterCount = 6;

    void onReadyRead(QTcpSocket* socket)
    {
        QByteArray& buffer = buffers_[socket];
        buffer.append(socket->readAll());
        while (buffer.size() >= 8) {
            const int pduLength = (static_cast<quint8>(buffer.at(4)) << 8)
                                  | static_cast<quint8>(buffer.at(5));
            const int total = 6 + pduLength;
            if (buffer.size() < total)
                break;
            const QByteArray frame = buffer.left(total);
            buffer.remove(0, total);
            respond(socket, frame);
        }
    }

    void respond(QTcpSocket* socket, const QByteArray& frame)
    {
        const quint16 transaction = static_cast<quint16>(
            (static_cast<quint8>(frame.at(0)) << 8) | static_cast<quint8>(frame.at(1)));
        const quint8 unit = static_cast<quint8>(frame.at(6));
        const quint8 function = static_cast<quint8>(frame.at(7));
        if (frame.size() < 12)
            return;

        const int address = (static_cast<quint8>(frame.at(8)) << 8)
                            | static_cast<quint8>(frame.at(9));
        if (function == 0x04) {
            const int count = (static_cast<quint8>(frame.at(10)) << 8)
                              | static_cast<quint8>(frame.at(11));
            QByteArray pdu;
            pdu.append(char(0x04));
            pdu.append(char(count * 2));
            for (int i = 0; i < count; ++i) {
                const quint16 value =
                    address + i < kRegisterCount ? registers_[address + i] : 0;
                pdu.append(char(value >> 8));
                pdu.append(char(value & 0xFF));
            }
            writeFrame(socket, transaction, unit, pdu);
        } else if (function == 0x06) {
            const quint16 value = static_cast<quint16>(
                (static_cast<quint8>(frame.at(10)) << 8)
                | static_cast<quint8>(frame.at(11)));
            if (address >= 0 && address < kRegisterCount)
                registers_[address] = value;
            writeFrame(socket, transaction, unit, frame.mid(7)); // FC06 原样回显
        }
    }

    void writeFrame(QTcpSocket* socket, quint16 transaction, quint8 unit,
                    const QByteArray& pdu)
    {
        QByteArray frame;
        frame.append(char(transaction >> 8));
        frame.append(char(transaction & 0xFF));
        frame.append(char(0)); // 协议标识
        frame.append(char(0));
        const int length = 1 + pdu.size();
        frame.append(char(length >> 8));
        frame.append(char(length & 0xFF));
        frame.append(char(unit));
        frame.append(pdu);
        socket->write(frame);
    }

    QTcpServer* server_ = nullptr;
    QHash<QTcpSocket*, QByteArray> buffers_;
    QList<QTcpSocket*> sockets_;
    quint16 registers_[kRegisterCount] = {1000, 2000, 3000, 4000, 5000, 6000};
};

} // namespace

// =============================================================================
// TstModbusDriver —— libmodbus 适配层（注册、轮询、写入、错误映射）
// =============================================================================
class TstModbusDriver : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void driverRegistered();
    void rejectsUnsupportedBackend();
    void pollsAndWrites();
    void queryTextUnsupported();
};

void TstModbusDriver::initTestCase()
{
    qRegisterMetaType<QVector<double>>("QVector<double>");
}

void TstModbusDriver::driverRegistered()
{
    ProtocolRegistry& registry = ProtocolRegistry::instance();
    QVERIFY(registry.find(QStringLiteral("modbusTcp")) != nullptr);

    const ProtocolCapabilities caps =
        registry.capabilities(QStringLiteral("modbusTcp"));
    QVERIFY(caps.readable);
    QVERIFY(caps.writable);
    QVERIFY(!caps.versionReadable);
    QVERIFY(caps.discoverable);
    QCOMPARE(caps.defaultPort, 502);
}

void TstModbusDriver::rejectsUnsupportedBackend()
{
    QString error;
    QVERIFY(ProtocolRegistry::instance().createClient(
                QStringLiteral("modbusTcp"), BackendKind::Sidecar, nullptr, &error)
            == nullptr);
    QVERIFY(error.contains(QStringLiteral("不支持")));
}

void TstModbusDriver::pollsAndWrites()
{
    // 假从站运行在独立线程：适配器的 open/read 是阻塞调用，
    // 同线程时事件循环无法处理 socket 事件，必然超时。
    QThread serverThread;
    auto* server = new FakeModbusServer;
    server->moveToThread(&serverThread);
    connect(&serverThread, &QThread::finished, server, &QObject::deleteLater);
    serverThread.start();

    bool listening = false;
    quint16 port = 0;
    QMetaObject::invokeMethod(server, [server, &listening, &port] {
        listening = server->listen();
        port = server->port();
    }, Qt::BlockingQueuedConnection);
    QVERIFY(listening);

    auto registerValue = [server](int index) {
        quint16 value = 0;
        QMetaObject::invokeMethod(server, [server, &value, index] {
            value = server->reg(index);
        }, Qt::BlockingQueuedConnection);
        return value;
    };

    QString error;
    IProtocolClient* client = ProtocolRegistry::instance().createClient(
        QStringLiteral("modbusTcp"), BackendKind::InProcessLibrary, nullptr, &error);
    QVERIFY2(client != nullptr, qPrintable(error));

    QSignalSpy opened(client, &IProtocolClient::opened);
    QSignalSpy values(client, &IProtocolClient::valuesUpdated);
    QSignalSpy closed(client, &IProtocolClient::closed);

    LinkSpec spec;
    spec.host = QStringLiteral("127.0.0.1");
    spec.port = port;
    spec.unitId = 1;
    spec.options = QJsonObject{{QStringLiteral("registerCount"), 6.0},
                               {QStringLiteral("pollMs"), 20.0},
                               {QStringLiteral("responseTimeoutMs"), 1000.0}};
    QVERIFY2(client->open(spec, &error), qPrintable(error));
    QCOMPARE(opened.count(), 1);

    QTRY_VERIFY_WITH_TIMEOUT(values.count() > 0, 3000);
    const QVector<double> sample = values.last().at(0).value<QVector<double>>();
    QVERIFY(sample.size() == 6);
    QCOMPARE(sample.at(0), 1000.0);
    QCOMPARE(sample.at(5), 6000.0);

    // SET_VOUT → 寄存器 0；SET_IOUT → 寄存器 1。
    CommandRequest command;
    command.command = aegis::test::DeviceCommand::SetVout;
    command.value = 1234;
    QVERIFY2(client->write(command, &error), qPrintable(error));
    QTRY_COMPARE_WITH_TIMEOUT(registerValue(0), quint16(1234), 3000);

    command.command = aegis::test::DeviceCommand::SetIout;
    command.value = 65534; // 有符号 16 位应解释为 -2
    QVERIFY2(client->write(command, &error), qPrintable(error));
    QTRY_COMPARE_WITH_TIMEOUT(registerValue(1), quint16(65534), 3000);

    auto lastFirst = [&values] {
        return values.isEmpty()
                   ? 0.0
                   : values.last().at(0).value<QVector<double>>().value(0);
    };
    auto lastSecond = [&values] {
        return values.isEmpty()
                   ? 0.0
                   : values.last().at(0).value<QVector<double>>().value(1);
    };
    QTRY_VERIFY_WITH_TIMEOUT(lastFirst() == 1234.0, 3000);
    QTRY_VERIFY_WITH_TIMEOUT(lastSecond() == -2.0, 3000);

    // 未映射命令被明确拒绝。
    command.command = aegis::test::DeviceCommand::Reset;
    QVERIFY(!client->write(command, &error));
    QVERIFY(!error.isEmpty());

    client->close();
    QCOMPARE(closed.count(), 1);
    delete client;

    serverThread.quit();
    serverThread.wait();
}

void TstModbusDriver::queryTextUnsupported()
{
    QString error;
    IProtocolClient* client = ProtocolRegistry::instance().createClient(
        QStringLiteral("modbusTcp"), BackendKind::InProcessLibrary, nullptr, &error);
    QVERIFY(client != nullptr);

    QString reply;
    QVERIFY(!client->queryText(QStringLiteral("*IDN?"), &reply, &error, 100));
    QVERIFY(error.contains(QStringLiteral("不支持")));
    delete client;
}

QTEST_GUILESS_MAIN(TstModbusDriver)
#include "tst_modbus_driver.moc"
