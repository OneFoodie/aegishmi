#pragma once // 头文件保护

#include <QHash>
#include <QList>
#include <QMetaObject>
#include <QSet>
#include <QStringList>
#include <QVector>
#include <QWidget>

class QLabel;
class QListWidget;
class QPlainTextEdit;
class QPushButton;

namespace aegis::security {
class AuthService;
}

namespace aegis::service {
class DeviceService;
}

namespace aegis::ui {

class SparklineWidget;
class WaferMapView;

// =============================================================================
// ProbePage —— 探针台监控页
//
// 展示分层：
//   顶部：设备/连接、GEM 控制状态、运行状态、Recipe、Lot、Wafer、报警数
//   左侧：2D 晶圆图
//   右侧：温控（实际/设定）、接触电阻、良率、计数、探针卡（寿命/针压/清针）、
//         机械位置（X/Y/Z/θ）、真空、产出（单点耗时/剩余时间/UPH）
//   底部：活动报警列表 + 事件流
//
// 数据契约（S1F3 SVID 顺序，见 docs/05 第 10.6 节）：
//   0 DieX 1 DieY 2 卡盘温度 3 接触电阻 4 晶圆号 5 温度设定
//   6 探针卡使用次数 7 寿命次数 8 针压 9 清针次数
//   10 卡盘X 11 卡盘Y 12 卡盘Z 13 卡盘θ 14 真空 15 控制状态 16 运行状态
//   17 LotID(文本) 18 WaferID(文本) 19 Recipe(文本)
// 字段缺失时对应控件显示 “--”，不影响其它字段。
// =============================================================================
class ProbePage : public QWidget {
    Q_OBJECT

public:
    explicit ProbePage(security::AuthService* auth, QWidget* parent = nullptr);

    void setDevice(service::DeviceService* service);

private:
    enum FieldIndex {
        FieldDieX = 0,
        FieldDieY,
        FieldChuckTemp,
        FieldContactR,
        FieldWaferNo,
        FieldTempSet,
        FieldCardUsage,
        FieldCardLife,
        FieldForce,
        FieldCleanCount,
        FieldChuckX,
        FieldChuckY,
        FieldChuckZ,
        FieldTheta,
        FieldVacuum,
        FieldControlState,
        FieldProcessState,
        FieldLotId,
        FieldWaferId,
        FieldRecipe,
    };

    void bindService(service::DeviceService* service);
    void onProbeEvent(int waferNo, int dieX, int dieY, bool pass);
    void onProbeStatus(const QVector<double>& numbers, const QStringList& texts);
    void onProbeAlarm(quint32 alid, bool set, const QString& text);
    void onOnlineResult(bool accepted, quint8 ack);
    void onCommandResult(const QString& cpName, bool accepted, const QString& detail);
    void onRecipeResult(const QString& ppid, bool accepted, quint8 ackc7);
    void onRecipeVerified(const QString& ppid, bool match, const QString& detail);
    void onTerminalMessage(const QString& text);
    void onTerminalSent(bool accepted);
    void updateControlButtons();
    void sendControlCommand(const QString& cpName, const QString& confirmText);
    void downloadRecipe();
    void sendTerminalMessage();
    void ensureWafer(int waferNo);
    void refreshSummary();
    void refreshOutput();
    void appendEvent(const QString& text);

    static QString controlStateText(double value);
    static QString processStateText(double value);

    QLabel* deviceLabel_ = nullptr;
    QLabel* stateLabel_ = nullptr;
    QLabel* gemStateLabel_ = nullptr;
    QLabel* processStateLabel_ = nullptr;
    QLabel* recipeLabel_ = nullptr;
    QLabel* lotLabel_ = nullptr;
    QLabel* waferIdLabel_ = nullptr;
    QLabel* alarmCountLabel_ = nullptr;

    QLabel* waferLabel_ = nullptr;
    QLabel* positionLabel_ = nullptr;

    QLabel* tempValue_ = nullptr;
    QLabel* resistanceValue_ = nullptr;
    QLabel* testedValue_ = nullptr;
    QLabel* passValue_ = nullptr;
    QLabel* failValue_ = nullptr;
    QLabel* yieldValue_ = nullptr;
    QLabel* uphValue_ = nullptr;
    QLabel* dieTimeValue_ = nullptr;
    QLabel* remainingValue_ = nullptr;
    QLabel* cardUsageValue_ = nullptr;
    QLabel* cardLifeValue_ = nullptr;
    QLabel* forceValue_ = nullptr;
    QLabel* cleanValue_ = nullptr;
    QLabel* motionValue_ = nullptr;
    QLabel* vacuumValue_ = nullptr;

    WaferMapView* map_ = nullptr;
    SparklineWidget* tempSpark_ = nullptr;
    QPlainTextEdit* eventLog_ = nullptr;
    QListWidget* alarmList_ = nullptr;
    QPushButton* onlineButton_ = nullptr;
    QPushButton* startButton_ = nullptr;
    QPushButton* resumeButton_ = nullptr;
    QPushButton* pauseButton_ = nullptr;
    QPushButton* stopButton_ = nullptr;
    QPushButton* abortButton_ = nullptr;
    QPushButton* recipeButton_ = nullptr;
    QPushButton* terminalButton_ = nullptr;

    security::AuthService* auth_ = nullptr;
    service::DeviceService* service_ = nullptr;
    QList<QMetaObject::Connection> connections_;
    int waferNo_ = -1;
    int lastDieX_ = -1;
    int lastDieY_ = -1;
    int activeAlarms_ = 0;
    QSet<quint32> activeAlarmIds_;
    QHash<quint32, qint64> alarmStartMs_;
    bool connected_ = false;
    int controlState_ = 0; // 1=Offline 2=Online-Local 3=Online-Remote

    qint64 lastDieMs_ = 0;
    double avgDieMs_ = 0.0; // 单点平均耗时（指数滑动平均）
};

} // namespace aegis::ui
