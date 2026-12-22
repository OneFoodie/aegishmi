#pragma once // 头文件保护

#include "service/device/services/device_protocol_service.h"

#include <QJsonObject>
#include <QString>

namespace aegis::infra {
class MqttClient;
}

namespace aegis::service {

// MQTT 设备服务：订阅 JSON 数据主题采集、发布命令、读取版本主题。
class MqttDeviceService : public DeviceProtocolService {
    Q_OBJECT

public:
    explicit MqttDeviceService(const DeviceServiceContext& ctx, QObject* parent = nullptr);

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
    infra::MqttClient* client_ = nullptr;
    QString host_;
    quint16 port_ = 0;
    QJsonObject options_;
    int rateHz_ = 10;
};

} // namespace aegis::service
