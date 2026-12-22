#include "ui/probe_page.h"

#include "security/auth_service.h"
#include "service/device/device_service.h"
#include "protocol/probe_contract.h"
#include "ui/wafer_map_view.h"

#include <QDateTime>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPainter>
#include <QPainterPath>
#include <QPair>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QStringList>
#include <QVBoxLayout>

#include <algorithm>

namespace aegis::ui {
namespace probe = aegis::protocol::probe;

namespace {
// 界面行为常量
constexpr int kSparklinePoints = 60;     // 温度 sparkline 保留点数
constexpr int kEventLogMaxLines = 500;   // 事件流最大行数
constexpr int kAlarmListMaxItems = 200;  // 活动报警列表上限
constexpr double kPercentScale = 100.0;  // 百分比换算
constexpr double kCardLifeWarnPct = 95.0;
constexpr double kCardLifeCriticalPct = 90.0;
constexpr double kDieTimeSmoothing = 0.75; // 单点耗时指数滑动平均系数
constexpr qint64 kMinDieDeltaMs = 100;
constexpr qint64 kMaxDieDeltaMs = 600000;
constexpr double kSecondsPerHour = 3600.0;

QLabel* makeCaption(const QString& text, QWidget* parent)
{
    auto* label = new QLabel(text, parent);
    label->setStyleSheet(QStringLiteral("color:#8892a0;font-size:12px;"));
    return label;
}

QLabel* makeValue(const QString& text, QWidget* parent, int size = 18)
{
    auto* label = new QLabel(text, parent);
    label->setStyleSheet(QStringLiteral("color:#e9eef5;font-size:%1px;font-weight:600;")
                             .arg(size));
    return label;
}

QFrame* makeCard(const QString& caption, QLabel** value, QWidget* parent)
{
    auto* card = new QFrame(parent);
    card->setStyleSheet(QStringLiteral(
        "QFrame{background:#11151b;border:1px solid #232a35;border-radius:10px;}"));
    auto* layout = new QVBoxLayout(card);
    layout->setContentsMargins(12, 8, 12, 8);
    layout->setSpacing(3);
    layout->addWidget(makeCaption(caption, card));
    *value = makeValue(QStringLiteral("--"), card, 16);
    layout->addWidget(*value);
    return card;
}

QFrame* makeCardWithWidget(const QString& caption, QWidget* content, QWidget* parent)
{
    auto* card = new QFrame(parent);
    card->setStyleSheet(QStringLiteral(
        "QFrame{background:#11151b;border:1px solid #232a35;border-radius:10px;}"));
    auto* layout = new QVBoxLayout(card);
    layout->setContentsMargins(12, 8, 12, 8);
    layout->setSpacing(3);
    layout->addWidget(makeCaption(caption, card));
    layout->addWidget(content);
    return card;
}

} // namespace

// =============================================================================
// SparklineWidget —— 轻量趋势线（保留最近 N 个点，无坐标轴）
// 用于卡盘温度的实时走势，比再开一张图表页更贴近现场扫一眼的需求。
// =============================================================================
class SparklineWidget : public QWidget {
public:
    explicit SparklineWidget(QWidget* parent = nullptr)
        : QWidget(parent)
    {
        setFixedHeight(30);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

    void push(double value)
    {
        values_.append(value);
        while (values_.size() > kSparklinePoints)
            values_.removeFirst();
        update();
    }

    void clear()
    {
        values_.clear();
        update();
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing, true);
        if (values_.size() < 2) {
            painter.setPen(QColor(0x5a, 0x66, 0x75));
            painter.drawText(rect(), Qt::AlignCenter, QStringLiteral("--"));
            return;
        }

        double minValue = values_.first();
        double maxValue = values_.first();
        for (double value : values_) {
            minValue = std::min(minValue, value);
            maxValue = std::max(maxValue, value);
        }
        const double span = std::max(0.2, maxValue - minValue);
        minValue -= span * 0.1;

        const qreal step = static_cast<qreal>(width())
                           / std::max(1, static_cast<int>(values_.size()) - 1);
        QPainterPath path;
        for (int i = 0; i < values_.size(); ++i) {
            const qreal x = i * step;
            const qreal y = height() - 2
                            - (values_.at(i) - minValue) / (span * 1.2) * (height() - 4);
            if (i == 0)
                path.moveTo(x, y);
            else
                path.lineTo(x, y);
        }
        painter.setPen(QPen(QColor(0x3d, 0xdc, 0x97), 1.5));
        painter.setBrush(Qt::NoBrush);
        painter.drawPath(path);
    }

private:
    QVector<double> values_;
};

ProbePage::ProbePage(security::AuthService* auth, QWidget* parent)
    : QWidget(parent)
    , auth_(auth)
{
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(16, 14, 16, 16);
    root->setSpacing(10);

    // ---- 顶部：设备 / 状态 / 身份 ----
    auto* header = new QFrame(this);
    header->setStyleSheet(QStringLiteral(
        "QFrame{background:#11151b;border:1px solid #232a35;border-radius:10px;}"));
    auto* headerLayout = new QVBoxLayout(header);
    headerLayout->setContentsMargins(14, 8, 14, 8);
    headerLayout->setSpacing(6);

    auto* line1 = new QHBoxLayout();
    line1->setSpacing(16);
    deviceLabel_ = new QLabel(QStringLiteral("探针台（未选择设备）"), header);
    deviceLabel_->setStyleSheet(QStringLiteral("color:#e9eef5;font-size:15px;font-weight:600;"));
    line1->addWidget(deviceLabel_);

    stateLabel_ = new QLabel(QStringLiteral("未连接"), header);
    stateLabel_->setStyleSheet(QStringLiteral(
        "color:#8892a0;border:1px solid #2b3440;border-radius:9px;padding:2px 10px;"));
    line1->addWidget(stateLabel_);

    line1->addWidget(makeCaption(QStringLiteral("GEM 控制状态"), header));
    gemStateLabel_ = makeValue(QStringLiteral("--"), header, 13);
    line1->addWidget(gemStateLabel_);

    line1->addWidget(makeCaption(QStringLiteral("运行状态"), header));
    processStateLabel_ = makeValue(QStringLiteral("--"), header, 13);
    line1->addWidget(processStateLabel_);
    line1->addStretch(1);

    const QString controlStyle = QStringLiteral(
        "QPushButton{background:#161b23;border:1px solid #2b3440;border-radius:8px;"
        "color:#cfd8e3;padding:4px 10px;font-size:12px;}"
        "QPushButton:hover{border-color:#3b4553;}"
        "QPushButton:disabled{color:#5d6775;border-color:#232a35;}");
    auto makeControl = [&](const QString& text) {
        auto* button = new QPushButton(text, header);
        button->setStyleSheet(controlStyle);
        return button;
    };
    onlineButton_ = makeControl(QStringLiteral("请求 Remote"));
    startButton_ = makeControl(QStringLiteral("开始"));
    resumeButton_ = makeControl(QStringLiteral("继续"));
    pauseButton_ = makeControl(QStringLiteral("暂停"));
    stopButton_ = makeControl(QStringLiteral("停止"));
    abortButton_ = makeControl(QStringLiteral("急停"));
    recipeButton_ = makeControl(QStringLiteral("下发配方"));
    terminalButton_ = makeControl(QStringLiteral("终端消息"));
    line1->addWidget(onlineButton_);
    line1->addWidget(startButton_);
    line1->addWidget(resumeButton_);
    line1->addWidget(pauseButton_);
    line1->addWidget(stopButton_);
    line1->addWidget(abortButton_);
    line1->addWidget(recipeButton_);
    line1->addWidget(terminalButton_);

    connect(onlineButton_, &QPushButton::clicked, this, [this] {
        if (service_ != nullptr)
            service_->probeRequestOnline();
    });
    connect(startButton_, &QPushButton::clicked, this, [this] {
        sendControlCommand(QStringLiteral("START"), QStringLiteral("开始测试？"));
    });
    connect(resumeButton_, &QPushButton::clicked, this, [this] {
        sendControlCommand(QStringLiteral("RESUME"), QStringLiteral("继续测试？"));
    });
    connect(pauseButton_, &QPushButton::clicked, this, [this] {
        sendControlCommand(QStringLiteral("PAUSE"), QStringLiteral("暂停当前测试？"));
    });
    connect(stopButton_, &QPushButton::clicked, this, [this] {
        sendControlCommand(QStringLiteral("STOP"), QStringLiteral("停止当前测试？"));
    });
    connect(abortButton_, &QPushButton::clicked, this, [this] {
        sendControlCommand(QStringLiteral("ABORT"), QStringLiteral("中止当前作业？"));
    });
    connect(recipeButton_, &QPushButton::clicked, this, [this] { downloadRecipe(); });
    connect(terminalButton_, &QPushButton::clicked, this, [this] { sendTerminalMessage(); });

    alarmCountLabel_ = new QLabel(QStringLiteral("报警 0"), header);
    alarmCountLabel_->setStyleSheet(QStringLiteral(
        "color:#ffb454;border:1px solid #6b4b16;border-radius:9px;padding:2px 10px;"));
    line1->addWidget(alarmCountLabel_);
    headerLayout->addLayout(line1);

    auto* line2 = new QHBoxLayout();
    line2->setSpacing(16);
    line2->addWidget(makeCaption(QStringLiteral("Recipe"), header));
    recipeLabel_ = makeValue(QStringLiteral("--"), header, 13);
    line2->addWidget(recipeLabel_);
    line2->addWidget(makeCaption(QStringLiteral("Lot"), header));
    lotLabel_ = makeValue(QStringLiteral("--"), header, 13);
    line2->addWidget(lotLabel_);
    line2->addWidget(makeCaption(QStringLiteral("Wafer ID"), header));
    waferIdLabel_ = makeValue(QStringLiteral("--"), header, 13);
    line2->addWidget(waferIdLabel_);
    line2->addStretch(1);
    line2->addWidget(makeCaption(QStringLiteral("当前晶圆"), header));
    waferLabel_ = makeValue(QStringLiteral("--"), header, 13);
    line2->addWidget(waferLabel_);
    line2->addWidget(makeCaption(QStringLiteral("当前点位"), header));
    positionLabel_ = makeValue(QStringLiteral("--"), header, 13);
    line2->addWidget(positionLabel_);
    headerLayout->addLayout(line2);

    root->addWidget(header);

    // ---- 主体：左晶圆图 / 右侧指标（可滚动）----
    auto* body = new QHBoxLayout();
    body->setSpacing(10);

    auto* mapCard = new QFrame(this);
    mapCard->setStyleSheet(QStringLiteral(
        "QFrame{background:#11151b;border:1px solid #232a35;border-radius:10px;}"));
    auto* mapLayout = new QVBoxLayout(mapCard);
    mapLayout->setContentsMargins(8, 8, 8, 8);
    map_ = new WaferMapView(mapCard);
    mapLayout->addWidget(map_);
    body->addWidget(mapCard, 3);

    auto* sideHost = new QWidget(this);
    auto* grid = new QGridLayout(sideHost);
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setHorizontalSpacing(8);
    grid->setVerticalSpacing(8);

    // 温度卡片：数值 + 最近 60 个采样点的 sparkline。
    auto* tempBox = new QWidget(sideHost);
    auto* tempLayout = new QVBoxLayout(tempBox);
    tempLayout->setContentsMargins(0, 0, 0, 0);
    tempLayout->setSpacing(2);
    tempValue_ = makeValue(QStringLiteral("--"), tempBox, 16);
    tempLayout->addWidget(tempValue_);
    tempSpark_ = new SparklineWidget(tempBox);
    tempLayout->addWidget(tempSpark_);
    grid->addWidget(makeCardWithWidget(QStringLiteral("卡盘温度 实际/设定 (℃)"), tempBox, sideHost),
                    0, 0);
    grid->addWidget(makeCard(QStringLiteral("接触电阻 (mΩ)"), &resistanceValue_, sideHost), 0, 1);
    grid->addWidget(makeCard(QStringLiteral("良率"), &yieldValue_, sideHost), 0, 2);
    grid->addWidget(makeCard(QStringLiteral("已测"), &testedValue_, sideHost), 1, 0);
    grid->addWidget(makeCard(QStringLiteral("通过"), &passValue_, sideHost), 1, 1);
    grid->addWidget(makeCard(QStringLiteral("失败"), &failValue_, sideHost), 1, 2);

    grid->addWidget(makeCard(QStringLiteral("探针卡寿命"), &cardLifeValue_, sideHost), 2, 0);
    grid->addWidget(makeCard(QStringLiteral("针压 (gf)"), &forceValue_, sideHost), 2, 1);
    grid->addWidget(makeCard(QStringLiteral("清针次数"), &cleanValue_, sideHost), 2, 2);

    grid->addWidget(makeCard(QStringLiteral("卡使用次数"), &cardUsageValue_, sideHost), 3, 0);
    grid->addWidget(makeCard(QStringLiteral("单点耗时 (s)"), &dieTimeValue_, sideHost), 3, 1);
    grid->addWidget(makeCard(QStringLiteral("UPH（片/小时）"), &uphValue_, sideHost), 3, 2);

    motionValue_ = makeValue(QStringLiteral("--"), sideHost, 12);
    vacuumValue_ = makeValue(QStringLiteral("--"), sideHost, 14);
    grid->addWidget(makeCardWithWidget(QStringLiteral("卡盘位置 X/Y/Z/θ"), motionValue_,
                                      sideHost), 4, 0, 1, 2);
    grid->addWidget(makeCard(QStringLiteral("真空吸附"), &vacuumValue_, sideHost), 4, 2);

    grid->addWidget(makeCard(QStringLiteral("剩余时间 (s)"), &remainingValue_, sideHost), 5, 0, 1, 3);

    alarmList_ = new QListWidget(sideHost);
    alarmList_->setMaximumHeight(84);
    alarmList_->setStyleSheet(QStringLiteral(
        "QListWidget{background:#0d1116;color:#ffb454;border:1px solid #232a35;"
        "border-radius:10px;font-size:12px;padding:4px;}"));
    grid->addWidget(makeCardWithWidget(QStringLiteral("活动报警"), alarmList_, sideHost), 6, 0, 1, 3);

    eventLog_ = new QPlainTextEdit(sideHost);
    eventLog_->setReadOnly(true);
    eventLog_->setMaximumBlockCount(kEventLogMaxLines);
    eventLog_->setStyleSheet(QStringLiteral(
        "QPlainTextEdit{background:#0d1116;color:#9aa6b5;border:1px solid #232a35;"
        "border-radius:10px;font-size:12px;padding:6px;}"));
    eventLog_->setPlaceholderText(QStringLiteral("探针台事件会显示在这里…"));
    grid->addWidget(makeCardWithWidget(QStringLiteral("事件流"), eventLog_, sideHost), 7, 0, 1, 3);

    grid->setRowStretch(7, 1);

    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setWidget(sideHost);
    body->addWidget(scroll, 2);

    root->addLayout(body, 1);

    connect(map_, &WaferMapView::dieClicked, this, [this](int x, int y) {
        appendEvent(QStringLiteral("查看点位 (%1, %2)").arg(x).arg(y));
    });
    connect(alarmList_, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem* item) {
                if (item == nullptr)
                    return;
                const quint32 alid = item->data(Qt::UserRole).toUInt();
                const QString alarmText = item->data(Qt::UserRole + 1).toString();
                if (!item->text().contains(QStringLiteral("✓")))
                    item->setText(item->text() + QStringLiteral(" ✓"));
                appendEvent(QStringLiteral("操作员确认报警 ALID %1").arg(alid));
                if (auth_ != nullptr) {
                    auth_->audit(QStringLiteral("报警确认"),
                                 QStringLiteral("ALID %1").arg(alid),
                                 QStringLiteral("确认"), alarmText);
                }
            });

