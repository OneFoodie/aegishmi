#include "service/device/device_manager.h"

#include "engine/facade/engine_facade.h"
#include "service/device/device_service.h"
#include "service/device/io_thread_pool.h"
#include "test/test_device.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QSet>
#include <QTimer>

namespace aegis::service {

namespace {

// v2 引擎直接支持的流式 TCP 协议；
// 自定义串口、OPC UA、RTU、SECS 仍走旧执行器路径（串口由 QSerialPort 驱动）。
bool supportsV2(const QString& protocol)
{
    return protocol == QLatin1String("custom")
        || protocol == QLatin1String("modbusTcp")
        || protocol == QLatin1String("scpi")
        || protocol == QLatin1String("mqtt")
        || protocol == QLatin1String("ethernetIp")
        || protocol == QLatin1String("eip");
}

// 用设备级单链路字段合成一条主链路（旧 fleet.json 兼容路径）。
LinkSpec linkFromSpec(const DeviceSpec& spec)
{
    LinkSpec link;
    link.id = QStringLiteral("main");
    link.role = QStringLiteral("main");
    link.protocol = spec.protocol;
    link.host = spec.host;
    link.port = spec.port;
    link.unitId = spec.unitId;
    link.baudRate = spec.baudRate;
    link.endpoint = spec.endpoint;
    link.deviceConfigPath = spec.deviceConfigPath;
    link.autoConnect = spec.autoConnect;
    link.scpiQuery = spec.scpiQuery;
    link.scpiPollMs = spec.scpiPollMs;
    link.scpiScale = spec.scpiScale;
    link.scpiTransport = spec.scpiTransport;
    link.options = spec.options;
    return link;
}

// 把链路参数回写到设备级字段，供界面按旧方式展示主链路。
void syncSpecFromMain(DeviceSpec* spec, const QVector<LinkSpec>& links)
{
    for (const LinkSpec& link : links) {
        if (!link.isMain())
            continue;
        spec->protocol = link.protocol;
        spec->host = link.host;
        spec->port = link.port;
        spec->unitId = link.unitId;
        spec->baudRate = link.baudRate;
        spec->endpoint = link.endpoint;
        spec->deviceConfigPath = link.deviceConfigPath;
        spec->autoConnect = link.autoConnect;
        spec->scpiQuery = link.scpiQuery;
        spec->scpiPollMs = link.scpiPollMs;
        spec->scpiScale = link.scpiScale;
        spec->scpiTransport = link.scpiTransport;
        spec->options = link.options;
        break;
    }
}

LinkSpec parseLink(const QJsonObject& object, const QDir& baseDir, const QString& defaultId)
{
    LinkSpec link;
    link.id = object.value(QStringLiteral("id")).toString(defaultId);
    link.role = object.value(QStringLiteral("role")).toString(QStringLiteral("main"));
    link.protocol = object.value(QStringLiteral("protocol")).toString(
        QStringLiteral("custom"));
    link.host = object.value(QStringLiteral("host")).toString(QStringLiteral("127.0.0.1"));
    link.port = static_cast<quint16>(object.value(QStringLiteral("port")).toInt(9527));
    link.unitId = object.value(QStringLiteral("unitId")).toInt(1);
    link.baudRate = object.value(QStringLiteral("baudRate")).toInt(115200);
    link.endpoint = object.value(QStringLiteral("endpoint")).toString();
    link.autoConnect = object.value(QStringLiteral("autoConnect")).toBool(true);
    link.scpiQuery = object.value(QStringLiteral("scpiQuery")).toString(
        QStringLiteral("MEAS:VOLT:DC?"));
    link.scpiPollMs = object.value(QStringLiteral("scpiPollMs")).toInt(100);
    link.scpiScale = object.value(QStringLiteral("scpiScale")).toDouble(1.0);
    link.scpiTransport = object.value(QStringLiteral("transport")).toString(
        QStringLiteral("tcp"));
    link.options = object.value(QStringLiteral("options")).toObject();

    QString configPath = object.value(QStringLiteral("config")).toString();
    if (!configPath.isEmpty() && QDir::isRelativePath(configPath))
        configPath = baseDir.absoluteFilePath(configPath);
    link.deviceConfigPath = configPath;
    return link;
}

// 解析一台设备（单链路字段 + 可选 links 数组）。
DeviceSpec parseDevice(const QJsonObject& object, const QDir& baseDir, int index)
{
    DeviceSpec spec;
    spec.id = object.value(QStringLiteral("id")).toString(
        QStringLiteral("dev%1").arg(index));
    spec.name = object.value(QStringLiteral("name")).toString(spec.id);
    spec.protocol = object.value(QStringLiteral("protocol")).toString(
        QStringLiteral("custom"));
    spec.host = object.value(QStringLiteral("host")).toString(
        QStringLiteral("127.0.0.1"));
    spec.port = static_cast<quint16>(object.value(QStringLiteral("port")).toInt(9527));
    spec.unitId = object.value(QStringLiteral("unitId")).toInt(1);
    spec.baudRate = object.value(QStringLiteral("baudRate")).toInt(115200);
    spec.endpoint = object.value(QStringLiteral("endpoint")).toString();
    spec.autoConnect = object.value(QStringLiteral("autoConnect")).toBool(true);
    spec.scpiQuery = object.value(QStringLiteral("scpiQuery")).toString(
        QStringLiteral("MEAS:VOLT:DC?"));
    spec.scpiPollMs = object.value(QStringLiteral("scpiPollMs")).toInt(100);
    spec.scpiScale = object.value(QStringLiteral("scpiScale")).toDouble(1.0);
    spec.scpiTransport = object.value(QStringLiteral("transport")).toString(
        QStringLiteral("tcp"));
    spec.options = object.value(QStringLiteral("options")).toObject();

    // 通道配置路径：相对清单文件所在目录解析，便于整包移动。
    QString configPath = object.value(QStringLiteral("config")).toString();
    if (!configPath.isEmpty() && QDir::isRelativePath(configPath))
        configPath = baseDir.absoluteFilePath(configPath);
    spec.deviceConfigPath = configPath;

    // 多链路：links 为空时按旧单链路字段合成一条主链路。
    const QJsonArray links = object.value(QStringLiteral("links")).toArray();
    if (links.isEmpty()) {
        spec.links = {linkFromSpec(spec)};
    } else {
        QSet<QString> seen;
        int linkIndex = 0;
        for (const QJsonValue& linkValue : links) {
            LinkSpec link = parseLink(linkValue.toObject(), baseDir,
                                      QStringLiteral("link%1").arg(++linkIndex));
            if (link.id.isEmpty() || seen.contains(link.id))
                continue;
            seen.insert(link.id);
            spec.links.append(link);
        }
        if (spec.links.isEmpty())
            spec.links = {linkFromSpec(spec)};
        syncSpecFromMain(&spec, spec.links);
    }
    return spec;
}

// 从 I/O 线程池借一条通信线程：重载链路独占，其余共享。
QThread* acquireIoThread(const LinkSpec& link, const core::DeviceConfig& config)
{
    return IoThreadPool::instance().acquire(
        IoThreadPool::prefersExclusive(link.protocol, config.sampleRateHz));
}

// 测试引擎的路由对象：按步骤的 linkId 选择链路，空则主链路。
class LinkRouter final : public aegis::test::ITestDevice {
public:
    LinkRouter(DeviceManager* manager, QString deviceId)
        : manager_(manager)
        , deviceId_(std::move(deviceId))
    {
    }

