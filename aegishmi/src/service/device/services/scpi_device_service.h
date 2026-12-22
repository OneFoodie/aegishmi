#pragma once // 头文件保护

#include "service/device/services/device_protocol_service.h"

#include <QString>

#include <atomic>

namespace aegis::infra {
class ScpiClient;
}

namespace aegis::service {

// SCPI 仪器服务：周期查询命令采样、文本查询/写命令、版本读取。
class ScpiDeviceService : public DeviceProtocolService {
    Q_OBJECT

public:
    explicit ScpiDeviceService(const DeviceServiceContext& ctx, QObject* parent = nullptr);

    void open(const QString& host, quint16 port, const QString& measureCommand,
              int pollMs, double scale);
    void close() override;
    void reopen() override;
    bool sendCommand(test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status) override;
    bool queryText(const QString& cmd, int timeoutMs,
                   QString* value, QString* errorMessage) override;
    int sampleRateHz() const override;
    void shutdownOnThread() override;

private:
    infra::ScpiClient* client_ = nullptr;
    QString host_;
    quint16 port_ = 0;
    QString query_;
    int pollMs_ = 100;
    std::atomic<double> scale_{1.0};
};

} // namespace aegis::service
