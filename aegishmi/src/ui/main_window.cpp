#include "ui/main_window.h"

#include "security/auth_service.h"   // 当前用户与审计
#include "core/fleet_layout.h"       // 模拟器虚拟设备端口→协议映射
#include "engine/facade/engine_facade.h"    // v2 引擎快照
#include "engine/telemetry/telemetry_snapshot.h"
#include "service/alarm/alarm_monitor.h"   // 阈值报警
#include "service/device/device_manager.h"  // 多设备管理
#include "service/device/device_service.h"  // DeviceStats / ChunkRingBuffer 的完整定义
#include "service/mes/mes_uploader.h"    // MES 上传
#include "service/update/update_checker.h"  // 轻量版本检测（SY-05）
#include "storage/summary_writer.h"  // 摘要异步写入
#include "storage/system_repository.h" // 审计/报警存储
#include "storage/test_repository.h" // SQLite 仓储
#include "ui/alarm_page.h"           // 报警页
#include "ui/audit_page.h"           // 审计页
#include "ui/dashboard_page.h"       // 生产看板
#include "ui/device_list_model.h"    // 虚拟化设备列表模型
#include "ui/help_dialog.h"           // 快速上手指南
#include "ui/history_page.h"         // 历史记录页
#include "ui/login_dialog.h"         // 切换用户
#include "ui/plugin_page.h"           // 插件管理
#include "ui/scsi_storage_panel.h"    // SCSI 存储节点右侧工作台
#include "ui/shift_page.h"           // 班组与交接班
#include "ui/spc_page.h"             // SPC 控制图
#include "ui/test_page.h"            // 自动测试页
#include "ui/trend_page.h"           // 趋势页
#include "ui/theme.h"             // 全局主题与提示标签
#include "ui/user_page.h"            // 用户管理
#include "ui/waveform_view.h"        // 自绘波形控件
#include "ui/probe_page.h"           // 探针台监控页

#include <QAbstractAnimation>
#include <QAbstractItemView>
#include <QAbstractSocket>
#include <QButtonGroup>
#include <QCheckBox>
#include <QColor>
#include <QComboBox>
#include <QCoreApplication>
#include <QDebug> // qInfo：把界面日志同步写文件
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGraphicsOpacityEffect>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QLabel>
#include <QLineEdit>
#include <QItemSelectionModel>
#include <QListView>
#include <QListWidget>
#include <QMessageBox>
#include <QNetworkInterface>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSerialPortInfo>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTabBar>
#include <QTabWidget>
#include <QTime>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cmath>

namespace aegis::ui {

namespace {

// 波形横轴窗口长度（秒）。
constexpr double kWindowSeconds = 3.0;

// 协议下拉索引 → fleet.json 的 protocol 字符串。
// 集中在这里，避免连接/回显两处三元表达式各自维护。
QString protocolKeyFromIndex(int index)
{
    switch (index) {
    case 1: return QStringLiteral("modbusTcp");
    case 2: return QStringLiteral("modbusRtu");
    case 3: return QStringLiteral("opcUa");
    case 4: return QStringLiteral("scpi");
    case 5: return QStringLiteral("ethernetIp");
    case 6: return QStringLiteral("mqtt");
    case 7: return QStringLiteral("iec104");
    case 8: return QStringLiteral("dnp3");
    case 9: return QStringLiteral("secsGem");
    case 10: return QStringLiteral("discovery");
    case 11: return QStringLiteral("customSerial");
    default: return QStringLiteral("custom");
    }
}

int protocolIndexFromKey(const QString& key)
{
    if (key == QLatin1String("modbusTcp")) return 1;
    if (key == QLatin1String("modbusRtu")) return 2;
    if (key == QLatin1String("opcUa")) return 3;
    if (key == QLatin1String("scpi")) return 4;
    if (key == QLatin1String("ethernetIp") || key == QLatin1String("eip")) return 5;
    if (key == QLatin1String("mqtt")) return 6;
    if (key == QLatin1String("iec104")) return 7;
    if (key == QLatin1String("dnp3")) return 8;
    if (key == QLatin1String("secsGem") || key == QLatin1String("secs")) return 9;
    if (key == QLatin1String("discovery") || key == QLatin1String("profinet")
        || key == QLatin1String("ethercat"))
        return 10;
    if (key == QLatin1String("customSerial")) return 11;
    return 0;
}

int defaultPortForIndex(int index)
{
    switch (index) {
    case 1: return 5020;
    case 3: return 4840;
    case 4: return 5025;
    case 5: return 44818;
    case 6: return 1883;
    case 7: return 2404;
    case 8: return 20000;
    case 9: return 5000;
    case 10: return 0;
    default: return 9527;
    }
}

bool protocolUsesPort(int index)
{
    return index == 0 || index == 1 || index == 4 || index == 5
        || index == 6 || index == 7 || index == 8 || index == 9;
}

bool protocolUsesOptions(int index)
{
    return index >= 5 && index <= 10;
}

// 链路地址摘要：串口显示端口 + 波特率，TCP/其它显示 host:port，OPC UA 显示端点。
QString linkAddressText(const service::LinkSpec& link)
{
    if (link.protocol == QLatin1String("opcUa")) {
        return link.endpoint.isEmpty()
            ? QStringLiteral("opc.tcp://%1:%2").arg(link.host).arg(link.port)
            : link.endpoint;
    }
    if (link.protocol == QLatin1String("modbusRtu")
        || link.protocol == QLatin1String("customSerial")) {
        return QStringLiteral("%1 @ %2 bps").arg(link.host).arg(link.baudRate);
    }
    return QStringLiteral("%1:%2").arg(link.host).arg(link.port);
}

// 设备清单候选：当前清单、其同级 fleet*.json，以及程序/源码目录下的 configs/devices。
QStringList candidateFleetPaths(const QString& currentPath)
{
    QStringList result;
    auto appendUnique = [&result](const QString& path) {
        if (path.isEmpty())
            return;
        const QFileInfo info(path);
        if (!info.exists() || !info.isFile())
            return;
        const QString absolute = info.absoluteFilePath();
        if (!result.contains(absolute))
            result.append(absolute);
    };

    appendUnique(currentPath);
    if (!currentPath.isEmpty()) {
        const QDir siblingDir = QFileInfo(currentPath).absoluteDir();
        const QFileInfoList siblings =
            siblingDir.entryInfoList({QStringLiteral("fleet*.json")}, QDir::Files, QDir::Name);
        for (const QFileInfo& info : siblings)
            appendUnique(info.absoluteFilePath());
    }

    const QString appDir = QCoreApplication::applicationDirPath();
    const QStringList dirs{
        appDir + QStringLiteral("/configs/devices"),
        appDir + QStringLiteral("/../../configs/devices"),
    };
    for (const QString& dirPath : dirs) {
        const QDir dir(dirPath);
        if (!dir.exists())
            continue;
        const QFileInfoList files =
            dir.entryInfoList({QStringLiteral("fleet*.json")}, QDir::Files, QDir::Name);
        for (const QFileInfo& info : files)
            appendUnique(info.absoluteFilePath());
    }
    return result;
}

// 设备清单下拉文案：文件名 + 设备数/链路数，双链路配置一眼能区分。
QString fleetDisplayLabel(const QString& path)
{
    const QFileInfo info(path);
    if (info.isDir())
        return QStringLiteral("%1（目录）").arg(info.fileName());

    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return info.fileName();
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject())
        return info.fileName();

    const QJsonArray devices = document.object().value(QStringLiteral("devices")).toArray();
    int links = 0;
    for (const QJsonValue& device : devices) {
        const QJsonArray deviceLinks =
            device.toObject().value(QStringLiteral("links")).toArray();
        links += deviceLinks.isEmpty() ? 1 : deviceLinks.size();
    }
    return QStringLiteral("%1（%2 设备 · %3 链路）")
        .arg(info.fileName())
        .arg(devices.size())
        .arg(links);
}

} // namespace

// =============================================================================
// 构造函数：创建服务 -> 组装界面 -> 连接信号 -> 启动定时器
// =============================================================================
MainWindow::MainWindow(security::AuthService* auth,
                       storage::SystemRepository* systemRepository, QWidget* parent)
    : QMainWindow(parent)
    , auth_(auth)
    , systemRepository_(systemRepository)
{
    // 0) 工位配置：工位号/线体/治具/SN 规则/MES 地址。
    stationConfig_ = core::StationConfig::loadActive();

    // 0.1) 质检复核策略：工位可要求复核人必须为质检员/管理员（QA-07+）。
    if (auth_ != nullptr)
        auth_->setRequireQualityApprover(stationConfig_.qualityApprovalOnly);

    // 0.2) 多语言（SY-06）：先安装翻译再建界面，保证首屏语言正确。
    languageManager_.restoreFromSettings();
    connect(&languageManager_, &core::LanguageManager::languageChanged, this,
            [this](const QString&) { retranslateUi(); });

    // 1) 多设备管理器：读取 configs/devices/fleet.json（缺失时退化为 1 台默认设备）。
    //    每台设备内部都有自己的通信线程与环形缓冲。
    manager_ = new service::DeviceManager(this);
    // 清单重载/切换会销毁旧 DeviceService：先让页面解除裸指针绑定，避免悬空访问崩溃。
    connect(manager_, &service::DeviceManager::fleetAboutToReload, this, [this] {
        if (testPage_ != nullptr)
            testPage_->setDevice(nullptr, QString());
        if (probePage_ != nullptr)
            probePage_->setDevice(nullptr);
        currentDeviceId_.clear();
        currentLinkId_.clear();
        linkLastLatency_.clear();
    });
    QString fleetError;
    manager_->loadFleet(QString(), &fleetError);

    // 1.1) 发现式入网：只读扫描网段/串口，结果实例化后写入 fleet.d 并热加载。
    discovery_ = new service::DiscoveryService(this);
    connect(discovery_, &service::DiscoveryService::resultReady, this,
            [this](const service::DiscoveryResult& result) {
                discoveryResults_.append(result);
                appendLog(QStringLiteral("发现设备：%1 %2:%3 %4")
                              .arg(result.protocol, result.host)
                              .arg(result.port)
                              .arg(result.model));
                if (discoveryProgress_ != nullptr) {
                    discoveryProgress_->setLabelText(
                        QStringLiteral("正在发现设备… 已发现 %1 台")
                            .arg(discoveryResults_.size()));
                }
            });
    connect(discovery_, &service::DiscoveryService::progress, this,
            [this](int done, int total) {
                if (discoveryProgress_ == nullptr)
                    return;
                discoveryProgress_->setMaximum(total);
                discoveryProgress_->setValue(done);
            });
    connect(discovery_, &service::DiscoveryService::finished, this,
            &MainWindow::onDiscoveryFinished);

    // 2) 打开测试记录数据库。放在用户数据目录，避免程序目录没有写权限。
    repository_ = new storage::TestRepository();
    const QString dataDir =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QDir().mkpath(dataDir);
    const QString dbPath = dataDir + QStringLiteral("/aegis.db");
    QString dbError;
    const bool dbReady = repository_->open(dbPath, &dbError);

    // 2.1) 波形摘要写线程：每台设备每秒的 min/max/avg 攒批写入同一个数据库。
    //      必须无父对象创建，否则 moveToThread 失败、写操作会落回 UI 线程并导致退出死锁。
    summaryWriter_ = new storage::SummaryWriter();
    summaryWriter_->start(dbPath);

    // 2.2) 阈值报警：legacy 消费秒级摘要；v2 由引擎聚合线程判定后回调计数。
    alarmMonitor_ = new service::AlarmMonitor(manager_, systemRepository_, this);
    if (manager_->isV2()) {
        manager_->attachEngineSinks(summaryWriter_, alarmMonitor_, dbPath);
        connect(alarmMonitor_, &service::AlarmMonitor::shelved, this,
                [this](const QString& deviceId, int channel, int minutes) {
                    manager_->shelveAlarm(deviceId, channel, minutes);
                });
        if (engine::EngineFacade* engine = manager_->engine()) {
            connect(engine, &engine::EngineFacade::snapshotReady, this,
                    &MainWindow::onEngineSnapshot);
        }
    } else {
        connect(manager_, &service::DeviceManager::deviceSummaryReady,
                this, [this](const QString& id, const service::DeviceSummary& summary) {
                    if (summaryWriter_ != nullptr)
                        summaryWriter_->enqueue(id, summary);
                });
        connect(manager_, &service::DeviceManager::deviceSummaryReady,
                alarmMonitor_, &service::AlarmMonitor::onSummary);
    }

    // 2.3) MES 上传：测试落库后把 JSON 写入本地 outbox，异步上传/重试。
    mesUploader_ = new service::MesUploader(repository_, stationConfig_, systemRepository_, this);
    connect(mesUploader_, &service::MesUploader::logMessage, this, &MainWindow::appendLog);
    connect(mesUploader_, &service::MesUploader::statusChanged, this, [this] {
        if (dashboardPage_ != nullptr)
            dashboardPage_->refresh();
    });

    // 3) 创建界面并填充设备列表（列表第一项会被选中）。
    buildUi();
    refreshDeviceList();

    // 4) 信号槽连接。
    connect(connectButton_, &QPushButton::clicked, this, &MainWindow::toggleConnection);
    connect(manager_, &service::DeviceManager::deviceConnectionChanged,
            this, &MainWindow::onDeviceConnectionChanged);
    connect(manager_, &service::DeviceManager::deviceLog,
            this, &MainWindow::onDeviceLog);
    // 清单热加载/发现入网后刷新设备列表，保持界面与文件一致。
    connect(manager_, &service::DeviceManager::fleetLoaded,
            this, &MainWindow::refreshDeviceList);
    connect(testPage_, &TestPage::runningChanged,
            this, &MainWindow::onTestRunningChanged);

    // 4.0) 产线联动：测试落库 -> MES 上传；看板切工单 -> 测试页。
    connect(testPage_, &TestPage::runSaved, this, [this](int runId) {
        if (mesUploader_ != nullptr)
            mesUploader_->enqueue(runId);
        // 首件状态、治具计数、看板统计都会在落库后变化。
        if (dashboardPage_ != nullptr)
            dashboardPage_->refresh();
    });
    connect(dashboardPage_, &DashboardPage::activeOrderChanged, this,
            [this](const QString& orderNo, const QString& product) {
                if (testPage_ == nullptr)
                    return;
                // 运行期间不允许换工单：把看板恢复成测试页正在使用的工单。
                if (testPage_->isRunning() && orderNo != testPage_->workOrderNo()) {
                    appendLog(QStringLiteral("测试执行中，不能切换工单"));
                    dashboardPage_->setActiveOrder(testPage_->workOrderNo(), false);
                    return;
                }

                testPage_->setWorkOrder(orderNo, product);
                if (shiftPage_ != nullptr)
                    shiftPage_->setActiveOrder(orderNo, product);
                QSettings settings;
                if (orderNo.isEmpty())
                    settings.remove(QStringLiteral("production/activeOrder"));
                else
                    settings.setValue(QStringLiteral("production/activeOrder"), orderNo);

                appendLog(orderNo.isEmpty()
                              ? QStringLiteral("当前工单已清空")
                              : QStringLiteral("当前工单：%1（%2）").arg(orderNo, product));
            });
    connect(dashboardPage_, &DashboardPage::mesRetryRequested, this, [this] {
        if (mesUploader_ != nullptr)
            mesUploader_->retryDead();
    });

    // 4.1) 报警事件：更新设备列表告警标记、页签计数、报警页。
    connect(alarmMonitor_, &service::AlarmMonitor::alarmRaised,
            this, [this](const storage::AlarmRecord& alarm) {
                alarmCounts_[alarm.deviceId] = alarmCounts_.value(alarm.deviceId) + 1;
                updateDeviceItem(alarm.deviceId);

                const QString levelText = alarm.level == QLatin1String("HIGH")
                                              ? QStringLiteral("高于上限")
                                              : QStringLiteral("低于下限");
                appendLog(QStringLiteral("[报警] %1 %2 %3：%4 %5（阈值 %6 %7）")
                              .arg(alarm.deviceName.isEmpty() ? alarm.deviceId
                                                              : alarm.deviceName)
                              .arg(alarm.channelName)
                              .arg(levelText)
                              .arg(alarm.value, 0, 'f', 1)
                              .arg(alarm.unit)
                              .arg(alarm.threshold, 0, 'f', 1)
                              .arg(alarm.unit));
                // 高频报警只做轻量状态更新，界面刷新合并到 300ms 定时器。
                scheduleAlarmUiRefresh();
            });
    connect(alarmMonitor_, &service::AlarmMonitor::alarmCleared,
            this, [this](int, const QString& deviceId) {
                auto it = alarmCounts_.find(deviceId);
                if (it != alarmCounts_.end()) {
                    if (--it.value() <= 0)
                        alarmCounts_.erase(it);
                }
                updateDeviceItem(deviceId);
                appendLog(QStringLiteral("[报警] %1 已恢复").arg(manager_->spec(deviceId).name));
                scheduleAlarmUiRefresh();
            });

    // 5) 界面刷新定时器：50ms ≈ 20fps。固定刷新率避免"数据一到就重绘"导致的 CPU 抖动。
    uiTimer_ = new QTimer(this);
    uiTimer_->setInterval(50);
    connect(uiTimer_, &QTimer::timeout, this, &MainWindow::onTick);
    uiTimer_->start();

    appendLog(QStringLiteral("AegisHMI 启动，设备数：%1").arg(manager_->count()));
    if (!fleetError.isEmpty())
        appendLog(QStringLiteral("设备清单：%1").arg(fleetError));
    appendLog(dbReady ? QStringLiteral("测试记录数据库：%1").arg(dbPath)
                      : QStringLiteral("数据库打开失败：%1").arg(dbError));

    // 5.1) 启动 MES 上传（未配置则只提示，不影响本地测试）。
    if (mesUploader_ != nullptr) {
        mesUploader_->start();
        appendLog(mesUploader_->enabled()
                      ? QStringLiteral("MES 上传已启用：%1").arg(stationConfig_.mesUrl)
                      : QStringLiteral("MES 上传未启用（configs/station.json 的 mes.enabled）"));
    }

    // 5.2) 恢复上次使用的工单；不存在/已关闭则用看板当前选中项。
    QSettings settings;
    const QString savedOrder =
        settings.value(QStringLiteral("production/activeOrder")).toString();
    if (!savedOrder.isEmpty() && repository_->isOpen()
        && repository_->findWorkOrder(savedOrder).status == QLatin1String("ACTIVE")) {
        dashboardPage_->setActiveOrder(savedOrder, true);
    } else if (!dashboardPage_->activeOrderNo().isEmpty()) {
        dashboardPage_->setActiveOrder(dashboardPage_->activeOrderNo(), true);
    } else {
        testPage_->setWorkOrder(QString(), QString());
    }

    // 6) 按当前登录角色启用/禁用操作。
    applyRolePermissions();

    // 6.1) 首次启动显示"快速上手"，避免用户面对界面无从下手。
    QTimer::singleShot(800, this, [this] { HelpDialog::showIfNeeded(this); });

    // 7) 启动后自动连接所有 autoConnect 设备。
    QTimer::singleShot(300, this, [this] { manager_->connectAll(); });
}