    bool sendCommand(test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status,
                     const QString& linkId) override
    {
        DeviceService* service = manager_->link(deviceId_, linkId);
        if (service == nullptr)
            return false;
        return service->sendCommand(command, channel, value, timeoutMs, status, linkId);
    }

    bool queryText(const QString& cmd, int timeoutMs, QString* value,
                   QString* errorMessage, const QString& linkId) override
    {
        DeviceService* service = manager_->link(deviceId_, linkId);
        if (service == nullptr) {
            if (errorMessage != nullptr)
                *errorMessage = QStringLiteral("链路不存在：%1").arg(linkId);
            return false;
        }
        return service->queryText(cmd, timeoutMs, value, errorMessage, linkId);
    }

    std::vector<std::int16_t> sampleWindow(int channel, int windowMs,
                                           const QString& linkId) override
    {
        DeviceService* service = manager_->link(deviceId_, linkId);
        return service != nullptr
            ? service->sampleWindow(channel, windowMs, linkId)
            : std::vector<std::int16_t>{};
    }

    int sampleRateHz(const QString& linkId) const override
    {
        DeviceService* service = manager_->link(deviceId_, linkId);
        return service != nullptr ? service->sampleRateHz(linkId) : 0;
    }

    test::MotionOutcome runMotion(const test::MotionSpec& spec,
                                  const QString& linkId) override
    {
        DeviceService* service = manager_->link(deviceId_, linkId);
        if (service == nullptr) {
            test::MotionOutcome outcome;
            outcome.error = QStringLiteral("链路不存在：%1").arg(linkId);
            return outcome;
        }
        return service->runMotion(spec, linkId);
    }

