// =============================================================================
// tst_ui_smoke.cpp —— 主界面按钮响应冒烟测试（离屏）
//
// 目的：在没有真人操作的情况下，构建真实主窗口（含全部页面/服务/数据库），
// 依次切换左侧导航的每个页面，点击当前页上所有可见且可用的按钮，
// 确认槽函数不会崩溃、不会卡死、不会误关主窗口。
//
// 覆盖方式：
//   1) 逐个点击导航按钮，并断言页签索引确实切换（页面切换功能可用）；
//   2) 每页只枚举"该页自己的控件"并点击全部可见按钮（含禁用状态统计），
//      避免顶部常驻按钮跳页导致其它页按钮被判为不可见而漏测；
//   3) 顶部常驻按钮（报警入口/使用说明/检查更新等）单独一轮点击；
//   4) 记录每页实际点击数量，数量过少直接失败，避免"假覆盖"。
//
// 不覆盖：
//   - 真实网段扫描（发现设备/扫描），由 scripts/sim10_connect_test.ps1 覆盖；
//   - 模态对话框内部按钮：点击父按钮后对话框会被看门狗自动取消，
//     不进入"保存流程编辑/创建工单"等会写现场配置的深层操作。
//
// 模态对话框处理：点击"导出/确认/关于"等会弹出对话框并进入嵌套事件循环，
// 用一个 60ms 的看门狗定时器自动关闭所有可见 QDialog，相当于用户点"取消"。
// =============================================================================
#include <QtTest>

#include <QAbstractItemView>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QLineEdit>
#include <QListView>
#include <QPushButton>
#include <QLabel>
#include <QScrollArea>
#include <QSerialPort>
#include <QSerialPortInfo>
#include <QStackedWidget>
#include <QLineEdit>
#include <QTableWidget>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>

#include "protocol/frame.h"
#include "protocol/frame_codec.h"
#include "security/auth_service.h"
#include "storage/system_repository.h"
#include "ui/main_window.h"
#include "ui/theme.h"
#include "ui/waveform_view.h"

using namespace aegis;

namespace {

// 左侧导航按钮：createNavigationRail 中设置 role=nav（可切换页面）。
bool isNavButton(const QPushButton* button)
{
    return button->property("role").toString() == QLatin1String("nav");
}

// 发现设备按钮会把界面拖入真实网段扫描，改由模拟器脚本覆盖。
bool shouldSkipButton(const QPushButton* button)
{
    const QString text = button->text();
    return text.contains(QStringLiteral("发现")) || text.contains(QStringLiteral("扫描"));
}

// 自动关闭模态对话框：模拟用户取消，避免 exec() 阻塞测试。
void closeVisibleDialogs()
{
    const auto widgets = QApplication::topLevelWidgets();
    for (QWidget* widget : widgets) {
        auto* dialog = qobject_cast<QDialog*>(widget);
        if (dialog != nullptr && dialog->isVisible())
            dialog->reject();
    }
}

// 泵一轮事件循环：让槽函数的异步动作（定时器/网络/落库）落地。
void pumpEvents(int ms)
{
    QElapsedTimer slice;
    slice.start();
    while (slice.elapsed() < ms)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
}

// 在事件循环中轮询等待条件成立，避免使用阻塞 sleep 卡住串口/网络事件。
template <typename Predicate>
bool pumpUntil(Predicate predicate, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (!predicate() && timer.elapsed() < timeoutMs)
        pumpEvents(10);
    return predicate();
}

} // namespace

class TstUiSmoke : public QObject {
    Q_OBJECT

private slots:
    void clicksAllButtons();
    void showsDualLinkDevice();
    void serialReconnectKeepsWaveform();
    void storageNodeSwitchesRightPanel();
};

