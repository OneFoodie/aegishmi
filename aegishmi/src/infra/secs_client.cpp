#include "infra/secs_client.h"

#include "protocol/secs_messages.h"

#include <QDateTime>
#include <QJsonArray>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>

namespace aegis::infra {
using aegis::protocol::hsms::Message;
using aegis::protocol::hsms::SType;
using aegis::protocol::secs2::Format;
using aegis::protocol::secs2::Item;
namespace secs = aegis::protocol::secs;

namespace {
// 应答等待超时与 ACK 哨兵值
constexpr int kReplyTimeoutMs = 5000;
constexpr quint8 kAckNotConnected = 0xFF; // 链路未建立
constexpr quint8 kAckTimeout = 0xFE;      // 等待应答超时

// 连接/轮询默认值与边界
constexpr int kTickIntervalMs = 1000;
constexpr qint64 kConnectTimeoutMs = 10000;
constexpr int kDefaultPollMs = 1000;
constexpr int kMinPollMs = 100;
constexpr int kMaxPollMs = 60000;
constexpr int kDefaultLinktestSec = 10;
constexpr int kMinLinktestSec = 0;
constexpr int kMaxLinktestSec = 600;
constexpr int kDefaultTimeoutSec = 30;
constexpr int kMinTimeoutSec = 5;
constexpr int kMaxTimeoutSec = 600;
constexpr quint32 kSyntheticSvidStep = 100; // 设备查询 S1F3 时的模拟值步长

// S6F11 报文结构下标：CEID、RPTID、数据项、可选判定项
constexpr int kEventCeidIndex = 0;
constexpr int kEventDataIndex = 2;
constexpr int kEventPassIndex = 3;
constexpr int kEventMinItems = 3;
// 单值 ACK / S7F6 / S5F1 的字段下标
constexpr int kAckCodeIndex = 0;
constexpr int kRecipeNameIndex = 0;
constexpr int kRecipeBodyIndex = 1;
constexpr int kAlarmAlcdIndex = 0;
constexpr int kAlarmAlidIndex = 1;
constexpr int kAlarmTextIndex = 2;
// S10 终端消息：L,2 { A TID, A TEXT }
constexpr int kTerminalTidIndex = 0;
constexpr int kTerminalTextIndex = 1;
} // namespace

SecsClient::SecsClient(QObject* parent)
    : QObject(parent)
{
    socket_ = new QTcpSocket(this);

    tickTimer_ = new QTimer(this);
    tickTimer_->setInterval(kTickIntervalMs);
    connect(tickTimer_, &QTimer::timeout, this, &SecsClient::onTick);

    pollTimer_ = new QTimer(this);
    connect(pollTimer_, &QTimer::timeout, this, &SecsClient::requestStatus);

    selectTimer_ = new QTimer(this);
    selectTimer_->setSingleShot(true);
    connect(selectTimer_, &QTimer::timeout, this, [this] {
        if (state_ == State::Selecting)
            fail(QStringLiteral("HSMS Select 超时"));
    });

    connect(socket_, &QTcpSocket::connected, this, &SecsClient::onConnected);
    connect(socket_, &QTcpSocket::readyRead, this, &SecsClient::onReadyRead);
    connect(socket_, &QTcpSocket::disconnected, this, &SecsClient::onDisconnected);
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    connect(socket_, &QAbstractSocket::errorOccurred, this,
            [this](QAbstractSocket::SocketError) {
                fail(QStringLiteral("TCP 错误：") + socket_->errorString());
            });
#else
    connect(socket_, QOverload<QAbstractSocket::SocketError>::of(&QAbstractSocket::error),
            this, [this](QAbstractSocket::SocketError) {
                fail(QStringLiteral("TCP 错误：") + socket_->errorString());
            });
#endif
}

SecsClient::~SecsClient()
{
    if (socket_ != nullptr) {
        socket_->abort();
        delete socket_;
        socket_ = nullptr;
    }
}

void SecsClient::open(const QString& host, quint16 port, const QJsonObject& options)
{
    resetState();
    if (socket_->state() != QAbstractSocket::UnconnectedState)
        socket_->abort();
    host_ = host;
    port_ = port;
    deviceId_ = static_cast<quint16>(options.value(QStringLiteral("deviceId")).toInt(0));
    mdln_ = options.value(QStringLiteral("mdln")).toString(QStringLiteral("AEGIS-SECS"));
    softrev_ = options.value(QStringLiteral("softrev")).toString(QStringLiteral("1.0.0"));

    svids_.clear();
    for (const QJsonValue& value : options.value(QStringLiteral("svids")).toArray())
        svids_.append(static_cast<quint32>(value.toInt()));

    ceids_.clear();
    for (const QJsonValue& value : options.value(QStringLiteral("ceids")).toArray())
        ceids_.append(static_cast<quint32>(value.toInt()));

    pollMs_ = std::clamp(options.value(QStringLiteral("pollMs")).toInt(kDefaultPollMs),
                         kMinPollMs, kMaxPollMs);
    linktestSec_ = std::clamp(options.value(QStringLiteral("linktestSec")).toInt(kDefaultLinktestSec),
                              kMinLinktestSec, kMaxLinktestSec);
    timeoutSec_ = std::clamp(options.value(QStringLiteral("timeoutSec")).toInt(kDefaultTimeoutSec),
                             kMinTimeoutSec, kMaxTimeoutSec);
    autoOnline_ = options.value(QStringLiteral("autoOnline")).toBool(true);

    state_ = State::Connecting;
    lastRxMs_ = QDateTime::currentMSecsSinceEpoch();
    tickTimer_->start();
    emit logMessage(QStringLiteral("HSMS 连接 %1:%2（设备 ID %3）")
                        .arg(host_)
                        .arg(port_)
                        .arg(deviceId_));
    socket_->connectToHost(host_, port_);
}

void SecsClient::close()
{
    if (state_ == State::Selected)
        sendControl(SType::SeparateReq, nextSystem());
    resetState();
    socket_->abort();
}

void SecsClient::resetState()
{
    state_ = State::Idle;
    buffer_.clear();
    pendingStatusSystem_ = 0;
    pendingOnlineSystem_ = 0;
    onlineDeadlineMs_ = 0;
    pendingCommandSystem_ = 0;
    pendingCommandName_.clear();
    commandDeadlineMs_ = 0;
    pendingRecipeSystem_ = 0;
    pendingRecipeName_.clear();
    pendingRecipeContent_.clear();
    recipeDeadlineMs_ = 0;
    pendingReadSystem_ = 0;
    pendingReadName_.clear();
    pendingReadExpected_.clear();
    readDeadlineMs_ = 0;
    pendingTerminalSystem_ = 0;
    terminalDeadlineMs_ = 0;
    onlineRequested_ = false;
    tickTimer_->stop();
    pollTimer_->stop();
    selectTimer_->stop();
}

quint32 SecsClient::nextSystem()
{
    const quint32 value = systemCounter_++;
    if (systemCounter_ == 0)
        systemCounter_ = 1;
    return value;
}

void SecsClient::onConnected()
{
    state_ = State::Selecting;
    lastRxMs_ = QDateTime::currentMSecsSinceEpoch();
    sendControl(SType::SelectReq, nextSystem());
    selectTimer_->start(static_cast<int>(kSelectTimeoutMs));
}

void SecsClient::onDisconnected()
{
    resetState();
    emit closed();
}

void SecsClient::onReadyRead()
{
    buffer_.append(socket_->readAll());
    int offset = 0;
    for (;;) {
        Message message;
        QString error;
        const int before = offset;
        if (!protocol::hsms::decode(buffer_, offset, message, &error)) {
            offset = before;
            if (!error.isEmpty() && !error.contains(QStringLiteral("不完整"))) {
                emit logMessage(QStringLiteral("HSMS 解析失败：") + error);
                buffer_.clear();
                offset = 0;
            }
            break;
        }
        lastRxMs_ = QDateTime::currentMSecsSinceEpoch();
        if (message.isControl())
            handleControl(message);
        else
            handleData(message);
    }
    if (offset > 0)
        buffer_.remove(0, offset);
}

void SecsClient::onTick()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();

