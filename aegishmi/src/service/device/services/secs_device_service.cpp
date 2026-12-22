#include "service/device/services/secs_device_service.h"

#include "infra/secs_client.h"
#include "protocol/probe_contract.h"
#include "service/device/ingest_worker.h"

#include <QJsonArray>
#include <QMetaObject>

#include <algorithm>

namespace aegis::service {

SecsDeviceService::SecsDeviceService(const DeviceServiceContext& ctx, QObject* parent)
    : DeviceProtocolService(ctx, parent)
{
    client_ = new infra::SecsClient();
    prepareClient(client_);

    connect(client_, &infra::SecsClient::opened, this, [this] {
        emit opened(QStringLiteral("已连接（SECS/GEM）"),
                    QStringLiteral("SECS/GEM 会话建立"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::SecsClient::closed, this, [this] {
        emit closed(QStringLiteral("SECS/GEM 会话断开"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::SecsClient::failed, this, [this](const QString& reason) {
        emit errorOccurred(QStringLiteral("SECS/GEM 错误：") + reason);
    }, Qt::QueuedConnection);

    if (ctx_.ingest != nullptr) {
        connect(client_, &infra::SecsClient::valuesUpdated,
                ctx_.ingest, &IngestWorker::onScalarValues, Qt::DirectConnection);
    }

    // 探针台指标：按 probe_contract.h 的 SVID 下标取温度、接触电阻与点位。
    connect(client_, &infra::SecsClient::valuesUpdated, this,
            [this](const QVector<double>& values, qint64) {
                if (values.size() <= protocol::probe::kWaferNo)
                    return;
                emit probeMetrics(values.at(protocol::probe::kChuckTemp),
                                  values.at(protocol::probe::kContactR),
                                  static_cast<int>(values.at(protocol::probe::kWaferNo)),
                                  static_cast<int>(values.at(protocol::probe::kDieX)),
                                  static_cast<int>(values.at(protocol::probe::kDieY)));
            }, Qt::QueuedConnection);

    connect(client_, &infra::SecsClient::statusValues, this,
            &SecsDeviceService::probeStatus, Qt::QueuedConnection);
    connect(client_, &infra::SecsClient::alarmRaised, this,
            &SecsDeviceService::probeAlarm, Qt::QueuedConnection);
    connect(client_, &infra::SecsClient::alarmRaised, this,
            [this](quint32 alid, bool set, const QString& text) {
                emit logMessage(QStringLiteral("SECS 报警 ALID %1：%2 %3")
                                    .arg(alid)
                                    .arg(set ? QStringLiteral("发生") : QStringLiteral("清除"),
                                         text));
            }, Qt::QueuedConnection);

    connect(client_, &infra::SecsClient::onlineRequestFinished, this,
            [this](bool accepted, quint8 ack) { emit probeOnlineResult(accepted, ack); },
            Qt::QueuedConnection);
    connect(client_, &infra::SecsClient::remoteCommandFinished, this,
            [this](const QString& cpName, bool accepted, quint8, const QString& detail) {
                emit probeCommandResult(cpName, accepted, detail);
            }, Qt::QueuedConnection);
    connect(client_, &infra::SecsClient::recipeSendFinished, this,
            [this](const QString& ppid, bool accepted, quint8 ackc7) {
                emit probeRecipeResult(ppid, accepted, ackc7);
            }, Qt::QueuedConnection);
    connect(client_, &infra::SecsClient::recipeVerified, this,
            [this](const QString& ppid, bool match, const QString& detail) {
                emit probeRecipeVerified(ppid, match, detail);
            }, Qt::QueuedConnection);
    connect(client_, &infra::SecsClient::terminalMessage, this,
            &SecsDeviceService::probeTerminalMessage, Qt::QueuedConnection);
    connect(client_, &infra::SecsClient::terminalMessageSent, this,
            &SecsDeviceService::probeTerminalSent, Qt::QueuedConnection);

    // 通用 S6F11 事件：只有探针台的 CEID 才转成 probeEvent。
    connect(client_, &infra::SecsClient::eventReport, this,
            [this](quint32 ceid, const QVector<double>& values, const QStringList&,
                   bool hasPass, bool pass) {
                if (ceid != protocol::probe::kCeidDieDone
                    && ceid != protocol::probe::kCeidWaferDone) {
                    return;
                }
                if (values.size() <= protocol::probe::kWaferNo)
                    return;
                const int dieX = static_cast<int>(values.at(protocol::probe::kDieX));
                const int dieY = static_cast<int>(values.at(protocol::probe::kDieY));
                const int waferNo = static_cast<int>(values.at(protocol::probe::kWaferNo));
                emit probeEvent(waferNo, dieX, dieY, hasPass ? pass : true);
            }, Qt::QueuedConnection);

    connect(client_, &infra::SecsClient::logMessage, this,
            &DeviceProtocolService::logMessage, Qt::QueuedConnection);
}

void SecsDeviceService::open(const QString& host, quint16 port, const QJsonObject& options)
{
    host_ = host;
    port_ = port;

    QJsonObject effective = options;
    if (effective.value(QStringLiteral("svids")).toArray().isEmpty()) {
        QJsonArray svids;
        const int channels = ctx_.config != nullptr ? ctx_.config->channelCount : 6;
        for (int i = 0; i < std::max(1, channels); ++i)
            svids.append(1001 + i);
        effective.insert(QStringLiteral("svids"), svids);
    }
    const int pollMs = std::clamp(
        effective.value(QStringLiteral("pollMs")).toInt(1000), 100, 60000);
    effective.insert(QStringLiteral("pollMs"), pollMs);
    options_ = effective;

    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_, host, port, effective] {
        client->open(host, port, effective);
    }, Qt::QueuedConnection);
}

void SecsDeviceService::close()
{
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_] { client->close(); },
                              Qt::QueuedConnection);
}

void SecsDeviceService::reopen()
{
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_, host = host_, port = port_,
                                        options = options_] {
        client->open(host, port, options);
    }, Qt::QueuedConnection);
}

bool SecsDeviceService::sendCommand(test::DeviceCommand, int, int, int, quint8& status)
{
    status = 0xFF;
    return false; // SECS/GEM 暂无通用测试命令映射
}

bool SecsDeviceService::queryText(const QString&, int, QString*, QString* errorMessage)
{
    if (errorMessage != nullptr)
        *errorMessage = QStringLiteral("当前协议不支持版本读取");
    return false;
}

int SecsDeviceService::sampleRateHz() const
{
    const int pollMs = options_.value(QStringLiteral("pollMs")).toInt(1000);
    return std::max(1, 1000 / std::max(1, pollMs));
}

void SecsDeviceService::requestOnline()
{
    if (client_ == nullptr) {
        emit probeOnlineResult(false, 0xFF);
        return;
    }
    QMetaObject::invokeMethod(client_, [client = client_] { client->requestOnline(); },
                              Qt::QueuedConnection);
}

void SecsDeviceService::sendRemoteCommand(
    const QString& cpName, const QVector<QPair<QString, QString>>& params)
{
    if (client_ == nullptr) {
        emit probeCommandResult(cpName, false, QStringLiteral("当前链路不是 SECS"));
        return;
    }
    const QString name = cpName.trimmed().toUpper();
    QMetaObject::invokeMethod(client_, [client = client_, name, params] {
        client->sendRemoteCommand(name, params);
    }, Qt::QueuedConnection);
}

void SecsDeviceService::sendRecipe(const QString& ppid, const QByteArray& content)
{
    if (client_ == nullptr) {
        emit probeRecipeResult(ppid, false, 0xFF);
        return;
    }
    QMetaObject::invokeMethod(client_, [client = client_, ppid, content] {
        client->sendRecipe(ppid, content);
    }, Qt::QueuedConnection);
}

void SecsDeviceService::sendTerminalMessage(const QString& text)
{
    if (client_ == nullptr) {
        emit probeTerminalSent(false);
        return;
    }
    QMetaObject::invokeMethod(client_, [client = client_, text] {
        client->sendTerminalMessage(text);
    }, Qt::QueuedConnection);
}

void SecsDeviceService::shutdownOnThread()
{
    destroyClientOnThread(client_);
}

} // namespace aegis::service