void TstUiSmoke::clicksAllButtons()
{
    ui::applyTheme(*qApp);

    // 独立临时数据库：不改动本机现场数据。
    QTemporaryDir dataDir;
    QVERIFY(dataDir.isValid());

    storage::SystemRepository repository;
    QString error;
    QVERIFY2(repository.open(dataDir.filePath(QStringLiteral("aegis.db")), &error),
             qPrintable(error));

    security::AuthService auth(&repository);
    QVERIFY2(auth.seedDefaults(&error), qPrintable(error));
    QVERIFY2(auth.login(QStringLiteral("admin"), QStringLiteral("admin123"), &error),
             qPrintable(error));

    ui::MainWindow window(&auth, &repository);
    window.resize(1280, 800);
    window.show();
    QTest::qWait(100); // 让首帧、定时器与页面初始化完成

    // 主页面页签：导航按钮与页签一一对应，用来断言"点击后确实切换了页面"。
    auto* tabs = window.findChild<QTabWidget*>();
    QVERIFY2(tabs != nullptr, "未找到主界面页签控件");

    QList<QPushButton*> navButtons;
    for (QPushButton* button : window.findChildren<QPushButton*>()) {
        if (isNavButton(button))
            navButtons.append(button);
    }
    QVERIFY2(navButtons.size() == tabs->count(),
             qPrintable(QStringLiteral("导航按钮数与页签数不一致（%1 vs %2）")
                            .arg(navButtons.size())
                            .arg(tabs->count())));

    // 看门狗：任何弹出的对话框 60ms 后自动取消。
    QTimer watchdog;
    connect(&watchdog, &QTimer::timeout, &window, [] { closeVisibleDialogs(); });
    watchdog.start(60);

    int totalClicked = 0;
    int totalDisabled = 0;
    int totalSkipped = 0;
    QStringList failures;   // 会导致测试失败的问题
    QStringList coverage;   // 每页实际点击数量（输出到日志便于核查）

    // ---- 第 1 轮：逐页切换，点击该页自己的按钮 ----
    for (int pageIndex = 0; pageIndex < navButtons.size(); ++pageIndex) {
        QPushButton* nav = navButtons.at(pageIndex);
        QWidget* page = tabs->widget(pageIndex);
        if (!nav->isVisible()) {
            // 角色权限导致该页隐藏（如非管理员的审计/用户页），不算缺陷。
            coverage << QStringLiteral("%1=隐藏").arg(nav->text());
            continue;
        }

        closeVisibleDialogs();
        QTest::mouseClick(nav, Qt::LeftButton);
        pumpEvents(40);

        if (tabs->currentIndex() != pageIndex) {
            failures << QStringLiteral("点击导航“%1”后页签未切换（当前 %2，期望 %3）")
                            .arg(nav->text())
                            .arg(tabs->currentIndex())
                            .arg(pageIndex);
            continue;
        }

        // 监控页：左侧信息栏与右侧波形区域必须保持明确间距，不能重叠。
        if (pageIndex == 1) {
            auto* leftScroll = page->findChild<QScrollArea*>(QStringLiteral("monitorLeftScroll"));
            auto* waveform = page->findChild<QWidget*>(QStringLiteral("waveformView"));
            QVERIFY2(leftScroll != nullptr && waveform != nullptr,
                     "监控页缺少左侧信息栏或波形控件");
            const QRect leftRect(leftScroll->mapTo(page, QPoint(0, 0)), leftScroll->size());
            const QRect waveRect(waveform->mapTo(page, QPoint(0, 0)), waveform->size());
            const int gap = waveRect.left() - leftRect.right() - 1;
            QVERIFY2(gap >= 12,
                     qPrintable(QStringLiteral("左侧信息栏与波形重叠或间距不足：gap=%1（left=%2..%3, wave=%4..%5）")
                                    .arg(gap)
                                    .arg(leftRect.left())
                                    .arg(leftRect.right())
                                    .arg(waveRect.left())
                                    .arg(waveRect.right())));
        }

        // 行相关按钮（导出/重置口令/改角色等）需要选中一行才可用：像真人一样
        // 点击首行，否则这些按钮一直处于禁用态，测不到点击响应。
        for (QAbstractItemView* view : page->findChildren<QAbstractItemView*>()) {
            // 只处理页面上可见的列表/表格；跳过下拉框内部隐藏的弹出视图，
            // 避免误改协议/语言等选择项。
            if (!view->isVisible() || view->model() == nullptr
                || view->model()->rowCount() == 0)
                continue;
            const QModelIndex first = view->model()->index(0, 0);
            const QRect rect = view->visualRect(first);
            if (rect.isValid() && !rect.isEmpty())
                QTest::mouseClick(view->viewport(), Qt::LeftButton, Qt::NoModifier,
                                  rect.center());
        }
        pumpEvents(20);

        // 点击前先统计该页可见按钮数：为 0 说明页面/布局异常，属于缺陷。
        int visibleCount = 0;
        for (QPushButton* button : page->findChildren<QPushButton*>()) {
            if (button->isVisible())
                ++visibleCount;
        }
        if (visibleCount == 0)
            failures << QStringLiteral("页面“%1”没有任何可见按钮").arg(nav->text());

        int pageClicked = 0;
        int pageDisabled = 0;
        QStringList clickedTexts;
        QStringList disabledTexts;
        const QList<QPushButton*> pageButtons = page->findChildren<QPushButton*>();
        for (QPushButton* button : pageButtons) {
            if (shouldSkipButton(button)) {
                ++totalSkipped;
                continue;
            }
            if (!button->isVisible())
                continue;
            if (!button->isEnabled()) {
                ++totalDisabled;
                ++pageDisabled;
                disabledTexts << button->text();
                continue;
            }

            // 个别按钮点击后可能跳到其它页（如"查看历史"），点下一个前切回来。
            if (tabs->currentIndex() != pageIndex) {
                QTest::mouseClick(nav, Qt::LeftButton);
                pumpEvents(20);
            }
            // 点击可能导致本页控件重建，执行前再确认一次。
            if (!button->isVisible() || !button->isEnabled())
                continue;

            QTest::mouseClick(button, Qt::LeftButton);
            pumpEvents(30);
            closeVisibleDialogs();

            if (!window.isVisible()) {
                failures << QStringLiteral("点击“%1”后主窗口被意外关闭")
                                .arg(button->text());
                break;
            }
            clickedTexts << button->text();
            ++pageClicked;
            ++totalClicked;
        }

        coverage << QStringLiteral("%1=%2[%3]禁用%4[%5]")
                        .arg(nav->text())
                        .arg(pageClicked)
                        .arg(clickedTexts.join(QStringLiteral("|")))
                        .arg(pageDisabled)
                        .arg(disabledTexts.join(QStringLiteral("|")));
        if (!window.isVisible())
            break;
    }

    // ---- 第 2 轮：顶部常驻按钮（不属于任何页签） ----  ----
    // 报警入口会切换到报警页，属于正常行为；这里只验证不崩溃。
    int chromeClicked = 0;
    QStringList chromeTexts;
    for (QPushButton* button : window.findChildren<QPushButton*>()) {
        if (isNavButton(button) || shouldSkipButton(button))
            continue;
        if (!button->isVisible() || !button->isEnabled())
            continue;
        bool insidePage = false;
        for (QWidget* parent = button->parentWidget(); parent != nullptr;
             parent = parent->parentWidget()) {
            if (parent == tabs || tabs->indexOf(parent) >= 0) {
                insidePage = true;
                break;
            }
        }
        if (insidePage)
            continue;

        QTest::mouseClick(button, Qt::LeftButton);
        pumpEvents(30);
        closeVisibleDialogs();
        if (!window.isVisible()) {
            failures << QStringLiteral("点击顶部“%1”后主窗口被意外关闭").arg(button->text());
            break;
        }
        chromeTexts << button->text();
        ++chromeClicked;
        ++totalClicked;
    }
    if (!chromeTexts.isEmpty())
        coverage << QStringLiteral("顶部=%1[%2]")
                        .arg(chromeClicked)
                        .arg(chromeTexts.join(QStringLiteral("|")));

    watchdog.stop();

    qInfo().noquote() << "UI 冒烟覆盖：" << coverage.join(QStringLiteral("，"));
    qInfo() << "UI 冒烟合计：点击" << totalClicked << "个按钮，禁用"
            << totalDisabled << "个，跳过" << totalSkipped << "个";

    QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
    // 总量下限：防止枚举/可见性判断再次失效造成"假覆盖"。
    QVERIFY2(totalClicked >= 30,
             qPrintable(QStringLiteral("实际点击的按钮数量过少（%1），覆盖不足：%2")
                            .arg(totalClicked)
                            .arg(coverage.join(QStringLiteral("，")))));
}

