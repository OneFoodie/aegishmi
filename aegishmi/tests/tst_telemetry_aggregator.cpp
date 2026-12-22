// =============================================================================
// tst_telemetry_aggregator.cpp —— 遥测聚合/报警状态机/队列/快照测试
// =============================================================================
#include <QtTest>

#include <QCoreApplication>
#include <QDateTime>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>

#include "core/chunk_ring_buffer.h"
#include "core/device_config.h"
#include "engine/core/sample_queue.h"
#include "engine/facade/engine_facade.h"
#include "engine/telemetry/channel_alarm_evaluator.h"
#include "engine/telemetry/telemetry_aggregator.h"
#include "storage/system_repository.h"

using namespace aegis;
using namespace aegis::engine;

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

service::ChannelSummary summaryOf(double value, int count = 100)
{
    service::ChannelSummary s;
    s.minValue = value;
    s.maxValue = value;
    s.avgValue = value;
    s.sampleCount = count;
    return s;
}

} // namespace

class TstTelemetryAggregator : public QObject {
    Q_OBJECT

private slots:
    void alarmEvaluatorDeadbandDedupAndIsolation();
    void alarmEvaluatorShelve();
    void boundedQueueDropsOldestAndCounts();
    void aggregatorSummariesAlarmsWaveform();
    void snapshotMailboxCoalescesLatest();
};

void TstTelemetryAggregator::alarmEvaluatorDeadbandDedupAndIsolation()
{
    core::DeviceConfig config = core::DeviceConfig::make(2);
    config.channels[0].hasHigh = true;
    config.channels[0].high = 6000.0;
    config.channels[0].deadband = 50.0;
    config.channels[1].hasLow = true;
    config.channels[1].low = 100.0;
    config.channels[1].deadband = 10.0;

    ChannelAlarmEvaluator evaluator;
    auto eval = [&](const QString& device, double ch0, double ch1, qint64 now) {
        QVector<service::ChannelSummary> window;
        window.append(summaryOf(ch0));
        window.append(summaryOf(ch1));
        QVector<AlarmEvalEvent> events;
        evaluator.evaluate(device, device, config, window, now, &events);
        return events;
    };

    // 正常范围不报警。
    QVERIFY(eval(QStringLiteral("dev1"), 5000.0, 500.0, 1000).isEmpty());

    // 越限报警，模拟落库后 confirm 回填 id。
    auto events = eval(QStringLiteral("dev1"), 6500.0, 500.0, 2000);
    QCOMPARE(events.size(), 1);
    QVERIFY(events.at(0).raised);
    QCOMPARE(events.at(0).level, 1);
    QCOMPARE(events.at(0).record.threshold, 6000.0);
    evaluator.confirmRaised(QStringLiteral("dev1"), 0, 1, 11);

    // 回差内保持。
    QVERIFY(eval(QStringLiteral("dev1"), 5980.0, 500.0, 3000).isEmpty());

    // 回落超过回差：恢复并带回 id。
    events = eval(QStringLiteral("dev1"), 5900.0, 500.0, 4000);
    QCOMPARE(events.size(), 1);
    QVERIFY(!events.at(0).raised);
    QCOMPARE(events.at(0).alarmId, 11);

    // 20 秒内重复同级别报警被去重（不产生事件）。
    events = eval(QStringLiteral("dev1"), 6500.0, 500.0, 5000);
    QVERIFY(events.isEmpty());
    events = eval(QStringLiteral("dev1"), 5900.0, 500.0, 6000);
    QVERIFY(events.isEmpty());

    // 另一设备同类高报警不受去重影响。
    events = eval(QStringLiteral("dev2"), 6500.0, 500.0, 7000);
    QCOMPARE(events.size(), 1);
    QVERIFY(events.at(0).raised);
    QCOMPARE(events.at(0).deviceId, QStringLiteral("dev2"));

    // 低报警独立判定。
    events = eval(QStringLiteral("dev1"), 5000.0, 50.0, 8000);
    QCOMPARE(events.size(), 1);
    QVERIFY(events.at(0).raised);
    QCOMPARE(events.at(0).level, -1);

    // 21 秒后设备 1 高报警可再次触发。
    events = eval(QStringLiteral("dev1"), 6500.0, 500.0, 23000);
    QVERIFY(!events.isEmpty());
    QVERIFY(events.last().raised);
    QCOMPARE(events.last().level, 1);
}