void MainWindow::showPage(int index)
{
    if (tabs_ != nullptr && index >= 0 && index < tabs_->count())
        tabs_->setCurrentIndex(index);
}

MainWindow::~MainWindow()
{
    flushPendingLogs();
    // 先停上传器（中止在途请求），避免它继续访问即将销毁的仓储。
    if (mesUploader_ != nullptr) {
        mesUploader_->stop();
        mesUploader_->disconnect(this);
    }

    // 先断开管理器的信号，避免子对象析构时（设备 flush 摘要）回调到本对象。
    if (manager_ != nullptr) {
        manager_->disconnect(this);
        if (alarmMonitor_ != nullptr)
            manager_->disconnect(alarmMonitor_);
        if (engine::EngineFacade* engine = manager_->engine())
            engine->shutdown();
    }
    // 刷完剩余摘要并退出写线程；该对象没有父对象，需要手动释放。
    if (summaryWriter_ != nullptr) {
        summaryWriter_->stop();
        delete summaryWriter_;
        summaryWriter_ = nullptr;
    }
    // 页面只持有仓储指针，不在析构中使用；这里统一释放。
    delete repository_;
    repository_ = nullptr;
}

// =============================================================================
// buildUi：生产（看板）+ 监控（连接 + 波形 + 日志）+ 自动测试 + 历史/趋势/报警/审计
// =============================================================================
void MainWindow::buildUi()
{
    tabs_ = new QTabWidget(this);

    // 生产看板放在首屏：工单、产量、良率、MES 状态一眼可见。
    dashboardPage_ = new DashboardPage(repository_, auth_, stationConfig_, this);
    tabs_->addTab(dashboardPage_, tr("生产"));

    tabs_->addTab(createMonitorPage(), tr("监控"));

    // 探针台页：2D 晶圆图 + 温度/接触电阻/良率 + 事件流（SECS/GEM 设备）。
    probePage_ = new ProbePage(auth_, this);
    tabs_->addTab(probePage_, tr("探针台"));
    // 隐藏半导体检测（探针台）菜单入口；保留页面实现便于后续恢复。
    tabs_->setTabVisible(TabProbe, false);

    // 自动测试页需要访问设备服务（下发命令、采集窗口）与数据库（保存结果）。
    // 具体测试哪台设备由设备列表选择后调用 setDevice() 决定。
    testPage_ = new TestPage(repository_, auth_, stationConfig_, this);
    tabs_->addTab(testPage_, tr("自动测试"));

    // 存储设备页：本机 SCSI 命令台、透传结果与最近命令，独立页面与自动测试同级。
    auto* storagePage = new QWidget();
    auto* storageLayout = new QVBoxLayout(storagePage);
    storageLayout->setContentsMargins(12, 12, 12, 12);
    storageLayout->setSpacing(0);
    scsiStoragePanel_ = new ScsiStoragePanel(this);
    connect(scsiStoragePanel_, &ScsiStoragePanel::logMessage, this, &MainWindow::appendLog);
    storageLayout->addWidget(scsiStoragePanel_);
    tabs_->addTab(storagePage, tr("存储设备"));

    historyPage_ = new HistoryPage(repository_, auth_, stationConfig_, this);
    tabs_->addTab(historyPage_, tr("历史"));

    // 趋势页：读 sample_summary 表，显示秒级 min/max 包络与 avg 曲线。
    trendPage_ = new TrendPage(repository_, manager_, this);
    tabs_->addTab(trendPage_, tr("趋势"));

    // SPC 页：按测试项计算 Cp/Cpk 并绘制 I-MR 控制图。
    spcPage_ = new SpcPage(repository_, this);
    tabs_->addTab(spcPage_, tr("SPC"));

    // 班组页：班次、操作员资质与交接班记录。
    shiftPage_ = new ShiftPage(repository_, auth_, stationConfig_, this);
    tabs_->addTab(shiftPage_, tr("班组"));

    // 插件页：展示/自检外部插件项目（插件工程独立维护，运行期从 plugins 目录加载）。
    pluginPage_ = new PluginPage(stationConfig_, auth_, this);
    tabs_->addTab(pluginPage_, tr("插件"));

    // 报警页：阈值报警列表与确认（观察员只读）。
    alarmPage_ = new AlarmPage(systemRepository_, auth_, alarmMonitor_, this);
    connect(alarmPage_, &AlarmPage::deviceRequested,
            this, &MainWindow::locateDeviceFromAlarm);
    alarmTabIndex_ = tabs_->addTab(alarmPage_, tr("报警"));

    // 审计页：仅管理员可见（applyRolePermissions 里控制显示）。
    auditPage_ = new AuditPage(systemRepository_, auth_, this);
    auditTabIndex_ = tabs_->addTab(auditPage_, tr("审计"));

    // 用户管理：仅管理员可见。
    userPage_ = new UserPage(systemRepository_, auth_, this);
    userTabIndex_ = tabs_->addTab(userPage_, tr("用户"));

    // 切到历史/趋势/报警/审计页时自动刷新，避免显示过期数据。
    connect(tabs_, &QTabWidget::currentChanged, this, [this](int index) {
        updatePageHeader(index);
        syncNavigation();
        if (dashboardPage_ != nullptr && tabs_->widget(index) == dashboardPage_)
            dashboardPage_->refresh();
        if (historyPage_ != nullptr && tabs_->widget(index) == historyPage_)
            historyPage_->refresh();
        if (trendPage_ != nullptr && tabs_->widget(index) == trendPage_)
            trendPage_->refresh();
        if (spcPage_ != nullptr && tabs_->widget(index) == spcPage_)
            spcPage_->refresh();
        if (shiftPage_ != nullptr && tabs_->widget(index) == shiftPage_)
            shiftPage_->refresh();
        if (pluginPage_ != nullptr && tabs_->widget(index) == pluginPage_)
            pluginPage_->refresh();
        if (alarmPage_ != nullptr && tabs_->widget(index) == alarmPage_)
            alarmPage_->refresh();
        if (auditPage_ != nullptr && tabs_->widget(index) == auditPage_)
            auditPage_->refresh();
        if (userPage_ != nullptr && tabs_->widget(index) == userPage_)
            userPage_->refresh();
    });

    // 工业风框架：左侧导航栏 + 深色控制台顶栏 + 页面标题区 + 内容页。
    // 仍沿用 QTabWidget 承载各页（保留现有刷新/权限逻辑），只隐藏它的标签栏。
    tabs_->setProperty("role", QStringLiteral("content"));
    tabs_->setDocumentMode(true);
    tabs_->tabBar()->hide();

    auto* central = new QWidget(this);
    auto* shell = new QHBoxLayout(central);
    shell->setContentsMargins(0, 0, 0, 0);
    shell->setSpacing(0);
    shell->addWidget(createNavigationRail());

    auto* mainArea = new QWidget();
    mainArea->setProperty("role", QStringLiteral("contentArea"));
    auto* mainLayout = new QVBoxLayout(mainArea);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);
    mainLayout->addWidget(createStatusHeader());

    auto* content = new QWidget();
    auto* contentLayout = new QVBoxLayout(content);
    contentLayout->setContentsMargins(18, 14, 18, 14);
    contentLayout->setSpacing(10);

    pageHeader_ = new QWidget();
    auto* pageHeaderLayout = new QVBoxLayout(pageHeader_);
    pageHeaderLayout->setContentsMargins(2, 0, 2, 0);
    pageHeaderLayout->setSpacing(2);
    pageTitle_ = new QLabel();
    pageTitle_->setProperty("role", QStringLiteral("pageTitle"));
    pageSubtitle_ = new QLabel();
    pageSubtitle_->setProperty("role", QStringLiteral("pageSubtitle"));
    pageHeaderLayout->addWidget(pageTitle_);
    pageHeaderLayout->addWidget(pageSubtitle_);
    contentLayout->addWidget(pageHeader_);
    contentLayout->addWidget(tabs_, 1);
    mainLayout->addWidget(content, 1);

    shell->addWidget(mainArea, 1);
    setCentralWidget(central);
    resize(1360, 840);
    // 窗口标题/页签等主框架文案统一在 retranslateUi 里设置，语言切换时复用。
    retranslateUi();

    // ---- 版本检测：启动后延迟检查一次；离线/无清单时静默跳过 ----
    updateChecker_ = new service::UpdateChecker(stationConfig_, this);
    connect(updateChecker_, &service::UpdateChecker::checked, this,
            [this](service::UpdateChecker::Status status,
                   const service::VersionInfo& info, const QString& message) {
                if (status == service::UpdateChecker::Status::UpdateAvailable) {
                    QString text = message;
                    if (!info.notes.isEmpty())
                        text += QStringLiteral("\n\n更新说明：") + info.notes;
                    if (!info.url.isEmpty())
                        text += QStringLiteral("\n升级包：") + info.url;
                    QMessageBox::information(this, QStringLiteral("发现新版本"), text);
                } else if (manualUpdateCheck_) {
                    QMessageBox::information(this, QStringLiteral("检查更新"), message);
                }
                manualUpdateCheck_ = false;
                appendLog(message);
            });
    if (stationConfig_.updateCheckOnStartup) {
        QTimer::singleShot(3000, this, [this]() {
            manualUpdateCheck_ = false;
            updateChecker_->check();
        });
    }
}

// =============================================================================
// retranslateUi：语言切换后重设主框架文案（窗口标题 / 页签 / 左侧关键标签）。
// 页面内部文案迁移到 tr() 后会由 Qt 的 LanguageChange 事件自动刷新。
// =============================================================================
void MainWindow::retranslateUi()
{
    QString title = tr("AegisHMI - 工业设备自动测试上位机");
    const QString version = QCoreApplication::applicationVersion();
    if (!version.isEmpty())
        title += QStringLiteral("  v") + version;
    setWindowTitle(title);

    if (tabs_ != nullptr) {
        tabs_->setTabText(TabDashboard, tr("生产"));
        tabs_->setTabText(TabMonitor, tr("监控"));
        tabs_->setTabText(TabProbe, tr("探针台"));
        tabs_->setTabText(TabTest, tr("自动测试"));
        tabs_->setTabText(TabStorage, tr("存储设备"));
        tabs_->setTabText(TabHistory, tr("历史"));
        tabs_->setTabText(TabTrend, tr("趋势"));
        tabs_->setTabText(TabSpc, tr("SPC"));
        tabs_->setTabText(TabShift, tr("班组"));
        tabs_->setTabText(TabPlugin, tr("插件"));
        if (alarmTabIndex_ >= 0)
            tabs_->setTabText(alarmTabIndex_, tr("报警"));
        if (auditTabIndex_ >= 0)
            tabs_->setTabText(auditTabIndex_, tr("审计"));
        if (userTabIndex_ >= 0)
            tabs_->setTabText(userTabIndex_, tr("用户"));

        // 每个页签都给出悬停说明：不知道"这个页是干什么的"时不用翻文档。
        tabs_->setTabToolTip(TabDashboard, tr("工单切换、产量/良率、MES 上传状态、工步耗时 Top"));
        tabs_->setTabToolTip(TabMonitor, tr("设备连接、实时波形、链路健康、捕获/点检/报文诊断、运行日志"));
        tabs_->setTabToolTip(TabProbe, tr("2D 晶圆图、点位判定、卡盘温度、接触电阻与探针事件"));
        tabs_->setTabToolTip(TabTest, tr("加载/编辑方案、SN 与料号校验、执行测试与单步调试"));
        tabs_->setTabToolTip(TabStorage, tr("本机 SCSI 存储设备：命令透传、执行结果与最近命令"));
        tabs_->setTabToolTip(TabHistory, tr("按 SN/工单/方案/判定检索，导出 PDF/CSV"));
        tabs_->setTabToolTip(TabTrend, tr("秒级 min/max 包络与平均值曲线"));
        tabs_->setTabToolTip(TabSpc, tr("Cp/Cpk 与控制图判异"));
        tabs_->setTabToolTip(TabShift, tr("班次、交接班记录与操作员资质"));
        tabs_->setTabToolTip(TabPlugin, tr("用户插件：版本/能力/清单状态、自检与目录管理"));
        if (alarmTabIndex_ >= 0)
            tabs_->setTabToolTip(alarmTabIndex_, tr("阈值报警列表与确认/恢复（标题显示未恢复数量）"));
        if (auditTabIndex_ >= 0)
            tabs_->setTabToolTip(auditTabIndex_, tr("登录、连接、测试、复核等操作留痕（仅管理员）"));
        if (userTabIndex_ >= 0)
            tabs_->setTabToolTip(userTabIndex_, tr("账号、角色与口令管理（仅管理员）"));
    }
    if (fleetLabel_ != nullptr)
        fleetLabel_->setText(tr("设备清单"));
    if (deviceListLabel_ != nullptr)
        deviceListLabel_->setText(tr("设备列表"));
    if (linkLabel_ != nullptr)
        linkLabel_->setText(tr("链路"));

    // 用户/角色与报警角标文案由既有逻辑统一刷新。
    applyRolePermissions();
    updateAlarmTab();
    syncNavigation();
    updatePageHeader(tabs_ != nullptr ? tabs_->currentIndex() : 0);
}