    if (state_ == State::Connecting && now - lastRxMs_ > kConnectTimeoutMs) {
        fail(QStringLiteral("TCP 连接超时"));
        return;
    }
    if (state_ != State::Selected)
        return;

    if (timeoutSec_ > 0 && now - lastRxMs_ > static_cast<qint64>(timeoutSec_) * 1000) {
        fail(QStringLiteral("HSMS 链路 %1 秒无数据（心跳超时）").arg(timeoutSec_));
        return;
    }
    if (linktestSec_ > 0 && now - lastLinktestMs_ > static_cast<qint64>(linktestSec_) * 1000) {
        lastLinktestMs_ = now;
        sendControl(SType::LinktestReq, nextSystem());
    }

    // ONLINE 请求超时：避免 pendingOnlineSystem_ 永久挂起。
    if (pendingOnlineSystem_ != 0 && onlineDeadlineMs_ > 0 && now > onlineDeadlineMs_) {
        pendingOnlineSystem_ = 0;
        onlineDeadlineMs_ = 0;
        onlineRequested_ = false;
        emit onlineRequestFinished(false, kAckTimeout);
    }

    // 远程命令应答超时：明确失败，避免界面一直等待。
    if (pendingCommandSystem_ != 0 && commandDeadlineMs_ > 0 && now > commandDeadlineMs_) {        const QString name = pendingCommandName_;
        pendingCommandSystem_ = 0;
        pendingCommandName_.clear();
        commandDeadlineMs_ = 0;
        emit remoteCommandFinished(name, false, kAckTimeout, QStringLiteral("等待应答超时"));
    }

