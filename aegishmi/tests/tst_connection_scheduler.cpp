// =============================================================================
// tst_connection_scheduler.cpp —— 批量连接调度测试
//
// 覆盖：
//   - 1000 个本地监听端口并发连接全部成功且总耗时 < 5s；
//   - 不可达端口 2s 超时计失败；
//   - 手动断开后不再自动重连。
// =============================================================================
#include <QtTest>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTcpServer>
#include <QThread>
#include <QVector>

#include "core/device_config.h"
#include "engine/facade/engine_facade.h"
#include "service/device/device_manager.h"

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

service::LinkSpec makeLink(quint16 port)
{
    service::LinkSpec spec;
    spec.id = QStringLiteral("main");
    spec.role = QStringLiteral("main");
    spec.protocol = QStringLiteral("custom");
    spec.host = QStringLiteral("127.0.0.1");
    spec.port = port;
    spec.autoConnect = true;
    return spec;
}

} // namespace

class TstConnectionScheduler : public QObject {
    Q_OBJECT

private slots:
    void connectsThousandPortsConcurrently();
    void failedPortTimesOutAndManualDisconnectSticks();
};

void TstConnectionScheduler::connectsThousandPortsConcurrently()
{
    constexpr int kCount = 1000;
    constexpr quint16 kBasePort = 22000;

    QVector<QTcpServer*> servers;
    servers.reserve(kCount);
    QVector<quint16> ports;
    ports.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        auto* server = new QTcpServer();
        if (server->listen(QHostAddress::LocalHost,
                           static_cast<quint16>(kBasePort + i))) {
            servers.append(server);
            ports.append(server->serverPort());
        } else {
            delete server;
        }
    }
    QVERIFY2(servers.size() >= 900, qPrintable(QStringLiteral("仅监听 %1 个端口")
                                                    .arg(servers.size())));

    engine::EngineFacade facade;
    facade.start(4);
    facade.setSinks(nullptr, nullptr, QString());
    const core::DeviceConfig config = core::DeviceConfig::make(6, 10000);
    for (int i = 0; i < ports.size(); ++i) {
        facade.registerLink(QStringLiteral("dev%1").arg(i), QStringLiteral("main"),
                            QStringLiteral("设备%1").arg(i), QStringLiteral("main"),
                            true, makeLink(ports.at(i)), config);
    }

    QElapsedTimer timer;
    timer.start();
    facade.connectAll();
    while (timer.elapsed() < 6000) {
        pumpEvents(10);
        const QVector<service::LinkHealth> health = facade.linkHealth();
        int online = 0;
        for (const service::LinkHealth& item : health)
            if (item.connected)
                ++online;
        if (online == ports.size())
            break;
    }
    const qint64 elapsed = timer.elapsed();
    const QVector<service::LinkHealth> health = facade.linkHealth();
    int online = 0;
    for (const service::LinkHealth& item : health)
        if (item.connected)
            ++online;
    QCOMPARE(online, ports.size());
    QVERIFY2(elapsed < 5000, qPrintable(QStringLiteral("连接耗时 %1 ms").arg(elapsed)));
    qInfo("1000-port connect elapsed: %lld ms", static_cast<long long>(elapsed));

    // 手动断开后保持离线，不再自动重连。
    const quint32 firstKey = facade.keyFor(QStringLiteral("dev0"), QStringLiteral("main"));
    facade.disconnectLink(firstKey);
    QTRY_VERIFY_WITH_TIMEOUT(!facade.isLinkConnected(firstKey), 1500);
    pumpEvents(1600);
    QVERIFY(!facade.isLinkConnected(firstKey));

    facade.shutdown();
    qDeleteAll(servers);
}

void TstConnectionScheduler::failedPortTimesOutAndManualDisconnectSticks()
{
    // 找一个确定未监听的端口。
    QTcpServer probe;
    QVERIFY(probe.listen(QHostAddress::LocalHost, 0));
    const quint16 closedPort = probe.serverPort();
    probe.close();

    engine::EngineFacade facade;
    facade.start(2);
    facade.setSinks(nullptr, nullptr, QString());
    facade.registerLink(QStringLiteral("bad"), QStringLiteral("main"),
                        QStringLiteral("不可达"), QStringLiteral("main"), true,
                        makeLink(closedPort), core::DeviceConfig::make(6, 10000));

    bool finished = false;
    int finishedFailed = -1;
    int finishedTotal = 0;
    connect(&facade, &engine::EngineFacade::connectAllFinished, this,
            [&](int total, int failed) {
                finished = true;
                finishedTotal = total;
                finishedFailed = failed;
            });

    QElapsedTimer timer;
    timer.start();
    facade.connectAll();
    const bool done = QTest::qWaitFor([&] { return finished; },
                                      static_cast<int>(4000));
    QVERIFY(done);
    QCOMPARE(finishedTotal, 1);
    QCOMPARE(finishedFailed, 1);
    // 连接拒绝应立即失败，不可达地址由分片 2s 定时器兜底；两者都需在调度周期内结束。
    QVERIFY(timer.elapsed() <= 3500);
    QVERIFY(!facade.isLinkConnected(
        facade.keyFor(QStringLiteral("bad"), QStringLiteral("main"))));
    facade.disconnectAll();
    facade.shutdown();
}

QTEST_GUILESS_MAIN(TstConnectionScheduler)
#include "tst_connection_scheduler.moc"