// =============================================================================
// createNavigationRail：左侧工业风导航栏
//
// 相比原先的顶部页签，左侧纵向导航更符合工业上位机/SCADA 的操作习惯：
// 目标更大、可带图标与状态角标、当前页有明确高亮。
// =============================================================================
QWidget* MainWindow::createNavigationRail()
{
    auto* rail = new QFrame();
    rail->setProperty("role", QStringLiteral("rail"));
    rail->setFixedWidth(178);

    auto* layout = new QVBoxLayout(rail);
    layout->setContentsMargins(12, 18, 12, 14);
    layout->setSpacing(3);

    auto* brand = new QLabel(QStringLiteral("AEGIS"));
    brand->setProperty("role", QStringLiteral("brand"));
    auto* brandSub = new QLabel(QStringLiteral("工位测试终端"));
    brandSub->setProperty("role", QStringLiteral("brandSub"));
    layout->addWidget(brand);
    layout->addWidget(brandSub);
    layout->addSpacing(18);

    // 与页签顺序一一对应；文字统一在 syncNavigation 里跟随页签文案（支持多语言）。
    const char* const iconKinds[] = {
        "production", "monitor", "probe", "test", "storage", "history", "trend",
        "spc", "shift", "plugin", "alarm", "audit", "user",
    };
    const int kindCount = static_cast<int>(sizeof(iconKinds) / sizeof(iconKinds[0]));

    auto* group = new QButtonGroup(rail);
    group->setExclusive(true);
    navButtons_.clear();
    for (int i = 0; i < tabs_->count() && i < kindCount; ++i) {
        auto* button = new QPushButton();
        button->setProperty("role", QStringLiteral("nav"));
        button->setCheckable(true);
        button->setCursor(Qt::PointingHandCursor);
        button->setIcon(navIcon(QString::fromLatin1(iconKinds[i])));
        button->setIconSize(QSize(18, 18));
        button->setFixedHeight(38);
        group->addButton(button, i);
        layout->addWidget(button);
        navButtons_.append(button);
        connect(button, &QPushButton::clicked, this, [this, i] {
            if (tabs_ != nullptr)
                tabs_->setCurrentIndex(i);
        });
    }

    layout->addStretch(1);
    const QString version = QCoreApplication::applicationVersion();
    auto* versionLabel = new QLabel(version.isEmpty() ? QStringLiteral("HMI")
                                                      : QStringLiteral("v%1").arg(version));
    versionLabel->setProperty("role", QStringLiteral("brandSub"));
    layout->addWidget(versionLabel);
    return rail;
}

void MainWindow::syncNavigation()
{
    if (tabs_ == nullptr || navButtons_.isEmpty())
        return;

    const int current = tabs_->currentIndex();
    for (int i = 0; i < navButtons_.size() && i < tabs_->count(); ++i) {
        QPushButton* button = navButtons_.at(i);
        const QString text = tabs_->tabText(i);
        const QString tip = tabs_->tabToolTip(i);
        const bool visible = tabs_->isTabVisible(i);
        const bool checked = i == current;
        // 仅在状态变化时更新，避免报警高峰反复触发按钮重排/重绘。
        if (button->text() != text)
            button->setText(text);
        if (button->toolTip() != tip)
            button->setToolTip(tip);
        if (button->isHidden() == visible)
            button->setVisible(visible);
        if (button->isChecked() != checked)
            button->setChecked(checked);
    }
}

// 页面标题区：标题取自页签文案，副标题给出一句话说明；切换时做轻微淡入。
void MainWindow::updatePageHeader(int index)
{
    if (pageTitle_ == nullptr || pageSubtitle_ == nullptr || tabs_ == nullptr || index < 0)
        return;

    pageTitle_->setText(tabs_->tabText(index));

    static const QStringList subtitles = {
        QStringLiteral("工单、产量良率、MES 上传状态与瓶颈工步"),
        QStringLiteral("设备连接、实时波形、链路健康与诊断工具"),
        QStringLiteral("晶圆图、点位判定与探针接触状态"),
        QStringLiteral("方案加载、SN/料号校验、执行与单步调试"),
        QStringLiteral("本机 SCSI 存储设备：命令透传、结果与最近命令"),
        QStringLiteral("按 SN/工单/方案检索历史结果并导出报告"),
        QStringLiteral("秒级趋势包络与多通道对比"),
        QStringLiteral("Cp/Cpk 与控制图判异"),
        QStringLiteral("班次、交接班记录与人员资质"),
        QStringLiteral("外部插件：版本/能力、清单状态、自检与目录管理"),
        QStringLiteral("阈值报警确认与搁置处理"),
        QStringLiteral("登录、连接、测试与复核的审计留痕"),
        QStringLiteral("账号、角色与口令管理"),
    };
    pageSubtitle_->setText(index < subtitles.size() ? subtitles.at(index) : QString());

    // 淡入过渡：让页面切换有反馈，但只作用于标题区，不影响波形刷新性能。
    if (pageHeader_->graphicsEffect() != nullptr)
        pageHeader_->setGraphicsEffect(nullptr);
    auto* effect = new QGraphicsOpacityEffect(pageHeader_);
    pageHeader_->setGraphicsEffect(effect);
    auto* animation = new QPropertyAnimation(effect, "opacity", this);
    animation->setDuration(170);
    animation->setStartValue(0.0);
    animation->setEndValue(1.0);
    connect(animation, &QPropertyAnimation::finished, this, [this] {
        if (pageHeader_ != nullptr)
            pageHeader_->setGraphicsEffect(nullptr);
    });
    animation->start(QAbstractAnimation::DeleteWhenStopped);
}

// =============================================================================
// createStatusHeader：顶部常驻状态条 + 报警横幅
//
// 借鉴 WinCC/Ignition 的做法：不管当前在哪个页签，链路在线数、未恢复报警、
// 当前工单与登录用户都一眼可见；报警可一键跳到报警页处理。
// =============================================================================
QWidget* MainWindow::createStatusHeader()
{
    auto* container = new QWidget();
    auto* layout = new QVBoxLayout(container);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    auto* bar = new QFrame();
    bar->setProperty("role", QStringLiteral("topbar"));
    auto* row = new QHBoxLayout(bar);
    row->setContentsMargins(12, 6, 12, 6);
    row->setSpacing(10);

    auto* appTitle = new QLabel(QStringLiteral("控制台"));
    appTitle->setProperty("role", QStringLiteral("chip"));
    row->addWidget(appTitle);

    onlineChip_ = new QLabel(QStringLiteral("链路 0/0 在线"));
    onlineChip_->setProperty("role", QStringLiteral("chip"));
    onlineChip_->setToolTip(QStringLiteral("已连接链路数 / 总链路数（所有设备合计）"));

    orderChip_ = new QLabel(QStringLiteral("工单 —"));
    orderChip_->setProperty("role", QStringLiteral("chip"));
    orderChip_->setToolTip(QStringLiteral("当前生产工单；在“生产”页切换"));

    userChip_ = new QLabel(QStringLiteral("用户 —"));
    userChip_->setProperty("role", QStringLiteral("chip"));
    userChip_->setToolTip(QStringLiteral("当前登录用户与角色"));

    alarmChip_ = makeButton(QStringLiteral("无报警"), QStringLiteral("chip"));
    alarmChip_->setToolTip(QStringLiteral("未恢复报警数量；点击打开报警页"));

    row->addWidget(onlineChip_);
    row->addWidget(alarmChip_);
    row->addWidget(orderChip_);
    row->addWidget(userChip_);
    row->addStretch(1);

    helpButton_ = makeButton(QStringLiteral("使用说明"));
    helpButton_->setToolTip(QStringLiteral("打开快速上手指南：操作流程、页签功能地图与常见问题"));
    row->addWidget(helpButton_);
    layout->addWidget(bar);

    alarmBanner_ = new QPushButton();
    alarmBanner_->setProperty("role", QStringLiteral("alarmBanner"));
    alarmBanner_->setVisible(false);
    layout->addWidget(alarmBanner_);

    auto openAlarmPage = [this] {
        if (alarmTabIndex_ >= 0 && tabs_ != nullptr)
            tabs_->setCurrentIndex(alarmTabIndex_);
    };
    connect(alarmChip_, &QPushButton::clicked, this, openAlarmPage);
    connect(alarmBanner_, &QPushButton::clicked, this, openAlarmPage);
    connect(helpButton_, &QPushButton::clicked, this, &MainWindow::showQuickStart);

    return container;
}

// 刷新顶部状态条：链路在线数、未恢复报警、工单与用户。
void MainWindow::refreshHeader()
{
    if (manager_ == nullptr)
        return;

    int total = 0;
    int online = 0;
    int withData = 0;
    if (manager_->isV2()) {
        // v2：直接使用 200ms 聚合快照计数，避免每秒遍历 1000 条链路。
        total = snapshotTotal_;
        online = snapshotOnline_;
        withData = snapshotWithData_;
    } else {
        const QVector<service::LinkHealth> health = manager_->linkHealth();
        for (const service::LinkHealth& item : health) {
            ++total;
            if (item.connected)
                ++online;
            if (item.frames > 0)
                ++withData;
        }
    }

    if (onlineChip_ != nullptr) {
        onlineChip_->setText(QStringLiteral("链路 %1/%2 在线 · 有数据 %3")
                                 .arg(online)
                                 .arg(total)
                                 .arg(withData));
        setStatusTone(onlineChip_,
                      total > 0 && online == total && withData == total ? StatusTone::Ok
                      : online > 0                                      ? StatusTone::Warn
                                                                        : StatusTone::Neutral);
    }

    const int alarms = alarmMonitor_ != nullptr ? alarmMonitor_->openCount() : 0;
    if (alarmChip_ != nullptr) {
        alarmChip_->setText(alarms > 0 ? QStringLiteral("报警 %1").arg(alarms)
                                       : QStringLiteral("无报警"));
        setTone(alarmChip_, alarms > 0 ? StatusTone::Error : StatusTone::Ok);
    }
    if (alarmBanner_ != nullptr) {
        alarmBanner_->setText(
            QStringLiteral("⚠  %1 条报警未恢复 — 点击查看并处理").arg(alarms));
        alarmBanner_->setVisible(alarms > 0);
    }

    QString order = testPage_ != nullptr ? testPage_->workOrderNo() : QString();
    if (order.isEmpty() && dashboardPage_ != nullptr)
        order = dashboardPage_->activeOrderNo();
    if (orderChip_ != nullptr) {
        orderChip_->setText(order.isEmpty() ? QStringLiteral("工单 —")
                                            : QStringLiteral("工单 %1").arg(order));
    }

    if (userChip_ != nullptr && auth_ != nullptr) {
        const security::UserInfo info = auth_->currentUser();
        userChip_->setText(QStringLiteral("用户 %1 · %2")
                               .arg(info.name,
                                    security::AuthService::roleDisplayName(info.role)));
    }

    refreshFaceplate();
}

// v2 引擎 200ms 聚合快照：仅在聚合计数变化时更新顶部在线数。
void MainWindow::onEngineSnapshot(const engine::TelemetrySnapshot& snapshot)
{
    const bool changed = snapshot.totalLinks != snapshotTotal_
        || snapshot.onlineLinks != snapshotOnline_
        || snapshot.withDataLinks != snapshotWithData_;
    snapshotTotal_ = snapshot.totalLinks;
    snapshotOnline_ = snapshot.onlineLinks;
    snapshotWithData_ = snapshot.withDataLinks;
    if (!changed || onlineChip_ == nullptr)
        return;
    onlineChip_->setText(QStringLiteral("链路 %1/%2 在线 · 有数据 %3")
                             .arg(snapshotOnline_)
                             .arg(snapshotTotal_)
                             .arg(snapshotWithData_));
    setStatusTone(onlineChip_,
                  snapshotTotal_ > 0 && snapshotOnline_ == snapshotTotal_
                          && snapshotWithData_ == snapshotTotal_
                      ? StatusTone::Ok
                  : snapshotOnline_ > 0 ? StatusTone::Warn
                                        : StatusTone::Neutral);
}

// 设备 Faceplate：波形上方的身份卡片（名称/地址/链路/状态）。
void MainWindow::refreshFaceplate()
{
    if (faceplateName_ == nullptr || manager_ == nullptr)
        return;

    if (currentDeviceId_.isEmpty()) {
        faceplateName_->setText(QStringLiteral("未选择设备"));
        faceplateMeta_->setText(QStringLiteral("在左侧选择设备后显示地址与链路"));
        faceplateState_->setText(QStringLiteral("未连接"));
        setStatusTone(faceplateState_, StatusTone::Neutral);
        return;
    }

    const service::DeviceSpec spec = manager_->spec(currentDeviceId_);
    const QString linkId = currentLinkId_.isEmpty() ? manager_->mainLinkId(currentDeviceId_)
                                                    : currentLinkId_;
    const service::LinkSpec link = manager_->linkSpec(currentDeviceId_, linkId);

    QString address;
    if (link.protocol == QLatin1String("opcUa")) {
        address = link.endpoint.isEmpty()
            ? QStringLiteral("opc.tcp://%1:%2").arg(link.host).arg(link.port)
            : link.endpoint;
    } else if (link.protocol == QLatin1String("modbusRtu")
               || link.protocol == QLatin1String("customSerial")) {
        address = QStringLiteral("%1 @ %2 bps").arg(link.host).arg(link.baudRate);
    } else {
        address = QStringLiteral("%1:%2").arg(link.host).arg(link.port);
    }

    faceplateName_->setText(spec.name);
    faceplateMeta_->setText(QStringLiteral("%1 · %2 · 链路 %3%4")
                                .arg(link.protocol, address, linkId,
                                     link.isMain() ? QStringLiteral("（主）")
                                                   : QStringLiteral("（辅助）")));

    const service::DeviceService* service = manager_->link(currentDeviceId_, currentLinkId_);
    const bool connected = service != nullptr && service->isConnected();
    faceplateState_->setText(connected ? QStringLiteral("已连接") : QStringLiteral("未连接"));
    setStatusTone(faceplateState_, connected ? StatusTone::Ok : StatusTone::Neutral);
}

