#pragma once // 头文件保护

#include "protocol/hsms.h"
#include "protocol/probe_contract.h"
#include "protocol/secs2.h"

#include <QByteArray>
#include <QList>
#include <QObject>
#include <QString>

class QTcpServer;
class QTcpSocket;
class QTimer;

namespace aegis::sim {

// =============================================================================
// SecsServer —— 半导体设备模拟端（SECS/GEM，HSMS-SS 被动模式）
//
// 用于没有真实设备时联调：
//   - 应答 Select / Linktest / Separate
//   - S1F1 → S1F2、S1F13 → S1F14、S1F3 → S1F4（按请求的 SVID 个数回模拟值）
//   - S2F33/S2F35/S2F37 配方与事件使能一律回 ACK
//   - 每 500ms 主动推 S6F11（CEID 1001），每 10 秒推一条 S5F1 报警
//
// 数值是 6 通道正弦波，单位按毫伏量级（约 ±1200），便于界面上看到波形。
// =============================================================================
class SecsServer : public QObject {
    Q_OBJECT

public:
    // 设备画像：Generic = 通用 6 通道仪表；Probe = 晶圆探针台（点位/温度/接触电阻）。
    enum class Profile { Generic, Probe };

    // 异常注入：用于验证上位机的失败/重连/报警路径；-1 表示不覆盖。
    struct Faults {
        int hcack = -1;         // 覆盖 S2F42 的 HCACK
        int ackc7 = -1;         // 覆盖 S7F4 的 ACKC7
        int dropAfterSec = 0;   // 连接建立后 N 秒主动断开一次
        int alarmBurst = 0;     // 通信建立后连发 N 条报警
        bool corruptRecipe = false; // 保存配方时追加脏字节，触发回读不一致
    };

    explicit SecsServer(QObject* parent = nullptr);
    void setProfile(Profile profile) { profile_ = profile; }
    void setFaults(const Faults& faults) { faults_ = faults; }
    // 通信建立后向 Host 推送一条终端消息（S10F1），用于验证设备消息展示。
    void setTerminalText(const QString& text) { terminalText_ = text; }

    bool listen(quint16 port);
    void stop();
    quint16 port() const;

private:
    struct Session {
        QTcpSocket* socket = nullptr;
        QByteArray buffer;
        bool selected = false;
        quint16 sessionId = 0;
    };

    void onNewConnection();
    void onReadyRead(Session* session);
    void onDisconnected(Session* session);
    Session* sessionForSocket(QTcpSocket* socket) const;
    void handleMessage(Session* session, const protocol::hsms::Message& message);
    void sendMessage(Session* session, const protocol::hsms::Message& message);
    void pushEvent(Session* session);
    void pushAlarm(Session* session);
    void pushInjectedAlarm(Session* session, int index);
    void onTick();

    static QByteArray encodeItem(const protocol::secs2::Item& item);
    QList<double> sampleValues(int count);
    quint32 nextSystem();

    QTcpServer* server_ = nullptr;
    QList<Session*> sessions_;
    QTimer* tickTimer_ = nullptr;
    quint32 systemCounter_ = 1000;
    double phase_ = 0.0;
    int tickCount_ = 0;
    bool alarmSet_ = false;

    // 探针台画像的状态
    Profile profile_ = Profile::Generic;
    int dieX_ = 0;          // 当前点位 X
    int dieY_ = 0;          // 当前点位 Y
    int waferIndex_ = 1;    // 晶圆序号
    double contactR_ = 20.0; // 接触电阻（mΩ）
    int cardUsage_ = 0;     // 探针卡累计使用次数
    int cleanCount_ = 0;    // 清针次数
    int controlState_ = aegis::protocol::probe::kOnlineRemote; // GEM 控制状态
    int processState_ = aegis::protocol::probe::kExecuting;    // 运行状态
    QString recipeName_ = QStringLiteral("PROBE-STD"); // 当前配方（S7F3 可更新）
    QByteArray recipeContent_ = "NAME=PROBE-STD\nDIES=10x10\nTEMP=25.0\n";

    Faults faults_;
    bool dropDone_ = false;
    bool burstDone_ = false;
    QString terminalText_;
    bool terminalDone_ = false;
};

} // namespace aegis::sim
