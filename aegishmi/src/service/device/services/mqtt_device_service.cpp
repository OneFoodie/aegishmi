#include "service/device/services/mqtt_device_service.h"

#include "infra/mqtt_client.h"
#include "service/device/device_ack_registry.h"
#include "service/device/ingest_worker.h"

#include <QJsonDocument>
#include <QMetaObject>

#include <algorithm>

namespace aegis::service {

MqttDeviceService::MqttDeviceService(const DeviceServiceContext& ctx, QObject* parent)
    : DeviceProtocolService(ctx, parent)
{
    client_ = new infra::MqttClient();
    prepareClient(client_);

    connect(client_, &infra::MqttClient::opened, this, [this] {
        emit opened(QStringLiteral("已连接（MQTT）"), QStringLiteral("MQTT 会话建立"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::MqttClient::closed, this, [this] {
        emit closed(QStringLiteral("MQTT 会话断开"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::MqttClient::failed, this, [this](const QString& reason) {
        emit errorOccurred(QStringLiteral("MQTT 错误：") + reason);
    }, Qt::QueuedConnection);

    if (ctx_.ingest != nullptr) {
        connect(client_, &infra::MqttClient::valuesUpdated,
                ctx_.ingest, &IngestWorker::onScalarValues, Qt::DirectConnection);
    }
    connect(client_, &infra::MqttClient::writeCompleted, this,
            [this](quint16 transaction, bool ok, quint8 status) {
                if (ctx_.acks != nullptr)
                    ctx_.acks->complete(transaction, ok ? status : 0xFF, QString());
            }, Qt::QueuedConnection);
    connect(client_, &infra::MqttClient::readCompleted, this,
            [this](quint16 transaction, bool ok, const QString& text) {
                if (ctx_.acks != nullptr)
                    ctx_.acks->complete(transaction, ok ? 0 : 0xFF,
                                        ok ? text.trimmed() : QString());
            }, Qt::QueuedConnection);
}

void MqttDeviceService::open(const QString& host, quint16 port, const QJsonObject& options)
{
    host_ = host;
    port_ = port;
    options_ = options;
    rateHz_ = std::clamp(options.value(QStringLiteral("sampleHz")).toInt(10), 1, 1000);

    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_, host, port, options] {
        client->open(host, port, options);
    }, Qt::QueuedConnection);
}

void MqttDeviceService::close()
{
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_] { client->close(); },
                              Qt::QueuedConnection);
}

void MqttDeviceService::reopen()
{
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_,
                              [client = client_, host = host_, port = port_,
                               options = options_] { client->open(host, port, options); },
                              Qt::QueuedConnection);
}

bool MqttDeviceService::sendCommand(test::DeviceCommand command, int channel, int value,
                                    int timeoutMs, quint8& status)
{
    Q_UNUSED(channel)

    QJsonObject body;
    switch (command) {
    case test::DeviceCommand::SetVout:
        body.insert(QStringLiteral("cmd"), QStringLiteral("SET_VOUT"));
        body.insert(QStringLiteral("value"), std::clamp(value, -32768, 32767));
        break;
    case test::DeviceCommand::SetIout:
        body.insert(QStringLiteral("cmd"), QStringLiteral("SET_IOUT"));
        body.insert(QStringLiteral("value"), std::clamp(value, -32768, 32767));
        break;
    case test::DeviceCommand::Reset:
        body.insert(QStringLiteral("cmd"), QStringLiteral("RESET"));
        break;
    case test::DeviceCommand::ReadMeasure: {
        // 事件驱动协议：最近 5 秒有数据即视为可读；具体采样由 sampleWindow 获取。
        const qint64 age = lastInboundAgeMs();
        status = (age >= 0 && age <= 5000) ? 0 : 0xFF;
        return status == 0;
    }
    default:
        return false;
    }

    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning()
        || ctx_.acks == nullptr)
        return false;

    const quint16 transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    const QString topic = options_
                              .value(QStringLiteral("cmdTopic"))
                              .toString(QStringLiteral("aegis/cmd"));
    const int qos = qBound(0, options_.value(QStringLiteral("qos")).toInt(1), 1);
    const QByteArray payload = QJsonDocument(body).toJson(QJsonDocument::Compact);

    QMetaObject::invokeMethod(client_,
                              [client = client_, transaction, topic, payload, qos] {
                                  client->publishCommand(transaction, topic.toUtf8(),
                                                         payload, qos);
                              },
                              Qt::QueuedConnection);

    return ctx_.acks->wait(transaction, timeoutMs, &status, nullptr);
}

bool MqttDeviceService::queryText(const QString&, int timeoutMs,
                                  QString* value, QString* errorMessage)
{
    auto fail = [errorMessage](const QString& reason) {
        if (errorMessage != nullptr)
            *errorMessage = reason;
        return false;
    };

    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning()
        || ctx_.acks == nullptr)
        return fail(QStringLiteral("通信线程未运行"));

    const int waitMs = std::max(1, timeoutMs);
    const quint16 transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    QMetaObject::invokeMethod(client_, [client = client_, transaction, waitMs] {
        client->requestText(transaction, waitMs);
    }, Qt::QueuedConnection);

    quint8 status = 0xFF;
    QString replyText;
    if (!ctx_.acks->wait(transaction, waitMs, &status, &replyText))
        return fail(QStringLiteral("读取版本超时"));
    if (status != 0)
        return fail(QStringLiteral("设备未返回版本信息"));

    if (value != nullptr)
        *value = replyText;
    return true;
}

int MqttDeviceService::sampleRateHz() const
{
    return std::max(1, rateHz_); // 事件驱动，取配置的上报频率
}

void MqttDeviceService::shutdownOnThread()
{
    destroyClientOnThread(client_);
}

} // namespace aegis::service