// 双链路设备（TCP 主链路 + 串口辅助链路）在界面中的展示与切换。
void TstUiSmoke::showsDualLinkDevice()
{
    ui::applyTheme(*qApp);

    QTemporaryDir dataDir;
    QVERIFY(dataDir.isValid());

    // 两个清单放在同一目录：设备清单下拉应同时枚举，并可运行时切换。
    const QString dualPath = dataDir.filePath(QStringLiteral("fleet_dual.json"));
    const QString singlePath = dataDir.filePath(QStringLiteral("fleet_single.json"));
    {
        QFile file(dualPath);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(R"({
          "devices": [{
            "id": "dev_dual",
            "name": "TCP+串口双链路设备",
            "links": [
              {"id": "main", "role": "main", "protocol": "custom",
               "host": "127.0.0.1", "port": 29527, "autoConnect": false},
              {"id": "aux", "role": "aux", "protocol": "customSerial",
               "host": "COM10", "baudRate": 115200, "autoConnect": false}
            ]
          }]
        })");
    }
    {
        QFile file(singlePath);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(R"({
          "devices": [{
            "id": "dev_single",
            "name": "单链路设备",
            "protocol": "custom",
            "host": "127.0.0.1",
            "port": 29528,
            "autoConnect": false
          }]
        })");
    }

    storage::SystemRepository repository;
    QString error;
    QVERIFY2(repository.open(dataDir.filePath(QStringLiteral("aegis.db")), &error),
             qPrintable(error));
    security::AuthService auth(&repository);
    QVERIFY2(auth.seedDefaults(&error), qPrintable(error));
    QVERIFY2(auth.login(QStringLiteral("admin"), QStringLiteral("admin123"), &error),
             qPrintable(error));

    qputenv("AEGIS_FLEET_CONFIG", QDir::toNativeSeparators(dualPath).toUtf8());
    ui::MainWindow window(&auth, &repository);
    qunsetenv("AEGIS_FLEET_CONFIG");
    window.resize(1280, 800);
    window.show();
    pumpEvents(100);

    auto* fleetCombo = window.findChild<QComboBox*>(QStringLiteral("fleetCombo"));
    auto* linkCombo = window.findChild<QComboBox*>(QStringLiteral("linkCombo"));
    auto* linkHealth = window.findChild<QTableWidget*>(QStringLiteral("linkHealthTable"));
    auto* protocolCombo = window.findChild<QComboBox*>(QStringLiteral("protocolCombo"));
    auto* hostEdit = window.findChild<QLineEdit*>(QStringLiteral("hostEdit"));
    auto* baudCombo = window.findChild<QComboBox*>(QStringLiteral("baudCombo"));
    QVERIFY(fleetCombo != nullptr);
    QVERIFY(linkCombo != nullptr);
    QVERIFY(linkHealth != nullptr);
    QVERIFY(protocolCombo != nullptr);
    QVERIFY(hostEdit != nullptr);
    QVERIFY(baudCombo != nullptr);

    // 设备清单下拉同时列出同目录清单，当前选中双链路清单。
    QVERIFY(fleetCombo->count() >= 2);
    QCOMPARE(QFileInfo(fleetCombo->currentData().toString()).absoluteFilePath(),
             QFileInfo(dualPath).absoluteFilePath());
    QVERIFY2(fleetCombo->currentText().contains(QStringLiteral("2 链路")),
             qPrintable(fleetCombo->currentText()));

    // 链路下拉展示主/辅两条链路及各自地址。
    QCOMPARE(linkCombo->count(), 2);
    QCOMPARE(linkCombo->itemData(0).toString(), QStringLiteral("main"));
    QCOMPARE(linkCombo->itemData(1).toString(), QStringLiteral("aux"));
    QVERIFY2(linkCombo->itemText(0).contains(QStringLiteral("主链路")),
             qPrintable(linkCombo->itemText(0)));
    QVERIFY2(linkCombo->itemText(0).contains(QStringLiteral("29527")),
             qPrintable(linkCombo->itemText(0)));
    QVERIFY2(linkCombo->itemText(1).contains(QStringLiteral("辅助链路")),
             qPrintable(linkCombo->itemText(1)));
    QVERIFY2(linkCombo->itemText(1).contains(QStringLiteral("COM10")),
             qPrintable(linkCombo->itemText(1)));
    QVERIFY2(linkCombo->itemText(1).contains(QStringLiteral("115200")),
             qPrintable(linkCombo->itemText(1)));

    // 链路健康表同时显示两条链路及协议/地址。
    QCOMPARE(linkHealth->rowCount(), 2);
    QVERIFY(linkHealth->item(0, 0) != nullptr);
    QVERIFY(linkHealth->item(0, 1) != nullptr);
    QVERIFY(linkHealth->item(1, 0) != nullptr);
    QVERIFY(linkHealth->item(1, 1) != nullptr);
    QVERIFY2(linkHealth->item(0, 0)->text().contains(QStringLiteral("main")),
             qPrintable(linkHealth->item(0, 0)->text()));
    QVERIFY2(linkHealth->item(0, 1)->text().contains(QStringLiteral("custom")),
             qPrintable(linkHealth->item(0, 1)->text()));
    QVERIFY2(linkHealth->item(1, 0)->text().contains(QStringLiteral("aux")),
             qPrintable(linkHealth->item(1, 0)->text()));
    QVERIFY2(linkHealth->item(1, 1)->text().contains(QStringLiteral("customSerial")),
             qPrintable(linkHealth->item(1, 1)->text()));
    QVERIFY2(linkHealth->item(1, 1)->text().contains(QStringLiteral("COM10")),
             qPrintable(linkHealth->item(1, 1)->text()));

    // 切换到辅助链路：表单回显自定义串口协议与串口参数。
    linkCombo->setCurrentIndex(1);
    pumpEvents(30);
    QCOMPARE(protocolCombo->currentData().toInt(), 11);
    QCOMPARE(hostEdit->text(), QStringLiteral("COM10"));
    QCOMPARE(baudCombo->currentText(), QStringLiteral("115200"));

    // 运行时切换设备清单：从双链路切到单链路，界面同步刷新。
    const int singleIndex = fleetCombo->findData(QFileInfo(singlePath).absoluteFilePath());
    QVERIFY2(singleIndex >= 0, qPrintable(fleetCombo->currentText()));
    fleetCombo->setCurrentIndex(singleIndex);
    pumpEvents(50);
    QCOMPARE(linkCombo->count(), 1);
    QCOMPARE(linkCombo->itemData(0).toString(), QStringLiteral("main"));
    QCOMPARE(linkHealth->rowCount(), 1);
    QCOMPARE(QFileInfo(fleetCombo->currentData().toString()).absoluteFilePath(),
             QFileInfo(singlePath).absoluteFilePath());

    // 再切回双链路并再次切回单链路：反复销毁/重建 DeviceService 时页面不能访问悬空指针。
    const int dualIndex = fleetCombo->findData(QFileInfo(dualPath).absoluteFilePath());
    QVERIFY(dualIndex >= 0);
    fleetCombo->setCurrentIndex(dualIndex);
    pumpEvents(50);
    QCOMPARE(linkCombo->count(), 2);
    QCOMPARE(linkHealth->rowCount(), 2);
    const int singleAgainIndex =
        fleetCombo->findData(QFileInfo(singlePath).absoluteFilePath());
    QVERIFY(singleAgainIndex >= 0);
    fleetCombo->setCurrentIndex(singleAgainIndex);
    pumpEvents(50);
    QCOMPARE(linkCombo->count(), 1);
    QCOMPARE(linkHealth->rowCount(), 1);
}