    void abortMotion(const QString& linkId) override
    {
        if (DeviceService* service = manager_->link(deviceId_, linkId))
            service->abortMotion(linkId);
    }

private:
    DeviceManager* manager_ = nullptr;
    QString deviceId_;
};

} // namespace

DeviceManager::DeviceManager(QObject* parent)
    : QObject(parent)
{
    // M5 开关：默认使用 v2 新引擎；AEGIS_ENGINE=legacy 可回退旧路径一个周期。
    const QString mode = qEnvironmentVariable("AEGIS_ENGINE").trimmed().toLower();
    const bool useV2 = mode != QLatin1String("legacy");
    if (useV2) {
        engine_ = new engine::EngineFacade(this);
        engine_->start();
        connect(engine_, &engine::EngineFacade::linkConnectionChanged, this,
                [this](quint32 key, const QString&, const QString&, bool connected,
                       const QString& detail) {
                    onEngineConnectionChanged(key, connected, detail);
                });
        connect(engine_, &engine::EngineFacade::connectProgress, this,
                &DeviceManager::connectProgress);
        connect(engine_, &engine::EngineFacade::connectAllFinished, this,
                &DeviceManager::connectAllFinished);
        connect(engine_, &engine::EngineFacade::deviceLog, this,
                &DeviceManager::deviceLog);
        connect(engine_, &engine::EngineFacade::sampleWindowReady, this,
                [this](const QString& deviceId, const QString& linkId, quint64 captureId,
                       int channel, const QVector<qint16>& samples) {
                    onEngineSampleWindowReady(deviceId, linkId, captureId, channel, samples);
                });
        connect(engine_, &engine::EngineFacade::sampleWindowFailed, this,
                [this](const QString& deviceId, const QString& linkId, quint64 captureId,
                       const QString& reason) {
                    onEngineSampleWindowFailed(deviceId, linkId, captureId, reason);
                });
    }
}

DeviceManager::~DeviceManager()
{
    if (engine_ != nullptr) {
        engine_->disconnect(this);
        engine_->shutdown();
    }
    // DeviceService 析构会停掉/释放通信线程，这里按顺序释放即可。
    for (Entry& entry : entries_)
        removeEntry(entry);
    entries_.clear();
}

void DeviceManager::removeEntry(Entry& entry)
{
    for (LinkEntry& link : entry.links) {
        if (link.engineLink && engine_ != nullptr)
            engine_->removeLink(link.engineKey);
        engineLinkPaths_.remove(link.engineKey);
        delete link.service;
        link.service = nullptr;
    }
    entry.links.clear();
    delete entry.router;
    entry.router = nullptr;
}

QString DeviceManager::defaultFleetPath()
{
    const QString fromEnv = qEnvironmentVariable("AEGIS_FLEET_CONFIG");
    if (!fromEnv.isEmpty() && QFileInfo::exists(fromEnv))
        return fromEnv;

    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList bases{appDir, appDir + QStringLiteral("/../..")};
    for (const QString& base : bases) {
        // 优先分设备目录：fleet.d/*.json（每台设备一个文件）。
        const QString dir = base + QStringLiteral("/configs/devices/fleet.d");
        if (QFileInfo(dir).isDir()
            && !QDir(dir).entryInfoList({QStringLiteral("*.json")}, QDir::Files).isEmpty()) {
            return dir;
        }
        // 兼容旧的单文件清单。
        const QString file = base + QStringLiteral("/configs/devices/fleet.json");
        if (QFileInfo::exists(file))
            return file;
    }
    return QString();
}

core::DeviceConfig DeviceManager::loadDeviceConfig(const QString& path)
{
    if (path.isEmpty())
        return core::DeviceConfig::loadActive();

    QFileInfo info(path);
    if (!info.exists())
        return core::DeviceConfig::loadActive();

    return core::DeviceConfig::load(path);
}

// =============================================================================
// readFleet：把文件/目录清单解析为设备列表（不做任何增量或连接动作）
//
// 目录模式（fleet.d）下每个 *.json 视为一台设备；也支持单文件里写
// {"devices":[...]}。单个文件正在写入或格式错误时跳过，等待下一次变更事件。
// =============================================================================
bool DeviceManager::readFleet(const QString& path, QVector<FleetDevice>* devices,
                              QString* error) const
{
    const QFileInfo info(path);
    QVector<QJsonObject> objects;
    QVector<QDir> baseDirs;

    if (info.isDir()) {
        const QDir dir(info.absoluteFilePath());
        const QFileInfoList files =
            dir.entryInfoList({QStringLiteral("*.json")}, QDir::Files, QDir::Name);
        for (const QFileInfo& fileInfo : files) {
            QFile file(fileInfo.absoluteFilePath());
            if (!file.open(QIODevice::ReadOnly))
                continue;
            QJsonParseError parseError{};
            const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
            if (parseError.error != QJsonParseError::NoError || !document.isObject())
                continue;

            const QJsonObject root = document.object();
            const QJsonArray list = root.value(QStringLiteral("devices")).toArray();
            if (list.isEmpty()) {
                objects.append(root); // 单设备文件：根对象即设备
                baseDirs.append(fileInfo.absoluteDir());
            } else {
                for (const QJsonValue& value : list) {
                    objects.append(value.toObject());
                    baseDirs.append(fileInfo.absoluteDir());
                }
            }
        }
        if (objects.isEmpty()) {
            if (error != nullptr)
                *error = QStringLiteral("设备目录为空或没有可解析的 JSON：%1").arg(path);
            return false;
        }
    } else {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly)) {
            if (error != nullptr)
                *error = QStringLiteral("无法打开设备清单：%1").arg(file.errorString());
            return false;
        }
        QJsonParseError parseError{};
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            if (error != nullptr)
                *error = QStringLiteral("设备清单 JSON 解析失败：%1").arg(parseError.errorString());
            return false;
        }
        const QJsonArray list = document.object().value(QStringLiteral("devices")).toArray();
        if (list.isEmpty()) {
            if (error != nullptr)
                *error = QStringLiteral("设备清单为空（缺少 devices 数组）");
            return false;
        }
        for (const QJsonValue& value : list) {
            objects.append(value.toObject());
            baseDirs.append(info.absoluteDir());
        }
    }

    QSet<QString> seen;
    int index = 0;
    for (int i = 0; i < objects.size(); ++i) {
        DeviceSpec spec = parseDevice(objects.at(i), baseDirs.at(i), ++index);
        if (spec.id.isEmpty() || seen.contains(spec.id))
            continue; // 重复 id 只保留第一个
        seen.insert(spec.id);
        devices->append(FleetDevice{spec, objects.at(i)});
    }
    return !devices->isEmpty();
}

