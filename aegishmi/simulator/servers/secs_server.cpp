#include "servers/secs_server.h"

#include "protocol/secs2.h"
#include "protocol/probe_contract.h"
#include "protocol/secs_messages.h"

#include <QDateTime>
#include <QPointer>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <cmath>

namespace aegis::sim {
using aegis::protocol::hsms::Message;
using aegis::protocol::hsms::SType;
using aegis::protocol::secs2::Item;
namespace secs = aegis::protocol::secs;
namespace probe = aegis::protocol::probe;

namespace {
constexpr quint16 kServerId = 0;      // 设备侧 SessionID（与上位机 deviceId 对应）
constexpr quint32 kEventCeid = 1001;  // 采集事件
constexpr quint32 kAlarmId = 2001;    // 报警 ID
constexpr int kChannelCount = 6;
const char* kMdln = "AEGIS-SECS-SIM";
const char* kSoftrev = "1.0.0";

// 探针台仿真参数
constexpr int kTicksPerDie = 2;     // 每 2 个 tick 走一个点位（500ms/tick → 1 秒/点）
constexpr int kTicksPerWafer = 100; // 每 100 个 tick 换一片
constexpr int kTickIntervalMs = 500;
constexpr int kAlarmBurstDelayMs = 600;
constexpr int kTerminalDelayMs = 800;
constexpr double kContactRAlarmThreshold = 30.0; // 接触电阻报警阈值（mΩ）
constexpr double kChuckMmPerDie = 5.0;           // 卡盘每点位移动距离（mm）
constexpr double kTempBaseC = 25.0;              // 温度基准
constexpr double kTempWaveC = 0.3;               // 温度波动幅值
constexpr double kTempSetC = 25.0;               // 温度设定值
constexpr double kForceGf = 120.0;               // 针压（gf）
constexpr double kThetaDeg = 0.05;               // 卡盘 θ（deg）
constexpr int kCardLifeTotal = 200000;           // 探针卡寿命（次）
constexpr int kVacuumOn = 1;                     // 真空已吸附
constexpr quint32 kProbeReportId = 2002;         // S6F11 的 RPTID
constexpr int kFailPatternPeriod = 7;            // 演示用失败点分布周期
constexpr double kWavePhaseStep = 0.05;          // 波形相位步进
constexpr double kContactRBase = 22.0;           // 接触电阻基准（mΩ）
constexpr double kContactRDrift = 9.0;           // 接触电阻漂移幅值
constexpr double kContactRDriftPhase = 0.35;     // 接触电阻漂移相位系数

// 报警 ALCD：bit7=1 发生，=0 清除
constexpr char kAlcdSet = static_cast<char>(0x80);
constexpr char kAlcdClear = static_cast<char>(0x00);
} // namespace

SecsServer::SecsServer(QObject* parent)
    : QObject(parent)
{
    server_ = new QTcpServer(this);
    connect(server_, &QTcpServer::newConnection, this, &SecsServer::onNewConnection);

    tickTimer_ = new QTimer(this);
    tickTimer_->setInterval(kTickIntervalMs);
    connect(tickTimer_, &QTimer::timeout, this, &SecsServer::onTick);
    tickTimer_->start();
}

bool SecsServer::listen(quint16 port)
{
    return server_->listen(QHostAddress::Any, port);
}

void SecsServer::stop()
{
    for (Session* session : sessions_) {
        if (session->socket != nullptr) {
            session->socket->abort();
            session->socket->deleteLater();
        }
        delete session;
    }
    sessions_.clear();
    server_->close();
}

quint16 SecsServer::port() const
{
    return server_->serverPort();
}

void SecsServer::onNewConnection()
{
    while (server_->hasPendingConnections()) {
        QTcpSocket* socket = server_->nextPendingConnection();
        auto* session = new Session;
        session->socket = socket;
        session->sessionId = kServerId;
        sessions_.append(session);

        connect(socket, &QTcpSocket::readyRead, this,
                [this, session] { onReadyRead(session); });
        connect(socket, &QTcpSocket::disconnected, this,
                [this, session] { onDisconnected(session); });

        qInfo("[SECS] 上位机已连接：%s:%d", qUtf8Printable(socket->peerAddress().toString()),
              socket->peerPort());

        // 异常注入：连接建立后 N 秒主动断开一次，用于验证上位机自动重连。
        if (faults_.dropAfterSec > 0 && !dropDone_) {
            dropDone_ = true;
            const int delayMs = faults_.dropAfterSec * 1000;
            QTimer::singleShot(delayMs, this, [this] {
                // 先取 socket 快照再 abort：abort 会同步触发 disconnected，
                // onDisconnected 会从 sessions_ 删除并销毁当前 Session。
                QList<QPointer<QTcpSocket>> sockets;
                for (Session* item : sessions_) {
                    if (item->socket != nullptr)
                        sockets.append(QPointer<QTcpSocket>(item->socket));
                }
                for (const QPointer<QTcpSocket>& socket : sockets) {
                    if (socket != nullptr) {
                        qInfo("[SECS] 故障注入：主动断开连接");
                        socket->abort();
                    }
                }
            });
        }
    }
}

void SecsServer::onReadyRead(Session* session)
{
    if (session == nullptr || session->socket == nullptr)
        return;

    session->buffer.append(session->socket->readAll());
    int offset = 0;
    for (;;) {
        Message message;
        QString error;
        const int before = offset;
        if (!protocol::hsms::decode(session->buffer, offset, message, &error)) {
            offset = before;
            if (!error.isEmpty() && !error.contains(QStringLiteral("不完整"))) {
                qWarning("[SECS] 报文解析失败：%s", qUtf8Printable(error));
                session->buffer.clear();
                offset = 0;
            }
            break;
        }
        handleMessage(session, message);
    }
    if (offset > 0)
        session->buffer.remove(0, offset);
}

void SecsServer::onDisconnected(Session* session)
{
    if (session == nullptr)
        return;
    qInfo("[SECS] 上位机断开");
    sessions_.removeOne(session);
    if (session->socket != nullptr) {
        session->socket->deleteLater();
        session->socket = nullptr;
    }
    delete session;
}

SecsServer::Session* SecsServer::sessionForSocket(QTcpSocket* socket) const
{
    if (socket == nullptr)
        return nullptr;
    for (Session* session : sessions_) {
        if (session->socket == socket)
            return session;
    }
    return nullptr;
}

quint32 SecsServer::nextSystem()
{
    return systemCounter_++;
}

QByteArray SecsServer::encodeItem(const Item& item)
{
    return protocol::secs2::encode(item);
}

QList<double> SecsServer::sampleValues(int count)
{
    QList<double> values;
    if (profile_ == Profile::Probe) {
        // 探针台：点位 X/Y、卡盘温度、接触电阻、晶圆序号
        values << dieX_ << dieY_ << (kTempBaseC + kTempWaveC * std::sin(phase_)) << contactR_
               << waferIndex_;
        while (values.size() > std::max(1, count))
            values.removeLast();
        return values;
    }

    const int channels = std::max(1, count);
    for (int i = 0; i < channels; ++i) {
        const double offset = i * 0.8;
        values.append(1000.0 * std::sin(phase_ + offset) + 40.0 * i);
    }
    return values;
}

void SecsServer::sendMessage(Session* session, const Message& message)
{
    if (session == nullptr || session->socket == nullptr)
        return;
    session->socket->write(protocol::hsms::encode(message));
}

void SecsServer::handleMessage(Session* session, const Message& message)
{
    if (message.isControl()) {
        switch (static_cast<SType>(message.sType)) {
        case SType::SelectReq: {
            session->selected = true;
            session->sessionId = message.sessionId;
            sendMessage(session, Message::control(message.sessionId, SType::SelectRsp,
                                                  message.systemBytes, QByteArray(1, '\0')));
            qInfo("[SECS] 收到 Select.req，已接受");
            return;
        }
        case SType::LinktestReq:
            sendMessage(session, Message::control(message.sessionId, SType::LinktestRsp,
                                                  message.systemBytes));
            return;
        case SType::DeselectReq:
            session->selected = false;
            sendMessage(session, Message::control(message.sessionId, SType::DeselectRsp,
                                                  message.systemBytes, QByteArray(1, '\0')));
            return;
        case SType::SeparateReq:
            session->selected = false;
            if (session->socket != nullptr)
                session->socket->disconnectFromHost();
            return;
        default:
            return;
        }
    }

    const quint8 stream = message.stream;
    const quint8 function = message.function;

    const auto reply = [&](quint8 replyFunction, const Item& body) {
        sendMessage(session, Message::data(message.sessionId, stream, replyFunction, false,
                                           message.systemBytes, encodeItem(body)));
    };

    switch (stream) {
    case secs::kStreamStatus:
        if (function == secs::kS1F17) { // Request ONLINE → S1F18（ONLACK=0 接受）
            controlState_ = probe::kOnlineRemote;
            processState_ = probe::kExecuting;
            reply(secs::kS1F18, Item::binary(QByteArray(1, '\0')));
            qInfo("[SECS] 收到 S1F17，已进入 Online-Remote");
            return;
        }
        if (function == secs::kS1F1) {
            reply(secs::kS1F2, Item::list({Item::ascii(QString::fromLatin1(kMdln)),
                                           Item::ascii(QString::fromLatin1(kSoftrev))}));
            return;
        }
        if (function == secs::kS1F13) {
            reply(secs::kS1F14,
                  Item::list({Item::binary(QByteArray(1, '\0')),
                              Item::list({Item::ascii(QString::fromLatin1(kMdln)),
                                          Item::ascii(QString::fromLatin1(kSoftrev))})}));
            // 异常注入：通信建立后连发 N 条报警，用于验证去重/计数/持续时长。
            if (faults_.alarmBurst > 0 && !burstDone_) {
                burstDone_ = true;
                const int count = faults_.alarmBurst;
                const QPointer<QTcpSocket> guard(session->socket);
                QTimer::singleShot(kAlarmBurstDelayMs, session->socket, [this, guard, count] {
                    Session* current = sessionForSocket(guard.data());
                    if (current == nullptr)
                        return;
                    for (int i = 0; i < count; ++i)
                        pushInjectedAlarm(current, i + 1);
                });
            }
            // 可选：通信建立后向 Host 推送一条终端消息（设备 → 上位机，S10F1）。
            if (!terminalText_.isEmpty() && !terminalDone_) {
                terminalDone_ = true;
                const QString text = terminalText_;
                const QPointer<QTcpSocket> guard(session->socket);
                QTimer::singleShot(kTerminalDelayMs, session->socket, [this, guard, text] {
                    Session* current = sessionForSocket(guard.data());
                    if (current == nullptr)
                        return;
                    const Item body =
                        Item::list({Item::ascii(QStringLiteral("0")), Item::ascii(text)});
                    sendMessage(current, Message::data(current->sessionId,
                                                       secs::kStreamTerminal, secs::kS10F1, true,
                                                       nextSystem(), encodeItem(body)));
                    qInfo("[SECS] 推送终端消息 S10F1：%s", qUtf8Printable(text));
                });
            }
            return;
        }
        if (function == secs::kS1F3) {
            Item request;
            int offset = 0;
            int count = kChannelCount;
            if (protocol::secs2::decode(message.body, offset, request) && request.isList()
                && !request.children.isEmpty()) {
                count = request.children.size();
            }

            QVector<Item> values;
            if (profile_ == Profile::Probe) {
                // 顺序与 docs/05 第 10.6 节的 SVID 表一致：
                // 0..16 数值，17..19 文本（Lot/Wafer/Recipe）。
                const QVector<Item> all{
                    Item::f4(dieX_),
                    Item::f4(dieY_),
                    Item::f4(kTempBaseC + kTempWaveC * std::sin(phase_)),
                    Item::f4(contactR_),
                    Item::f4(waferIndex_),
                    Item::f4(kTempSetC),           // 温度设定
                    Item::f4(cardUsage_),          // 探针卡使用次数
                    Item::f4(kCardLifeTotal),      // 探针卡寿命（次）
                    Item::f4(kForceGf),            // 针压 gf
                    Item::f4(cleanCount_),         // 清针次数
                    Item::f4(dieX_ * kChuckMmPerDie), // 卡盘 X（mm）
                    Item::f4(dieY_ * kChuckMmPerDie), // 卡盘 Y（mm）
                    Item::f4(0.0),                 // 卡盘 Z
                    Item::f4(kThetaDeg),           // 卡盘 θ
                    Item::f4(kVacuumOn),           // 真空吸附
                    Item::f4(controlState_), // GEM 控制状态
                    Item::f4(processState_), // 运行状态
                    Item::ascii(QStringLiteral("LOT-20261210")),
                    Item::ascii(QStringLiteral("W-%1").arg(waferIndex_, 4, 10, QLatin1Char('0'))),
                    Item::ascii(recipeName_),
                };
                for (int i = 0; i < std::min<int>(count, static_cast<int>(all.size())); ++i)
                    values.append(all.at(i));
            }
            else {
                for (double value : sampleValues(count))
                    values.append(Item::f4(value));
            }
            reply(secs::kS1F4, Item::list(values));
            return;
        }
        break;
    case secs::kStreamControl:
        // 远程命令 S2F41 → S2F42（HCACK：0 接受，1 不支持，2 当前状态不允许，4 参数无效）
        if (function == secs::kS2F41) {
            Item request;
            int offset = 0;
            QString cpName;
            if (protocol::secs2::decode(message.body, offset, request) && request.isList()
                && !request.children.isEmpty()) {
                cpName = request.children.first().text().trimmed().toUpper();
            }

            // CPVAL：L,n { L,2 { A CPNAME, A CPVALUE } }
            quint8 paramHcack = secs::kHcackOk;
            QStringList paramTrace;
            const QStringList allowed = {QStringLiteral("LOTID"), QStringLiteral("WAFERID"),
                                         QStringLiteral("PPID"), QStringLiteral("SLOT"),
                                         QStringLiteral("REASON")};
            if (request.children.size() >= 2 && request.children.at(1).isList()) {
                for (const Item& cp : request.children.at(1).children) {
                    if (!cp.isList() || cp.children.size() < 2) {
                        paramHcack = secs::kHcackInvalidParameter;
                        continue;
                    }
                    const QString key = cp.children.at(0).text().trimmed().toUpper();
                    const QString value = cp.children.at(1).text();
                    paramTrace.append(QStringLiteral("%1=%2").arg(key, value));
                    if (!allowed.contains(key)) {
                        paramHcack = secs::kHcackInvalidParameter;
                        continue;
                    }
                    // START/RESUME 若指定 PPID，必须与设备当前配方一致。
                    if (key == QLatin1String("PPID") && !value.isEmpty()
                        && value != recipeName_) {
                        paramHcack = secs::kHcackInvalidParameter;
                    }
                }
            }

            int nextState = processState_;
            quint8 hcack = secs::kHcackOk;
            if (cpName == QLatin1String("STOP")) {
                nextState = probe::kIdle;
            }
            else if (cpName == QLatin1String("PAUSE")) {
                nextState = probe::kPaused;
            }
            else if (cpName == QLatin1String("ABORT")) {
                nextState = probe::kIdle;
            }
            else if (cpName == QLatin1String("START") || cpName == QLatin1String("RESUME")) {
                if (controlState_ == probe::kOnlineRemote)
                    nextState = probe::kExecuting;
                else
                    hcack = secs::kHcackInvalidParameter;
            }
            else {
                hcack = secs::kHcackUnsupported;
            }
            if (hcack == secs::kHcackOk && paramHcack != secs::kHcackOk)
                hcack = paramHcack;
            if (faults_.hcack >= 0) {
                hcack = static_cast<quint8>(faults_.hcack);
                qInfo("[SECS] 故障注入：覆盖 HCACK=%d", faults_.hcack);
            }
            if (hcack == secs::kHcackOk)
                processState_ = nextState;

            reply(secs::kS2F42, Item::list({Item::binary(QByteArray(1, static_cast<char>(hcack))),
                                             Item::list()}));
            qInfo("[SECS] 远程命令 %s%s → HCACK=%d，运行状态=%d",
                  qUtf8Printable(cpName),
                  paramTrace.isEmpty()
                      ? ""
                      : qUtf8Printable(QStringLiteral("（%1）").arg(paramTrace.join(QStringLiteral(", ")))),
                  hcack, processState_);
            return;
        }
        // 配方/事件使能类请求：统一回 ACK（状态 0 = 接受）。
        if (function == secs::kS2F33) {
            reply(secs::kS2F34, Item::list({Item::binary(QByteArray(1, '\0'))}));
            return;
        }
        if (function == secs::kS2F35) {
            reply(secs::kS2F36, Item::list({Item::binary(QByteArray(1, '\0'))}));
            return;
        }
        if (function == secs::kS2F37) {
            reply(secs::kS2F38, Item::list({Item::binary(QByteArray(1, '\0'))}));
            return;
        }
        break;
    case secs::kStreamAlarm:
        if (function == secs::kS5F2) // 上位机对报警的确认
            return;
        break;
    case secs::kStreamRecipe:
        // 配方：S7F3 下发（PPID + 内容），S7F5 读取
        if (function == secs::kS7F3) {
            Item request;
            int offset = 0;
            if (protocol::secs2::decode(message.body, offset, request) && request.isList()) {
                if (!request.children.isEmpty())
                    recipeName_ = request.children.first().text();
                if (request.children.size() >= 2)
                    recipeContent_ = request.children.at(1).bytes;
            }
            if (faults_.corruptRecipe) {
                recipeContent_.append("\nCORRUPTED");
                qInfo("[SECS] 故障注入：配方内容追加脏字节");
            }
            const quint8 ackc7 = faults_.ackc7 >= 0
                                     ? static_cast<quint8>(faults_.ackc7)
                                     : secs::kAckc7Ok;
            if (faults_.ackc7 >= 0)
                qInfo("[SECS] 故障注入：覆盖 ACKC7=%d", faults_.ackc7);
            reply(secs::kS7F4, Item::binary(QByteArray(1, static_cast<char>(ackc7))));
            qInfo("[SECS] 收到配方下发 S7F3：%s（%d 字节）", qUtf8Printable(recipeName_),
                  recipeContent_.size());
            return;
        }
        if (function == secs::kS7F5) {
            reply(secs::kS7F6,
                  Item::list({Item::ascii(recipeName_), Item::binary(recipeContent_)}));
            return;
        }
        break;
    case secs::kStreamTerminal:
        // 上位机终端消息 S10F3 → S10F4；本模拟器同时支持 S10F1 主动推送。
        if (function == secs::kS10F3) {
            Item request;
            int offset = 0;
            QString text;
            if (protocol::secs2::decode(message.body, offset, request) && request.isList()) {
                for (const Item& child : request.children) {
                    if (child.format == protocol::secs2::Format::Ascii)
                        text = child.text();
                }
            }
            reply(secs::kS10F4, Item::list({Item::binary(QByteArray(1, '\0'))}));
            qInfo("[SECS] 收到终端消息 S10F3：%s", qUtf8Printable(text));
            return;
        }
        if (function == secs::kS10F2) // 对 S10F1 的应答
            return;
        break;
    default:
        break;
    }

    if (message.wBit) {
        reply(static_cast<quint8>(function + 1), Item::list());
    }
}

void SecsServer::pushEvent(Session* session)
{
    if (profile_ == Profile::Probe) {
        // 单点完成 / 整片完成（每 kTicksPerWafer 个 tick 一片）
        const quint32 ceid = (tickCount_ % kTicksPerWafer == 0) ? probe::kCeidWaferDone
                                                                : probe::kCeidDieDone;
        QVector<Item> values;
        for (double value : sampleValues(5))
            values.append(Item::f4(value));
        // 判定：接触电阻过大或每第 kFailPatternPeriod 个点位记为失败，便于界面看到红色格子。
        const bool pass = ceid == probe::kCeidWaferDone
                          || (contactR_ < kContactRAlarmThreshold
                              && ((dieX_ + dieY_) % kFailPatternPeriod != 0));
        const Item body = Item::list({Item::u4(ceid), Item::u4(kProbeReportId),
                                      Item::list(values), Item::list({Item::boolean(pass)})});
        sendMessage(session, Message::data(session->sessionId, secs::kStreamEvent, secs::kS6F11, false, nextSystem(),
                                           encodeItem(body)));
        return;
    }

    QVector<Item> values;
    for (double value : sampleValues(kChannelCount))
        values.append(Item::f4(value));

    const Item body = Item::list({Item::u4(kEventCeid), Item::u4(1001),
                                  Item::list(values)});
    sendMessage(session, Message::data(session->sessionId, secs::kStreamEvent, secs::kS6F11, false, nextSystem(),
                                       encodeItem(body)));
}

void SecsServer::pushAlarm(Session* session)
{
    if (profile_ == Profile::Probe) {
        // 接触电阻超过 30mΩ 视为探针接触不良
        const bool high = contactR_ > kContactRAlarmThreshold;
        const int alcd = high ? kAlcdSet : kAlcdClear;
        const Item body = Item::list(
            {Item::binary(QByteArray(1, static_cast<char>(alcd))),
             Item::u4(probe::kAlidContactR),
             Item::ascii(high ? QStringLiteral("Probe contact resistance high")
                              : QStringLiteral("Probe contact resistance normal"))});
        sendMessage(session, Message::data(session->sessionId, secs::kStreamAlarm, secs::kS5F1, true, nextSystem(),
                                           encodeItem(body)));
        return;
    }

    alarmSet_ = !alarmSet_;
    QByteArray alcd(1, alarmSet_ ? kAlcdSet : kAlcdClear);
    const Item body = Item::list(
        {Item::binary(alcd), Item::u4(kAlarmId),
         Item::ascii(alarmSet_ ? QStringLiteral("Chamber temperature high")
                               : QStringLiteral("Chamber temperature back to normal"))});
    sendMessage(session, Message::data(session->sessionId, secs::kStreamAlarm, secs::kS5F1, true, nextSystem(),
                                       encodeItem(body)));
}

void SecsServer::pushInjectedAlarm(Session* session, int index)
{
    if (session == nullptr || session->socket == nullptr)
        return;
    const Item body = Item::list(
        {Item::binary(QByteArray(1, kAlcdSet)),
         Item::u4(probe::kAlidInjectedBase + static_cast<quint32>(index)),
         Item::ascii(QStringLiteral("Injected alarm %1").arg(index))});
    sendMessage(session, Message::data(session->sessionId, secs::kStreamAlarm, secs::kS5F1, true, nextSystem(),
                                       encodeItem(body)));
    qInfo("[SECS] 故障注入：报警 %d", static_cast<int>(probe::kAlidInjectedBase) + index);
}

void SecsServer::onTick()
{
    phase_ += kWavePhaseStep;
    ++tickCount_;

    if (profile_ == Profile::Probe) {
        // 每 2 个 tick（1 秒）走一个点位；10×10 点位后换下一片。
        // 只有运行状态为 Executing 时才推进，STOP/PAUSE 后停住。
        if (tickCount_ % kTicksPerDie == 0 && processState_ == probe::kExecuting) {
            if (dieX_ >= probe::kGridColumns - 1) {
                dieX_ = 0;
                if (++dieY_ >= probe::kGridRows) {
                    dieY_ = 0;
                    ++waferIndex_;
                }
            }
            else {
                ++dieX_;
            }
            ++cardUsage_;
            if (cardUsage_ % 50 == 0)
                ++cleanCount_;
        }
        contactR_ = kContactRBase + kContactRDrift * std::fabs(std::sin(phase_ * kContactRDriftPhase));
    }

    for (Session* session : sessions_) {
        if (session == nullptr || !session->selected)
            continue;
        pushEvent(session);
        if (tickCount_ % 20 == 0) // 约 10 秒一次报警
            pushAlarm(session);
    }
}

} // namespace aegis::sim