    // 配方下发应答超时
    if (pendingRecipeSystem_ != 0 && recipeDeadlineMs_ > 0 && now > recipeDeadlineMs_) {
        const QString name = pendingRecipeName_;
        pendingRecipeSystem_ = 0;
        pendingRecipeName_.clear();
        pendingRecipeContent_.clear();
        recipeDeadlineMs_ = 0;
        emit recipeSendFinished(name, false, kAckTimeout);
    }

    // 配方回读（S7F5）应答超时
    if (pendingReadSystem_ != 0 && readDeadlineMs_ > 0 && now > readDeadlineMs_) {
        const QString name = pendingReadName_;
        pendingReadSystem_ = 0;
        pendingReadName_.clear();
        pendingReadExpected_.clear();
        readDeadlineMs_ = 0;
        emit recipeVerified(name, false, QStringLiteral("回读超时"));
    }

    // 终端消息（S10F3）应答超时
    if (pendingTerminalSystem_ != 0 && terminalDeadlineMs_ > 0 && now > terminalDeadlineMs_) {
        pendingTerminalSystem_ = 0;
        terminalDeadlineMs_ = 0;
        emit terminalMessageSent(false);
    }
}

void SecsClient::sendControl(SType type, quint32 systemBytes, const QByteArray& body)
{
    const Message message = Message::control(deviceId_, type, systemBytes, body);
    socket_->write(protocol::hsms::encode(message));
}

void SecsClient::sendData(quint8 stream, quint8 function, bool wBit, const Item& body,
                          quint32 systemBytes)
{
    const quint32 system = systemBytes == 0 ? nextSystem() : systemBytes;
    const Message message = Message::data(deviceId_, stream, function, wBit, system,
                                          protocol::secs2::encode(body));
    socket_->write(protocol::hsms::encode(message));
}

void SecsClient::sendReply(quint8 stream, quint8 function, quint32 systemBytes,
                           const Item& body)
{
    sendData(stream, function, false, body, systemBytes);
}

void SecsClient::requestOnline()
{
    if (state_ != State::Selected) {
        emit onlineRequestFinished(false, kAckNotConnected);
        return;
    }
    onlineRequested_ = true;
    pendingOnlineSystem_ = nextSystem();
    onlineDeadlineMs_ = QDateTime::currentMSecsSinceEpoch() + kReplyTimeoutMs;
    sendData(secs::kStreamStatus, secs::kS1F17, true, Item::list(), pendingOnlineSystem_);
    emit logMessage(QStringLiteral("请求设备进入 ONLINE（S1F17）"));
}

