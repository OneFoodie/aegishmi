// =============================================================================
// fleet_bench.cpp —— 1000 台设备集群压测工具（无界面）
//
// 用法：
//   aegis_fleet_bench.exe [--engine v2|legacy] [--devices 1000]
//       [--fleet fleet.json] [--port-base 10000] [--connect-timeout 5000]
//       [--run-seconds 5] [--json-out result.json] [--shards N]
//
// 输出：连接完成耗时、在线/有数据链路数、总帧/字节速率、每链路最小/最大/平均帧率、
//       进程 CPU/内存与失败链路列表。
// =============================================================================
#include "core/device_config.h"
#include "core/fleet_layout.h"
#include "engine/facade/engine_facade.h"
#include "service/device/device_manager.h"
#include "service/device/device_service.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QTemporaryFile>
#include <QThread>

#include <algorithm>
#include <atomic>
#include <cstdio>

#ifdef Q_OS_WIN
#include <windows.h>
#include <psapi.h>
#endif

using namespace aegis;

namespace {

void pumpEvents(int ms = 0)
{
    QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    if (ms > 0) {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < ms) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
            QThread::msleep(5);
        }
    }
}

double processCpuSeconds()
{
#ifdef Q_OS_WIN
    FILETIME createTime, exitTime, kernelTime, userTime;
    if (!GetProcessTimes(GetCurrentProcess(), &createTime, &exitTime,
                         &kernelTime, &userTime)) {
        return 0.0;
    }
    const auto toU64 = [](const FILETIME& ft) {
        ULARGE_INTEGER value;
        value.LowPart = ft.dwLowDateTime;
        value.HighPart = ft.dwHighDateTime;
        return value.QuadPart;
    };
    return static_cast<double>(toU64(kernelTime) + toU64(userTime)) * 1e-7;
#else
    return 0.0;
#endif
}

double processMemoryMB()
{
#ifdef Q_OS_WIN
    PROCESS_MEMORY_COUNTERS counters;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        return static_cast<double>(counters.WorkingSetSize) / (1024.0 * 1024.0);
#else
    Q_UNUSED(0);
#endif
    return 0.0;
}

struct FleetEntry {
    QString id;
    QString name;
    QString protocol;
    QString host;
    quint16 port = 9527;
    int unitId = 1;
    QString scpiQuery = QStringLiteral("MEAS:VOLT:DC?");
    int scpiPollMs = 100;
    double scpiScale = 1.0;
    QJsonObject options;
    bool autoConnect = true;
};

QVector<FleetEntry> defaultFleet(int devices, int basePort)
{
    QVector<FleetEntry> entries;
    entries.reserve(devices);
    for (int i = 0; i < devices; ++i) {
        FleetEntry entry;
        entry.id = QStringLiteral("dev%1").arg(i + 1);
        entry.name = QStringLiteral("设备-%1").arg(i + 1);
        const auto protocol = core::fleet::protocolAt(i);
        entry.protocol = QString::fromLatin1(core::fleet::protocolKey(protocol));
        entry.host = QStringLiteral("127.0.0.1");
        entry.port = static_cast<quint16>(basePort + i);
        entries.append(entry);
    }
    return entries;
}

bool loadFleetJson(const QString& path, QVector<FleetEntry>* entries, QString* error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("无法打开 %1").arg(path);
        return false;
    }
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        *error = QStringLiteral("JSON 解析失败：%1").arg(parseError.errorString());
        return false;
    }
    const QJsonArray devices = document.object().value(QStringLiteral("devices")).toArray();
    if (devices.isEmpty()) {
        *error = QStringLiteral("缺少 devices 数组");
        return false;
    }
    for (const QJsonValue& value : devices) {
        const QJsonObject object = value.toObject();
        FleetEntry entry;
        entry.id = object.value(QStringLiteral("id")).toString();
        entry.name = object.value(QStringLiteral("name")).toString(entry.id);
        entry.protocol = object.value(QStringLiteral("protocol")).toString(QStringLiteral("custom"));
        entry.host = object.value(QStringLiteral("host")).toString(QStringLiteral("127.0.0.1"));
        entry.port = static_cast<quint16>(object.value(QStringLiteral("port")).toInt(9527));
        entry.unitId = object.value(QStringLiteral("unitId")).toInt(1);
        entry.scpiQuery = object.value(QStringLiteral("scpiQuery"))
                              .toString(QStringLiteral("MEAS:VOLT:DC?"));
        entry.scpiPollMs = object.value(QStringLiteral("scpiPollMs")).toInt(100);
        entry.scpiScale = object.value(QStringLiteral("scpiScale")).toDouble(1.0);
        entry.options = object.value(QStringLiteral("options")).toObject();
        entry.autoConnect = object.value(QStringLiteral("autoConnect")).toBool(true);
        if (!entry.id.isEmpty())
            entries->append(entry);
    }
    return !entries->isEmpty();
}