    appendEvent(QStringLiteral("探针台视图就绪，等待设备数据"));
}

void ProbePage::setDevice(service::DeviceService* service)
{
    if (service == service_)
        return;
    bindService(service);
}

void ProbePage::bindService(service::DeviceService* service)
{
    for (const QMetaObject::Connection& connection : connections_)
        disconnect(connection);
    connections_.clear();

    service_ = service;
    waferNo_ = -1;
    lastDieX_ = -1;
    lastDieY_ = -1;
    activeAlarms_ = 0;
    activeAlarmIds_.clear();
    alarmStartMs_.clear();
    connected_ = false;
    controlState_ = 0;
    lastDieMs_ = 0;
    avgDieMs_ = 0.0;
    map_->resetWafer(0);
    alarmList_->clear();
    if (tempSpark_ != nullptr)
        tempSpark_->clear();
    alarmCountLabel_->setText(QStringLiteral("报警 0"));

    waferLabel_->setText(QStringLiteral("--"));
    positionLabel_->setText(QStringLiteral("--"));
    tempValue_->setText(QStringLiteral("--"));
    resistanceValue_->setText(QStringLiteral("--"));
    motionValue_->setText(QStringLiteral("--"));
    vacuumValue_->setText(QStringLiteral("--"));
    cardLifeValue_->setText(QStringLiteral("--"));
    forceValue_->setText(QStringLiteral("--"));
    cleanValue_->setText(QStringLiteral("--"));
    cardUsageValue_->setText(QStringLiteral("--"));
    dieTimeValue_->setText(QStringLiteral("--"));
    remainingValue_->setText(QStringLiteral("--"));
    uphValue_->setText(QStringLiteral("--"));
    gemStateLabel_->setText(QStringLiteral("--"));
    processStateLabel_->setText(QStringLiteral("--"));
    recipeLabel_->setText(QStringLiteral("--"));
    lotLabel_->setText(QStringLiteral("--"));
    waferIdLabel_->setText(QStringLiteral("--"));
    refreshSummary();

    if (service_ == nullptr) {
        deviceLabel_->setText(QStringLiteral("探针台（未选择设备）"));
        stateLabel_->setText(QStringLiteral("未连接"));
        updateControlButtons();
        return;
    }

    deviceLabel_->setText(QStringLiteral("探针台"));
    connected_ = service_->isConnected();
    stateLabel_->setText(connected_ ? QStringLiteral("已连接") : QStringLiteral("未连接"));
    connections_.append(connect(service_, &service::DeviceService::connectedChanged, this,
                                [this](bool connected, const QString&) {
                                    connected_ = connected;
                                    stateLabel_->setText(connected
                                                             ? QStringLiteral("已连接")
                                                             : QStringLiteral("未连接"));
                                    updateControlButtons();
                                }));
    connections_.append(connect(service_, &service::DeviceService::probeEvent, this,
                                &ProbePage::onProbeEvent));
    connections_.append(connect(service_, &service::DeviceService::probeStatus, this,
                                &ProbePage::onProbeStatus));
    connections_.append(connect(service_, &service::DeviceService::probeAlarm, this,
                                &ProbePage::onProbeAlarm));
    connections_.append(connect(service_, &service::DeviceService::probeOnlineResult, this,
                                &ProbePage::onOnlineResult));
    connections_.append(connect(service_, &service::DeviceService::probeCommandResult, this,
                                &ProbePage::onCommandResult));
    connections_.append(connect(service_, &service::DeviceService::probeRecipeResult, this,
                                &ProbePage::onRecipeResult));
    connections_.append(connect(service_, &service::DeviceService::probeRecipeVerified, this,
                                &ProbePage::onRecipeVerified));
    connections_.append(connect(service_, &service::DeviceService::probeTerminalMessage, this,
                                &ProbePage::onTerminalMessage));
    connections_.append(connect(service_, &service::DeviceService::probeTerminalSent, this,
                                &ProbePage::onTerminalSent));
    appendEvent(QStringLiteral("已绑定设备，等待探针台数据"));
    updateControlButtons();
}