// 串口链路断开重连后右侧波形必须继续刷新（需要 com0com COM10 <-> COM11）。
void TstUiSmoke::serialReconnectKeepsWaveform()
{
    bool hasCom10 = false;
    bool hasCom11 = false;
    for (const QSerialPortInfo& info : QSerialPortInfo::availablePorts()) {
        if (info.portName().compare(QStringLiteral("COM10"), Qt::CaseInsensitive) == 0)
            hasCom10 = true;
        if (info.portName().compare(QStringLiteral("COM11"), Qt::CaseInsensitive) == 0)
            hasCom11 = true;
    }
    if (!hasCom10 || !hasCom11)
        QSKIP("需要 com0com COM10 <-> COM11 虚拟串口对");

    ui::applyTheme(*qApp);
    QTemporaryDir dataDir;
    QVERIFY(dataDir.isValid());

    const QString fleetPath = dataDir.filePath(QStringLiteral("fleet_serial.json"));
    {
        QFile file(fleetPath);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(R"({
          "devices": [{
            "id": "dev_serial",
            "name": "串口波形设备",
            "protocol": "customSerial",
            "host": "COM10",
            "baudRate": 115200,
            "autoConnect": false
          }]
        })");
    }

    storage::SystemRepository repository;
    QString error;
    QVERIFY2(repository.open(dataDir.filePath(QStringLiteral("aegis.db")), &error),
             qPrintable(error));
    security::AuthService auth(&repository);
    QVERIFY2(auth.seedDefaults(&error), qPrintable(error));
    QVERIFY2(auth.login(QStringLiteral("admin"), QStringLiteral("admin123"), &error),
             qPrintable(error));

    qputenv("AEGIS_FLEET_CONFIG", QDir::toNativeSeparators(fleetPath).toUtf8());
    ui::MainWindow window(&auth, &repository);
    qunsetenv("AEGIS_FLEET_CONFIG");
    window.resize(1280, 800);
    window.show();
    window.showPage(1); // 监控页
    pumpEvents(100);

    auto* connectButton = window.findChild<QPushButton*>(QStringLiteral("connectButton"));
    auto* waveform = window.findChild<ui::WaveformView*>(QStringLiteral("waveformView"));
    QVERIFY(connectButton != nullptr);
    QVERIFY(waveform != nullptr);
    QCOMPARE(connectButton->text(), QStringLiteral("连接"));

    // 先发起连接让上位机打开 COM10，再打开对端 COM11 发数据。
    QTest::mouseClick(connectButton, Qt::LeftButton);
    QVERIFY2(pumpUntil([&] { return connectButton->text() == QStringLiteral("断开"); }, 4000),
             qPrintable(connectButton->text()));

    QSerialPort peer;
    peer.setPortName(QStringLiteral("COM11"));
    peer.setBaudRate(115200);
    peer.setDataBits(QSerialPort::Data8);
    peer.setParity(QSerialPort::NoParity);
    peer.setStopBits(QSerialPort::OneStop);
    peer.setFlowControl(QSerialPort::NoFlowControl);
    if (!peer.open(QIODevice::ReadWrite))
        QSKIP("COM11 被占用或无法打开，跳过串口波形用例");

    QTimer sender;
    sender.setTimerType(Qt::PreciseTimer);
    sender.setInterval(10);
    int seq = 0;
    std::uint32_t timestampMs = 0;
    connect(&sender, &QTimer::timeout, &peer, [&] {
        protocol::Frame frame;
        frame.type = protocol::FrameType::Data;
        frame.seq = static_cast<std::uint16_t>(seq++);
        std::vector<std::int16_t> samples(6, static_cast<std::int16_t>(100 + (seq & 0xFF)));
        frame.payload = protocol::encodeDataPayload(timestampMs, samples.data(),
                                                    samples.size());
        timestampMs += 10;
        const std::vector<std::uint8_t> bytes = protocol::FrameCodec::encode(frame);
        peer.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<qint64>(bytes.size()));
    });
    sender.start();

    QVERIFY2(pumpUntil([&] { return waveform->hasData(); }, 4000),
             "串口首次连接后波形未收到数据");

    // 主动断开 -> 重新连接，重复两轮：每轮重连后波形都必须恢复刷新。
    for (int cycle = 1; cycle <= 2; ++cycle) {
        QTest::mouseClick(connectButton, Qt::LeftButton);
        QVERIFY2(pumpUntil([&] { return connectButton->text() == QStringLiteral("连接"); }, 4000),
                 qPrintable(QStringLiteral("第 %1 次断开超时").arg(cycle)));
        QVERIFY2(pumpUntil([&] { return !waveform->hasData(); }, 2000),
                 qPrintable(QStringLiteral("第 %1 次断开后波形未清空").arg(cycle)));

        QTest::mouseClick(connectButton, Qt::LeftButton);
        QVERIFY2(pumpUntil([&] { return connectButton->text() == QStringLiteral("断开"); }, 4000),
                 qPrintable(QStringLiteral("第 %1 次重连超时").arg(cycle)));
        QVERIFY2(pumpUntil([&] { return waveform->hasData(); }, 4000),
                 qPrintable(QStringLiteral("第 %1 次重连后波形未恢复刷新").arg(cycle)));
    }

    sender.stop();
    peer.close();
}

