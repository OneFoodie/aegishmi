#include "engine/protocol/handlers/scpi_handler.h"

#include <QDateTime>

#include <algorithm>
#include <cmath>

namespace aegis::engine {

void ScpiHandler::reset()
{
    rx_.clear();
    queue_.clear();
    current_ = Request{};
    busy_ = false;
    waitingPoll_ = false;
    nextPollMs_ = 0;
}

void ScpiHandler::onConnected()
{
    reset();
    pollIntervalMs_ = std::clamp(ctx_->spec.scpiPollMs, 50, 5000);
    nextPollMs_ = QDateTime::currentMSecsSinceEpoch() + pollIntervalMs_;
}

void ScpiHandler::enqueue(const Request& request)
{
    queue_.push_back(request);
}

void ScpiHandler::pump(qint64 nowMs)
{
    if (busy_ || waitingPoll_ || queue_.isEmpty())
        return;
    current_ = queue_.takeFirst();
    busy_ = true;
    QByteArray line = current_.command;
    if (!line.endsWith('\n'))
        line.append('\n');
    ctx_->sendBytes(line);
    if (!current_.expectResponse) {
        ctx_->complete(current_.requestId, true, 0);
        busy_ = false;
        current_ = Request{};
    }
    Q_UNUSED(nowMs);
}

void ScpiHandler::finishCurrent(bool ok, const QString& text)
{
    if (!busy_)
        return;
    const Request done = current_;
    busy_ = false;
    current_ = Request{};
    ctx_->complete(done.requestId, ok, ok ? 0 : 0xFF, text);
}

void ScpiHandler::onTick(qint64 nowMs)
{
    if (busy_ && current_.expectResponse && nowMs >= current_.deadlineMs)
        finishCurrent(false, QString());
    // 轮询请求在途超时：释放状态，避免后续命令被永久挡住。
    if (waitingPoll_
        && nowMs - pollSentMs_ > std::max<qint64>(500, pollIntervalMs_ * 3)) {
        waitingPoll_ = false;
    }
    pump(nowMs);

    if (!busy_ && !waitingPoll_ && nowMs >= nextPollMs_) {
        const QString query = ctx_->spec.scpiQuery.trimmed().isEmpty()
            ? QStringLiteral("MEAS:VOLT:DC?")
            : ctx_->spec.scpiQuery.trimmed();
        QByteArray line = query.toLatin1();
        if (!line.endsWith('\n'))
            line.append('\n');
        waitingPoll_ = true;
        pollSentMs_ = nowMs;
        nextPollMs_ = nowMs + pollIntervalMs_;
        ctx_->sendBytes(line);
    }
}

void ScpiHandler::onBytes(const QByteArray& data)
{
    rx_.append(data);
    while (true) {
        const int pos = rx_.indexOf('\n');
        if (pos < 0)
            break;
        const QString line = QString::fromLatin1(rx_.left(pos)).trimmed();
        rx_.remove(0, pos + 1);

        if (busy_) {
            finishCurrent(true, line);
            continue;
        }
        if (waitingPoll_) {
            waitingPoll_ = false;
            bool ok = false;
            const double value = line.section(QLatin1Char(','), 0, 0).trimmed().toDouble(&ok);
            if (ok && std::isfinite(value)) {
                const double scale = ctx_->spec.scpiScale != 0.0
                    && std::isfinite(ctx_->spec.scpiScale) ? ctx_->spec.scpiScale : 1.0;
                pushScalars(QVector<double>{value * scale});
            }
        }
    }
    if (rx_.size() > 64 * 1024)
        rx_.clear();
}

void ScpiHandler::sendCommand(quint64 requestId, test::DeviceCommand command,
                              int, int value)
{
    Request request;
    request.requestId = requestId;
    request.deadlineMs = QDateTime::currentMSecsSinceEpoch() + 5000;
    switch (command) {
    case test::DeviceCommand::SetVout:
        request.command = QStringLiteral("SOUR:VOLT %1")
                              .arg(static_cast<double>(value) / 1000.0, 0, 'f', 3)
                              .toLatin1();
        request.expectResponse = false;
        break;
    case test::DeviceCommand::SetIout:
        request.command = QStringLiteral("SOUR:CURR %1")
                              .arg(static_cast<double>(value) / 1000.0, 0, 'f', 3)
                              .toLatin1();
        request.expectResponse = false;
        break;
    case test::DeviceCommand::Reset:
        request.command = QByteArrayLiteral("*RST");
        request.expectResponse = false;
        break;
    case test::DeviceCommand::ReadMeasure:
        request.command = (ctx_->spec.scpiQuery.trimmed().isEmpty()
                               ? QStringLiteral("MEAS:VOLT:DC?")
                               : ctx_->spec.scpiQuery.trimmed()).toLatin1();
        request.expectResponse = true;
        break;
    default:
        ctx_->complete(requestId, false, 0xFF);
        return;
    }
    enqueue(request);
    pump(QDateTime::currentMSecsSinceEpoch());
}

void ScpiHandler::queryText(quint64 requestId, const QString& cmd, int timeoutMs)
{
    Request request;
    request.requestId = requestId;
    request.command = (cmd.trimmed().isEmpty() ? QStringLiteral("*IDN?") : cmd.trimmed())
                          .toLatin1();
    request.expectResponse = true;
    request.deadlineMs = QDateTime::currentMSecsSinceEpoch() + qMax(50, timeoutMs);
    enqueue(request);
    pump(QDateTime::currentMSecsSinceEpoch());
}

} // namespace aegis::engine