QString ProbePage::controlStateText(double value)
{
    switch (static_cast<int>(value)) {
    case probe::kOffline:
        return QStringLiteral("Offline");
    case probe::kOnlineLocal:
        return QStringLiteral("Online-Local");
    case probe::kOnlineRemote:
        return QStringLiteral("Online-Remote");
    default:
        return QStringLiteral("--");
    }
}

QString ProbePage::processStateText(double value)
{
    switch (static_cast<int>(value)) {
    case probe::kIdle:
        return QStringLiteral("Idle");
    case probe::kExecuting:
        return QStringLiteral("Executing");
    case probe::kPaused:
        return QStringLiteral("Paused");
    case probe::kError:
        return QStringLiteral("Error");
    default:
        return QStringLiteral("--");
    }
}

void ProbePage::onProbeStatus(const QVector<double>& numbers, const QStringList& texts)
{
    const auto num = [&numbers](int index) -> double {
        return index >= 0 && index < numbers.size() ? numbers.at(index) : 0.0;
    };
    const auto has = [&numbers](int index) { return index < numbers.size(); };
    const auto txt = [&texts](int index) -> QString {
        if (index < texts.size() && !texts.at(index).isEmpty())
            return texts.at(index);
        return QStringLiteral("--");
    };

    if (has(FieldWaferNo))
        ensureWafer(static_cast<int>(num(FieldWaferNo)));

    if (has(FieldChuckTemp)) {
        if (has(FieldTempSet))
            tempValue_->setText(QStringLiteral("%1 / %2")
                                    .arg(num(FieldChuckTemp), 0, 'f', 1)
                                    .arg(num(FieldTempSet), 0, 'f', 1));
        else
            tempValue_->setText(QString::number(num(FieldChuckTemp), 'f', 1));
        if (tempSpark_ != nullptr)
            tempSpark_->push(num(FieldChuckTemp));
    }
    if (has(FieldContactR))
        resistanceValue_->setText(QString::number(num(FieldContactR), 'f', 1));

    if (has(FieldCardLife) && num(FieldCardLife) > 0 && has(FieldCardUsage)) {
        const double used = num(FieldCardUsage);
        const double life = num(FieldCardLife);
        const double remainPct = kPercentScale * (life - used) / life;
        cardLifeValue_->setText(QStringLiteral("%1%").arg(remainPct, 0, 'f', 2));
        // 寿命预警：剩余低于 95% 变橙，低于 90% 变红加粗。
        if (remainPct < kCardLifeCriticalPct) {
            cardLifeValue_->setStyleSheet(QStringLiteral(
                "color:#ff5c5c;font-size:16px;font-weight:700;"));
        } else if (remainPct < kCardLifeWarnPct) {
            cardLifeValue_->setStyleSheet(QStringLiteral(
                "color:#ffb454;font-size:16px;font-weight:600;"));
        } else {
            cardLifeValue_->setStyleSheet(QStringLiteral(
                "color:#e9eef5;font-size:16px;font-weight:600;"));
        }
        cardUsageValue_->setText(QStringLiteral("%1 次").arg(static_cast<qint64>(used)));
    }
    if (has(FieldForce))
        forceValue_->setText(QString::number(num(FieldForce), 'f', 0));
    if (has(FieldCleanCount))
        cleanValue_->setText(QString::number(static_cast<qint64>(num(FieldCleanCount))));

    if (has(FieldChuckX) && has(FieldChuckY)) {
        motionValue_->setText(QStringLiteral("X %1  Y %2\nZ %3  θ %4")
                                  .arg(num(FieldChuckX), 0, 'f', 1)
                                  .arg(num(FieldChuckY), 0, 'f', 1)
                                  .arg(num(FieldChuckZ), 0, 'f', 2)
                                  .arg(num(FieldTheta), 0, 'f', 2));
    }
    if (has(FieldVacuum))
        vacuumValue_->setText(num(FieldVacuum) != 0.0 ? QStringLiteral("已吸附")
                                                       : QStringLiteral("未吸附"));
    if (has(FieldControlState)) {
        controlState_ = static_cast<int>(num(FieldControlState));
        gemStateLabel_->setText(controlStateText(num(FieldControlState)));
        updateControlButtons();
    }
    if (has(FieldProcessState))
        processStateLabel_->setText(processStateText(num(FieldProcessState)));

    if (FieldLotId < texts.size() && !texts.at(FieldLotId).isEmpty())
        lotLabel_->setText(txt(FieldLotId));
    if (FieldWaferId < texts.size() && !texts.at(FieldWaferId).isEmpty())
        waferIdLabel_->setText(txt(FieldWaferId));
    if (FieldRecipe < texts.size() && !texts.at(FieldRecipe).isEmpty())
        recipeLabel_->setText(txt(FieldRecipe));

    if (has(FieldDieX))
        positionLabel_->setText(QStringLiteral("(%1, %2)")
                                    .arg(static_cast<int>(num(FieldDieX)))
                                    .arg(static_cast<int>(num(FieldDieY))));
    if (has(FieldDieX))
        map_->setCurrentDie(static_cast<int>(num(FieldDieX)),
                            static_cast<int>(num(FieldDieY)));
}

