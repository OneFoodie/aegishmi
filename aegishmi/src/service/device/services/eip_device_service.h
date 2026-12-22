#pragma once // 头文件保护

#include "service/device/services/device_protocol_service.h"

#include <QJsonObject>
#include <QString>

namespace aegis::infra {
class EipClient;
}

namespace aegis::service {

// EtherNet/IP 设备服务：Read Tag 周期采集、Write Tag 命令、版本标签读取。
class EipDeviceService : public DeviceProtocolService {
    Q_OBJECT

public:
    explicit EipDeviceService(const DeviceServiceContext& ctx, QObject* parent = nullptr);

    void open(const QString& host, quint16 port, const QJsonObject& options);
    void close() override;
    void reopen() override;
    bool sendCommand(test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status) override;
    bool queryText(const QString& cmd, int timeoutMs,
                   QString* value, QString* errorMessage) override;
    int sampleRateHz() const override;
    void shutdownOnThread() override;

private:
    infra::EipClient* client_ = nullptr;
    QString host_;
    quint16 port_ = 0;
    QJsonObject options_;
    int rateHz_ = 10;
};

} // namespace aegis::service