// “存储设备”作为与“自动测试”同级的导航页：点击左侧导航按钮后显示 SCSI 命令台。
void TstUiSmoke::storageNodeSwitchesRightPanel()
{
    ui::applyTheme(*qApp);
    QTemporaryDir dataDir;
    QVERIFY(dataDir.isValid());

    const QString fleetPath = dataDir.filePath(QStringLiteral("fleet_ui.json"));
    {
        QFile file(fleetPath);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(R"({
          "devices": [{
            "id": "dev_ui",
            "name": "界面测试设备",
            "protocol": "custom",
            "host": "127.0.0.1",
            "port": 29529,
            "autoConnect": false
          }]
        })");
    }

    storage::SystemRepository repository;
    QString error;
    QVERIFY2(repository.open(dataDir.filePath(QStringLiteral("aegis.db")), &error),
             qPrintable(error));
    security::AuthService auth(&repository);
    QVERIFY2(auth.seedDefaults(&error), qPrintable(error));
    QVERIFY2(auth.login(QStringLiteral("admin"), QStringLiteral("admin123"), &error),
             qPrintable(error));

    qputenv("AEGIS_FLEET_CONFIG", QDir::toNativeSeparators(fleetPath).toUtf8());
    ui::MainWindow window(&auth, &repository);
    qunsetenv("AEGIS_FLEET_CONFIG");
    window.resize(1280, 800);
    window.show();
    window.showPage(1);
    pumpEvents(80);

    auto* tabs = window.findChild<QTabWidget*>();
    auto* scsiPanel = window.findChild<QWidget*>(QStringLiteral("scsiStoragePanel"));
    QVERIFY(tabs != nullptr);
    QVERIFY(scsiPanel != nullptr);
    QVERIFY2(window.findChild<QPushButton*>(QStringLiteral("storageNodeButton")) == nullptr,
             "不应再使用设备列表内的存储按钮格式");

    QPushButton* storageNav = nullptr;
    for (QPushButton* button : window.findChildren<QPushButton*>()) {
        if (button->property("role").toString() == QLatin1String("nav")
            && button->text() == QStringLiteral("存储设备")) {
            storageNav = button;
            break;
        }
    }
    QVERIFY2(storageNav != nullptr, "左侧导航栏缺少“存储设备”页签");
    QVERIFY2(storageNav->isVisible(), "左侧“存储设备”导航按钮应可见");

    QTest::mouseClick(storageNav, Qt::LeftButton);
    pumpEvents(40);
    QVERIFY(scsiPanel->isVisible());

    auto* executeButton = window.findChild<QPushButton*>(QStringLiteral("scsiExecuteButton"));
    auto* statusPill = window.findChild<QLabel*>(QStringLiteral("scsiStatusPill"));
    QVERIFY(executeButton != nullptr);
    QVERIFY(statusPill != nullptr);
    QCOMPARE(statusPill->text(), QStringLiteral("READY · 待执行"));
    QTest::mouseClick(executeButton, Qt::LeftButton);
    QVERIFY2(pumpUntil([&] { return statusPill->text() != QStringLiteral("READY · 待执行"); }, 4000),
             "SCSI INQUIRY 未返回结果");
    qInfo().noquote() << "SCSI execute status:" << statusPill->text();
    QVERIFY2(statusPill->text().startsWith(QStringLiteral("GOOD"))
                 || statusPill->text().contains(QStringLiteral("ERROR"))
                 || statusPill->text().contains(QStringLiteral("CHECK")),
             qPrintable(statusPill->text()));

    // 原始 CDB 模式：手动编辑 CDB 并发送 INQUIRY。
    auto* catalogTree = window.findChild<QTreeWidget*>(QStringLiteral("scsiCatalogTree"));
    auto* cdbEdit = window.findChild<QLineEdit*>(QStringLiteral("scsiCdbLabel"));
    QVERIFY(catalogTree != nullptr);
    QVERIFY(cdbEdit != nullptr);
    QTreeWidgetItem* rawItem = nullptr;
    for (int i = 0; i < catalogTree->topLevelItemCount() && rawItem == nullptr; ++i) {
        QTreeWidgetItem* category = catalogTree->topLevelItem(i);
        for (int j = 0; j < category->childCount(); ++j) {
            if (category->child(j)->text(0) == QStringLiteral("原始 CDB 执行")) {
                rawItem = category->child(j);
                break;
            }
        }
    }
    QVERIFY2(rawItem != nullptr, "命令集中缺少“原始 CDB 执行”");
    catalogTree->setCurrentItem(rawItem);
    pumpEvents(30);
    QVERIFY(!cdbEdit->isReadOnly());
    cdbEdit->setText(QStringLiteral("12 00 00 00 60 00"));
    QCOMPARE(statusPill->text(), QStringLiteral("READY · 待执行"));
    QTest::mouseClick(executeButton, Qt::LeftButton);
    QVERIFY2(pumpUntil([&] { return statusPill->text() != QStringLiteral("READY · 待执行"); }, 4000),
             "原始 CDB 执行未返回结果");
    qInfo().noquote() << "SCSI raw CDB status:" << statusPill->text();
    QVERIFY2(statusPill->text().startsWith(QStringLiteral("GOOD"))
                 || statusPill->text().contains(QStringLiteral("ERROR"))
                 || statusPill->text().contains(QStringLiteral("CHECK")),
             qPrintable(statusPill->text()));

    // 安全策略：RAW DATA OUT 必须被拦截，不能向真实设备发送修改类 CDB。
    auto* directionCombo = window.findChild<QComboBox*>(QStringLiteral("scsiDirectionCombo"));
    QVERIFY(directionCombo != nullptr);
    directionCombo->setCurrentIndex(directionCombo->findData(2));
    pumpEvents(30);
    QTest::mouseClick(executeButton, Qt::LeftButton);
    QVERIFY2(pumpUntil([&] { return statusPill->text().contains(QStringLiteral("BLOCKED")); }, 2000),
             qPrintable(statusPill->text()));

    // 内置 WRITE(10) 同样禁止执行，执行按钮应禁用。
    QTreeWidgetItem* writeItem = nullptr;
    for (int i = 0; i < catalogTree->topLevelItemCount() && writeItem == nullptr; ++i) {
        QTreeWidgetItem* category = catalogTree->topLevelItem(i);
        for (int j = 0; j < category->childCount(); ++j) {
            if (category->child(j)->text(0) == QStringLiteral("WRITE(10)")) {
                writeItem = category->child(j);
                break;
            }
        }
    }
    QVERIFY(writeItem != nullptr);
    catalogTree->setCurrentItem(writeItem);
    pumpEvents(30);
    QVERIFY(!executeButton->isEnabled());
    QVERIFY(statusPill->text().contains(QStringLiteral("BLOCKED")));

    tabs->setCurrentIndex(0);
    pumpEvents(30);
    QVERIFY(!scsiPanel->isVisible());
}

int main(int argc, char* argv[])
{
    // 离屏渲染：CI/无人值守机器上没有桌面也能跑，且不会弹出真实窗口。
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("AegisHMI"));
    app.setOrganizationName(QStringLiteral("AegisLab"));

    TstUiSmoke testCase;
    return QTest::qExec(&testCase, argc, argv);
}

#include "tst_ui_smoke.moc"