void ProbePage::ensureWafer(int waferNo)
{
    if (waferNo == waferNo_)
        return;
    waferNo_ = waferNo;
    lastDieX_ = -1;
    lastDieY_ = -1;
    map_->resetWafer(waferNo);
    waferLabel_->setText(QString::number(waferNo));
    appendEvent(QStringLiteral("切换到第 %1 片晶圆").arg(waferNo));
    refreshSummary();
}

void ProbePage::onProbeEvent(int waferNo, int dieX, int dieY, bool pass)
{
    ensureWafer(waferNo);
    if (dieX < 0 || dieY < 0)
        return;

    const bool sameDie = (dieX == lastDieX_ && dieY == lastDieY_);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (!sameDie) {
        if (lastDieMs_ > 0) {
            const double delta = static_cast<double>(now - lastDieMs_);
            if (delta > kMinDieDeltaMs && delta < kMaxDieDeltaMs)
                avgDieMs_ = avgDieMs_ <= 0.0
                                ? delta
                                : kDieTimeSmoothing * avgDieMs_
                                      + (1.0 - kDieTimeSmoothing) * delta;
        }
        lastDieMs_ = now;
    }
    lastDieX_ = dieX;
    lastDieY_ = dieY;
    map_->markDie(dieX, dieY, pass);
    map_->setCurrentDie(dieX, dieY);
    positionLabel_->setText(QStringLiteral("(%1, %2)").arg(dieX).arg(dieY));
    if (!sameDie) {
        appendEvent(QStringLiteral("%1 点位 (%2, %3) %4")
                        .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")),
                             QString::number(dieX), QString::number(dieY),
                             pass ? QStringLiteral("通过") : QStringLiteral("失败")));
    }
    refreshSummary();
    refreshOutput();
}

