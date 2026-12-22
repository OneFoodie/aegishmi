#pragma once // 头文件保护

#include "service/device/services/device_protocol_service.h"

#include <QByteArray>
#include <QJsonObject>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVector>

namespace aegis::infra {
class SecsClient;
}

namespace aegis::service {

// SECS/GEM（HSMS-SS）设备服务：状态采集、事件/报警与探针台控制。
class SecsDeviceService : public DeviceProtocolService {
    Q_OBJECT

public:
    explicit SecsDeviceService(const DeviceServiceContext& ctx, QObject* parent = nullptr);

    void open(const QString& host, quint16 port, const QJsonObject& options);
    void close() override;
    void reopen() override;
    bool sendCommand(test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status) override;
    bool queryText(const QString& cmd, int timeoutMs,
                   QString* value, QString* errorMessage) override;
    int sampleRateHz() const override;

    // 探针台控制（仅 SECS 链路）。
    void requestOnline();
    void sendRemoteCommand(const QString& cpName,
                           const QVector<QPair<QString, QString>>& params = {});
    void sendRecipe(const QString& ppid, const QByteArray& content);
    void sendTerminalMessage(const QString& text);

    void shutdownOnThread() override;

signals:
    void probeEvent(int waferNo, int dieX, int dieY, bool pass);
    void probeMetrics(double chuckTemp, double contactR, int waferNo, int dieX, int dieY);
    void probeStatus(const QVector<double>& numbers, const QStringList& texts);
    void probeAlarm(quint32 alid, bool set, const QString& text);
    void probeOnlineResult(bool accepted, quint8 ack);
    void probeCommandResult(const QString& cpName, bool accepted, const QString& detail);
    void probeRecipeResult(const QString& ppid, bool accepted, quint8 ackc7);
    void probeRecipeVerified(const QString& ppid, bool match, const QString& detail);
    void probeTerminalMessage(const QString& text);
    void probeTerminalSent(bool accepted);

private:
    infra::SecsClient* client_ = nullptr;
    QString host_;
    quint16 port_ = 0;
    QJsonObject options_;
};

} // namespace aegis::service