bool DeviceManager::loadFleet(const QString& path, QString* error)
{
    // 先通知界面解除对旧 DeviceService 的引用，再销毁旧设备。
    emit fleetAboutToReload();
    // 重新加载前先释放旧设备（会停止/释放通信线程）。
    for (Entry& entry : entries_)
        removeEntry(entry);
    entries_.clear();
    if (engine_ != nullptr)
        engine_->clearLinks();
    connectQueue_.clear();
    connectInFlight_.clear();
    if (connectTimer_ != nullptr)
        connectTimer_->stop();

    QString fleetPath = path;
    if (fleetPath.isEmpty())
        fleetPath = defaultFleetPath();

    if (fleetPath.isEmpty() || !QFileInfo::exists(fleetPath)) {
        // 没有清单：退化为 1 台默认设备，保持单设备模式可用。
        fleetPath_.clear();
        DeviceSpec spec;
        spec.id = QStringLiteral("dev1");
        spec.name = QStringLiteral("设备-1");
        spec.protocol = QStringLiteral("custom");
        spec.host = QStringLiteral("127.0.0.1");
        spec.port = 9527;
        addDevice(spec, core::DeviceConfig::loadActive());
        if (error != nullptr && !fleetPath.isEmpty())
            *error = QStringLiteral("设备清单不存在：%1").arg(fleetPath);
        emit fleetLoaded();
        return !entries_.isEmpty();
    }

    QVector<FleetDevice> devices;
    if (!readFleet(fleetPath, &devices, error))
        return false;

    fleetPath_ = fleetPath;
    for (const FleetDevice& device : devices) {
        addDevice(device.spec, loadDeviceConfig(device.spec.deviceConfigPath));
        if (Entry* entry = find(device.spec.id))
            entry->raw = device.raw;
    }

    watchFleet(fleetPath_);
    emit fleetLoaded();
    return !entries_.isEmpty();
}

// =============================================================================
// reloadFleet：按 id 做增/改/删 diff 的热加载
//
// 原文 JSON 一致的设备直接跳过（不断开、不重建），只处理真正变化的设备；
// 解析失败时保留旧配置，避免编辑器半写入瞬间清空设备列表。
// =============================================================================
bool DeviceManager::reloadFleet(QString* error)
{
    if (fleetPath_.isEmpty() || !QFileInfo::exists(fleetPath_))
        return false;

    QVector<FleetDevice> devices;
    if (!readFleet(fleetPath_, &devices, error))
        return false; // 半写入/格式错误：保留旧配置

    // 即将按 id 增改删链路，先让界面解除可能指向旧服务的引用。
    emit fleetAboutToReload();

    QSet<QString> incoming;
    for (const FleetDevice& device : devices)
        incoming.insert(device.spec.id);

    // 删除已从清单移除的设备。
    for (int i = entries_.size() - 1; i >= 0; --i) {
        if (incoming.contains(entries_.at(i).spec.id))
            continue;
        removeEntry(entries_[i]);
        entries_.removeAt(i);
    }

    for (const FleetDevice& device : devices) {
        Entry* entry = find(device.spec.id);
        if (entry == nullptr) {
            addDevice(device.spec, loadDeviceConfig(device.spec.deviceConfigPath));
            if (Entry* added = find(device.spec.id))
                added->raw = device.raw;
            continue;
        }
        if (entry->raw == device.raw)
            continue; // 原文未变化：保持现有连接
        applyDeviceUpdate(entry, device.spec);
        entry->raw = device.raw;
    }

    // 编辑器常用"替换文件"方式保存，文件监听会丢失，这里补回来。
    watchFleet(fleetPath_);
    emit fleetLoaded();
    return true;
}

// 更新链路参数；当协议在 v2（TCP）与 legacy（串口/RTU 等）之间切换时重建链路服务。
// 返回 true 表示链路对象已重建。
bool DeviceManager::prepareLinkForSpec(Entry& entry, LinkEntry& link, const LinkSpec& spec)
{
    const bool wantEngine = engine_ != nullptr && supportsV2(spec.protocol);
    if (wantEngine == link.engineLink) {
        link.spec = spec;
        return false;
    }

    if (link.engineLink && engine_ != nullptr)
        engine_->removeLink(link.engineKey);
    engineLinkPaths_.remove(link.engineKey);
    delete link.service;
    link.service = nullptr;

    const core::DeviceConfig linkConfig = spec.deviceConfigPath == entry.spec.deviceConfigPath
        ? entry.config
        : loadDeviceConfig(spec.deviceConfigPath);
    link = makeLinkEntry(entry.spec.id, spec, linkConfig, entry.spec.name);
    return true;
}

// 用最新 spec 更新一台已存在的设备：删除多余链路，更新/补充变化的链路。
void DeviceManager::applyDeviceUpdate(Entry* entry, const DeviceSpec& spec)
{
    if (entry == nullptr)
        return;

    entry->config = loadDeviceConfig(spec.deviceConfigPath);
    const QVector<LinkSpec> links = spec.links.isEmpty()
        ? QVector<LinkSpec>{linkFromSpec(spec)}
        : spec.links;

    // 删除不再存在的链路。
    for (int i = entry->links.size() - 1; i >= 0; --i) {
        bool present = false;
        for (const LinkSpec& linkSpec : links) {
            if (linkSpec.id == entry->links.at(i).spec.id) {
                present = true;
                break;
            }
        }
        if (!present) {
            delete entry->links[i].service;
            entry->links.removeAt(i);
        }
    }

    // 更新或补充链路；参数未变化的链路保持连接。
    for (const LinkSpec& linkSpec : links) {
        LinkEntry* link = findLinkById(entry, linkSpec.id);
        if (link == nullptr) {
            const core::DeviceConfig linkConfig =
                linkSpec.deviceConfigPath == spec.deviceConfigPath
                ? entry->config
                : loadDeviceConfig(linkSpec.deviceConfigPath);
            entry->links.append(makeLinkEntry(entry->spec.id, linkSpec, linkConfig,
                                              entry->spec.name));
            continue;
        }
        if (sameLink(link->spec, linkSpec))
            continue;
        const bool rebuilt = prepareLinkForSpec(*entry, *link, linkSpec);
        if (!rebuilt && link->engineLink && engine_ != nullptr) {
            engine_->updateLink(link->engineKey, spec.name, linkSpec.role,
                                linkSpec.isMain(), linkSpec, entry->config);
        }
        if (linkSpec.autoConnect)
            applyLink(*entry, *link);
    }

    entry->spec = spec;
    entry->spec.links = links;
    syncSpecFromMain(&entry->spec, links);
}