void TstTelemetryAggregator::alarmEvaluatorShelve()
{
    core::DeviceConfig config = core::DeviceConfig::make(1);
    config.channels[0].hasHigh = true;
    config.channels[0].high = 6000.0;
    config.channels[0].deadband = 50.0;

    ChannelAlarmEvaluator evaluator;
    evaluator.shelve(QStringLiteral("dev1"), 0, 10, 1000);
    QVector<AlarmEvalEvent> events;
    evaluator.evaluate(QStringLiteral("dev1"), QStringLiteral("dev1"), config,
                       QVector<service::ChannelSummary>{summaryOf(6500.0)}, 2000, &events);
    QVERIFY(events.isEmpty());

    // 到期后仍越限会重新报警。
    events.clear();
    evaluator.evaluate(QStringLiteral("dev1"), QStringLiteral("dev1"), config,
                       QVector<service::ChannelSummary>{summaryOf(6500.0)},
                       1000 + 11 * 60 * 1000, &events);
    QCOMPARE(events.size(), 1);
    QVERIFY(events.at(0).raised);
}

void TstTelemetryAggregator::boundedQueueDropsOldestAndCounts()
{
    SampleQueue queue(4);
    for (int i = 0; i < 10; ++i) {
        SampleChunk chunk;
        chunk.linkKey = static_cast<quint32>(i + 1);
        queue.push(std::move(chunk));
    }
    QCOMPARE(queue.size(), std::size_t(4));
    QCOMPARE(queue.dropped(), std::uint64_t(6));
    const std::vector<SampleChunk> batch = queue.takeBatch(0);
    QCOMPARE(static_cast<int>(batch.size()), 4);
    QCOMPARE(batch.front().linkKey, 7u);
    QCOMPARE(batch.back().linkKey, 10u);
}

