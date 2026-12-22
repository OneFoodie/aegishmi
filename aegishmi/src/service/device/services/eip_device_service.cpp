#include "service/device/services/eip_device_service.h"

#include "infra/eip_client.h"
#include "protocol/eip_cip.h"
#include "service/device/device_ack_registry.h"
#include "service/device/ingest_worker.h"

#include <QJsonArray>
#include <QMetaObject>

#include <algorithm>

namespace aegis::service {

EipDeviceService::EipDeviceService(const DeviceServiceContext& ctx, QObject* parent)
    : DeviceProtocolService(ctx, parent)
{
    client_ = new infra::EipClient();
    prepareClient(client_);

    connect(client_, &infra::EipClient::opened, this, [this] {
        emit opened(QStringLiteral("已连接（EtherNet/IP）"),
                    QStringLiteral("EtherNet/IP 会话建立"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::EipClient::closed, this, [this] {
        emit closed(QStringLiteral("EtherNet/IP 会话断开"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::EipClient::failed, this, [this](const QString& reason) {
        emit errorOccurred(QStringLiteral("EtherNet/IP 错误：") + reason);
    }, Qt::QueuedConnection);

    if (ctx_.ingest != nullptr) {
        connect(client_, &infra::EipClient::valuesUpdated,
                ctx_.ingest, &IngestWorker::onScalarValues, Qt::DirectConnection);
    }
    connect(client_, &infra::EipClient::writeCompleted, this,
            [this](quint16 transaction, bool ok, quint8 status) {
                if (ctx_.acks != nullptr)
                    ctx_.acks->complete(transaction, ok ? status : 0xFF, QString());
            }, Qt::QueuedConnection);
    connect(client_, &infra::EipClient::readCompleted, this,
            [this](quint16 transaction, bool ok, const QString& text) {
                if (ctx_.acks != nullptr)
                    ctx_.acks->complete(transaction, ok ? 0 : 0xFF,
                                        ok ? text.trimmed() : QString());
            }, Qt::QueuedConnection);
}

void EipDeviceService::open(const QString& host, quint16 port, const QJsonObject& options)
{
    host_ = host;
    port_ = port;

    // 未配置 tags 时按通道数生成 CH0..CHn-1；Read Tag 结果按标签顺序入库。
    QJsonObject effective = options;
    if (effective.value(QStringLiteral("tags")).toArray().isEmpty()) {
        QJsonArray tags;
        const int channels = ctx_.config != nullptr ? ctx_.config->channelCount : 6;
        for (int i = 0; i < std::max(1, channels); ++i)
            tags.append(QStringLiteral("CH%1").arg(i));
        effective.insert(QStringLiteral("tags"), tags);
    }
    const int pollMs = std::clamp(
        effective.value(QStringLiteral("pollMs")).toInt(100), 20, 5000);
    effective.insert(QStringLiteral("pollMs"), pollMs);
    options_ = effective;
    rateHz_ = std::max(1, 1000 / pollMs);

    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_, host, port, effective] {
        client->open(host, port, effective);
    }, Qt::QueuedConnection);
}

void EipDeviceService::close()
{
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_] { client->close(); },
                              Qt::QueuedConnection);
}

void EipDeviceService::reopen()
{
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_, host = host_, port = port_,
                                        options = options_] {
        client->open(host, port, options);
    }, Qt::QueuedConnection);
}

bool EipDeviceService::sendCommand(test::DeviceCommand command, int channel, int value,
                                   int timeoutMs, quint8& status)
{
    Q_UNUSED(channel)

    QString tag;
    int typeCode = protocol::eip::TypeReal;
    double writeValue = value;

    switch (command) {
    case test::DeviceCommand::SetVout:
        tag = options_.value(QStringLiteral("tagVout"))
                  .toString(QStringLiteral("Aegis.Vout"));
        break;
    case test::DeviceCommand::SetIout:
        tag = options_.value(QStringLiteral("tagIout"))
                  .toString(QStringLiteral("Aegis.Iout"));
        break;
    case test::DeviceCommand::Reset:
        tag = options_.value(QStringLiteral("tagReset"))
                  .toString(QStringLiteral("Aegis.Reset"));
        typeCode = protocol::eip::TypeBool;
        writeValue = 1.0;
        break;
    case test::DeviceCommand::ReadMeasure: {
        const qint64 age = lastInboundAgeMs();
        status = (age >= 0 && age <= 5000) ? 0 : 0xFF;
        return status == 0;
    }
    default:
        return false;
    }
    if (tag.isEmpty())
        return false;

    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning()
        || ctx_.acks == nullptr)
        return false;

    const quint16 transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    QMetaObject::invokeMethod(client_,
                              [client = client_, transaction, tag, typeCode, writeValue] {
                                  client->writeTag(transaction, tag, typeCode, writeValue);
                              },
                              Qt::QueuedConnection);

    return ctx_.acks->wait(transaction, timeoutMs, &status, nullptr);
}

bool EipDeviceService::queryText(const QString&, int timeoutMs,
                                 QString* value, QString* errorMessage)
{
    auto fail = [errorMessage](const QString& reason) {
        if (errorMessage != nullptr)
            *errorMessage = reason;
        return false;
    };

    const QString tag = options_.value(QStringLiteral("tagVersion"))
                            .toString(QStringLiteral("Aegis.Version"));
    if (tag.isEmpty())
        return fail(QStringLiteral("未配置版本标签"));
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning()
        || ctx_.acks == nullptr)
        return fail(QStringLiteral("通信线程未运行"));

    const int waitMs = std::max(1, timeoutMs);
    const quint16 transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    QMetaObject::invokeMethod(client_, [client = client_, transaction, tag] {
        client->readTag(transaction, tag);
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

int EipDeviceService::sampleRateHz() const
{
    return std::max(1, rateHz_); // 1 / pollMs
}

void EipDeviceService::shutdownOnThread()
{
    destroyClientOnThread(client_);
}

} // namespace aegis::service