void ProbePage::onProbeAlarm(quint32 alid, bool set, const QString& text)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    if (set) {
        // 去重：同一 ALID 未清除前重复上报只记录一次，避免报警风暴刷屏。
        if (activeAlarmIds_.contains(alid))
            return;
        activeAlarmIds_.insert(alid);
        alarmStartMs_.insert(alid, now);

        const QString line = QStringLiteral("%1 ALID %2 %3")
                                 .arg(QDateTime::currentDateTime().toString(
                                          QStringLiteral("HH:mm:ss")),
                                      QString::number(alid), text);
        auto* item = new QListWidgetItem(line);
        item->setData(Qt::UserRole, alid);
        item->setData(Qt::UserRole + 1, text);
        item->setToolTip(QStringLiteral("双击确认该报警"));
        alarmList_->insertItem(0, item);
        while (alarmList_->count() > kAlarmListMaxItems)
            delete alarmList_->takeItem(alarmList_->count() - 1);
        appendEvent(QStringLiteral("报警发生：") + line);
    }
    else {
        if (!activeAlarmIds_.contains(alid)) {
            appendEvent(QStringLiteral("报警清除（未记录）：ALID %1 %2").arg(alid).arg(text));
            return;
        }
        activeAlarmIds_.remove(alid);
        const qint64 startMs = alarmStartMs_.take(alid);
        const qint64 seconds = std::max<qint64>(0, (now - startMs) / 1000);

        for (int i = alarmList_->count() - 1; i >= 0; --i) {
            if (alarmList_->item(i)->data(Qt::UserRole).toUInt() == alid) {
                delete alarmList_->takeItem(i);
                break;
            }
        }
        appendEvent(QStringLiteral("报警清除：ALID %1（持续 %2 秒）%3")
                        .arg(alid)
                        .arg(seconds)
                        .arg(text));
    }

    activeAlarms_ = activeAlarmIds_.size();
    alarmCountLabel_->setText(QStringLiteral("报警 %1").arg(activeAlarms_));
}