service::LinkSpec toLinkSpec(const FleetEntry& entry)
{
    service::LinkSpec spec;
    spec.id = QStringLiteral("main");
    spec.role = QStringLiteral("main");
    spec.protocol = entry.protocol;
    spec.host = entry.host;
    spec.port = entry.port;
    spec.unitId = entry.unitId;
    spec.scpiQuery = entry.scpiQuery;
    spec.scpiPollMs = entry.scpiPollMs;
    spec.scpiScale = entry.scpiScale;
    spec.options = entry.options;
    spec.autoConnect = entry.autoConnect;
    return spec;
}

struct LinkRunInfo {
    service::LinkSpec spec;
    quint64 startFrames = 0;
    quint64 startBytes = 0;
};

int runV2(const QVector<FleetEntry>& entries, int connectTimeoutMs, int runSeconds,
          int shards, QJsonObject* result)
{
    engine::EngineFacade facade;
    facade.start(shards);
    facade.setSinks(nullptr, nullptr, QString());

    core::DeviceConfig config = core::DeviceConfig::make(6, 10000);

    QElapsedTimer connectTimer;
    connectTimer.start();
    for (const FleetEntry& entry : entries) {
        const service::LinkSpec spec = toLinkSpec(entry);
        facade.registerLink(entry.id, QStringLiteral("main"), entry.name,
                            QStringLiteral("main"), true, spec, config);
    }

    facade.connectAll();
    const int total = entries.size();
    QVector<service::LinkHealth> health;
    qint64 allOnlineMs = -1;
    qint64 allDataMs = -1;

    while (connectTimer.elapsed() < connectTimeoutMs) {
        pumpEvents(10);
        health = facade.linkHealth();
        int online = 0;
        int withData = 0;
        for (const service::LinkHealth& item : health) {
            if (item.connected)
                ++online;
            if (item.frames > 0)
                ++withData;
        }
        if (online == total && allOnlineMs < 0)
            allOnlineMs = connectTimer.elapsed();
        if (withData == total && allDataMs < 0) {
            allDataMs = connectTimer.elapsed();
            break;
        }
    }
    health = facade.linkHealth();
    int online = 0;
    int withData = 0;
    for (const service::LinkHealth& item : health) {
        if (item.connected)
            ++online;
        if (item.frames > 0)
            ++withData;
    }

    // 记录运行前基线
    QVector<LinkRunInfo> runInfo;
    runInfo.reserve(total);
    for (int i = 0; i < entries.size(); ++i) {
        LinkRunInfo info;
        info.spec = toLinkSpec(entries.at(i));
        const quint32 key = facade.keyFor(entries.at(i).id, QStringLiteral("main"));
        const service::DeviceStats stats = facade.linkStats(key);
        info.startFrames = stats.frames;
        info.startBytes = stats.bytes;
        runInfo.append(info);
    }

    const double cpuStart = processCpuSeconds();
    QElapsedTimer runTimer;
    runTimer.start();
    const qint64 runEnd = static_cast<qint64>(runSeconds) * 1000;
    while (runTimer.elapsed() < runEnd)
        pumpEvents(20);
    const double elapsedSec = qMax(0.001, static_cast<double>(runTimer.elapsed()) / 1000.0);
    const double cpuUsed = processCpuSeconds() - cpuStart;
    const double cpuPercent = cpuUsed / elapsedSec * 100.0;
    const double memoryMB = processMemoryMB();

    // 运行结束时统计每条链路的帧率
    double totalFrames = 0.0;
    double totalBytes = 0.0;
    double minFps = 1e9;
    double maxFps = 0.0;
    int activeLinks = 0;
    QJsonArray failedLinks;
    QJsonArray perLink;
    for (int i = 0; i < entries.size(); ++i) {
        const quint32 key = facade.keyFor(entries.at(i).id, QStringLiteral("main"));
        const service::DeviceStats stats = facade.linkStats(key);
        const service::LinkHealth item = [&] {
            const QVector<service::LinkHealth> one = facade.linkHealth(entries.at(i).id);
            return one.isEmpty() ? service::LinkHealth{} : one.first();
        }();
        const double frames = static_cast<double>(stats.frames - runInfo.at(i).startFrames);
        const double bytes = static_cast<double>(stats.bytes - runInfo.at(i).startBytes);
        totalFrames += frames;
        totalBytes += bytes;
        const double fps = frames / elapsedSec;
        if (item.connected) {
            minFps = std::min(minFps, fps);
            maxFps = std::max(maxFps, fps);
            if (fps > 0.0)
                ++activeLinks;
        } else {
            failedLinks.append(entries.at(i).id + QStringLiteral("@")
                               + QString::number(runInfo.at(i).spec.port));
        }
        if (i < 5) {
            QJsonObject one;
            one.insert(QStringLiteral("device"), entries.at(i).id);
            one.insert(QStringLiteral("protocol"), runInfo.at(i).spec.protocol);
            one.insert(QStringLiteral("fps"), fps);
            one.insert(QStringLiteral("bytesPerSec"), bytes / elapsedSec);
            perLink.append(one);
        }
    }
    if (minFps > 1e8)
        minFps = 0.0;

    QJsonObject obj;
    obj.insert(QStringLiteral("engine"), QStringLiteral("v2"));
    obj.insert(QStringLiteral("total"), total);
    obj.insert(QStringLiteral("online"), online);
    obj.insert(QStringLiteral("withData"), withData);
    obj.insert(QStringLiteral("allOnlineMs"), static_cast<double>(allOnlineMs));
    obj.insert(QStringLiteral("allDataMs"), static_cast<double>(allDataMs));
    obj.insert(QStringLiteral("runSeconds"), elapsedSec);
    obj.insert(QStringLiteral("totalFrames"), totalFrames);
    obj.insert(QStringLiteral("frameRate"), totalFrames / elapsedSec);
    obj.insert(QStringLiteral("byteRate"), totalBytes / elapsedSec);
    obj.insert(QStringLiteral("minLinkFps"), minFps);
    obj.insert(QStringLiteral("maxLinkFps"), maxFps);
    obj.insert(QStringLiteral("avgLinkFps"), total > 0 ? totalFrames / elapsedSec / total : 0.0);
    obj.insert(QStringLiteral("activeLinks"), activeLinks);
    obj.insert(QStringLiteral("failedLinks"), failedLinks);
    obj.insert(QStringLiteral("sampleLinks"), perLink);
    obj.insert(QStringLiteral("processCpuPercent"), cpuPercent);
    obj.insert(QStringLiteral("memoryMB"), memoryMB);

    std::printf("v2 fleet: total=%d online=%d withData=%d allOnline=%lldms allData=%lldms\n",
                total, online, withData, static_cast<long long>(allOnlineMs),
                static_cast<long long>(allDataMs));
    std::printf("run %.2fs: frames/s=%.1f bytes/s=%.1f minFps=%.2f maxFps=%.2f\n",
                elapsedSec, totalFrames / elapsedSec, totalBytes / elapsedSec,
                minFps, maxFps);
    std::printf("process cpu=%.2f%% memory=%.1fMB failed=%d\n",
                cpuPercent, memoryMB, failedLinks.size());

    *result = obj;
    facade.disconnectAll();
    facade.shutdown();
    return (online == total && withData == total) ? 0 : 1;
}