void SecsClient::sendRemoteCommand(const QString& cpName,
                                   const QVector<QPair<QString, QString>>& params)
{
    if (state_ != State::Selected) {
        emit remoteCommandFinished(cpName, false, kAckNotConnected, QStringLiteral("HSMS 未选中"));
        return;
    }
    pendingCommandSystem_ = nextSystem();
    pendingCommandName_ = cpName;
    commandDeadlineMs_ = QDateTime::currentMSecsSinceEpoch() + kReplyTimeoutMs;

    // S2F41 = L,2 { A CPNAME, L,n { L,2 { A CPNAME, A CPVALUE } } }
    QVector<Item> cpvals;
    QStringList trace;
    for (const auto& param : params) {
        const QString key = param.first.trimmed().toUpper();
        if (key.isEmpty())
            continue;
        cpvals.append(Item::list({Item::ascii(key), Item::ascii(param.second)}));
        trace.append(QStringLiteral("%1=%2").arg(key, param.second));
    }
    const Item body = Item::list({Item::ascii(cpName), Item::list(cpvals)});
    sendData(secs::kStreamControl, secs::kS2F41, true, body, pendingCommandSystem_);
    emit logMessage(trace.isEmpty()
                        ? QStringLiteral("下发远程命令 %1（S2F41）").arg(cpName)
                        : QStringLiteral("下发远程命令 %1（S2F41，%2）")
                              .arg(cpName, trace.join(QStringLiteral(", "))));
}

void SecsClient::handleOnlineReply(const Message& message)
{
    Item body;
    int offset = 0;
    quint8 ack = secs::kOnlackDenied;
    if (protocol::secs2::decode(message.body, offset, body)) {
        if (!body.bytes.isEmpty())
            ack = static_cast<quint8>(body.bytes.at(0));
        else if (!body.ints.isEmpty())
            ack = static_cast<quint8>(body.ints.value(0));
    }
    pendingOnlineSystem_ = 0;
    onlineDeadlineMs_ = 0;
    emit onlineRequestFinished(ack == secs::kOnlackOk, ack);
}

void SecsClient::handleCommandReply(const Message& message)
{
    Item body;
    int offset = 0;
    quint8 hcack = secs::kHcackUnsupported;
    if (protocol::secs2::decode(message.body, offset, body) && body.isList()
        && !body.children.isEmpty()) {
        const Item& ackItem = body.children.at(kAckCodeIndex);
        if (!ackItem.bytes.isEmpty())
            hcack = static_cast<quint8>(ackItem.bytes.at(0));
        else if (!ackItem.ints.isEmpty())
            hcack = static_cast<quint8>(ackItem.ints.value(0));
    }
    const QString name = pendingCommandName_;
    pendingCommandSystem_ = 0;
    pendingCommandName_.clear();
    commandDeadlineMs_ = 0;
    emit remoteCommandFinished(name, hcack == secs::kHcackOk, hcack,
                               hcack == secs::kHcackOk
                                   ? QStringLiteral("已接受")
                                   : QStringLiteral("设备拒绝（HCACK=%1）").arg(hcack));
}

void SecsClient::sendRecipe(const QString& ppid, const QByteArray& content)
{
    if (state_ != State::Selected) {
        emit recipeSendFinished(ppid, false, kAckNotConnected);
        return;
    }
    pendingRecipeSystem_ = nextSystem();
    pendingRecipeName_ = ppid;
    pendingRecipeContent_ = content;
    recipeDeadlineMs_ = QDateTime::currentMSecsSinceEpoch() + kReplyTimeoutMs;
    const Item body = Item::list({Item::ascii(ppid), Item::binary(content)});
    sendData(secs::kStreamRecipe, secs::kS7F3, true, body, pendingRecipeSystem_);
    emit logMessage(QStringLiteral("下发配方 %1（S7F3，%2 字节）").arg(ppid).arg(content.size()));
}

void SecsClient::sendTerminalMessage(const QString& text)
{
    if (state_ != State::Selected) {
        emit terminalMessageSent(false);
        return;
    }
    pendingTerminalSystem_ = nextSystem();
    terminalDeadlineMs_ = QDateTime::currentMSecsSinceEpoch() + kReplyTimeoutMs;
    // S10F3：L,2 { A TID, A TEXT }
    const Item body = Item::list({Item::ascii(QStringLiteral("0")), Item::ascii(text)});
    sendData(secs::kStreamTerminal, secs::kS10F3, true, body, pendingTerminalSystem_);
    emit logMessage(QStringLiteral("发送终端消息（S10F3）：%1").arg(text));
}