void ProbePage::refreshSummary()
{
    testedValue_->setText(QString::number(map_->testedCount()));
    passValue_->setText(QString::number(map_->passedCount()));
    failValue_->setText(QString::number(map_->failedCount()));
    const int tested = map_->testedCount();
    if (tested > 0)
        yieldValue_->setText(QStringLiteral("%1%").arg(
            kPercentScale * map_->passedCount() / tested, 0, 'f', 1));
    else
        yieldValue_->setText(QStringLiteral("--"));
}

void ProbePage::refreshOutput()
{
    if (avgDieMs_ <= 0.0)
        return;
    dieTimeValue_->setText(QString::number(avgDieMs_ / 1000.0, 'f', 2));

    const int total = map_->totalCount();
    const int remainingDies = std::max(0, total - map_->testedCount());
    remainingValue_->setText(QString::number(remainingDies * avgDieMs_ / 1000.0, 'f', 0));

    const double waferSeconds = avgDieMs_ / 1000.0 * std::max(1, total);
    if (waferSeconds > 0.0)
        uphValue_->setText(QString::number(kSecondsPerHour / waferSeconds, 'f', 1));
}

void ProbePage::updateControlButtons()
{
    if (onlineButton_ == nullptr)
        return;

    // 权限 fail-closed：没有鉴权服务时不默认放行控制操作。
    const bool canOperate = (auth_ != nullptr) && auth_->can(security::Permission::Operate);
    const bool remote = (controlState_ == probe::kOnlineRemote);
    const bool ready = (service_ != nullptr) && connected_ && canOperate;

    onlineButton_->setEnabled(ready && !remote);
    startButton_->setEnabled(ready && remote);
    resumeButton_->setEnabled(ready && remote);
    pauseButton_->setEnabled(ready && remote);
    stopButton_->setEnabled(ready && remote);
    abortButton_->setEnabled(ready); // 急停不依赖 Remote，设备端可拒绝
    recipeButton_->setEnabled(ready && remote);
    terminalButton_->setEnabled(ready);
}