void TstTelemetryAggregator::aggregatorSummariesAlarmsWaveform()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.filePath(QStringLiteral("agg.db"));

    SampleQueue queue(4096);
    TelemetryAggregator aggregator(&queue);
    aggregator.setDbPath(dbPath);

    core::DeviceConfig config = core::DeviceConfig::make(2, 10);
    config.channels[0].hasHigh = true;
    config.channels[0].high = 6000.0;
    config.channels[0].deadband = 50.0;

    auto runtime1 = std::make_shared<LinkRuntime>();
    auto runtime2 = std::make_shared<LinkRuntime>();
    TelemetryAggregator::LinkInfo info1;
    info1.key = 1;
    info1.deviceKey = 1;
    info1.mainLink = true;
    info1.deviceId = QStringLiteral("dev1");
    info1.linkId = QStringLiteral("main");
    info1.deviceName = QStringLiteral("Dev1");
    info1.config = std::make_shared<const core::DeviceConfig>(config);
    info1.runtime = runtime1;
    aggregator.configureLink(info1);

    TelemetryAggregator::LinkInfo info2;
    info2.key = 2;
    info2.deviceKey = 2;
    info2.mainLink = true;
    info2.deviceId = QStringLiteral("dev2");
    info2.linkId = QStringLiteral("main");
    info2.deviceName = QStringLiteral("Dev2");
    info2.config = std::make_shared<const core::DeviceConfig>(config);
    info2.runtime = runtime2;
    aggregator.configureLink(info2);

    QVector<SummaryBatchItem> summaries;
    QVector<AlarmSignalItem> alarms;
    int snapshots = 0;
    std::mutex resultMutex;
    aggregator.setCallbacks(
        [&](const QVector<SummaryBatchItem>& batch) {
            std::lock_guard<std::mutex> lock(resultMutex);
            summaries += batch;
        },
        [&](const QVector<AlarmSignalItem>& batch) {
            std::lock_guard<std::mutex> lock(resultMutex);
            alarms += batch;
        },
        [&](const TelemetrySnapshot&) {
            std::lock_guard<std::mutex> lock(resultMutex);
            ++snapshots;
        });

    auto ring1 = std::make_shared<core::ChunkRingBuffer>(2, 8, 16);
    aggregator.subscribeWaveform(1, ring1);
    aggregator.start();
    pumpEvents(80); // 等待聚合线程打开数据库连接

    const qint64 sec = QDateTime::currentSecsSinceEpoch();
    const qint64 wall = sec * 1000;
    // dev1：10 点，CH0=5000..5009，CH1=100..109
    SampleChunk chunk;
    chunk.linkKey = 1;
    chunk.deviceKey = 1;
    chunk.mainLink = true;
    chunk.channelCount = 2;
    chunk.pointCount = 10;
    chunk.wallMs = wall;
    for (int i = 0; i < 10; ++i) {
        chunk.samples.push_back(static_cast<std::int16_t>(5000 + i));
        chunk.samples.push_back(static_cast<std::int16_t>(100 + i));
    }
    queue.push(std::move(chunk));

    // dev2：未订阅波形，不进入 ring1
    SampleChunk other;
    other.linkKey = 2;
    other.deviceKey = 2;
    other.mainLink = true;
    other.channelCount = 2;
    other.pointCount = 5;
    other.wallMs = wall;
    for (int i = 0; i < 5; ++i) {
        other.samples.push_back(static_cast<std::int16_t>(3000));
        other.samples.push_back(static_cast<std::int16_t>(200));
    }
    queue.push(std::move(other));

    // 推入下一秒数据触发上一秒摘要 flush。
    SampleChunk nextSec;
    nextSec.linkKey = 1;
    nextSec.deviceKey = 1;
    nextSec.mainLink = true;
    nextSec.channelCount = 2;
    nextSec.pointCount = 10;
    nextSec.wallMs = wall + 1000;
    nextSec.timestampMs = 1000;
    for (int i = 0; i < 10; ++i) {
        nextSec.samples.push_back(static_cast<std::int16_t>(5000 + i));
        nextSec.samples.push_back(static_cast<std::int16_t>(100 + i));
    }
    queue.push(std::move(nextSec));

    QTRY_VERIFY_WITH_TIMEOUT(([&] {
        std::lock_guard<std::mutex> lock(resultMutex);
        return !summaries.isEmpty();
    })(), 2000);

    {
        std::lock_guard<std::mutex> lock(resultMutex);
        bool found = false;
        for (const SummaryBatchItem& item : summaries) {
            if (item.deviceId != QLatin1String("dev1"))
                continue;
            found = true;
            QCOMPARE(item.summary.channels.size(), 2);
            const service::ChannelSummary& ch0 = item.summary.channels.at(0);
            QCOMPARE(ch0.sampleCount, 10);
            QCOMPARE(ch0.minValue, 5000.0);
            QCOMPARE(ch0.maxValue, 5009.0);
            QCOMPARE(ch0.avgValue, 5004.5);
            const service::ChannelSummary& ch1 = item.summary.channels.at(1);
            QCOMPARE(ch1.minValue, 100.0);
            QCOMPARE(ch1.maxValue, 109.0);
            QCOMPARE(ch1.avgValue, 104.5);
        }
        QVERIFY(found);
    }

    // 波形订阅只服务 deviceKey=1，且 ring1 只收到 dev1 的数据。
    QVERIFY(ring1->size() > 0);
    int totalPoints = 0;
    ring1->consume([&](const core::ChunkView& view) { totalPoints += view.pointCount; });
    QCOMPARE(totalPoints, 20); // 两批 dev1 各 10 点，不含 dev2

    // 越限：持续 200ms 窗口后触发报警并落库。
    for (int i = 0; i < 5; ++i) {
        SampleChunk high;
        high.linkKey = 1;
        high.deviceKey = 1;
        high.mainLink = true;
        high.channelCount = 2;
        high.pointCount = 1;
        high.wallMs = QDateTime::currentMSecsSinceEpoch();
        high.samples = {6500, 100};
        queue.push(std::move(high));
        pumpEvents(50);
    }
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
        std::lock_guard<std::mutex> lock(resultMutex);
        for (const AlarmSignalItem& item : alarms)
            if (item.raised && item.deviceId == QLatin1String("dev1"))
                return true;
        return false;
    })(), 2500);

    int raisedId = 0;
    {
        std::lock_guard<std::mutex> lock(resultMutex);
        for (const AlarmSignalItem& item : alarms) {
            if (item.raised && item.deviceId == QLatin1String("dev1")) {
                raisedId = item.alarmId;
                QCOMPARE(item.record.level, QStringLiteral("HIGH"));
                QCOMPARE(item.record.threshold, 6000.0);
                QCOMPARE(item.record.value, 6500.0);
                QVERIFY(item.record.id > 0);
            }
        }
    }
    QVERIFY(raisedId > 0);

    // 落库可见一条未恢复报警。
    {
        storage::SystemRepository repo;
        QString error;
        QVERIFY2(repo.open(dbPath, &error), qPrintable(error));
        QCOMPARE(repo.activeAlarmCount(), 1);
    }

    // 回落超过回差后恢复。
    for (int i = 0; i < 5; ++i) {
        SampleChunk low;
        low.linkKey = 1;
        low.deviceKey = 1;
        low.mainLink = true;
        low.channelCount = 2;
        low.pointCount = 1;
        low.wallMs = QDateTime::currentMSecsSinceEpoch();
        low.samples = {5000, 100};
        queue.push(std::move(low));
        pumpEvents(50);
    }
    QTRY_VERIFY_WITH_TIMEOUT(([&] {
        std::lock_guard<std::mutex> lock(resultMutex);
        for (const AlarmSignalItem& item : alarms)
            if (!item.raised && item.alarmId == raisedId)
                return true;
        return false;
    })(), 2500);
    {
        storage::SystemRepository repo;
        QString error;
        QVERIFY2(repo.open(dbPath, &error), qPrintable(error));
        QCOMPARE(repo.activeAlarmCount(), 0);
    }

    aggregator.stop();
    std::lock_guard<std::mutex> lock(resultMutex);
    QVERIFY(snapshots >= 1);
}

void TstTelemetryAggregator::snapshotMailboxCoalescesLatest()
{
    EngineFacade facade;
    facade.start(1);
    facade.setSinks(nullptr, nullptr, QString());
    QSignalSpy spy(&facade, &EngineFacade::snapshotReady);
    QTRY_VERIFY_WITH_TIMEOUT(spy.count() >= 1, 1500);

    spy.clear();
    // 主线程阻塞 650ms：聚合线程仍每 200ms 产生快照，但邮箱只保留最新一份。
    QThread::msleep(650);
    QCoreApplication::processEvents(QEventLoop::AllEvents, 1);
    QVERIFY(spy.count() >= 1);
    QVERIFY2(spy.count() == 1,
             qPrintable(QStringLiteral("阻塞期间应合并为 1 份快照，实际 %1 份")
                            .arg(spy.count())));
    const auto snapshot = spy.takeFirst().at(0).value<TelemetrySnapshot>();
    QVERIFY(snapshot.sequence >= 2);
    facade.shutdown();
}

QTEST_GUILESS_MAIN(TstTelemetryAggregator)
#include "tst_telemetry_aggregator.moc"