int runLegacy(const QVector<FleetEntry>& entries, int connectTimeoutMs, int runSeconds,
              QJsonObject* result)
{
    // legacy 基线：写临时 fleet.json 交给 DeviceManager。
    QTemporaryFile file(QDir::tempPath() + QStringLiteral("/aegis_bench_XXXXXX.json"));
    if (!file.open())
        return 2;
    QJsonArray devices;
    for (const FleetEntry& entry : entries) {
        QJsonObject object;
        object.insert(QStringLiteral("id"), entry.id);
        object.insert(QStringLiteral("name"), entry.name);
        object.insert(QStringLiteral("protocol"), entry.protocol);
        object.insert(QStringLiteral("host"), entry.host);
        object.insert(QStringLiteral("port"), static_cast<int>(entry.port));
        object.insert(QStringLiteral("unitId"), entry.unitId);
        object.insert(QStringLiteral("scpiQuery"), entry.scpiQuery);
        object.insert(QStringLiteral("scpiPollMs"), entry.scpiPollMs);
        object.insert(QStringLiteral("scpiScale"), entry.scpiScale);
        object.insert(QStringLiteral("options"), entry.options);
        object.insert(QStringLiteral("autoConnect"), entry.autoConnect);
        devices.append(object);
    }
    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    root.insert(QStringLiteral("devices"), devices);
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    file.flush();

    service::DeviceManager manager;
    QString error;
    if (!manager.loadFleet(file.fileName(), &error)) {
        std::fprintf(stderr, "load fleet failed: %s\n", error.toLocal8Bit().constData());
        return 2;
    }

    QElapsedTimer connectTimer;
    connectTimer.start();
    manager.connectAll();
    const int total = entries.size();
    qint64 allOnlineMs = -1;
    qint64 allDataMs = -1;
    while (connectTimer.elapsed() < connectTimeoutMs) {
        pumpEvents(20);
        const QVector<service::LinkHealth> health = manager.linkHealth();
        int online = 0;
        int withData = 0;
        for (const service::LinkHealth& item : health) {
            if (item.connected)
                ++online;
            if (item.frames > 0)
                ++withData;
        }
        if (online == total && allOnlineMs < 0)
            allOnlineMs = connectTimer.elapsed();
        if (withData == total && allDataMs < 0) {
            allDataMs = connectTimer.elapsed();
            break;
        }
    }
    const QVector<service::LinkHealth> health = manager.linkHealth();
    int online = 0;
    int withData = 0;
    for (const service::LinkHealth& item : health) {
        if (item.connected)
            ++online;
        if (item.frames > 0)
            ++withData;
    }
    QElapsedTimer runTimer;
    runTimer.start();
    const double cpuStart = processCpuSeconds();
    while (runTimer.elapsed() < static_cast<qint64>(runSeconds) * 1000)
        pumpEvents(20);
    const double elapsedSec = qMax(0.001, static_cast<double>(runTimer.elapsed()) / 1000.0);
    const double cpuPercent = (processCpuSeconds() - cpuStart) / elapsedSec * 100.0;
    const double memoryMB = processMemoryMB();

    std::printf("legacy fleet: total=%d online=%d withData=%d allOnline=%lldms allData=%lldms cpu=%.2f%% mem=%.1fMB\n",
                total, online, withData, static_cast<long long>(allOnlineMs),
                static_cast<long long>(allDataMs), cpuPercent, memoryMB);
    QJsonObject obj;
    obj.insert(QStringLiteral("engine"), QStringLiteral("legacy"));
    obj.insert(QStringLiteral("total"), total);
    obj.insert(QStringLiteral("online"), online);
    obj.insert(QStringLiteral("withData"), withData);
    obj.insert(QStringLiteral("allOnlineMs"), static_cast<double>(allOnlineMs));
    obj.insert(QStringLiteral("allDataMs"), static_cast<double>(allDataMs));
    obj.insert(QStringLiteral("processCpuPercent"), cpuPercent);
    obj.insert(QStringLiteral("memoryMB"), memoryMB);
    *result = obj;
    manager.disconnectAll();
    return (online == total && withData == total) ? 0 : 1;
}

} // namespace