void ProbePage::sendControlCommand(const QString& cpName, const QString& confirmText)
{
    if (service_ == nullptr)
        return;

    // START/RESUME 携带当前批次上下文，符合真实 EAP 的 S2F41 CPVAL 约定：
    // 设备可据此校验 Lot / Wafer / Recipe 是否匹配。
    QVector<QPair<QString, QString>> params;
    if (cpName == QLatin1String("START") || cpName == QLatin1String("RESUME")) {
        const auto add = [&params](const QString& key, const QString& value) {
            const QString text = value.trimmed();
            if (!text.isEmpty() && text != QLatin1String("--"))
                params.append(qMakePair(key, text));
        };
        add(QStringLiteral("LOTID"), lotLabel_->text());
        add(QStringLiteral("WAFERID"), waferIdLabel_->text());
        add(QStringLiteral("PPID"), recipeLabel_->text());
    }

    QString detail = QStringLiteral("%1\n\n当前：晶圆 %2 · 点位 %3 · Recipe %4")
                         .arg(confirmText, waferLabel_->text(), positionLabel_->text(),
                              recipeLabel_->text());
    if (!params.isEmpty()) {
        QStringList parts;
        for (const auto& param : params)
            parts.append(QStringLiteral("%1=%2").arg(param.first, param.second));
        detail += QStringLiteral("\n\n参数：") + parts.join(QStringLiteral(" · "));
    }

    const auto answer = QMessageBox::question(this, QStringLiteral("确认控制操作"), detail,
                                              QMessageBox::Yes | QMessageBox::No,
                                              QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;

    if (auth_ != nullptr)
        auth_->audit(QStringLiteral("探针台控制"), cpName, QStringLiteral("下发"), detail);

    if (params.isEmpty()) {
        appendEvent(QStringLiteral("下发命令：%1").arg(cpName));
    } else {
        QStringList parts;
        for (const auto& param : params)
            parts.append(QStringLiteral("%1=%2").arg(param.first, param.second));
        appendEvent(QStringLiteral("下发命令：%1（%2）").arg(cpName, parts.join(QStringLiteral(", "))));
    }
    service_->probeSendCommand(cpName, params);
}

void ProbePage::onOnlineResult(bool accepted, quint8 ack)
{
    appendEvent(accepted ? QStringLiteral("设备已进入 ONLINE（Remote）")
                         : QStringLiteral("ONLINE 请求被拒绝（ONLACK=%1）").arg(ack));
}

void ProbePage::onCommandResult(const QString& cpName, bool accepted, const QString& detail)
{
    appendEvent(QStringLiteral("命令 %1 %2：%3")
                    .arg(cpName, accepted ? QStringLiteral("成功") : QStringLiteral("失败"),
                         detail));
}

void ProbePage::onRecipeResult(const QString& ppid, bool accepted, quint8 ackc7)
{
    appendEvent(accepted ? QStringLiteral("配方 %1 下发成功").arg(ppid)
                         : QStringLiteral("配方 %1 下发失败（ACKC7=%2）").arg(ppid).arg(ackc7));
}

void ProbePage::onRecipeVerified(const QString& ppid, bool match, const QString& detail)
{
    appendEvent(match ? QStringLiteral("配方 %1 回读校验通过：%2").arg(ppid, detail)
                      : QStringLiteral("配方 %1 回读不一致：%2").arg(ppid, detail));
}

void ProbePage::onTerminalMessage(const QString& text)
{
    appendEvent(QStringLiteral("设备消息：%1").arg(text));
}

void ProbePage::onTerminalSent(bool accepted)
{
    appendEvent(accepted ? QStringLiteral("终端消息已送达设备")
                         : QStringLiteral("终端消息发送失败（超时或被拒绝）"));
}

void ProbePage::sendTerminalMessage()
{
    if (service_ == nullptr)
        return;

    bool ok = false;
    const QString text =
        QInputDialog::getText(this, QStringLiteral("设备终端消息"),
                              QStringLiteral("发送到设备屏幕的文本"),
                              QLineEdit::Normal, QStringLiteral("请确认探针卡状态"), &ok)
            .trimmed();
    if (!ok || text.isEmpty())
        return;

    appendEvent(QStringLiteral("发送终端消息：%1").arg(text));
    service_->probeSendTerminalMessage(text);
}

void ProbePage::downloadRecipe()
{
    if (service_ == nullptr)
        return;

    QString current = recipeLabel_->text();
    if (current == QStringLiteral("--") || current.isEmpty())
        current = QStringLiteral("PROBE-STD");

    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("下发配方"),
                                               QStringLiteral("配方名称（PPID）"),
                                               QLineEdit::Normal, current, &ok)
                             .trimmed();
    if (!ok || name.isEmpty())
        return;

    const QString content =
        QStringLiteral("NAME=%1\nLOT=%2\nWAFER=%3\nDIES=10x10\nTEMP=%4\nSENT=%5\n")
            .arg(name, lotLabel_->text(), waferIdLabel_->text(), tempValue_->text(),
                 QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));

    const auto answer = QMessageBox::question(
        this, QStringLiteral("确认下发配方"),
        QStringLiteral("将把配方 %1 下发给设备，内容 %2 字节。\n下发通常在设备空闲时进行，确认继续？")
            .arg(name)
            .arg(content.toUtf8().size()),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;

    if (auth_ != nullptr) {
        auth_->audit(QStringLiteral("配方下发"), name, QStringLiteral("下发"),
                     QStringLiteral("%1 字节").arg(content.toUtf8().size()));
    }

    appendEvent(QStringLiteral("下发配方：%1").arg(name));
    service_->probeDownloadRecipe(name, content.toUtf8());
}

void ProbePage::appendEvent(const QString& text)
{
    eventLog_->appendPlainText(text);
}

} // namespace aegis::ui