void SecsClient::handleTerminal(const Message& message)
{
    Item body;
    int offset = 0;
    QString text;
    const bool decoded =
        protocol::secs2::decode(message.body, offset, body) && body.isList();
    if (decoded) {
        if (body.children.size() > kTerminalTextIndex) {
            text = body.children.at(kTerminalTextIndex).text();
        }
        else {
            // 容错：少数设备只发一个文本项。
            for (const Item& child : body.children) {
                if (child.format == Format::Ascii || child.format == Format::Jis8) {
                    text = child.text();
                    break;
                }
            }
        }
    }
    if (text.isEmpty()) {
        emit logMessage(QStringLiteral("S10 终端消息结构异常或文本为空（TID 下标 %1）")
                            .arg(kTerminalTidIndex));
    }
    else {
        emit terminalMessage(text);
    }

    // S10F1 → S10F2；S10F3 → S10F4
    sendReply(secs::kStreamTerminal, static_cast<quint8>(message.function + 1), message.systemBytes,
              Item::list({Item::binary(QByteArray(1, '\0'))}));
}

void SecsClient::handleTerminalAck(const Message& message)
{
    Item body;
    int offset = 0;
    bool accepted = true;
    if (protocol::secs2::decode(message.body, offset, body)) {
        if (!body.bytes.isEmpty())
            accepted = body.bytes.at(0) == 0;
        else if (!body.ints.isEmpty())
            accepted = body.ints.value(0) == 0;
    }
    pendingTerminalSystem_ = 0;
    terminalDeadlineMs_ = 0;
    emit terminalMessageSent(accepted);
}

void SecsClient::handleRecipeReply(const Message& message)
{
    Item body;
    int offset = 0;
    quint8 ackc7 = secs::kAckc7Invalid;
    if (protocol::secs2::decode(message.body, offset, body)) {
        if (!body.bytes.isEmpty())
            ackc7 = static_cast<quint8>(body.bytes.at(0));
        else if (!body.ints.isEmpty())
            ackc7 = static_cast<quint8>(body.ints.value(0));
    }
    const QString name = pendingRecipeName_;
    const QByteArray expected = pendingRecipeContent_;
    pendingRecipeSystem_ = 0;
    pendingRecipeName_.clear();
    pendingRecipeContent_.clear();
    recipeDeadlineMs_ = 0;
    emit recipeSendFinished(name, ackc7 == secs::kAckc7Ok, ackc7);

    if (ackc7 != secs::kAckc7Ok)
        return;
    if (state_ != State::Selected) {
        emit recipeVerified(name, false, QStringLiteral("未回读：HSMS 未选中"));
        return;
    }

    // 下发被接受后立即回读（S7F5），逐字节比对设备保存的内容。
    pendingReadSystem_ = nextSystem();
    pendingReadName_ = name;
    pendingReadExpected_ = expected;
    readDeadlineMs_ = QDateTime::currentMSecsSinceEpoch() + kReplyTimeoutMs;
    sendData(secs::kStreamRecipe, secs::kS7F5, true, Item::list({Item::ascii(name)}),
             pendingReadSystem_);
    emit logMessage(QStringLiteral("回读配方 %1（S7F5）").arg(name));
}