// =============================================================================
// createMonitorPage：左侧控制面板 + 右侧波形
// =============================================================================
QWidget* MainWindow::createMonitorPage()
{
    auto* page = new QWidget();
    auto* root = new QHBoxLayout(page);
    auto* left = new QVBoxLayout();
    left->setContentsMargins(6, 4, 10, 4);
    left->setSpacing(7);

    // ---- 当前用户（角色决定可用操作）----
    auto* userRow = new QHBoxLayout();
    userLabel_ = new QLabel();
    userLabel_->setWordWrap(true);
    switchUserButton_ = makeButton(QStringLiteral("切换用户"));
    switchUserButton_->setToolTip(QStringLiteral("退出当前账号并切换到其他用户（测试运行中不可切换）"));
    // 语言切换（SY-06）：立即生效，选择会记住。
    languageCombo_ = new QComboBox();
    languageCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    languageCombo_->setMinimumContentsLength(4);
    for (const core::LanguageOption& option : core::LanguageManager::availableLanguages())
        languageCombo_->addItem(option.displayName, option.code);
    languageCombo_->setCurrentIndex(
        languageCombo_->findData(languageManager_.current()));
    languageCombo_->setToolTip(QStringLiteral("界面语言（切换后立即生效）"));
    // 手动检查更新（SY-05）：结果只提示，不自动下载/覆盖运行中的程序。
    auto* checkUpdateButton = new QPushButton(QStringLiteral("检查更新"));
    checkUpdateButton->setToolTip(
        QStringLiteral("读取工位配置的版本清单，发现新版本时提示说明与升级包地址"));
    userRow->addWidget(userLabel_, 1);
    userRow->addWidget(languageCombo_);
    userRow->addWidget(checkUpdateButton);
    userRow->addWidget(switchUserButton_);
    left->addLayout(userRow);
    left->addWidget(makeSectionTitle(QStringLiteral("① 选择设备并连接")));
    left->addWidget(makeHint(QStringLiteral(
        "选中设备后先核对协议与地址，再点击“连接”；连接期间参数锁定，断开后可修改。")));

    // 设备清单：直接切换 fleet*.json（含 TCP+串口双链路清单），无需改环境变量重启。
    auto* fleetRow = new QHBoxLayout();
    fleetLabel_ = new QLabel(QStringLiteral("设备清单"));
    fleetRow->addWidget(fleetLabel_);
    fleetCombo_ = new QComboBox();
    fleetCombo_->setObjectName(QStringLiteral("fleetCombo"));
    fleetCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    fleetCombo_->setMinimumContentsLength(10);
    fleetCombo_->setToolTip(QStringLiteral(
        "选择设备清单（configs/devices/fleet*.json）。\n"
        "每个清单可包含多台设备及其主/辅链路；切换后自动重新加载并连接 autoConnect 链路。"));
    fleetRow->addWidget(fleetCombo_, 1);
    left->addLayout(fleetRow);
    connect(fleetCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) {
                if (index < 0)
                    return;
                const QString path = fleetCombo_->itemData(index).toString();
                if (path.isEmpty())
                    return;
                const QString current = manager_->fleetPath();
                if (!current.isEmpty()
                    && QFileInfo(path).absoluteFilePath()
                        == QFileInfo(current).absoluteFilePath())
                    return;
                switchFleetConfig(path);
            });
    refreshFleetCombo();

    connect(switchUserButton_, &QPushButton::clicked, this, &MainWindow::switchUser);
    connect(languageCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) {
                const QString code = languageCombo_->itemData(index).toString();
                if (code.isEmpty() || code == languageManager_.current())
                    return;
                QString error;
                if (!languageManager_.apply(code, &error)) {
                    QMessageBox::warning(this, QStringLiteral("语言"), error);
                    return;
                }
                languageManager_.saveToSettings();
            });
    connect(checkUpdateButton, &QPushButton::clicked, this, [this]() {
        if (updateChecker_ == nullptr)
            return;
        manualUpdateCheck_ = true;
        updateChecker_->check();
    });
    left->addSpacing(6);

    // ---- 设备列表（多设备并发）：选中哪台就显示哪台的波形/统计 ----
    deviceListLabel_ = new QLabel(QStringLiteral("设备列表"));
    deviceListLabel_->setProperty("role", QStringLiteral("section"));
    auto* deviceHeaderRow = new QHBoxLayout();
    deviceHeaderRow->addWidget(deviceListLabel_);
    deviceHeaderRow->addStretch(1);
    discoverButton_ = makeButton(QStringLiteral("发现设备"));
    discoverButton_->setToolTip(QStringLiteral(
        "只读扫描本网段常见工业协议（自定义/Modbus/SCPI/MQTT/OPC UA/EtherNet-IP）与串口，\n"
        "勾选结果后写入 fleet.d 并热加载，无需手工填地址"));
    deviceHeaderRow->addWidget(discoverButton_);
    left->addLayout(deviceHeaderRow);
    connect(discoverButton_, &QPushButton::clicked, this, &MainWindow::discoverDevices);
    deviceModel_ = new DeviceListModel(this);
    deviceListView_ = new QListView();
    deviceListView_->setObjectName(QStringLiteral("deviceListView"));
    deviceListView_->setModel(deviceModel_);
    deviceListView_->setUniformItemSizes(true);
    deviceListView_->setSelectionMode(QAbstractItemView::SingleSelection);
    deviceListView_->setMinimumHeight(96);
    deviceListView_->setMaximumHeight(120);
    deviceListView_->setToolTip(QStringLiteral(
        "● 在线　○ 离线　⚠ 有未恢复报警\n点击设备查看其波形、统计与链路"));
    left->addWidget(deviceListView_);
    left->addWidget(makeHint(QStringLiteral(
        "标记说明：● 在线　○ 离线　⚠ 有报警。点击选择要查看/测试的设备。")));
    connect(deviceListView_->selectionModel(), &QItemSelectionModel::currentRowChanged,
            this, [this](const QModelIndex& current, const QModelIndex&) {
                onDeviceSelected(current.row());
            });
    left->addSpacing(6);

    // ---- 链路选择（EQ-06 多链路）：单链路设备只有一项 ----
    auto* linkRow = new QHBoxLayout();
    linkLabel_ = new QLabel(QStringLiteral("链路"));
    linkRow->addWidget(linkLabel_);
    linkCombo_ = new QComboBox();
    linkCombo_->setObjectName(QStringLiteral("linkCombo"));
    linkCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    linkCombo_->setMinimumContentsLength(10);
    linkCombo_->setToolTip(QStringLiteral(
        "一台设备可配置主/辅多条链路：右侧波形显示当前选中的链路，主链路同时负责摘要。\n"
        "连接/断开只作用于当前选中的链路。"));
    linkRow->addWidget(linkCombo_, 1);
    left->addLayout(linkRow);
    connect(linkCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) {
                if (index < 0 || currentDeviceId_.isEmpty())
                    return;
                currentLinkId_ = linkCombo_->itemData(index).toString();
                applySpecToControls(currentDeviceId_);
                // 切换链路后波形切换数据源：清空旧曲线与计数，重新从该链路接收。
                waveform_->clearData();
                applyChannelLimits(manager_->link(currentDeviceId_, currentLinkId_));
                resetCapture();
                pointsAdded_ = 0;
                pointsLastSecond_ = 0;
                const service::DeviceService* service =
                    manager_->link(currentDeviceId_, currentLinkId_);
                const bool connected = service != nullptr && service->isConnected();
                statusLabel_->setText(connected ? QStringLiteral("已连接")
                                                : QStringLiteral("未连接"));
                setStatusTone(statusLabel_, connected ? StatusTone::Ok : StatusTone::Neutral);
                connectButton_->setText(connected ? QStringLiteral("断开")
                                                  : QStringLiteral("连接"));
                setButtonRole(connectButton_,
                              connected ? QStringLiteral("danger") : QStringLiteral("primary"));
                updateStatsLabel();
                refreshLinkHealth();
                refreshFaceplate();
                refreshHeader();
            });
    left->addSpacing(6);

    // ---- 连接参数 ----
    left->addWidget(makeHint(QStringLiteral(
        "协议决定下面哪些参数生效：自定义 TCP 用端口；自定义串口 / RTU 用串口与波特率；"
        "Modbus 用站号；OPC UA 用端点 URL；SCPI 用查询命令与换算系数。")));
    auto* form = new QFormLayout();

    protocolCombo_ = new QComboBox();
    protocolCombo_->setObjectName(QStringLiteral("protocolCombo"));
    protocolCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    protocolCombo_->setMinimumContentsLength(10);
    protocolCombo_->addItem(QStringLiteral("自定义协议 (TCP)"), 0);
    protocolCombo_->addItem(QStringLiteral("Modbus TCP"), 1);
    protocolCombo_->addItem(QStringLiteral("Modbus RTU (串口)"), 2);
    protocolCombo_->addItem(QStringLiteral("OPC UA"), 3);
    protocolCombo_->addItem(QStringLiteral("SCPI 仪器 (TCP)"), 4);
    protocolCombo_->addItem(QStringLiteral("EtherNet/IP (CIP)"), 5);
    protocolCombo_->addItem(QStringLiteral("MQTT 3.1.1"), 6);
    protocolCombo_->addItem(QStringLiteral("自定义协议 (串口)"), 11);

    hostEdit_ = new QLineEdit(QStringLiteral("127.0.0.1"));
    hostEdit_->setObjectName(QStringLiteral("hostEdit"));
    serialPortCombo_ = new QComboBox();
    serialPortCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    serialPortCombo_->setMinimumContentsLength(8);
    serialPortCombo_->setEnabled(false);
    refreshSerialPorts();
    connect(serialPortCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int index) {
                const QString port = serialPortCombo_->itemData(index).toString();
                if (!port.isEmpty() && hostEdit_ != nullptr)
                    hostEdit_->setText(port);
            });
    portSpin_ = new QSpinBox();
    portSpin_->setRange(1, 65535);
    portSpin_->setValue(9527); // 自定义协议模拟器默认端口

    unitSpin_ = new QSpinBox();
    unitSpin_->setRange(1, 247); // Modbus 从站地址合法范围
    unitSpin_->setValue(1);
    unitSpin_->setEnabled(false);

    baudCombo_ = new QComboBox();
    baudCombo_->setObjectName(QStringLiteral("baudCombo"));
    baudCombo_->addItems({QStringLiteral("9600"), QStringLiteral("19200"),
                          QStringLiteral("38400"), QStringLiteral("57600"),
                          QStringLiteral("115200"), QStringLiteral("230400"),
                          QStringLiteral("460800"), QStringLiteral("921600")});
    baudCombo_->setCurrentText(QStringLiteral("115200"));
    baudCombo_->setEnabled(false);

    // SCPI 仪器专属参数：周期查询命令、轮询周期、读数换算系数。
    scpiQueryEdit_ = new QLineEdit(QStringLiteral("MEAS:VOLT:DC?"));
    scpiQueryEdit_->setToolTip(
        QStringLiteral("设备周期查询命令，如 MEAS:VOLT:DC? / MEAS:CURR:DC?"));
    scpiPollSpin_ = new QSpinBox();
    scpiPollSpin_->setRange(50, 5000); // 与 DeviceManager 的 clamp 一致
    scpiPollSpin_->setSuffix(QStringLiteral(" ms"));
    scpiPollSpin_->setValue(100);
    scpiScaleSpin_ = new QDoubleSpinBox();
    scpiScaleSpin_->setRange(0.001, 1000.0);
    scpiScaleSpin_->setDecimals(3);
    scpiScaleSpin_->setValue(1.0);
    scpiScaleSpin_->setToolTip(
        QStringLiteral("仪器读数换算到通道单位，如 V→mV 填 1000"));
    scpiQueryEdit_->setEnabled(false);
    scpiPollSpin_->setEnabled(false);
    scpiScaleSpin_->setEnabled(false);

    // 新协议专属参数：统一用 JSON 承载（EIP 标签、MQTT topic、IEC104 IOA、SECS SV…）。
    optionsEdit_ = new QLineEdit();
    optionsEdit_->setPlaceholderText(QStringLiteral("{\"pollMs\":100}"));
    optionsEdit_->setToolTip(QStringLiteral(
        "协议专属参数，JSON 对象。示例："
        "MQTT {\"dataTopic\":\"aegis/data\",\"cmdTopic\":\"aegis/cmd\"}；"
        "EtherNet/IP {\"pollMs\":100,\"tags\":[\"CH0\",\"CH1\"]}。"));
    optionsEdit_->setEnabled(false);

    // 每个参数都带悬停说明：现场人员不查文档也能判断该填什么。
    protocolCombo_->setToolTip(QStringLiteral(
        "通信协议。切换后端口会按协议给默认值；连接期间不可修改。"));
    hostEdit_->setToolTip(QStringLiteral(
        "设备地址：IP、串口名（如 COM3 / /dev/ttyUSB0）或 OPC UA 端点 URL。"));
    serialPortCombo_->setToolTip(QStringLiteral("枚举本机可用串口，选择后自动填入地址/串口。"));
    portSpin_->setToolTip(QStringLiteral(
        "TCP 端口：自定义协议默认 9527，Modbus TCP 502，SCPI 5025。"));
    unitSpin_->setToolTip(QStringLiteral("Modbus 从站地址（1~247）。"));
    baudCombo_->setToolTip(QStringLiteral("串口波特率，需与设备一致（RTU / 自定义串口）。"));
    scpiQueryEdit_->setToolTip(QStringLiteral(
        "周期查询命令，例如 MEAS:VOLT:DC?；结果写入 CH0。"));
    scpiPollSpin_->setToolTip(QStringLiteral(
        "查询周期。越短刷新越快，但会增加仪器负载。"));
    scpiScaleSpin_->setToolTip(QStringLiteral(
        "读数换算到通道单位：仪器返回 V、通道用 mV 时填 1000。"));

    form->addRow(QStringLiteral("协议"), protocolCombo_);
    form->addRow(QStringLiteral("地址/串口"), hostEdit_);
    form->addRow(QStringLiteral("已发现串口"), serialPortCombo_);
    form->addRow(QStringLiteral("端口"), portSpin_);
    form->addRow(QStringLiteral("站号"), unitSpin_);
    form->addRow(QStringLiteral("波特率"), baudCombo_);
    form->addRow(QStringLiteral("查询命令"), scpiQueryEdit_);
    form->addRow(QStringLiteral("轮询周期"), scpiPollSpin_);
    form->addRow(QStringLiteral("读数系数"), scpiScaleSpin_);
    form->addRow(QStringLiteral("协议参数(JSON)"), optionsEdit_);
    left->addLayout(form);

    // 切换协议时调整控件可用性与默认值。
    connect(protocolCombo_, &QComboBox::currentIndexChanged, this, [this](int index) {
        const int type = protocolCombo_->itemData(index).toInt();
        const bool modbus = (type == 1 || type == 2);
        const bool serial = (type == 2 || type == 11);
        const bool opcua = type == 3;
        const bool scpi = type == 4;

        unitSpin_->setEnabled(modbus);
        baudCombo_->setEnabled(serial);
        serialPortCombo_->setEnabled(serial);
        portSpin_->setEnabled(protocolUsesPort(type));
        scpiQueryEdit_->setEnabled(scpi);
        scpiPollSpin_->setEnabled(scpi);
        scpiScaleSpin_->setEnabled(scpi);
        optionsEdit_->setEnabled(protocolUsesOptions(type));

        if (opcua) {
            hostEdit_->setPlaceholderText(QStringLiteral("opc.tcp://127.0.0.1:4840"));
            if (hostEdit_->text() == QLatin1String("127.0.0.1"))
                hostEdit_->setText(QStringLiteral("opc.tcp://127.0.0.1:4840"));
        } else {
            hostEdit_->setPlaceholderText(serial ? QStringLiteral("COM3")
                                                 : QStringLiteral("127.0.0.1"));
            if (hostEdit_->text().startsWith(QLatin1String("opc.tcp://")))
                hostEdit_->setText(QStringLiteral("127.0.0.1"));
        }

        if (serial) {
            refreshSerialPorts();
            const QString host = hostEdit_->text().trimmed();
            if (host == QLatin1String("127.0.0.1")) {
                const QString port = serialPortCombo_->currentData().toString();
                if (!port.isEmpty())
                    hostEdit_->setText(port);
            }
        }

        // 只有当前端口还是某个协议的默认值时才跟着切换，避免覆盖用户手填端口。
        const int port = portSpin_->value();
        const bool isProtocolDefault = port == 9527 || port == 5020 || port == 5025
            || port == 44818 || port == 1883 || port == 2404
            || port == 20000 || port == 5000;
        if (!serial && isProtocolDefault)
            portSpin_->setValue(defaultPortForIndex(type));
    });

    // ---- 操作与状态：连接按钮是主操作，状态用颜色胶囊表达 ----
    connectButton_ = makeButton(QStringLiteral("连接"), QStringLiteral("primary"));
    connectButton_->setObjectName(QStringLiteral("connectButton"));
    connectButton_->setToolTip(QStringLiteral(
        "连接当前选中的设备/链路。已连接时按钮变为“断开”。"));
    statusLabel_ = new QLabel(QStringLiteral("未连接"));
    statusLabel_->setProperty("role", QStringLiteral("status"));
    statsLabel_ = new QLabel(QStringLiteral("暂无数据：连接设备后显示采样率与统计"));
    statsLabel_->setWordWrap(true);

    auto* statusRow = new QHBoxLayout();
    statusRow->addWidget(connectButton_);
    statusRow->addWidget(statusLabel_); // 胶囊按文字宽度显示，不拉伸成整条
    statusRow->addStretch(1);
    left->addLayout(statusRow);
    left->addWidget(statsLabel_);

    // ---- 链路健康面板（EQ-06 收尾）：每链路在线/延迟/帧数 ----
    left->addWidget(makeSectionTitle(QStringLiteral("② 查看数据与链路健康")));
    left->addWidget(makeHint(QStringLiteral(
        "右侧波形实时刷新；下表每秒更新每条链路的在线状态、最近入站延迟与累计帧数。")));
    linkHealthTable_ = new QTableWidget(0, 5);
    linkHealthTable_->setObjectName(QStringLiteral("linkHealthTable"));
    linkHealthTable_->setHorizontalHeaderLabels(
        {QStringLiteral("链路"), QStringLiteral("协议 / 地址"), QStringLiteral("状态"),
         QStringLiteral("延迟"), QStringLiteral("帧数")});
    linkHealthTable_->verticalHeader()->setVisible(false);
    // 列宽自适应左栏：协议/地址列占剩余宽度并省略过长文本，避免撑宽左栏压到右侧波形。
    linkHealthTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    linkHealthTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    linkHealthTable_->horizontalHeader()->setStretchLastSection(false);
    linkHealthTable_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    linkHealthTable_->setTextElideMode(Qt::ElideRight);
    linkHealthTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    linkHealthTable_->setSelectionMode(QAbstractItemView::NoSelection);
    linkHealthTable_->setMaximumHeight(96);
    linkHealthTable_->setToolTip(QStringLiteral(
        "状态：在线/离线\n延迟：最近一次收到数据距今的毫秒数（越小越好）\n"
        "帧数：本次连接累计解析的数据帧数"));
    linkHealthTable_->horizontalHeaderItem(2)->setToolTip(QStringLiteral("绿色=在线，红色=离线"));
    linkHealthTable_->horizontalHeaderItem(3)->setToolTip(
        QStringLiteral("最近一次入站数据距今的毫秒数；离线后保留最后一次数值，-- 表示还未收到过数据"));
    left->addWidget(linkHealthTable_);

    // ---- 工具：捕获波形 / 日常点检 / 报文诊断 ----
    left->addWidget(makeSectionTitle(QStringLiteral("③ 工具与诊断")));
    auto* captureRow = new QHBoxLayout();
    captureButton_ = makeButton(QStringLiteral("捕获波形…"));
    captureButton_->setToolTip(
        QStringLiteral("开始捕获最近 20 秒原始采样，再次点击保存为 CSV"));
    checkButton_ = makeButton(QStringLiteral("日常点检"));
    checkButton_->setToolTip(
        QStringLiteral("按 active.json 的 check/checkTolerance 检查各通道金样值"));
    captureLabel_ = new QLabel(QStringLiteral("未捕获"));
    captureLabel_->setProperty("role", QStringLiteral("hint"));
    captureRow->addWidget(captureButton_);
    captureRow->addWidget(checkButton_);
    captureRow->addWidget(captureLabel_, 1);
    left->addLayout(captureRow);
    connect(captureButton_, &QPushButton::clicked,
            this, &MainWindow::toggleWaveformCapture);
    connect(checkButton_, &QPushButton::clicked, this, &MainWindow::runDailyCheck);

    hexCheck_ = new QCheckBox(QStringLiteral("报文诊断（HEX）"));
    hexCheck_->setToolTip(
        QStringLiteral("在运行日志中显示收发报文（前 96 字节），用于现场排查通信问题"));
    left->addWidget(hexCheck_);
    connect(hexCheck_, &QCheckBox::toggled,
            this, &MainWindow::onHexLoggingToggled);
    left->addSpacing(8);

    // ---- 日志区：占据左栏剩余空间 ----
    left->addWidget(makeSectionTitle(QStringLiteral("运行日志")));
    logView_ = new QPlainTextEdit();
    logView_->setReadOnly(true);
    logView_->setMaximumBlockCount(500); // 只保留最近 500 行
    logView_->setMinimumHeight(150);
    logView_->setProperty("role", QStringLiteral("log"));
    logView_->setPlaceholderText(QStringLiteral(
        "连接、命令、报警、MES 上传等事件会显示在这里。"));
    logView_->setToolTip(QStringLiteral("按时间顺序显示运行事件；文件日志保存在用户数据目录 logs 下"));
    left->addWidget(logView_);

    // 左栏内容较多：放进滚动区，小屏幕/低分辨率下也不会挤掉日志或按钮。
    auto* leftScroll = new QScrollArea();
    leftScroll->setObjectName(QStringLiteral("monitorLeftScroll"));
    leftScroll->setFrameShape(QFrame::NoFrame);
    leftScroll->setWidgetResizable(true);
    leftScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    leftScroll->setFixedWidth(360);
    auto* leftWidget = new QWidget();
    leftWidget->setObjectName(QStringLiteral("monitorLeftPanel"));
    leftWidget->setLayout(left);
    leftScroll->setWidget(leftWidget);

    // ---- 右侧：设备 Faceplate（身份/地址/状态）+ 实时波形 ----
    waveform_ = new WaveformView();
    waveform_->setObjectName(QStringLiteral("waveformView"));
    waveform_->setWindowSeconds(kWindowSeconds);
    waveform_->setToolTip(QStringLiteral(
        "实时波形：滚轮缩放；左键放置 A 游标，右键放置 B 游标，双击清除游标。"));

    auto* faceplate = new QFrame();
    faceplate->setProperty("role", QStringLiteral("card"));
    auto* faceplateLayout = new QHBoxLayout(faceplate);
    faceplateLayout->setContentsMargins(14, 8, 14, 8);
    faceplateLayout->setSpacing(12);

    auto* faceplateText = new QVBoxLayout();
    faceplateText->setSpacing(2);
    faceplateName_ = new QLabel(QStringLiteral("未选择设备"));
    faceplateName_->setProperty("role", QStringLiteral("faceplateName"));
    faceplateMeta_ = new QLabel(QStringLiteral("在左侧选择设备后显示地址与链路"));
    faceplateMeta_->setProperty("role", QStringLiteral("hint"));
    faceplateText->addWidget(faceplateName_);
    faceplateText->addWidget(faceplateMeta_);
    faceplateState_ = new QLabel(QStringLiteral("未连接"));
    faceplateState_->setProperty("role", QStringLiteral("status"));
    faceplateLayout->addLayout(faceplateText, 1);
    faceplateLayout->addWidget(faceplateState_);

    auto* right = new QVBoxLayout();
    right->setContentsMargins(0, 0, 0, 0);
    right->setSpacing(10);
    right->addWidget(faceplate);
    right->addWidget(waveform_, 1);

    // 左栏与右侧波形之间保留明确间距，避免高 DPI/小窗口下贴靠或重叠。
    root->setContentsMargins(12, 10, 12, 10);
    root->setSpacing(16);
    root->addWidget(leftScroll);
    root->addLayout(right, 1);

    return page;
}

