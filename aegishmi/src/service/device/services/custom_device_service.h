#pragma once // 头文件保护

#include "service/device/services/device_protocol_service.h"

#include <QString>

namespace aegis::infra {
class TcpTransport;
class SerialTransport;
}

namespace aegis::control {
class MotionController;
}

namespace aegis::service {

// 自定义帧协议设备服务：TCP 字节流收包、命令/版本查询、Ping 心跳与运动控制。
class CustomDeviceService : public DeviceProtocolService {
    Q_OBJECT

public:
    explicit CustomDeviceService(const DeviceServiceContext& ctx, QObject* parent = nullptr);
    ~CustomDeviceService() override;

    void open(const QString& host, quint16 port);
    void openSerial(const QString& portName, int baudRate);
    void close() override;
    void reopen() override;
    bool sendCommand(test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status) override;
    bool queryText(const QString& cmd, int timeoutMs,
                   QString* value, QString* errorMessage) override;
    int sampleRateHz() const override;
    void sendHeartbeat() override;
    test::MotionOutcome runMotion(const test::MotionSpec& spec) override;
    void abortMotion() override;
    void shutdownOnThread() override;

private:
    void sendBytes(const QByteArray& data);

    infra::TcpTransport* transport_ = nullptr;
    infra::SerialTransport* serial_ = nullptr;
    control::MotionController* motion_ = nullptr;
    bool serialMode_ = false;
    QString host_;
    quint16 port_ = 0;
    QString serialPort_;
    int baudRate_ = 115200;
};

} // namespace aegis::service
