#pragma once // 头文件保护

#include "service/device/services/device_protocol_service.h"

#include <QString>

namespace aegis::infra {
class OpcUaClient;
}

namespace aegis::service {

// OPC UA 设备服务：订阅节点采集、写节点下发命令、读版本字符串。
class OpcUaDeviceService : public DeviceProtocolService {
    Q_OBJECT

public:
    explicit OpcUaDeviceService(const DeviceServiceContext& ctx, QObject* parent = nullptr);

    void open(const QString& endpoint);
    void close() override;
    void reopen() override;
    bool sendCommand(test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status) override;
    bool queryText(const QString& cmd, int timeoutMs,
                   QString* value, QString* errorMessage) override;
    int sampleRateHz() const override;
    bool supportsInboundTimeout() const override { return false; }
    void shutdownOnThread() override;

private:
    infra::OpcUaClient* client_ = nullptr;
    QString endpoint_;
};

} // namespace aegis::service