// =============================================================================
// toggleConnection：连接/断开"当前选中设备"
// =============================================================================
void MainWindow::toggleConnection()
{
    if (currentDeviceId_.isEmpty())
        return;

    // 观察员只能查看，不能改变设备连接状态。
    if (auth_ == nullptr || !auth_->can(security::Permission::Operate)) {
        appendLog(QStringLiteral("当前用户无操作权限（观察员只读）"));
        return;
    }

    service::DeviceService* device = currentLink();
    if (device != nullptr && device->isConnected()) {
        manager_->disconnectLink(currentDeviceId_, currentLinkId_);
        return;
    }

    const int type = protocolCombo_->currentData().toInt();
    const QString modeName = protocolCombo_->currentText();

    // 用界面上的参数覆盖选中链路的参数，再交给管理器按协议分发。
    const QString linkId = currentLinkId_.isEmpty() ? manager_->mainLinkId(currentDeviceId_)
                                                    : currentLinkId_;
    service::LinkSpec link = manager_->linkSpec(currentDeviceId_, linkId);
    link.id = linkId;
    link.protocol = protocolKeyFromIndex(type);
    if (type == 3) {
        link.endpoint = hostEdit_->text().trimmed();
    } else {
        link.host = hostEdit_->text().trimmed();
        link.port = static_cast<quint16>(portSpin_->value());
        link.unitId = unitSpin_->value();
        link.baudRate = baudCombo_->currentText().toInt();
        if (type == 4) {
            link.scpiQuery = scpiQueryEdit_->text().trimmed();
            link.scpiPollMs = scpiPollSpin_->value();
            link.scpiScale = scpiScaleSpin_->value();
        }
    }

    if ((type == 2 || type == 11) && link.host.isEmpty()) {
        appendLog(QStringLiteral("请先填写或选择串口"));
        return;
    }

    // 新协议的专属参数走 JSON；解析失败直接中止，避免带着半截配置去连接。
    if (protocolUsesOptions(type)) {
        const QString text = optionsEdit_->text().trimmed();
        if (text.isEmpty()) {
            link.options = QJsonObject();
        } else {
            QJsonParseError error{};
            const QJsonDocument document =
                QJsonDocument::fromJson(text.toUtf8(), &error);
            if (error.error != QJsonParseError::NoError || !document.isObject()) {
                appendLog(QStringLiteral("协议参数不是合法 JSON 对象：%1")
                              .arg(error.errorString()));
                return;
            }
            link.options = document.object();
        }
    }

    appendLog(QStringLiteral("[%1/%2] 正在连接 %3（%4）...")
                  .arg(manager_->spec(currentDeviceId_).name, linkId, link.host, modeName));
    manager_->connectLink(currentDeviceId_, linkId, link);
}

// 某条链路连接状态变化：刷新列表项、日志；若是当前设备/链路再刷新右侧状态。
void MainWindow::onDeviceConnectionChanged(const QString& id, const QString& linkId,
                                           bool connected, const QString& detail)
{
    updateDeviceItem(id);

    const service::DeviceSpec spec = manager_->spec(id);
    const QString linkText = QStringLiteral("/%1").arg(linkId);
    appendLog(QStringLiteral("[%1%2] %3").arg(spec.name, linkText, detail));

    // 连接/断开结果写审计（自动连接也会记录，便于还原现场）。
    if (auth_ != nullptr) {
        auth_->audit(connected ? QStringLiteral("连接设备") : QStringLiteral("断开设备"),
                     spec.name + linkText,
                     connected ? QStringLiteral("成功") : QStringLiteral("已断开"), detail);
    }

    // 任一条链路断开都清掉它未消费的环形缓冲，避免重连后读到旧连接的残留帧。
    if (!connected) {
        if (service::DeviceService* service = manager_->link(id, linkId)) {
            if (service->ring() != nullptr)
                service->ring()->clear();
        }
    }

    // 当前选中链路断开：清空右侧波形与捕获缓冲；重连后由新数据重新触发刷新。
    const bool selectedLink = (id == currentDeviceId_ && linkId == currentLinkId_);
    if (!connected && selectedLink) {
        waveform_->clearData();
        resetCapture();
        pointsAdded_ = 0;
        pointsLastSecond_ = 0;
    }

    if (id == currentDeviceId_)
        refreshLinkHealth();

    if (id != currentDeviceId_ || linkId != currentLinkId_)
        return;

    refreshHeader();
    refreshFaceplate();
    updateStatsLabel();
    statusLabel_->setText(connected ? QStringLiteral("已连接") : QStringLiteral("未连接"));
    statusLabel_->setToolTip(detail);
    setStatusTone(statusLabel_, connected ? StatusTone::Ok : StatusTone::Neutral);
    connectButton_->setText(connected ? QStringLiteral("断开") : QStringLiteral("连接"));
    setButtonRole(connectButton_,
                  connected ? QStringLiteral("danger") : QStringLiteral("primary"));

    // 连接期间禁止修改地址/端口/协议，避免界面参数与实际连接不一致。
    const int type = protocolCombo_->currentData().toInt();
    hostEdit_->setEnabled(!connected);
    portSpin_->setEnabled(!connected && (type == 0 || type == 1 || type == 4));
    protocolCombo_->setEnabled(!connected);
    unitSpin_->setEnabled(!connected && (type == 1 || type == 2));
    const bool serial = (type == 2 || type == 11);
    baudCombo_->setEnabled(!connected && serial);
    serialPortCombo_->setEnabled(!connected && serial);
    scpiQueryEdit_->setEnabled(!connected && type == 4);
    scpiPollSpin_->setEnabled(!connected && type == 4);
    scpiScaleSpin_->setEnabled(!connected && type == 4);
}

void MainWindow::onDeviceLog(const QString& id, const QString& linkId, const QString& message)
{
    const QString suffix = manager_->linkIds(id).size() > 1
        ? QStringLiteral("/%1").arg(linkId)
        : QString();
    appendLog(QStringLiteral("[%1%2] %3").arg(manager_->spec(id).name, suffix, message));
}

service::DeviceService* MainWindow::currentDevice() const
{
    if (currentDeviceId_.isEmpty())
        return nullptr;
    return manager_->device(currentDeviceId_);
}

service::DeviceService* MainWindow::currentLink() const
{
    if (currentDeviceId_.isEmpty())
        return nullptr;
    return manager_->link(currentDeviceId_, currentLinkId_);
}

bool MainWindow::anyLinkConnected(const QString& id) const
{
    const QStringList links = manager_->linkIds(id);
    for (const QString& linkId : links) {
        const service::DeviceService* service = manager_->link(id, linkId);
        if (service != nullptr && service->isConnected())
            return true;
    }
    return false;
}

// 按 fleet 配置重建左侧设备列表；默认选中第一台。
void MainWindow::refreshDeviceList()
{
    if (deviceListView_ == nullptr || deviceModel_ == nullptr)
        return;

    const QStringList ids = manager_->ids();
    QStringList names;
    QStringList tooltips;
    names.reserve(ids.size());
    tooltips.reserve(ids.size());
    for (const QString& id : ids) {
        const service::DeviceSpec spec = manager_->spec(id);
        names.append(spec.name);
        const QStringList linkIds = manager_->linkIds(id);
        if (linkIds.size() > 1) {
            // 多链路设备：提示完整列出主/辅链路及各自地址，便于现场核对。
            QStringList parts;
            for (const QString& linkId : linkIds) {
                const service::LinkSpec link = manager_->linkSpec(id, linkId);
                parts << QStringLiteral("%1 %2 %3")
                             .arg(linkId, link.protocol, linkAddressText(link));
            }
            tooltips.append(parts.join(QLatin1Char('\n')));
        } else {
            tooltips.append(QStringLiteral("%1  %2:%3")
                                .arg(spec.protocol, spec.host)
                                .arg(spec.port));
        }
    }
    {
        QSignalBlocker blocker(deviceModel_);
        deviceModel_->resetRows(ids, names, tooltips);
    }
    // 先给每台设备填入当前连接/报警状态。
    for (const QString& id : ids)
        deviceModel_->setDeviceState(id, anyLinkConnected(id), alarmCounts_.value(id, 0) > 0);

    if (deviceModel_->count() > 0) {
        const QModelIndex first = deviceModel_->index(0, 0);
        deviceListView_->setCurrentIndex(first);
        deviceListView_->scrollTo(first);
    }
    onDeviceSelected(deviceModel_->rowForId(deviceListView_->currentIndex().data(
        DeviceListModel::DeviceIdRole).toString()));
}