void DeviceManager::watchFleet(const QString& path)
{
    if (watcher_ == nullptr) {
        watcher_ = new QFileSystemWatcher(this);
        connect(watcher_, &QFileSystemWatcher::directoryChanged, this,
                [this] { scheduleReload(); });
        connect(watcher_, &QFileSystemWatcher::fileChanged, this,
                [this] { scheduleReload(); });
    }
    if (reloadTimer_ == nullptr) {
        reloadTimer_ = new QTimer(this);
        reloadTimer_->setSingleShot(true);
        connect(reloadTimer_, &QTimer::timeout, this, [this] {
            // 文件被整包替换后监听会丢失，重新挂上再重载。
            const QFileInfo info(fleetPath_);
            if (info.isFile() && watcher_ != nullptr
                && !watcher_->files().contains(info.absoluteFilePath())) {
                watcher_->addPath(info.absoluteFilePath());
            }
            reloadFleet();
        });
    }

    if (path.isEmpty() || watcher_ == nullptr)
        return;
    const QString absolute = QFileInfo(path).absoluteFilePath();
    if (!watcher_->directories().contains(absolute) && !watcher_->files().contains(absolute))
        watcher_->addPath(absolute);
}

void DeviceManager::scheduleReload()
{
    if (reloadTimer_ != nullptr)
        reloadTimer_->start(500); // 500ms 去抖：编辑器保存常触发多次事件
}

bool DeviceManager::sameLink(const LinkSpec& a, const LinkSpec& b)
{
    return a.id == b.id && a.role == b.role && a.protocol == b.protocol
        && a.host == b.host && a.port == b.port && a.unitId == b.unitId
        && a.baudRate == b.baudRate && a.endpoint == b.endpoint
        && a.deviceConfigPath == b.deviceConfigPath
        && a.autoConnect == b.autoConnect && a.scpiQuery == b.scpiQuery
        && a.scpiPollMs == b.scpiPollMs && a.scpiScale == b.scpiScale
        && a.scpiTransport == b.scpiTransport && a.options == b.options;
}


bool DeviceManager::addDevice(const DeviceSpec& spec, const core::DeviceConfig& config)
{
    if (spec.id.isEmpty() || contains(spec.id))
        return false;

    Entry entry;
    entry.spec = spec;
    entry.config = config;

    const QVector<LinkSpec> links = spec.links.isEmpty()
        ? QVector<LinkSpec>{linkFromSpec(spec)}
        : spec.links;
    entry.spec.links = links;
    syncSpecFromMain(&entry.spec, links);

    const QString id = spec.id;
    for (const LinkSpec& linkSpec : links) {
        const core::DeviceConfig linkConfig = linkSpec.deviceConfigPath == spec.deviceConfigPath
            ? config
            : loadDeviceConfig(linkSpec.deviceConfigPath);
        entry.links.append(makeLinkEntry(id, linkSpec, linkConfig, spec.name));
    }

    entry.router = new LinkRouter(this, id);
    entries_.append(entry);
    return true;
}

// 创建一条链路服务并接好聚合信号（新增设备/新增链路/热加载共用）。
DeviceManager::LinkEntry DeviceManager::makeLinkEntry(const QString& deviceId,
                                                     const LinkSpec& spec,
                                                     const core::DeviceConfig& config,
                                                     const QString& deviceName)
{
    LinkEntry link;
    link.spec = spec;

    if (engine_ != nullptr && supportsV2(spec.protocol)) {
        link.engineLink = true;
        link.service = new DeviceService(this, config, nullptr, true);
        link.engineKey = engine_->registerLink(
            deviceId, spec.id, deviceName.isEmpty() ? deviceId : deviceName,
            spec.role, spec.isMain(), spec, config);
        link.service->bindEngineProxy(engine_, link.engineKey);
        engineLinkPaths_.insert(link.engineKey, qMakePair(deviceId, spec.id));
    } else {
        link.service = new DeviceService(this, config, acquireIoThread(spec, config));
    }

    const QString linkId = spec.id;
    const bool isMain = spec.isMain();
    connect(link.service, &DeviceService::connectedChanged, this,
            [this, deviceId, linkId](bool connected, const QString& detail) {
                onLinkConnectionChanged(deviceId, linkId, connected);
                emit deviceConnectionChanged(deviceId, linkId, connected, detail);
            });
    connect(link.service, &DeviceService::logMessage, this,
            [this, deviceId, linkId](const QString& message) {
                emit deviceLog(deviceId, linkId, message);
            });
    if (isMain) {
        connect(link.service, &DeviceService::summaryReady, this,
                [this, deviceId](const aegis::service::DeviceSummary& summary) {
                    emit deviceSummaryReady(deviceId, summary);
                });
    }
    return link;
}

QStringList DeviceManager::ids() const
{
    QStringList result;
    result.reserve(entries_.size());
    for (const Entry& entry : entries_)
        result.append(entry.spec.id);
    return result;
}

bool DeviceManager::contains(const QString& id) const
{
    return find(id) != nullptr;
}