int main(int argc, char* argv[])
{
    QCoreApplication app(argc, argv);

    QString engineMode = QStringLiteral("v2");
    QString fleetPath;
    QString jsonOut;
    int devices = 1000;
    int basePort = 10000;
    int connectTimeoutMs = 5000;
    int runSeconds = 5;
    int shards = 0;

    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        const QString arg = args.at(i);
        const auto nextValue = [&args, &i] {
            return (i + 1 < args.size()) ? args.at(++i) : QString();
        };
        if (arg == QLatin1String("--engine"))
            engineMode = nextValue().toLower();
        else if (arg == QLatin1String("--fleet"))
            fleetPath = nextValue();
        else if (arg == QLatin1String("--devices"))
            devices = nextValue().toInt();
        else if (arg == QLatin1String("--port-base"))
            basePort = nextValue().toInt();
        else if (arg == QLatin1String("--connect-timeout"))
            connectTimeoutMs = nextValue().toInt();
        else if (arg == QLatin1String("--run-seconds"))
            runSeconds = nextValue().toInt();
        else if (arg == QLatin1String("--json-out"))
            jsonOut = nextValue();
        else if (arg == QLatin1String("--shards"))
            shards = nextValue().toInt();
    }

    QVector<FleetEntry> entries;
    if (!fleetPath.isEmpty()) {
        QString error;
        if (!loadFleetJson(fleetPath, &entries, &error)) {
            std::fprintf(stderr, "load fleet failed: %s\n", error.toLocal8Bit().constData());
            return 2;
        }
    } else {
        entries = defaultFleet(devices, basePort);
    }

    QJsonObject result;
    int code = 0;
    if (engineMode == QLatin1String("legacy"))
        code = runLegacy(entries, connectTimeoutMs, runSeconds, &result);
    else
        code = runV2(entries, connectTimeoutMs, runSeconds, shards, &result);

    if (!jsonOut.isEmpty()) {
        QFile out(jsonOut);
        if (out.open(QIODevice::WriteOnly | QIODevice::Truncate))
            out.write(QJsonDocument(result).toJson(QJsonDocument::Indented));
    }
    return code;
}