void MainWindow::updateDeviceItem(const QString& id)
{
    if (deviceModel_ == nullptr)
        return;
    deviceModel_->setDeviceState(id, anyLinkConnected(id), alarmCounts_.value(id, 0) > 0);
}

// 设备 -> 链路下拉：显示 id 与主/辅角色，默认选主链路。
void MainWindow::populateLinkCombo(const QString& id)
{
    if (linkCombo_ == nullptr)
        return;

    QSignalBlocker blocker(linkCombo_);
    linkCombo_->clear();

    const QStringList links = manager_->linkIds(id);
    for (const QString& linkId : links) {
        const service::LinkSpec spec = manager_->linkSpec(id, linkId);
        const QString roleText = spec.isMain() ? QStringLiteral("主链路")
                                               : QStringLiteral("辅助链路");
        linkCombo_->addItem(QStringLiteral("%1（%2 · %3）")
                                .arg(linkId, roleText, linkAddressText(spec)),
                            linkId);
        linkCombo_->setItemData(
            linkCombo_->count() - 1,
            QStringLiteral("%1 · %2 · %3").arg(linkId, spec.protocol, linkAddressText(spec)),
            Qt::ToolTipRole);
    }

    currentLinkId_ = manager_->mainLinkId(id);
    if (currentLinkId_.isEmpty())
        currentLinkId_ = links.value(0);
    const int index = linkCombo_->findData(currentLinkId_);
    if (index >= 0)
        linkCombo_->setCurrentIndex(index);
}

void MainWindow::refreshSerialPorts()
{
    if (serialPortCombo_ == nullptr)
        return;

    const QString current = hostEdit_ != nullptr ? hostEdit_->text().trimmed() : QString();
    QSignalBlocker blocker(serialPortCombo_);
    serialPortCombo_->clear();

    for (const QSerialPortInfo& info : QSerialPortInfo::availablePorts()) {
        const QString name = info.portName();
        if (name.isEmpty())
            continue;
        QString label = name;
        if (!info.description().isEmpty())
            label += QStringLiteral(" — ") + info.description();
        serialPortCombo_->addItem(label, name);
    }
    if (serialPortCombo_->count() == 0)
        serialPortCombo_->addItem(QStringLiteral("未发现串口"), QString());

    const int index = serialPortCombo_->findData(current);
    if (index >= 0)
        serialPortCombo_->setCurrentIndex(index);
}

// 枚举可用设备清单并回显当前加载项；没有候选时禁用下拉。
void MainWindow::refreshFleetCombo()
{
    if (fleetCombo_ == nullptr || manager_ == nullptr)
        return;

    const QString current = manager_->fleetPath();
    const QString currentAbs = current.isEmpty()
        ? QString()
        : QFileInfo(current).absoluteFilePath();

    QSignalBlocker blocker(fleetCombo_);
    fleetCombo_->clear();
    const QStringList paths = candidateFleetPaths(current);
    int currentIndex = -1;
    for (const QString& path : paths) {
        fleetCombo_->addItem(fleetDisplayLabel(path), path);
        const int index = fleetCombo_->count() - 1;
        fleetCombo_->setItemData(index, QDir::toNativeSeparators(path), Qt::ToolTipRole);
        if (!currentAbs.isEmpty() && QFileInfo(path).absoluteFilePath() == currentAbs)
            currentIndex = index;
    }
    if (currentIndex >= 0)
        fleetCombo_->setCurrentIndex(currentIndex);
    fleetCombo_->setEnabled(!paths.isEmpty());
}

// 运行时切换设备清单：断开旧链路 -> 加载新清单 -> 自动连接 autoConnect 链路。
void MainWindow::switchFleetConfig(const QString& path)
{
    if (manager_ == nullptr)
        return;
    if (testPage_ != nullptr && testPage_->isRunning()) {
        appendLog(QStringLiteral("测试执行中，不能切换设备清单"));
        refreshFleetCombo();
        return;
    }

    if (dailyCheckRunning_) {
        if (service::DeviceService* previous = currentDevice())
            previous->cancelSampleWindow(dailyCheckCaptureId_);
        dailyCheckRunning_ = false;
        dailyCheckCaptureId_ = 0;
        if (checkButton_ != nullptr) {
            checkButton_->setEnabled(true);
            checkButton_->setText(QStringLiteral("日常点检"));
        }
    }

    const QString previous = manager_->fleetPath();
    const QString targetAbs = QFileInfo(path).absoluteFilePath();
    if (!previous.isEmpty()
        && QFileInfo(previous).absoluteFilePath() == targetAbs)
        return;

    manager_->disconnectAll();
    currentDeviceId_.clear();
    currentLinkId_.clear();
    alarmCounts_.clear();
    if (waveform_ != nullptr)
        waveform_->clearData();
    resetCapture();
    pointsAdded_ = 0;
    pointsLastSecond_ = 0;

    QString error;
    if (!manager_->loadFleet(path, &error)) {
        appendLog(QStringLiteral("切换设备清单失败：%1")
                      .arg(error.isEmpty() ? QDir::toNativeSeparators(path) : error));
        // loadFleet 会先清空旧设备；失败时用原清单恢复，避免界面变空。
        if (!previous.isEmpty()) {
            QString restoreError;
            manager_->loadFleet(previous, &restoreError);
            QTimer::singleShot(300, this, [this] { manager_->connectAll(); });
        }
        refreshFleetCombo();
        QMessageBox::warning(this, QStringLiteral("设备清单"),
                             QStringLiteral("加载设备清单失败：%1")
                                 .arg(error.isEmpty() ? QDir::toNativeSeparators(path) : error));
        return;
    }

    appendLog(QStringLiteral("已切换设备清单：%1").arg(QDir::toNativeSeparators(path)));
    refreshFleetCombo();
    QTimer::singleShot(300, this, [this] { manager_->connectAll(); });
}

// 把设备/链路 spec 填回连接表单（不覆盖用户正在编辑的字段时由调用方保证）。
void MainWindow::applySpecToControls(const QString& id)
{
    const service::LinkSpec spec = manager_->linkSpec(id, currentLinkId_);
    const int type = protocolIndexFromKey(spec.protocol);
    const bool serial = (type == 2 || type == 11);

    const int comboIndex = protocolCombo_->findData(type);
    protocolCombo_->setCurrentIndex(comboIndex >= 0 ? comboIndex : 0);
    if (type == 3) {
        hostEdit_->setText(spec.endpoint.isEmpty()
                               ? QStringLiteral("opc.tcp://%1:%2").arg(spec.host).arg(spec.port)
                               : spec.endpoint);
    } else {
        hostEdit_->setText(spec.host);
    }
    if (serial)
        refreshSerialPorts();
    portSpin_->setValue(spec.port);
    unitSpin_->setValue(spec.unitId);
    baudCombo_->setCurrentText(QString::number(spec.baudRate));
    scpiQueryEdit_->setText(spec.scpiQuery);
    scpiPollSpin_->setValue(spec.scpiPollMs);
    scpiScaleSpin_->setValue(spec.scpiScale);
    optionsEdit_->setText(spec.options.isEmpty()
                              ? QString()
                              : QString::fromUtf8(
                                    QJsonDocument(spec.options).toJson(QJsonDocument::Compact)));

    const service::DeviceService* device = manager_->link(id, currentLinkId_);
    const bool connected = device != nullptr && device->isConnected();
    hostEdit_->setEnabled(!connected);
    serialPortCombo_->setEnabled(!connected && serial);
    portSpin_->setEnabled(!connected && protocolUsesPort(type));
    protocolCombo_->setEnabled(!connected);
    unitSpin_->setEnabled(!connected && (type == 1 || type == 2));
    baudCombo_->setEnabled(!connected && serial);
    scpiQueryEdit_->setEnabled(!connected && type == 4);
    scpiPollSpin_->setEnabled(!connected && type == 4);
    scpiScaleSpin_->setEnabled(!connected && type == 4);
    optionsEdit_->setEnabled(!connected && protocolUsesOptions(type));
}

void MainWindow::onDeviceSelected(int row)
{
    if (deviceModel_ == nullptr || row < 0 || row >= deviceModel_->count())
        return;

    // 测试执行期间禁止切换设备，避免命令/采集落到一半换目标。
    if (testPage_ != nullptr && testPage_->isRunning()) {
        appendLog(QStringLiteral("测试执行中，不能切换设备"));
        return;
    }

    const QString id = deviceModel_->deviceIdAt(row);
    if (id.isEmpty())
        return;

    if (id == currentDeviceId_) {
        if (linkCombo_ != nullptr && linkCombo_->count() == 0)
            populateLinkCombo(id);
        refreshLinkHealth();
        return;
    }

    // 切换设备前终止未完成的日常点检，避免结果落到新设备上。
    if (dailyCheckRunning_) {
        if (service::DeviceService* previous = currentDevice())
            previous->cancelSampleWindow(dailyCheckCaptureId_);
        dailyCheckRunning_ = false;
        dailyCheckCaptureId_ = 0;
        if (checkButton_ != nullptr) {
            checkButton_->setEnabled(true);
            checkButton_->setText(QStringLiteral("日常点检"));
        }
    }

    currentDeviceId_ = id;
    // 日常点检使用异步采样信号；设备切换后重新绑定到新的主链路。
    if (service::DeviceService* main = manager_->device(id)) {
        connect(main, &service::DeviceService::sampleWindowReady,
                this, &MainWindow::onSampleWindowReady, Qt::UniqueConnection);
        connect(main, &service::DeviceService::sampleWindowFailed,
                this, &MainWindow::onSampleWindowFailed, Qt::UniqueConnection);
    }
    populateLinkCombo(id);
    applySpecToControls(id);

    // 切换设备后波形从零开始（时间轴/通道数都可能不同），波形数据源为当前选中链路。
    waveform_->clearData();
    applyChannelLimits(manager_->link(id, currentLinkId_));
    resetCapture();
    pointsAdded_ = 0;
    pointsLastSecond_ = 0;
    if (testPage_ != nullptr)
        testPage_->setDevice(manager_, id);
    if (probePage_ != nullptr)
        probePage_->setDevice(manager_->device(id));
    if (service::DeviceService* device = manager_->link(id, currentLinkId_))
        device->setHexLogging(hexLogging_);

    const service::DeviceService* device = manager_->link(id, currentLinkId_);
    const bool connected = device != nullptr && device->isConnected();
    statusLabel_->setText(connected ? QStringLiteral("已连接") : QStringLiteral("未连接"));
    setStatusTone(statusLabel_, connected ? StatusTone::Ok : StatusTone::Neutral);
    connectButton_->setText(connected ? QStringLiteral("断开") : QStringLiteral("连接"));
    setButtonRole(connectButton_,
                  connected ? QStringLiteral("danger") : QStringLiteral("primary"));
    updateStatsLabel();
    refreshLinkHealth();
    refreshFaceplate();
    refreshHeader();

    appendLog(QStringLiteral("切换到设备 %1").arg(manager_->spec(id).name));
}

void MainWindow::onTestRunningChanged(bool running)
{
    if (deviceListView_ != nullptr)
        deviceListView_->setEnabled(!running);
    if (dashboardPage_ != nullptr)
        dashboardPage_->setOrderSelectionEnabled(!running);
    if (running)
        appendLog(QStringLiteral("测试开始，设备切换与工单切换已锁定"));
}

// =============================================================================
// applyRolePermissions：按当前登录用户角色统一启用/禁用操作
//
// 观察员：只能看波形/历史/趋势/报警，不能连接、测试、确认、导出；
// 操作员：在观察员基础上可连接、执行测试、确认报警、导出报表；
// 管理员：额外可见"审计"页。
// =============================================================================
void MainWindow::applyRolePermissions()
{
    if (auth_ == nullptr)
        return;

    const security::UserInfo info = auth_->currentUser();
    const bool operate = auth_->can(security::Permission::Operate);
    const bool admin = auth_->can(security::Permission::Administer);

    if (userLabel_ != nullptr) {
        userLabel_->setText(QStringLiteral("用户：%1（%2）")
                                .arg(info.name,
                                     security::AuthService::roleDisplayName(info.role)));
    }

    if (connectButton_ != nullptr) {
        connectButton_->setEnabled(operate);
        connectButton_->setToolTip(operate ? QString()
                                           : QStringLiteral("观察员仅可查看，不能连接设备"));
    }
    if (discoverButton_ != nullptr) {
        discoverButton_->setEnabled(operate);
        discoverButton_->setToolTip(operate ? QStringLiteral(
                                          "只读扫描本网段常见工业协议与串口，勾选后写入 fleet.d")
                                            : QStringLiteral("观察员仅可查看，不能发现/添加设备"));
    }
    if (testPage_ != nullptr)
        testPage_->setOperationAllowed(operate);
    if (dashboardPage_ != nullptr)
        dashboardPage_->setOperationAllowed(operate);
    if (historyPage_ != nullptr)
        historyPage_->setExportAllowed(operate);
    if (shiftPage_ != nullptr)
        shiftPage_->setOperationAllowed(operate);
    if (pluginPage_ != nullptr)
        pluginPage_->setOperationAllowed(operate);
    if (alarmPage_ != nullptr)
        alarmPage_->setAckAllowed(operate);
    if (tabs_ != nullptr && auditTabIndex_ >= 0)
        tabs_->setTabVisible(auditTabIndex_, admin);
    if (tabs_ != nullptr && userTabIndex_ >= 0)
        tabs_->setTabVisible(userTabIndex_, admin);

    syncNavigation();
    refreshHeader();
}

// 报警页签标题显示未恢复数量，切到别的页也能一眼看到异常。
void MainWindow::updateAlarmTab()
{
    if (tabs_ == nullptr || alarmTabIndex_ < 0)
        return;

    const int count = alarmMonitor_ != nullptr ? alarmMonitor_->openCount() : 0;
    const QString text = count > 0 ? QStringLiteral("报警 (%1)").arg(count)
                                   : QStringLiteral("报警");
    if (tabs_->tabText(alarmTabIndex_) != text)
        tabs_->setTabText(alarmTabIndex_, text);
    syncNavigation();
    refreshHeader();
}

// 切换用户：先登出（写审计），再弹出登录框。取消登录视为退出程序。
void MainWindow::switchUser()
{
    if (auth_ == nullptr)
        return;

    if (testPage_ != nullptr && testPage_->isRunning()) {
        appendLog(QStringLiteral("测试执行中，不能切换用户"));
        return;
    }
    if (QMessageBox::question(this, QStringLiteral("切换用户"),
                              QStringLiteral("确定退出当前账号并重新登录吗？"))
        != QMessageBox::Yes) {
        return;
    }

    auth_->logout();

    LoginDialog dialog(auth_, this);
    if (dialog.exec() != QDialog::Accepted) {
        appendLog(QStringLiteral("已取消登录，程序退出"));
        close();
        return;
    }

    applyRolePermissions();
    appendLog(QStringLiteral("切换用户：%1（%2）")
                  .arg(auth_->currentUser().name,
                       security::AuthService::roleDisplayName(auth_->currentUser().role)));
}

