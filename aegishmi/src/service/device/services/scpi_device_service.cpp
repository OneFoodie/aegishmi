#include "service/device/services/scpi_device_service.h"

#include "infra/scpi_client.h"
#include "service/device/device_ack_registry.h"
#include "service/device/ingest_worker.h"

#include <QMetaObject>

#include <algorithm>
#include <cmath>

namespace aegis::service {

ScpiDeviceService::ScpiDeviceService(const DeviceServiceContext& ctx, QObject* parent)
    : DeviceProtocolService(ctx, parent)
{
    client_ = new infra::ScpiClient();
    prepareClient(client_);

    connect(client_, &infra::ScpiClient::opened, this, [this] {
        emit opened(QStringLiteral("已连接（SCPI）"), QStringLiteral("SCPI 仪器连接建立"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::ScpiClient::closed, this, [this] {
        emit closed(QStringLiteral("SCPI 仪器连接断开"));
    }, Qt::QueuedConnection);
    connect(client_, &infra::ScpiClient::failed, this, [this](const QString& reason) {
        emit errorOccurred(QStringLiteral("SCPI 错误：") + reason);
    }, Qt::QueuedConnection);

    connect(client_, &infra::ScpiClient::queryCompleted, this,
            [this](quint16 transaction, bool ok, const QString& response) {
                if (transaction == 0)
                    return; // 周期轮询，不参与命令应答
                if (isHexLogging() && ok)
                    emit logMessage(QStringLiteral("SCPI RX: %1").arg(response));
                if (ctx_.acks != nullptr)
                    ctx_.acks->complete(transaction, ok ? 0 : 0xFF,
                                        ok ? response.trimmed() : QString());
            }, Qt::QueuedConnection);

    if (ctx_.ingest != nullptr) {
        connect(client_, &infra::ScpiClient::measurement,
                ctx_.ingest, [this](double value) {
                    if (ctx_.ingest != nullptr) {
                        ctx_.ingest->onScpiMeasurement(
                            value, scale_.load(std::memory_order_relaxed));
                    }
                }, Qt::DirectConnection);
    }
}

void ScpiDeviceService::open(const QString& host, quint16 port,
                             const QString& measureCommand, int pollMs, double scale)
{
    host_ = host;
    port_ = port;
    query_ = measureCommand.trimmed().isEmpty()
                 ? QStringLiteral("MEAS:VOLT:DC?")
                 : measureCommand.trimmed();
    pollMs_ = std::clamp(pollMs, 50, 5000);
    scale_ = (std::isfinite(scale) && scale != 0.0) ? scale : 1.0;

    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;

    const QString query = query_;
    const int interval = pollMs_;
    QMetaObject::invokeMethod(client_, [client = client_, host, port, query, interval] {
        client->setPolling(query, interval);
        client->open(host, port);
    }, Qt::QueuedConnection);
}

void ScpiDeviceService::close()
{
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_, [client = client_] { client->close(); },
                              Qt::QueuedConnection);
}

void ScpiDeviceService::reopen()
{
    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning())
        return;
    QMetaObject::invokeMethod(client_,
                              [client = client_, host = host_, port = port_,
                               query = query_, interval = pollMs_] {
                                  client->setPolling(query, interval);
                                  client->open(host, port);
                              },
                              Qt::QueuedConnection);
}

bool ScpiDeviceService::sendCommand(test::DeviceCommand command, int channel, int value,
                                    int timeoutMs, quint8& status)
{
    Q_UNUSED(channel)

    QByteArray commandText;
    bool expectResponse = false;
    switch (command) {
    case test::DeviceCommand::SetVout:
        commandText = QStringLiteral("SOUR:VOLT %1")
                          .arg(static_cast<double>(value) / 1000.0, 0, 'f', 3)
                          .toLatin1();
        break;
    case test::DeviceCommand::SetIout:
        commandText = QStringLiteral("SOUR:CURR %1")
                          .arg(static_cast<double>(value) / 1000.0, 0, 'f', 3)
                          .toLatin1();
        break;
    case test::DeviceCommand::ReadMeasure:
        commandText = query_.toLatin1();
        expectResponse = true;
        break;
    case test::DeviceCommand::Reset:
        commandText = QByteArrayLiteral("*RST");
        break;
    default:
        return false;
    }

    if (client_ == nullptr || ctx_.thread == nullptr || !ctx_.thread->isRunning()
        || ctx_.acks == nullptr)
        return false;

    const quint16 transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    if (isHexLogging())
        emit logMessage(QStringLiteral("SCPI TX: %1").arg(QString::fromLatin1(commandText)));

    if (expectResponse) {
        QMetaObject::invokeMethod(client_,
                                  [client = client_, transaction, commandText, timeoutMs] {
                                      client->query(transaction, commandText, timeoutMs);
                                  },
                                  Qt::QueuedConnection);
    } else {
        QMetaObject::invokeMethod(client_,
                                  [client = client_, transaction, commandText] {
                                      client->writeCommand(transaction, commandText);
                                  },
                                  Qt::QueuedConnection);
    }

    return ctx_.acks->wait(transaction, timeoutMs, &status, nullptr);
}

bool ScpiDeviceService::queryText(const QString& cmd, int timeoutMs,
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
    const QByteArray text =
        (cmd.trimmed().isEmpty() ? QStringLiteral("*IDN?") : cmd.trimmed()).toLatin1();
    const quint16 transaction = allocTransaction();
    ctx_.acks->registerWait(transaction);

    if (isHexLogging())
        emit logMessage(QStringLiteral("SCPI TX: %1").arg(QString::fromLatin1(text)));

    QMetaObject::invokeMethod(client_,
                              [client = client_, transaction, text, waitMs] {
                                  client->query(transaction, text, waitMs);
                              },
                              Qt::QueuedConnection);

    quint8 status = 0xFF;
    QString replyText;
    if (!ctx_.acks->wait(transaction, waitMs, &status, &replyText))
        return fail(QStringLiteral("读取版本超时"));
    if (status != 0)
        return fail(QStringLiteral("仪器未返回版本信息"));

    if (value != nullptr)
        *value = replyText;
    return true;
}

int ScpiDeviceService::sampleRateHz() const
{
    return std::max(1, 1000 / std::max(1, pollMs_)); // 按轮询周期
}

void ScpiDeviceService::shutdownOnThread()
{
    destroyClientOnThread(client_);
}

} // namespace aegis::service