void SecsClient::handleRecipeData(const Message& message)
{
    Item body;
    int offset = 0;
    const bool decoded = protocol::secs2::decode(message.body, offset, body);
    const QString name = pendingReadName_;
    const QByteArray expected = pendingReadExpected_;
    pendingReadSystem_ = 0;
    pendingReadName_.clear();
    pendingReadExpected_.clear();
    readDeadlineMs_ = 0;

    if (!decoded || !body.isList() || body.children.isEmpty()) {
        emit recipeVerified(name, false, QStringLiteral("S7F6 结构不符合预期"));
        return;
    }

    const QString deviceName = body.children.at(kRecipeNameIndex).text().trimmed();
    const QByteArray deviceContent =
        body.children.size() > kRecipeBodyIndex ? body.children.at(kRecipeBodyIndex).bytes
                                               : QByteArray();

    QStringList issues;
    if (deviceName != name)
        issues.append(QStringLiteral("PPID 不一致（设备=\"%1\"）")
                          .arg(deviceName.isEmpty() ? QStringLiteral("--") : deviceName));
    if (deviceContent.size() != expected.size())
        issues.append(QStringLiteral("长度不一致（设备 %1 / 下发 %2 字节）")
                          .arg(deviceContent.size())
                          .arg(expected.size()));
    else if (deviceContent != expected)
        issues.append(QStringLiteral("内容字节不一致"));

    if (issues.isEmpty()) {
        emit recipeVerified(name, true,
                            QStringLiteral("内容一致（%1 字节）").arg(deviceContent.size()));
    } else {
        emit recipeVerified(name, false, issues.join(QStringLiteral("；")));
    }
}

void SecsClient::handleControl(const Message& message)
{
    switch (static_cast<SType>(message.sType)) {
    case SType::SelectRsp: {
        selectTimer_->stop();
        const quint8 status = message.body.isEmpty()
                                  ? static_cast<quint8>(1)
                                  : static_cast<quint8>(message.body.at(0));
        if (status != 0) {
            fail(QStringLiteral("HSMS Select 被拒绝（状态 %1）").arg(status));
            return;
        }
        state_ = State::Selected;
        lastLinktestMs_ = QDateTime::currentMSecsSinceEpoch();
        emit opened();
        emit logMessage(QStringLiteral("HSMS 已选中，开始建立通信"));
        sendData(secs::kStreamStatus, secs::kS1F13, true,
                 Item::list({Item::ascii(mdln_), Item::ascii(softrev_)}));
        if (!ceids_.isEmpty()) {
            QVector<Item> ids;
            for (quint32 ceid : ceids_)
                ids.append(Item::u4(ceid));
            sendData(secs::kStreamControl, secs::kS2F37, true,
                     Item::list({Item::boolean(true), Item::list(ids)}));
        }
        if (!svids_.isEmpty())
            pollTimer_->start(pollMs_);
        break;
    }
    case SType::LinktestReq:
        sendControl(SType::LinktestRsp, message.systemBytes);
        break;
    case SType::LinktestRsp:
        break;
    case SType::DeselectReq:
        sendControl(SType::DeselectRsp, message.systemBytes);
        break;
    case SType::SeparateReq:
        emit logMessage(QStringLiteral("设备请求断开 HSMS 连接"));
        socket_->abort();
        break;
    case SType::RejectReq:
        emit logMessage(QStringLiteral("设备拒绝某个 HSMS 请求"));
        break;
    default:
        break;
    }
}

