#pragma once // 头文件保护

#include "service/device/services/device_protocol_service.h"

#include <QString>

namespace aegis::infra {
class ModbusTcpClient;
class ModbusRtuClient;
}

namespace aegis::service {

// Modbus 设备服务：同一协议逻辑，按构造参数区分 TCP / RTU 传输。
class ModbusDeviceService : public DeviceProtocolService {
    Q_OBJECT

public:
    explicit ModbusDeviceService(const DeviceServiceContext& ctx, bool rtu,
                                 QObject* parent = nullptr);

    void openTcp(const QString& host, quint16 port, int unitId);
    void openRtu(const QString& portName, int baudRate, int unitId);
    void close() override;
    void reopen() override;
    bool sendCommand(test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status) override;
    bool queryText(const QString& cmd, int timeoutMs,
                   QString* value, QString* errorMessage) override;
    int sampleRateHz() const override;
    void shutdownOnThread() override;

private:
    bool rtu_ = false;
    infra::ModbusTcpClient* tcp_ = nullptr;
    infra::ModbusRtuClient* serial_ = nullptr;
    QString host_;
    quint16 port_ = 0;
    QString serialPort_;
    int baudRate_ = 115200;
    int unitId_ = 1;
};

} // namespace aegis::service