DeviceSpec DeviceManager::spec(const QString& id) const
{
    if (const Entry* entry = find(id))
        return entry->spec;
    return {};
}

core::DeviceConfig DeviceManager::config(const QString& id) const
{
    if (const Entry* entry = find(id))
        return entry->config;
    return {};
}

DeviceService* DeviceManager::device(const QString& id) const
{
    if (const Entry* entry = find(id)) {
        const LinkEntry* link = findLink(entry, QString());
        return link != nullptr ? link->service : nullptr;
    }
    return nullptr;
}

DeviceService* DeviceManager::link(const QString& id, const QString& linkId) const
{
    if (const Entry* entry = find(id)) {
        const LinkEntry* link = findLink(entry, linkId);
        return link != nullptr ? link->service : nullptr;
    }
    return nullptr;
}

QStringList DeviceManager::linkIds(const QString& id) const
{
    QStringList result;
    if (const Entry* entry = find(id)) {
        result.reserve(entry->links.size());
        for (const LinkEntry& link : entry->links)
            result.append(link.spec.id);
    }
    return result;
}

QString DeviceManager::mainLinkId(const QString& id) const
{
    if (const Entry* entry = find(id)) {
        const LinkEntry* link = findLink(entry, QString());
        if (link != nullptr)
            return link->spec.id;
    }
    return {};
}

LinkSpec DeviceManager::linkSpec(const QString& id, const QString& linkId) const
{
    if (const Entry* entry = find(id)) {
        const LinkEntry* link = findLink(entry, linkId);
        if (link != nullptr)
            return link->spec;
    }
    return {};
}

QVector<LinkHealth> DeviceManager::linkHealth(const QString& id) const
{
    QVector<LinkHealth> result;
    for (const Entry& entry : entries_) {
        if (!id.isEmpty() && entry.spec.id != id)
            continue;
        for (const LinkEntry& link : entry.links) {
            if (link.service == nullptr)
                continue;

            LinkHealth health;
            health.deviceId = entry.spec.id;
            health.linkId = link.spec.id;
            health.role = link.spec.role;
            health.protocol = link.spec.protocol;
            health.connected = link.service->isConnected();
            health.lastInboundAgeMs = link.service->lastInboundAgeMs();
            const DeviceStats stats = link.service->stats();
            health.frames = stats.frames;
            health.crcErrors = stats.crcErrors;
            health.bytes = stats.bytes;
            health.reconnectAttempts = link.service->reconnectAttempts();
            result.append(health);
        }
    }
    return result;
}

aegis::test::ITestDevice* DeviceManager::testDevice(const QString& id) const
{
    if (const Entry* entry = find(id))
        return entry->router;
    return nullptr;
}

void DeviceManager::connectDevice(const QString& id, const DeviceSpec& spec)
{
    Entry* entry = find(id);
    if (entry == nullptr)
        return;

    // 地址/站号等参数以最新传入的为准；通道配置保持不变。
    entry->spec = spec;

    if (!spec.links.isEmpty()) {
        // 配置显式给出链路：按 id 更新已有链路，缺失的补建。
        for (const LinkSpec& linkSpec : spec.links) {
            LinkEntry* link = findLink(entry, linkSpec.id);
            if (link != nullptr) {
                prepareLinkForSpec(*entry, *link, linkSpec);
            } else {
                entry->links.append(makeLinkEntry(id, linkSpec, entry->config, entry->spec.name));
            }
        }
    } else if (!entry->links.isEmpty()) {
        // 旧式单链路参数：只更新主链路，保留辅助链路。
        LinkSpec mainSpec = linkFromSpec(spec);
        LinkEntry* mainLink = findLink(entry, QString());
        if (mainLink != nullptr) {
            mainSpec.id = mainLink->spec.id;
            mainSpec.role = mainLink->spec.role;
            prepareLinkForSpec(*entry, *mainLink, mainSpec);
        }
        QVector<LinkSpec> merged;
        for (const LinkEntry& link : entry->links)
            merged.append(link.spec);
        entry->spec.links = merged;
        syncSpecFromMain(&entry->spec, merged);
    }

    for (LinkEntry& link : entry->links) {
        if (link.spec.autoConnect)
            applyLink(*entry, link);
    }
}

void DeviceManager::connectLink(const QString& id, const QString& linkId, const LinkSpec& spec)
{
    Entry* entry = find(id);
    if (entry == nullptr)
        return;

    LinkEntry* link = findLink(entry, linkId);
    if (link == nullptr || link->service == nullptr)
        return;

    LinkSpec next = spec;
    next.id = linkId.isEmpty() ? link->spec.id : linkId;
    prepareLinkForSpec(*entry, *link, next);
    applyLink(*entry, *link);
}

void DeviceManager::applyLink(Entry& entry, LinkEntry& link)
{
    if (link.service == nullptr)
        return;
    if (link.engineLink && engine_ != nullptr) {
        engine_->updateLink(link.engineKey, entry.spec.name, link.spec.role,
                            link.spec.isMain(), link.spec, entry.config);
        if (link.spec.protocol == QLatin1String("scpi")
            && link.spec.scpiTransport.compare(QLatin1String("tcp"),
                                               Qt::CaseInsensitive) != 0) {
            link.service->deliverConnectedChanged(
                false, QStringLiteral("SCPI 传输 %1 需要厂商驱动，当前版本未启用")
                           .arg(link.spec.scpiTransport));
            return;
        }
        engine_->connectLink(link.engineKey, link.spec);
        return;
    }
    applySpec(link.service, link.spec);
}

