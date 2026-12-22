#include "service/device/services/opcua_device_service.h"

#include "infra/opcua_client.h"
#include "service/device/device_ack_registry.h"
#include "service/device/ingest_worker.h"

#include <QMetaObject>
#include <QStringList>

#include <algorithm>

namespace aegis::service {

OpcUaDeviceService::OpcUaDeviceService(const DeviceServiceContext& ctx, QObject* parent)
    : DeviceProtocolService(ctx, parent)
{
    client_ = new infra::OpcUaClient();
    prepareClient(client_);

    connect(client_, &infra::OpcUaClient::opened, this, [this] {
        emit opened(QStringLiteral("已连接（OPC UA）"), QStringLiteral("OPC UA 会话建立"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::OpcUaClient::closed, this, [this] {
        emit closed(QStringLiteral("OPC UA 会话关闭"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::OpcUaClient::failed, this, [this](const QString& reason) {
        emit errorOccurred(QStringLiteral("OPC UA 错误：") + reason);
    }, Qt::QueuedConnection);

    if (ctx_.ingest != nullptr) {
        connect(client_, &infra::OpcUaClient::valuesUpdated,
                ctx_.ingest, &IngestWorker::onScalarValues, Qt::DirectConnection);
    }
    connect(client_, &infra::OpcUaClient::writeCompleted, this,
            [this](quint16 transaction, bool ok, quint8 status) {
                if (ctx_.acks != nullptr)
                    ctx_.acks->complete(transaction, ok ? status : 0xFF, QString());
            }, Qt::QueuedConnection);
    connect(client_, &infra::OpcUaClient::readCompleted, this,
            [this](quint16 transaction, bool ok, const QString& text) {
                if (ctx_.acks != nullptr)
                    ctx_.acks->complete(transaction, ok ? 0 : 0xFF,
                                        ok ? text.trimmed() : QString());
            }, Qt::QueuedConnection);
}

void OpcUaDeviceService::open(const QString& endpoint)
{
    endpoint_ = endpoint;
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;

    // 按设备配置生成节点列表：模拟器在同一端点上暴露 Channel0..ChannelN-1。
    QStringList nodes;
    const int channels = ctx_.config != nullptr ? ctx_.config->channelCount : 6;
    nodes.reserve(channels);
    for (int i = 0; i < channels; ++i)
        nodes.append(QStringLiteral("ns=1;s=Channel%1").arg(i));

    QMetaObject::invokeMethod(client_, [client = client_, endpoint, nodes] {
        client->open(endpoint, nodes);
    }, Qt::QueuedConnection);
}

void OpcUaDeviceService::close()
{
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_] { client->close(); },
                              Qt::QueuedConnection);
}

void OpcUaDeviceService::reopen()
{
    open(endpoint_);
}

bool OpcUaDeviceService::sendCommand(test::DeviceCommand command, int channel, int value,
                                     int timeoutMs, quint8& status)
{
    Q_UNUSED(channel)

    int index = -1;
    switch (command) {
    case test::DeviceCommand::SetVout:
        index = 0;
        break;
    case test::DeviceCommand::SetIout:
        index = 1;
        break;
    default:
        return false; // READ_MEASURE / RESET 在 OPC UA 模式暂未实现
    }

    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning()
        || ctx_.acks == nullptr)
        return false;

    // 与 Modbus 写共用同一套应答等待机制；事务号同样放在 0x8000 段。
    const quint16 transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    const int nodeValue = std::clamp(value, -32768, 32767);
    QMetaObject::invokeMethod(client_,
                              [client = client_, transaction, index, nodeValue] {
                                  client->writeValue(transaction, index,
                                                     static_cast<double>(nodeValue));
                              },
                              Qt::QueuedConnection);

    return ctx_.acks->wait(transaction, timeoutMs, &status, nullptr);
}

bool OpcUaDeviceService::queryText(const QString& cmd, int timeoutMs,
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

    const QString trimmed = cmd.trimmed();
    const QString nodeId = trimmed.startsWith(QLatin1String("ns="))
        ? trimmed
        : QStringLiteral("ns=1;s=FirmwareVersion");
    const quint16 transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    QMetaObject::invokeMethod(client_, [client = client_, transaction, nodeId] {
        client->readString(transaction, nodeId);
    }, Qt::QueuedConnection);

    quint8 status = 0xFF;
    QString replyText;
    if (!ctx_.acks->wait(transaction, std::max(1, timeoutMs), &status, &replyText))
        return fail(QStringLiteral("读取版本超时"));
    if (status != 0 || replyText.isEmpty())
        return fail(QStringLiteral("设备未返回版本节点"));

    if (value != nullptr)
        *value = replyText;
    return true;
}

int OpcUaDeviceService::sampleRateHz() const
{
    return 10; // 订阅发布周期 100ms
}

void OpcUaDeviceService::shutdownOnThread()
{
    destroyClientOnThread(client_);
}

} // namespace aegis::service