void SecsClient::handleData(const Message& message)
{
    const quint8 stream = message.stream;
    const quint8 function = message.function;

    // 应答必须与在途请求的 SystemBytes 匹配；迟到/串扰应答只记录不消费。
    const auto matchesPending = [&message](quint32 pending) {
        return pending != 0 && message.systemBytes == pending;
    };
    const auto ignoreReply = [this, stream, function, &message] {
        emit logMessage(QStringLiteral("忽略不匹配的 S%1F%2（SystemBytes %3）")
                            .arg(stream)
                            .arg(function)
                            .arg(message.systemBytes));
    };

    // 控制类应答优先处理：S1F18（ONLINE）、S2F42（远程命令）
    if (stream == secs::kStreamStatus && function == secs::kS1F14 && !message.wBit) {
        // 通信建立完成后自动请求 ONLINE：断线重连后无需人工再点「请求 Remote」。
        emit logMessage(QStringLiteral("收到 S1F14，通信已建立"));
        if (autoOnline_ && !onlineRequested_)
            requestOnline();
        return;
    }
    if (stream == secs::kStreamStatus && function == secs::kS1F18 && !message.wBit) {
        if (!matchesPending(pendingOnlineSystem_)) {
            ignoreReply();
            return;
        }
        handleOnlineReply(message);
        return;
    }
    if (stream == secs::kStreamControl && function == secs::kS2F42 && !message.wBit) {
        if (!matchesPending(pendingCommandSystem_)) {
            ignoreReply();
            return;
        }
        handleCommandReply(message);
        return;
    }
    if (stream == secs::kStreamRecipe && function == secs::kS7F4 && !message.wBit) {
        if (!matchesPending(pendingRecipeSystem_)) {
            ignoreReply();
            return;
        }
        handleRecipeReply(message);
        return;
    }
    if (stream == secs::kStreamRecipe && function == secs::kS7F6 && !message.wBit) {
        if (!matchesPending(pendingReadSystem_)) {
            ignoreReply();
            return;
        }
        handleRecipeData(message);
        return;
    }
    if (stream == secs::kStreamTerminal) {
        if (!message.wBit && function == secs::kS10F4) {
            if (!matchesPending(pendingTerminalSystem_)) {
                ignoreReply();
                return;
            }
            handleTerminalAck(message);
            return;
        }
        if (message.wBit && (function == secs::kS10F1 || function == secs::kS10F3)) {
            handleTerminal(message);
            return;
        }
    }
    if (stream == secs::kStreamStatus && function == secs::kS1F4 && !message.wBit) {
        if (!matchesPending(pendingStatusSystem_)) {
            ignoreReply();
            return;
        }
        pendingStatusSystem_ = 0;
        handleStatusReply(message);
        return;
    }

    // 设备主动发来的确认/应答：记录即可。
    if (!message.wBit && (stream == secs::kStreamStatus || stream == secs::kStreamControl)
        && (function == secs::kS1F2 || function == secs::kS1F14 || function == secs::kS2F38)) {
        emit logMessage(QStringLiteral("收到 S%1F%2").arg(stream).arg(function));
        return;
    }

    switch (stream) {
    case secs::kStreamStatus:
        if (function == secs::kS1F1) { // Are You Online
            sendReply(secs::kStreamStatus, secs::kS1F2, message.systemBytes,
                      Item::list({Item::ascii(mdln_), Item::ascii(softrev_)}));
            return;
        }
        if (function == secs::kS1F13) { // Establish Communications Request
            sendReply(secs::kStreamStatus, secs::kS1F14, message.systemBytes,
                      Item::list({Item::binary(QByteArray(1, '\0')),
                                  Item::list({Item::ascii(mdln_), Item::ascii(softrev_)})}));
            emit logMessage(QStringLiteral("设备请求建立通信，已应答 S1F14"));
            return;
        }
        if (function == secs::kS1F3) { // 设备来查状态：按请求的 SVID 个数回值
            Item request;
            int offset = 0;
            QVector<Item> values;
            if (protocol::secs2::decode(message.body, offset, request) && request.isList()) {
                for (int i = 0; i < request.children.size(); ++i)
                    values.append(Item::u4(static_cast<quint32>(i) * kSyntheticSvidStep));
            }
            sendReply(secs::kStreamStatus, secs::kS1F4, message.systemBytes, Item::list(values));
            return;
        }
        break;
    case secs::kStreamAlarm:
        if (function == secs::kS5F1) { // 报警
            handleAlarm(message);
            return;
        }
        break;
    case secs::kStreamEvent:
        if (function == secs::kS6F11) { // 事件报告
            handleEvent(message);
            return;
        }
        break;
    default:
        break;
    }

    if (message.wBit) {
        // 未实现的主动消息：回一个空列表，避免设备侧一直等待。
        sendReply(stream, static_cast<quint8>(function + 1), message.systemBytes,
                  Item::list());
        emit logMessage(QStringLiteral("未处理的 S%1F%2，已回空应答").arg(stream).arg(function));
    }
}

void SecsClient::handleStatusReply(const Message& message)
{
    Item body;
    int offset = 0;
    if (!protocol::secs2::decode(message.body, offset, body)) {
        emit logMessage(QStringLiteral("S1F4 解析失败"));
        return;
    }

    // texts 与应答项一一对应；数值项留空串，便于上层按下标取值。
    QStringList texts;
    if (body.isList()) {
        for (const Item& child : body.children) {
            texts.append(child.format == Format::Ascii || child.format == Format::Jis8
                             ? child.text()
                             : QString());
        }
    }
    const QVector<double> values = numbers(body);
    emit statusValues(values, texts);

    if (values.isEmpty())
        return;
    emit valuesUpdated(values, QDateTime::currentMSecsSinceEpoch());
}