void DeviceManager::disconnectLink(const QString& id, const QString& linkId)
{
    Entry* entry = find(id);
    if (entry == nullptr)
        return;
    if (LinkEntry* link = findLink(entry, linkId)) {
        if (link->service != nullptr)
            link->service->disconnectDevice();
    }
}

void DeviceManager::disconnectDevice(const QString& id)
{
    if (Entry* entry = find(id)) {
        for (LinkEntry& link : entry->links) {
            if (link.service != nullptr)
                link.service->disconnectDevice();
        }
    }
}

// =============================================================================
// connectAll：错峰连接调度
//
// 500 条链路同步连接会形成连接风暴（瞬间 500 个 TCP SYN + 500 个事件），
// 这里改为队列调度：并发上限 8，每 50~80ms 抖动补位一个，完成一个补一个。
// 单条链路的"完成"= 连上（connectedChanged(true)）或 2 秒内没连上（计失败）。
// =============================================================================
void DeviceManager::connectAll()
{
    if (engine_ != nullptr) {
        // v2：批量调度由 ConnectionScheduler 负责；legacy 回退链路（OPC UA/RTU/SECS）直接连接。
        for (Entry& entry : entries_) {
            for (LinkEntry& link : entry.links) {
                if (!link.engineLink && link.spec.autoConnect && link.service != nullptr)
                    applySpec(link.service, link.spec);
            }
        }
        engine_->connectAll();
        return;
    }

    if (connectTimer_ == nullptr) {
        connectTimer_ = new QTimer(this);
        connectTimer_->setSingleShot(true);
        connect(connectTimer_, &QTimer::timeout, this, &DeviceManager::pumpConnectQueue);
    }
    connectTimer_->stop();
    connectQueue_.clear();
    connectInFlight_.clear();
    connectTotal_ = 0;
    connectDone_ = 0;
    connectFailed_ = 0;

    for (const Entry& entry : entries_) {
        for (const LinkEntry& link : entry.links) {
            if (link.spec.autoConnect && link.service != nullptr)
                connectQueue_.append(ConnectJob{entry.spec.id, link.spec.id, link.spec});
        }
    }
    connectTotal_ = connectQueue_.size();
    emit connectProgress(0, connectTotal_, 0);

    if (connectTotal_ == 0) {
        emit connectAllFinished(0, 0);
        return;
    }
    pumpConnectQueue();
}

void DeviceManager::pumpConnectQueue()
{
    constexpr int kMaxConcurrent = 8;

    // 一次只放一条：首条立即开始，其余按 50~80ms 抖动错峰。
    if (!connectQueue_.isEmpty() && connectInFlight_.size() < kMaxConcurrent)
        startConnectJob(connectQueue_.takeFirst());

    if (connectQueue_.isEmpty() && connectInFlight_.isEmpty()) {
        emit connectAllFinished(connectTotal_, connectFailed_);
        return;
    }

    if (!connectQueue_.isEmpty()) {
        const int jitterMs = 50 + QRandomGenerator::global()->bounded(31);
        connectTimer_->start(jitterMs);
    }
}

void DeviceManager::startConnectJob(const ConnectJob& job)
{
    const QString key = connectKey(job.deviceId, job.linkId);
    const int token = nextConnectToken_++;
    connectInFlight_.insert(key, token);

    DeviceService* service = link(job.deviceId, job.linkId);
    if (service == nullptr) {
        finishConnectJob(key, token, false);
        return;
    }

    // 超时兜底：2 秒仍未连上（不可达/端口拒绝）按失败计入并释放并发槽位。
    QTimer::singleShot(2000, this, [this, key, token] {
        finishConnectJob(key, token, false);
    });

    applySpec(service, job.spec);
}

void DeviceManager::finishConnectJob(const QString& key, int token, bool ok)
{
    const auto it = connectInFlight_.find(key);
    if (it == connectInFlight_.end() || it.value() != token)
        return; // 已被新一轮调度覆盖或已结束
    connectInFlight_.erase(it);

    ++connectDone_;
    if (!ok)
        ++connectFailed_;
    emit connectProgress(connectDone_, connectTotal_, connectFailed_);

    if (connectQueue_.isEmpty() && connectInFlight_.isEmpty()) {
        if (connectTimer_ != nullptr)
            connectTimer_->stop();
        emit connectAllFinished(connectTotal_, connectFailed_);
    }
}

void DeviceManager::onLinkConnectionChanged(const QString& id, const QString& linkId,
                                            bool connected)
{
    const auto it = connectInFlight_.find(connectKey(id, linkId));
    if (it == connectInFlight_.end())
        return;
    finishConnectJob(it.key(), it.value(), connected);
}

QString DeviceManager::connectKey(const QString& id, const QString& linkId)
{
    return id + QLatin1Char('/') + linkId;
}

void DeviceManager::disconnectAll()
{
    // 取消尚未开始的连接调度，避免断开后又被排队任务连上。
    if (connectTimer_ != nullptr)
        connectTimer_->stop();
    connectQueue_.clear();
    connectInFlight_.clear();

    if (engine_ != nullptr)
        engine_->disconnectAll();
    for (Entry& entry : entries_) {
        for (LinkEntry& link : entry.links) {
            if (link.service != nullptr && (!link.engineLink || engine_ == nullptr))
                link.service->disconnectDevice();
        }
    }
}

void DeviceManager::attachEngineSinks(storage::SummaryWriter* summaryWriter,
                                      AlarmMonitor* alarmMonitor, const QString& dbPath)
{
    if (engine_ != nullptr)
        engine_->setSinks(summaryWriter, alarmMonitor, dbPath);
}