// 把当前设备的通道阈值/报警限叠加到波形上（虚线）。
void MainWindow::applyChannelLimits(service::DeviceService* device)
{
    QVector<ChannelLimit> limits;
    if (device != nullptr) {
        const core::DeviceConfig& config = device->config();
        limits.reserve(config.channelCount);
        for (int ch = 0; ch < config.channelCount; ++ch) {
            ChannelLimit limit;
            limit.name = config.channelName(ch);
            const core::DeviceChannel& channel =
                ch < config.channels.size() ? config.channels.at(ch)
                                            : core::DeviceChannel{};
            limit.hasHigh = channel.hasHigh;
            limit.high = channel.high;
            limit.hasLow = channel.hasLow;
            limit.low = channel.low;
            limits.append(limit);
        }
    }
    waveform_->setChannelLimits(limits);
}

void MainWindow::resetCapture()
{
    captureActive_ = false;
    captureReady_ = false;
    captureChannelCount_ = 0;
    captureDeviceName_.clear();
    captureChannelNames_.clear();
    captureTimes_.clear();
    captureValues_.clear();
    if (captureButton_ != nullptr) {
        captureButton_->setText(QStringLiteral("捕获波形…"));
        captureLabel_->setText(QStringLiteral("未捕获"));
    }
}

bool MainWindow::saveCaptureCsv()
{
    if (!captureReady_ || captureTimes_.empty() || captureChannelCount_ <= 0)
        return false;

    QString base = QStringLiteral("waveform_%1_%2.csv")
                       .arg(captureDeviceName_.isEmpty() ? QStringLiteral("device")
                                                         : captureDeviceName_)
                       .arg(QDateTime::currentDateTime()
                                .toString(QStringLiteral("yyyyMMdd_HHmmss")));
    base.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")),
                 QStringLiteral("_"));

    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("保存原始波形"), base,
        QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty())
        return false;

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        appendLog(QStringLiteral("波形保存失败：%1").arg(file.errorString()));
        return false;
    }

    // UTF-8 BOM：Excel 直接打开中文通道名不乱码。
    file.write("\xEF\xBB\xBF");

    QString header = QStringLiteral("time_s");
    for (const QString& name : captureChannelNames_)
        header += QLatin1Char(',') + name;
    file.write((header + QLatin1String("\r\n")).toUtf8());

    const int channels = captureChannelCount_;
    for (std::size_t row = 0; row < captureTimes_.size(); ++row) {
        QString line = QString::number(captureTimes_[row], 'f', 6);
        for (int ch = 0; ch < channels; ++ch) {
            line += QLatin1Char(',')
                 + QString::number(captureValues_[row * static_cast<std::size_t>(channels)
                                                  + static_cast<std::size_t>(ch)]);
        }
        line += QLatin1String("\r\n");
        file.write(line.toUtf8());
    }
    file.close();

    appendLog(QStringLiteral("原始波形已导出：%1（%2 点 × %3 通道）")
                  .arg(path)
                  .arg(captureTimes_.size())
                  .arg(channels));
    captureLabel_->setText(
        QStringLiteral("已保存：%1").arg(QFileInfo(path).fileName()));
    captureReady_ = false;
    captureTimes_.clear();
    captureValues_.clear();
    captureChannelCount_ = 0;
    captureButton_->setText(QStringLiteral("捕获波形…"));
    return true;
}

void MainWindow::toggleWaveformCapture()
{
    if (captureActive_) {
        // 停止并立即保存。
        captureActive_ = false;
        captureReady_ = !captureTimes_.empty();
        captureButton_->setText(QStringLiteral("保存波形…"));
        captureLabel_->setText(QStringLiteral("已捕获，选择文件保存"));
        if (captureReady_)
            saveCaptureCsv();
        return;
    }

    if (captureReady_) {
        if (!saveCaptureCsv())
            return;
        return;
    }

    service::DeviceService* device = currentLink();
    if (device == nullptr || !device->isConnected()) {
        appendLog(QStringLiteral("请先连接当前链路再捕获原始波形"));
        captureLabel_->setText(QStringLiteral("当前链路未连接"));
        return;
    }

    resetCapture();
    captureActive_ = true;
    captureDeviceName_ = manager_->spec(currentDeviceId_).name;
    const core::DeviceConfig& config = device->config();
    for (int ch = 0; ch < config.channelCount; ++ch) {
        QString name = config.channelName(ch);
        const QString unit = config.channelUnit(ch);
        if (!unit.isEmpty())
            name += QStringLiteral("(%1)").arg(unit);
        captureChannelNames_.append(name);
    }
    captureButton_->setText(QStringLiteral("停止并保存"));
    captureLabel_->setText(QStringLiteral("捕获中…"));
    appendLog(QStringLiteral("开始捕获原始波形（最多 20 秒）"));
}

// 日常点检：对配置了 check 的通道逐个异步采一段窗口，比较金样值与容差。
// 采样在链路 worker 内计时，UI 线程只处理回调，不再被 500ms 窗口阻塞。
void MainWindow::runDailyCheck()
{
    if (dailyCheckRunning_)
        return;
    if (testPage_ != nullptr && testPage_->isRunning()) {
        appendLog(QStringLiteral("测试执行中，不能做日常点检"));
        return;
    }

    service::DeviceService* device = currentDevice();
    if (device == nullptr || !device->isConnected()) {
        appendLog(QStringLiteral("请先连接设备再做日常点检"));
        return;
    }

    const core::DeviceConfig& config = device->config();
    dailyCheckChannels_.clear();
    for (int ch = 0; ch < config.channelCount; ++ch) {
        if (config.channels.at(ch).hasCheck)
            dailyCheckChannels_.append(ch);
    }

    if (dailyCheckChannels_.isEmpty()) {
        QMessageBox::information(
            this, QStringLiteral("日常点检"),
            QStringLiteral("当前设备未配置点检通道。\n"
                           "在 configs/devices/active.json 的通道里增加 "
                           "\"check\" 与 \"checkTolerance\" 后重试。"));
        return;
    }

    dailyCheckRunning_ = true;
    dailyCheckDeviceId_ = currentDeviceId_;
    dailyCheckIndex_ = 0;
    dailyCheckLines_.clear();
    dailyCheckAllPass_ = true;
    dailyCheckCaptureId_ = 0;
    if (checkButton_ != nullptr)
        checkButton_->setEnabled(false);

    requestNextDailyCheck();
}

void MainWindow::requestNextDailyCheck()
{
    if (!dailyCheckRunning_)
        return;

    service::DeviceService* device = currentDevice();
    if (device == nullptr || currentDeviceId_ != dailyCheckDeviceId_) {
        dailyCheckRunning_ = false;
        dailyCheckCaptureId_ = 0;
        if (checkButton_ != nullptr) {
            checkButton_->setEnabled(true);
            checkButton_->setText(QStringLiteral("日常点检"));
        }
        return;
    }

    if (dailyCheckIndex_ >= dailyCheckChannels_.size()) {
        finishDailyCheck();
        return;
    }

    const int ch = dailyCheckChannels_.at(dailyCheckIndex_);
    if (checkButton_ != nullptr) {
        checkButton_->setText(QStringLiteral("点检中 %1/%2")
                                  .arg(dailyCheckIndex_ + 1)
                                  .arg(dailyCheckChannels_.size()));
    }

    dailyCheckCaptureId_ = device->requestSampleWindow(ch, 500);
    if (dailyCheckCaptureId_ == 0) {
        dailyCheckLines_ << QStringLiteral("%1：无数据")
                                .arg(device->config().channelName(ch));
        dailyCheckAllPass_ = false;
        ++dailyCheckIndex_;
        requestNextDailyCheck();
    }
}

void MainWindow::onSampleWindowReady(quint64 captureId, int channel,
                                     const QVector<qint16>& samples)
{
    if (!dailyCheckRunning_ || captureId != dailyCheckCaptureId_)
        return;

    service::DeviceService* device = currentDevice();
    if (device == nullptr || currentDeviceId_ != dailyCheckDeviceId_) {
        dailyCheckRunning_ = false;
        dailyCheckCaptureId_ = 0;
        if (checkButton_ != nullptr) {
            checkButton_->setEnabled(true);
            checkButton_->setText(QStringLiteral("日常点检"));
        }
        return;
    }

    dailyCheckCaptureId_ = 0;
    const core::DeviceConfig& config = device->config();
    if (channel < 0 || channel >= config.channelCount) {
        ++dailyCheckIndex_;
        requestNextDailyCheck();
        return;
    }
    const core::DeviceChannel& check = config.channels.at(channel);

    if (samples.isEmpty()) {
        dailyCheckLines_ << QStringLiteral("%1：无数据").arg(config.channelName(channel));
        dailyCheckAllPass_ = false;
    } else {
        double sum = 0.0;
        for (const qint16 value : samples)
            sum += value;
        const double average = sum / static_cast<double>(samples.size());
        const bool pass = std::abs(average - check.checkValue) <= check.checkTolerance;
        dailyCheckAllPass_ = dailyCheckAllPass_ && pass;
        dailyCheckLines_ << QStringLiteral("%1：实测 %2，参考 %3 ± %4 → %5")
                                .arg(config.channelName(channel))
                                .arg(average, 0, 'f', 1)
                                .arg(check.checkValue, 0, 'f', 1)
                                .arg(check.checkTolerance, 0, 'f', 1)
                                .arg(pass ? QStringLiteral("PASS") : QStringLiteral("FAIL"));
    }

    ++dailyCheckIndex_;
    requestNextDailyCheck();
}

void MainWindow::onSampleWindowFailed(quint64 captureId, const QString& reason)
{
    if (!dailyCheckRunning_ || captureId != dailyCheckCaptureId_)
        return;

    dailyCheckCaptureId_ = 0;
    service::DeviceService* device = currentDevice();
    const int ch = dailyCheckIndex_ < dailyCheckChannels_.size()
                       ? dailyCheckChannels_.at(dailyCheckIndex_)
                       : -1;
    dailyCheckLines_ << QStringLiteral("%1：%2")
                            .arg(ch >= 0 && device != nullptr
                                     ? device->config().channelName(ch)
                                     : QStringLiteral("通道"))
                            .arg(reason.isEmpty() ? QStringLiteral("无数据") : reason);
    dailyCheckAllPass_ = false;
    ++dailyCheckIndex_;
    requestNextDailyCheck();
}

void MainWindow::finishDailyCheck()
{
    dailyCheckRunning_ = false;
    dailyCheckCaptureId_ = 0;
    if (checkButton_ != nullptr) {
        checkButton_->setEnabled(true);
        checkButton_->setText(QStringLiteral("日常点检"));
    }

    const QString detail = dailyCheckLines_.join(QLatin1Char('\n'));
    if (detail.isEmpty())
        return;

    QMessageBox::information(this, QStringLiteral("日常点检"),
                             detail + (dailyCheckAllPass_ ? QStringLiteral("\n\n结论：PASS")
                                                          : QStringLiteral("\n\n结论：FAIL")));
    appendLog(QStringLiteral("日常点检 %1：%2")
                  .arg(dailyCheckAllPass_ ? QStringLiteral("PASS") : QStringLiteral("FAIL"),
                       QString(detail).replace(QLatin1Char('\n'),
                                               QStringLiteral(" | "))));
    if (auth_ != nullptr) {
        auth_->audit(QStringLiteral("日常点检"), stationConfig_.stationId,
                     dailyCheckAllPass_ ? QStringLiteral("通过") : QStringLiteral("失败"), detail);
    }
}

// 报文诊断开关：对所有设备统一生效，切换设备后也会重新应用。
void MainWindow::onHexLoggingToggled(bool enabled)
{
    hexLogging_ = enabled;
    if (service::DeviceService* device = currentDevice())
        device->setHexLogging(enabled);
    appendLog(enabled ? QStringLiteral("报文诊断已开启（日志显示收发 HEX）")
                      : QStringLiteral("报文诊断已关闭"));
}

// =============================================================================
// discoverDevices：发现设备入口
//
// 1) 取本机 IPv4 的 /24 网段（无网卡时退回 127.0.0.1）；
// 2) 对常见工业协议端口 + 本机串口生成只读探测目标；
// 3) QProgressDialog 展示进度、可取消；结果在 onDiscoveryFinished 中确认。
// 探测只读取设备身份（ListIdentity / FC43 / *IDN? / retained 消息），不写设备。
// =============================================================================
void MainWindow::discoverDevices()
{
    if (discovery_ == nullptr || discoveryRunning_)
        return;
    if (auth_ == nullptr || !auth_->can(security::Permission::Operate)) {
        appendLog(QStringLiteral("当前用户无操作权限（观察员只读）"));
        return;
    }

    QString prefix;
    for (const QNetworkInterface& iface : QNetworkInterface::allInterfaces()) {
        const QNetworkInterface::InterfaceFlags flags = iface.flags();
        if (!(flags & QNetworkInterface::IsUp) || (flags & QNetworkInterface::IsLoopBack))
            continue;
        for (const QNetworkAddressEntry& entry : iface.addressEntries()) {
            const QHostAddress address = entry.ip();
            if (address.protocol() != QAbstractSocket::IPv4Protocol || address.isLoopback())
                continue;
            const quint32 value = address.toIPv4Address();
            if (value == 0)
                continue;
            prefix = QStringLiteral("%1.%2.%3.")
                         .arg((value >> 24) & 0xFF)
                         .arg((value >> 16) & 0xFF)
                         .arg((value >> 8) & 0xFF);
            break;
        }
        if (!prefix.isEmpty())
            break;
    }

    struct ProtocolPort {
        const char* protocol;
        quint16 port;
    };
    static const ProtocolPort kPorts[] = {
        {"custom", 9527},     {"modbusTcp", 502},  {"scpi", 5025},
        {"mqtt", 1883},       {"opcUa", 4840},     {"ethernetIp", 44818},
    };

    QVector<service::DiscoveryTarget> targets;
    if (!prefix.isEmpty()) {
        for (const ProtocolPort& item : kPorts) {
            for (int host = 1; host <= 254; ++host) {
                service::DiscoveryTarget target;
                target.protocol = QString::fromLatin1(item.protocol);
                target.host = prefix + QString::number(host);
                target.port = item.port;
                targets.append(target);
            }
        }
    } else {
        for (const ProtocolPort& item : kPorts) {
            service::DiscoveryTarget target;
            target.protocol = QString::fromLatin1(item.protocol);
            target.host = QStringLiteral("127.0.0.1");
            target.port = item.port;
            targets.append(target);
        }
    }
    // 模拟器虚拟设备端口段：aegis_sim 在 127.0.0.1:10000-10999 监听 1000 台
    // 多协议设备，协议按端口分配（见 core/fleet_layout.h），扫描即可全部发现。
    for (int port = aegis::core::fleet::kBasePort;
         port < aegis::core::fleet::kBasePort + aegis::core::fleet::kTotalCount; ++port) {
        service::DiscoveryTarget target;
        target.protocol = QString::fromLatin1(aegis::core::fleet::protocolKey(
            aegis::core::fleet::protocolForPort(static_cast<quint16>(port))));
        target.host = QStringLiteral("127.0.0.1");
        target.port = static_cast<quint16>(port);
        targets.append(target);
    }
    targets.append(service::DiscoveryService::serialTargets());

    const QString scope = prefix.isEmpty()
        ? QStringLiteral("127.0.0.1")
        : prefix + QStringLiteral("1-254");
    const auto answer = QMessageBox::question(
        this, QStringLiteral("发现设备"),
        QStringLiteral("将只读探测 %1 上的常见工业协议端口与本机串口（共 %2 个目标）。\n"
                       "探测只读取设备身份，不会写入设备。是否继续？")
            .arg(scope)
            .arg(targets.size()),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes);
    if (answer != QMessageBox::Yes)
        return;

    discoveryResults_.clear();
    discoveryRunning_ = true;

    discoveryProgress_ = new QProgressDialog(
        QStringLiteral("正在发现设备…"), QStringLiteral("取消"), 0, targets.size(), this);
    discoveryProgress_->setWindowTitle(QStringLiteral("发现设备"));
    discoveryProgress_->setWindowModality(Qt::WindowModal);
    discoveryProgress_->setMinimumDuration(0);
    discoveryProgress_->setAutoClose(false);
    connect(discoveryProgress_, &QProgressDialog::canceled,
            discovery_, &service::DiscoveryService::cancel);

    appendLog(QStringLiteral("开始发现设备：%1 个目标").arg(targets.size()));
    discovery_->scan(targets);
}

