#pragma once // 头文件保护

#include "protocol/hsms.h"
#include "protocol/secs2.h"

#include <QByteArray>
#include <QJsonObject>
#include <QObject>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVector>

#include <cstdint>

class QTcpSocket;
class QTimer;

namespace aegis::infra {

// =============================================================================
// SecsClient —— SECS/GEM（HSMS-SS，主动模式）客户端
//
// 适用场景：半导体设备（E5 SECS-II / E30 GEM / E37 HSMS）数据采集。
// 连接流程：TCP → Select.req/rsp → S1F13（建立通信）→ 周期 S1F3 采集
//          → 接收 S6F11 事件与 S5F1 报警。
//
// 线程模型：与其它客户端一致，对象 moveToThread 到通信线程后使用；
//          数值通过 valuesUpdated 交给 IngestWorker 入库。
//
// 配置项（DeviceSpec.options）：
//   deviceId     会话 ID（默认 0）
//   mdln/softrev 设备型号与软件版本（默认 AEGIS-SECS / 1.0.0）
//   svids        状态变量 ID 数组，S1F3 轮询（为空则不轮询）
//   pollMs       轮询周期（默认 1000ms）
//   ceids        需要启用的事件 ID，连接后发 S2F37 使能
//   linktestSec  链路测试周期（默认 10 秒，0 表示关闭）
//   timeoutSec   无入站数据判定超时（默认 30 秒）
// =============================================================================
class SecsClient : public QObject {
    Q_OBJECT

public:
    explicit SecsClient(QObject* parent = nullptr);
    ~SecsClient() override;

public slots:
    void open(const QString& host, quint16 port, const QJsonObject& options);
    void close();

    // 请求 ONLINE（S1F17/S1F18）：进入 Online-Remote 后才允许远程命令。
    void requestOnline();
    // 远程命令（S2F41/S2F42）：cpName 大写；params 为 CPVAL 参数对
    // （如 LOTID / WAFERID / PPID），等待 HCACK，超时 5 秒。
    void sendRemoteCommand(const QString& cpName,
                           const QVector<QPair<QString, QString>>& params = {});
    // 配方下发（S7F3/S7F4）：PPID + 配方内容，等待 ACKC7，超时 5 秒；
    // 接受后自动 S7F5/S7F6 回读并逐字节比对，结果通过 recipeVerified 通知。
    void sendRecipe(const QString& ppid, const QByteArray& content);
    // 终端消息（S10F3/S10F4）：向设备屏幕推送一行文本，等待 ACK。
    void sendTerminalMessage(const QString& text);

signals:
    void opened();
    void closed();
    void failed(const QString& reason);
    // 一次采集结果（按 svids / 事件里的顺序），时标为主机接收时刻。
    void valuesUpdated(const QVector<double>& values, qint64 deviceMs);
    // S1F3 原始应答：numbers 为按顺序的数值项，texts 与应答项一一对应
    // （非文本项为空串）。用于展示 Lot/Wafer/Recipe 等字符串状态变量。
    void statusValues(const QVector<double>& numbers, const QStringList& texts);
    // 设备报警：S5F1，set=true 表示报警发生，false 表示清除。
    void alarmRaised(quint32 alid, bool set, const QString& text);
    // 通用 S6F11 事件：values/texts 为数据项解析结果；
    // hasPassFlag=true 时 pass 表示报文中附带的判定（BOOLEAN）。
    // 具体 CEID 的业务含义由上层（DeviceService）解释，客户端不绑定设备类型。
    void eventReport(quint32 ceid, const QVector<double>& values, const QStringList& texts,
                     bool hasPassFlag, bool pass);
    // S1F18：ONLINE 请求结果（ack=0 表示接受）。
    void onlineRequestFinished(bool accepted, quint8 ack);
    // S2F42：远程命令结果（hcack=0 表示接受）。
    void remoteCommandFinished(const QString& cpName, bool accepted, quint8 hcack,
                               const QString& detail);
    // S7F4：配方下发结果（ackc7=0 表示接受）。
    void recipeSendFinished(const QString& ppid, bool accepted, quint8 ackc7);
    // S7F6：配方回读校验结果（match=false 时 detail 说明差异）。
    void recipeVerified(const QString& ppid, bool match, const QString& detail);
    // 设备终端消息（S10F1/S10F3）与上位机消息下发结果（S10F4）。
    void terminalMessage(const QString& text);
    void terminalMessageSent(bool accepted);
    void logMessage(const QString& text);

private slots:
    void onConnected();
    void onReadyRead();
    void onDisconnected();
    void onTick();

private:
    enum class State { Idle, Connecting, Selecting, Selected };

    static constexpr quint32 kSelectTimeoutMs = 5000;

    quint32 nextSystem();
    void sendControl(protocol::hsms::SType type, quint32 systemBytes,
                     const QByteArray& body = QByteArray());
    void sendData(quint8 stream, quint8 function, bool wBit,
                  const protocol::secs2::Item& body, quint32 systemBytes = 0);
    void sendReply(quint8 stream, quint8 function, quint32 systemBytes,
                   const protocol::secs2::Item& body);
    void handleControl(const protocol::hsms::Message& message);
    void handleData(const protocol::hsms::Message& message);
    void handleStatusReply(const protocol::hsms::Message& message);
    void handleEvent(const protocol::hsms::Message& message);
    void handleAlarm(const protocol::hsms::Message& message);
    void handleOnlineReply(const protocol::hsms::Message& message);
    void handleCommandReply(const protocol::hsms::Message& message);
    void handleRecipeReply(const protocol::hsms::Message& message);
    void handleRecipeData(const protocol::hsms::Message& message);
    void handleTerminal(const protocol::hsms::Message& message);
    void handleTerminalAck(const protocol::hsms::Message& message);
    void requestStatus();
    void fail(const QString& reason);
    void resetState();

    static QVector<double> numbers(const protocol::secs2::Item& item);

    QTcpSocket* socket_ = nullptr;
    QTimer* tickTimer_ = nullptr;
    QTimer* pollTimer_ = nullptr;
    QTimer* selectTimer_ = nullptr;

    QByteArray buffer_;
    State state_ = State::Idle;
    quint32 systemCounter_ = 1;

    QString host_;
    quint16 port_ = 5000;
    quint16 deviceId_ = 0;
    QString mdln_;
    QString softrev_;
    QVector<quint32> svids_;
    QVector<quint32> ceids_;
    int pollMs_ = 1000;
    int linktestSec_ = 10;
    int timeoutSec_ = 30;
    bool autoOnline_ = true;     // 通信建立（S1F14）后自动请求 ONLINE
    bool onlineRequested_ = false; // 本次会话是否已发过 S1F17

    qint64 lastRxMs_ = 0;
    qint64 lastLinktestMs_ = 0;
    quint32 pendingStatusSystem_ = 0;
    quint32 pendingOnlineSystem_ = 0;
    qint64 onlineDeadlineMs_ = 0;
    quint32 pendingCommandSystem_ = 0;
    QString pendingCommandName_;
    qint64 commandDeadlineMs_ = 0;
    quint32 pendingRecipeSystem_ = 0;
    QString pendingRecipeName_;
    QByteArray pendingRecipeContent_;
    qint64 recipeDeadlineMs_ = 0;
    quint32 pendingReadSystem_ = 0;
    QString pendingReadName_;
    QByteArray pendingReadExpected_;
    qint64 readDeadlineMs_ = 0;
    quint32 pendingTerminalSystem_ = 0;
    qint64 terminalDeadlineMs_ = 0;
};

} // namespace aegis::infra