void DeviceManager::shelveAlarm(const QString& deviceId, int channel, int minutes)
{
    if (engine_ != nullptr)
        engine_->shelve(deviceId, channel, minutes);
}

void DeviceManager::onEngineConnectionChanged(quint32 key, bool connected,
                                              const QString& detail)
{
    const auto path = engineLinkPaths_.value(key);
    if (path.first.isEmpty())
        return;
    DeviceService* service = link(path.first, path.second);
    if (service != nullptr)
        service->deliverConnectedChanged(connected, detail);
}

void DeviceManager::onEngineSampleWindowReady(const QString& deviceId,
                                              const QString& linkId, quint64 captureId,
                                              int channel, const QVector<qint16>& samples)
{
    if (DeviceService* service = link(deviceId, linkId))
        service->deliverSampleWindowReady(captureId, channel, samples);
}

void DeviceManager::onEngineSampleWindowFailed(const QString& deviceId,
                                               const QString& linkId, quint64 captureId,
                                               const QString& reason)
{
    if (DeviceService* service = link(deviceId, linkId))
        service->deliverSampleWindowFailed(captureId, reason);
}

void DeviceManager::applySpec(DeviceService* service, const LinkSpec& spec)
{
    if (service == nullptr || service->isEngineProxy())
        return;

    if (spec.protocol == QLatin1String("modbusTcp")) {
        service->connectModbusTcp(spec.host, spec.port, spec.unitId);
    } else if (spec.protocol == QLatin1String("modbusRtu")) {
        service->connectModbusRtu(spec.host, spec.baudRate, spec.unitId);
    } else if (spec.protocol == QLatin1String("opcUa")) {
        const QString endpoint = spec.endpoint.isEmpty()
            ? QStringLiteral("opc.tcp://%1:%2").arg(spec.host).arg(spec.port)
            : spec.endpoint;
        service->connectOpcUa(endpoint);
    } else if (spec.protocol == QLatin1String("scpi")) {
        if (spec.scpiTransport.compare(QLatin1String("tcp"), Qt::CaseInsensitive) != 0) {
            // GPIB/USBTMC 需要厂商 VISA 驱动；未接入时让该链路明确不可用，
            // 不影响其它链路与主程序运行。
            service->reportLinkUnavailable(
                QStringLiteral("SCPI 传输 %1 需要厂商驱动，当前版本未启用（%2）")
                    .arg(spec.scpiTransport, spec.host));
            return;
        }
        service->connectScpi(spec.host, spec.port, spec.scpiQuery,
                             spec.scpiPollMs, spec.scpiScale);
    } else if (spec.protocol == QLatin1String("mqtt")) {
        service->connectMqtt(spec.host, spec.port, spec.options);
    } else if (spec.protocol == QLatin1String("ethernetIp")
               || spec.protocol == QLatin1String("eip")) {
        service->connectEip(spec.host, spec.port, spec.options);
    } else if (spec.protocol == QLatin1String("secs")
               || spec.protocol == QLatin1String("hsms")
               || spec.protocol == QLatin1String("gem")) {
        // 半导体设备 SECS/GEM（HSMS-SS 主动模式），默认端口 5000。
        service->connectSecs(spec.host, spec.port == 0 ? 5000 : spec.port, spec.options);
    } else if (spec.protocol == QLatin1String("customSerial")) {
        if (spec.host.trimmed().isEmpty()) {
            service->reportLinkUnavailable(QStringLiteral("自定义串口协议未配置串口名"));
        } else {
            service->connectCustomSerial(spec.host, spec.baudRate);
        }
    } else if (spec.protocol == QLatin1String("custom")) {
        service->connectTcp(spec.host, spec.port);
    } else {
        // 未知协议不再回落到自定义 TCP，避免把陌生端口当帧协议解析。
        service->reportLinkUnavailable(
            QStringLiteral("不支持的协议：%1").arg(spec.protocol));
    }
}

DeviceManager::Entry* DeviceManager::find(const QString& id)
{
    for (Entry& entry : entries_) {
        if (entry.spec.id == id)
            return &entry;
    }
    return nullptr;
}

const DeviceManager::Entry* DeviceManager::find(const QString& id) const
{
    for (const Entry& entry : entries_) {
        if (entry.spec.id == id)
            return &entry;
    }
    return nullptr;
}

DeviceManager::LinkEntry* DeviceManager::findLink(Entry* entry, const QString& linkId)
{
    if (entry == nullptr)
        return nullptr;
    for (LinkEntry& link : entry->links) {
        if (linkId.isEmpty() ? link.spec.isMain() : link.spec.id == linkId)
            return &link;
    }
    return nullptr;
}

const DeviceManager::LinkEntry* DeviceManager::findLink(const Entry* entry, const QString& linkId)
{
    if (entry == nullptr)
        return nullptr;
    for (const LinkEntry& link : entry->links) {
        if (linkId.isEmpty() ? link.spec.isMain() : link.spec.id == linkId)
            return &link;
    }
    return nullptr;
}

// 按精确 id 查找链路（热加载 diff 用，不做"空 id = 主链路"的兼容语义）。
DeviceManager::LinkEntry* DeviceManager::findLinkById(Entry* entry, const QString& linkId)
{
    if (entry == nullptr)
        return nullptr;
    for (LinkEntry& link : entry->links) {
        if (link.spec.id == linkId)
            return &link;
    }
    return nullptr;
}

} // namespace aegis::service