void MainWindow::onDiscoveryFinished(int found, bool canceled)
{
    discoveryRunning_ = false;
    if (discoveryProgress_ != nullptr) {
        discoveryProgress_->close();
        discoveryProgress_->deleteLater();
        discoveryProgress_ = nullptr;
    }

    appendLog(QStringLiteral("发现结束：%1 台%2")
                  .arg(found)
                  .arg(canceled ? QStringLiteral("（已取消，显示部分结果）") : QString()));

    if (discoveryResults_.isEmpty()) {
        QMessageBox::information(
            this, QStringLiteral("发现设备"),
            canceled ? QStringLiteral("已取消扫描，未发现设备。")
                     : QStringLiteral("本网段未发现可识别的设备。"));
        return;
    }
    showDiscoveryResults();
}

// 结果确认框：勾选要入网的设备，写入 fleet.d 并热加载。
void MainWindow::showDiscoveryResults()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("发现设备"));
    dialog.resize(680, 420);

    auto* layout = new QVBoxLayout(&dialog);
    auto* hint = new QLabel(
        QStringLiteral("共发现 %1 台设备。勾选后写入设备清单，可立即在左侧列表连接：")
            .arg(discoveryResults_.size()),
        &dialog);
    hint->setWordWrap(true);
    layout->addWidget(hint);

    auto* list = new QListWidget(&dialog);
    for (int i = 0; i < discoveryResults_.size(); ++i) {
        const service::DiscoveryResult& result = discoveryResults_.at(i);
        const service::DeviceSpec spec = service::DiscoveryService::makeSpec(result);
        const bool exists = manager_->contains(spec.id);
        const QString text =
            QStringLiteral("%1  %2:%3    %4 %5  置信度 %6")
                .arg(result.protocol, result.host)
                .arg(result.port)
                .arg(result.model)
                .arg(result.serial)
                .arg(QString::number(result.confidence, 'f', 2));
        auto* item = new QListWidgetItem(exists ? text + QStringLiteral("  [已存在]") : text,
                                         list);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(exists ? Qt::Unchecked : Qt::Checked);
        item->setData(Qt::UserRole, i);
    }
    layout->addWidget(list, 1);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,
                                         &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("添加并连接勾选设备"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    if (dialog.exec() != QDialog::Accepted)
        return;

    // 清单目录：当前清单本身就是 fleet.d 目录时直接写入并热加载；
    // 旧的单文件 fleet.json 模式不覆盖用户文件，只把设备加入本次会话。
    const QString fleetPath = manager_->fleetPath();
    const bool directoryMode = !fleetPath.isEmpty() && QFileInfo(fleetPath).isDir();
    const QString fleetDir = directoryMode
        ? fleetPath
        : QCoreApplication::applicationDirPath()
              + QStringLiteral("/configs/devices/fleet.d");

    int added = 0;
    QStringList failures;
    for (int row = 0; row < list->count(); ++row) {
        const QListWidgetItem* item = list->item(row);
        if (item->checkState() != Qt::Checked)
            continue;

        const service::DiscoveryResult& result =
            discoveryResults_.at(item->data(Qt::UserRole).toInt());
        const service::DeviceSpec spec = service::DiscoveryService::makeSpec(result);
        if (manager_->contains(spec.id))
            continue;

        if (directoryMode) {
            QString error;
            if (!service::DiscoveryService::writeFleetDevice(fleetDir, spec, &error)) {
                failures.append(QStringLiteral("%1：%2").arg(spec.id, error));
                continue;
            }
        } else if (!manager_->addDevice(spec, core::DeviceConfig::loadActive())) {
            failures.append(spec.id);
            continue;
        }

        ++added;
        appendLog(QStringLiteral("已加入设备：%1（%2 %3:%4）")
                      .arg(spec.id, spec.protocol, spec.host)
                      .arg(spec.port));
    }

    if (directoryMode && added > 0) {
        QString error;
        if (!manager_->reloadFleet(&error))
            appendLog(QStringLiteral("设备清单热加载失败：%1").arg(error));
    }

    // 扫描添加后立即建立并保持连接（1000 台虚拟设备演示要求）。
    if (added > 0)
        manager_->connectAll();

    refreshDeviceList();

    QString summary = QStringLiteral("已加入 %1 台设备").arg(added);
    if (!directoryMode && added > 0)
        summary += QStringLiteral("（当前为单文件清单模式，仅本次运行有效）");
    if (!failures.isEmpty())
        summary += QStringLiteral("；失败 %1 项：%2").arg(failures.size())
                       .arg(failures.join(QStringLiteral("，")));
    appendLog(summary);

    if (added > 0) {
        QMessageBox::information(
            this, QStringLiteral("发现设备"),
            summary + QStringLiteral("。\n可在左侧列表选择设备后点击“连接”。"));
    } else if (!failures.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("发现设备"), summary);
    }
}

// =============================================================================
// onTick：界面刷新主循环（每 50ms）
//
// 1. 从环形缓冲批量取数据
// 2. 按时间抽稀（300Hz）
// 3. 把抽稀后的点交给 WaveformView（只入队，不立即绘制）
// 4. 统一触发一次重绘
// =============================================================================
void MainWindow::onTick()
{
    // 波形跟随当前选中链路：串口链路（含辅助串口）断开重连后也能继续刷新。
    service::DeviceService* device = currentLink();
    if (device == nullptr)
        device = currentDevice();
    if (device == nullptr)
        return;

    // 只有监控页可见且当前链路在线时才消费波形，切到别页后停止拉取/重绘。
    const bool monitorVisible = tabs_ == nullptr
        || tabs_->currentWidget() == tabs_->widget(TabMonitor);
    const bool consumeWaveform = monitorVisible && device->isConnected();
    bool appended = false;
    if (consumeWaveform && device->ring() != nullptr) {
        // 消费当前可读的所有数据块。每块只做一次"按像素桶聚合"，不逐点重绘。
        device->ring()->consume([this, device, &appended](const core::ChunkView& chunk) {
            waveform_->appendChunk(chunk.startSec, chunk.samples, chunk.pointCount,
                                   chunk.channelCount, device->sampleRateHz());
            pointsAdded_ += static_cast<std::uint64_t>(chunk.pointCount);
            appended = true;

            // 原始波形捕获：把消费到的块原样累积，供导出 CSV（不额外占用通信线程）。
            if (captureActive_) {
                const int rate = std::max(1, device->sampleRateHz());
                captureChannelCount_ = chunk.channelCount;
                captureTimes_.reserve(captureTimes_.size()
                                      + static_cast<std::size_t>(chunk.pointCount));
                for (int i = 0; i < chunk.pointCount; ++i) {
                    captureTimes_.push_back(chunk.startSec
                                            + static_cast<double>(i) / rate);
                    const std::int16_t* point =
                        chunk.samples + static_cast<std::size_t>(i) * chunk.channelCount;
                    captureValues_.insert(captureValues_.end(), point,
                                          point + chunk.channelCount);
                }

                const qint64 maxPoints = static_cast<qint64>(rate) * 20; // 最多 20 秒
                if (static_cast<qint64>(captureTimes_.size()) >= maxPoints) {
                    captureActive_ = false;
                    captureReady_ = true;
                    captureButton_->setText(QStringLiteral("保存波形…"));
                    captureLabel_->setText(QStringLiteral("已捕获 20 秒，点击保存"));
                } else {
                    captureLabel_->setText(
                        QStringLiteral("捕获中：%1 点（约 %2 秒）")
                            .arg(captureTimes_.size())
                            .arg(captureTimes_.size() / static_cast<double>(rate), 0, 'f', 1));
                }
            }
        });
    }

    // 一批数据只触发一次重绘，而不是每块都 update()。
    if (appended)
        waveform_->update();

    // 每约 1 秒刷新一次统计文字（20 次 tick）。
    static int tickCounter = 0;
    if (++tickCounter % 20 == 0) {
        updateStatsLabel();
        refreshLinkHealth();
        refreshHeader();
    }
}

// =============================================================================
// updateStatsLabel：显示采样速率与链路统计
// =============================================================================
void MainWindow::updateStatsLabel()
{
    service::DeviceService* device = currentLink();
    if (device == nullptr)
        device = currentDevice();
    if (device == nullptr) {
        statsLabel_->setText(QStringLiteral("暂无设备"));
        return;
    }

    if (!device->isConnected()) {
        statsLabel_->setText(QStringLiteral("未连接：点击上方“连接”后显示实时采样率与统计"));
        return;
    }

    const auto& stats = device->stats();

    // 两次刷新之间的新增点数差 ≈ 最近 1 秒的采样点数。
    const std::uint64_t rate = pointsAdded_ - pointsLastSecond_;
    pointsLastSecond_ = pointsAdded_;

    statsLabel_->setText(QStringLiteral("采样率: %1 kS/s\n通道数: %2\n数据帧: %3\nCRC 错误: %4\n丢块: %5\n接收: %6 KB")
                             .arg(rate / 1000.0, 0, 'f', 1)
                             .arg(device->config().channelCount)
                             .arg(stats.frames)
                             .arg(stats.crcErrors)
                             .arg(stats.dropped)
                             .arg(stats.bytes / 1024.0, 0, 'f', 1));
}

// 链路健康面板：每链路在线状态、最近入站延迟与累计帧数。
void MainWindow::refreshLinkHealth()
{
    if (linkHealthTable_ == nullptr || manager_ == nullptr || currentDeviceId_.isEmpty())
        return;

    const QVector<service::LinkHealth> items = manager_->linkHealth(currentDeviceId_);

    auto setText = [this](int row, int column, const QString& text) {
        QTableWidgetItem* item = linkHealthTable_->item(row, column);
        if (item == nullptr) {
            item = new QTableWidgetItem();
            linkHealthTable_->setItem(row, column, item);
        }
        item->setText(text);
    };

    if (items.isEmpty()) {
        linkHealthTable_->setRowCount(1);
        setText(0, 0, QStringLiteral("暂无链路数据"));
        setText(0, 1, QString());
        setText(0, 2, QString());
        setText(0, 3, QString());
        setText(0, 4, QString());
        return;
    }

    linkHealthTable_->setRowCount(items.size());
    for (int row = 0; row < items.size(); ++row) {
        const service::LinkHealth& health = items.at(row);

        const bool mainLink = health.linkId == manager_->mainLinkId(currentDeviceId_)
            || health.role.compare(QStringLiteral("aux"), Qt::CaseInsensitive) != 0;
        setText(row, 0, QStringLiteral("%1（%2）")
                            .arg(health.linkId,
                                 mainLink ? QStringLiteral("主") : QStringLiteral("辅")));
        const service::LinkSpec linkSpec =
            manager_->linkSpec(currentDeviceId_, health.linkId);
        setText(row, 1, linkSpec.id.isEmpty()
                            ? health.protocol
                            : QStringLiteral("%1 · %2")
                                  .arg(health.protocol, linkAddressText(linkSpec)));
        setText(row, 2, health.connected ? QStringLiteral("在线") : QStringLiteral("离线"));
        // 在线时刷新最近入站延迟；离线后沿用最后一次在线数值，不再随每秒刷新增长。
        const QString latencyKey = health.deviceId + QLatin1Char('/') + health.linkId;
        QString latencyText;
        if (health.connected) {
            if (health.lastInboundAgeMs >= 0) {
                linkLastLatency_.insert(latencyKey, health.lastInboundAgeMs);
                latencyText = QStringLiteral("%1 ms").arg(health.lastInboundAgeMs);
            } else {
                linkLastLatency_.remove(latencyKey);
                latencyText = QStringLiteral("--");
            }
        } else {
            const auto it = linkLastLatency_.constFind(latencyKey);
            latencyText = it == linkLastLatency_.constEnd()
                ? QStringLiteral("--")
                : QStringLiteral("%1 ms").arg(it.value());
        }
        setText(row, 3, latencyText);
        setText(row, 4, QString::number(health.frames));

        if (QTableWidgetItem* status = linkHealthTable_->item(row, 2)) {
            status->setForeground(health.connected ? QColor(QStringLiteral("#2e7d5b"))
                                                   : QColor(QStringLiteral("#b3261e")));
        }
    }
}

// 打开"快速上手指南"。首次启动会自动弹一次（见构造函数）。
void MainWindow::showQuickStart()
{
    HelpDialog dialog(this);
    dialog.exec();
}

// 日志统一加时间戳，方便事后定位问题。
void MainWindow::appendLog(const QString& message)
{
    pendingLogs_.append(QStringLiteral("[%1] %2")
                            .arg(QTime::currentTime().toString("HH:mm:ss"))
                            .arg(message));
    if (logFlushTimer_ == nullptr) {
        logFlushTimer_ = new QTimer(this);
        logFlushTimer_->setSingleShot(true);
        connect(logFlushTimer_, &QTimer::timeout, this, &MainWindow::flushPendingLogs);
    }
    if (!logFlushTimer_->isActive())
        logFlushTimer_->start(120);
    // 文件日志由后台线程异步落盘，这里只入队，不再同步 flush。
    qInfo().noquote() << message;
}

void MainWindow::flushPendingLogs()
{
    if (pendingLogs_.isEmpty())
        return;
    if (logView_ != nullptr)
        logView_->appendPlainText(pendingLogs_.join(QLatin1Char('\n')));
    pendingLogs_.clear();
}

// 报警界面合并刷新：300ms 内的多条报警只触发一次顶部状态与报警表刷新。
void MainWindow::scheduleAlarmUiRefresh()
{
    if (alarmUiTimer_ == nullptr) {
        alarmUiTimer_ = new QTimer(this);
        alarmUiTimer_->setSingleShot(true);
        alarmUiTimer_->setInterval(300);
        connect(alarmUiTimer_, &QTimer::timeout, this, [this] {
            updateAlarmTab();
            if (alarmPage_ != nullptr && tabs_ != nullptr
                && tabs_->currentWidget() == alarmPage_)
                alarmPage_->refresh();
        });
    }
    if (!alarmUiTimer_->isActive())
        alarmUiTimer_->start();
}

// 报警与设备关联：选中设备并切到监控页。
void MainWindow::locateDeviceFromAlarm(const QString& deviceId)
{
    if (deviceId.isEmpty() || deviceModel_ == nullptr || deviceListView_ == nullptr
        || tabs_ == nullptr)
        return;
    const int row = deviceModel_->rowForId(deviceId);
    if (row >= 0) {
        const QModelIndex target = deviceModel_->index(row, 0);
        deviceListView_->setCurrentIndex(target);
        deviceListView_->scrollTo(target);
    }
    if (tabs_->currentIndex() != TabMonitor)
        tabs_->setCurrentIndex(TabMonitor);
}

} // namespace aegis::ui