void SecsClient::handleEvent(const Message& message)
{
    Item body;
    int offset = 0;
    if (!protocol::secs2::decode(message.body, offset, body) || !body.isList()
        || body.children.size() < kEventMinItems) {
        emit logMessage(QStringLiteral("S6F11 结构不符合预期"));
        return;
    }
    double ceidValue = 0.0;
    body.children.at(kEventCeidIndex).firstNumber(&ceidValue);
    const quint32 ceid = static_cast<quint32>(ceidValue);
    const Item& data = body.children.at(kEventDataIndex);
    const QVector<double> values = numbers(data);
    if (values.isEmpty()) {
        emit logMessage(QStringLiteral("S6F11 CEID %1 无采集值").arg(ceid));
        return;
    }

    QStringList texts;
    if (data.isList()) {
        for (const Item& child : data.children) {
            texts.append(child.format == Format::Ascii || child.format == Format::Jis8
                             ? child.text()
                             : QString());
        }
    }

    bool hasPassFlag = false;
    bool pass = true;
    if (body.children.size() > kEventPassIndex) {
        hasPassFlag = true;
        const Item& flag = body.children.at(kEventPassIndex);
        if (flag.isList() && !flag.children.isEmpty())
            pass = flag.children.first().ints.value(0) != 0;
        else if (flag.isNumeric())
            pass = flag.ints.value(0) != 0;
    }

    // 客户端只负责解析通用事件；CEID 的业务含义由上层解释。
    emit eventReport(ceid, values, texts, hasPassFlag, pass);
    emit valuesUpdated(values, QDateTime::currentMSecsSinceEpoch());
}

void SecsClient::handleAlarm(const Message& message)
{
    Item body;
    int offset = 0;
    if (!protocol::secs2::decode(message.body, offset, body) || !body.isList()
        || body.children.size() < 3) {
        emit logMessage(QStringLiteral("S5F1 结构不符合预期"));
        return;
    }
    const Item& alcdItem = body.children.at(kAlarmAlcdIndex);
    const int alcd = !alcdItem.bytes.isEmpty()
                         ? static_cast<int>(static_cast<quint8>(alcdItem.bytes.at(0)))
                         : static_cast<int>(alcdItem.ints.value(0));
    const quint32 alid =
        static_cast<quint32>(body.children.at(kAlarmAlidIndex).ints.value(0));
    const QString text = body.children.at(kAlarmTextIndex).text();
    const bool set = (alcd & 0x80) != 0;
    emit alarmRaised(alid, set, text);
    sendReply(secs::kStreamAlarm, secs::kS5F2, message.systemBytes,
              Item::list({Item::binary(QByteArray(1, '\0'))}));
}

void SecsClient::requestStatus()
{
    if (state_ != State::Selected || svids_.isEmpty())
        return;
    QVector<Item> ids;
    for (quint32 svid : svids_)
        ids.append(Item::u4(svid));
    pendingStatusSystem_ = nextSystem();
    sendData(secs::kStreamStatus, secs::kS1F3, true, Item::list(ids), pendingStatusSystem_);
}

void SecsClient::fail(const QString& reason)
{
    const bool wasActive = state_ != State::Idle;
    resetState();
    if (wasActive)
        emit failed(reason);
    if (socket_ != nullptr)
        socket_->abort();
}

QVector<double> SecsClient::numbers(const Item& item)
{
    QVector<double> out;
    if (!item.isList()) {
        double value = 0.0;
        if (item.firstNumber(&value))
            out.append(value);
        return out;
    }
    for (const Item& child : item.children) {
        if (child.isList() && child.children.size() >= 2) {
            // [VID, VALUE] 形式：取最后一个元素作为值
            double value = 0.0;
            if (child.children.last().firstNumber(&value))
                out.append(value);
        }
        else {
            double value = 0.0;
            if (child.firstNumber(&value))
                out.append(value);
        }
    }
    return out;
}

} // namespace aegis::infra
