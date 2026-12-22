#pragma once // 头文件保护

#include "core/device_config.h"
#include "test/test_device.h"

#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QThread>
#include <QtGlobal>

#include <atomic>
#include <cstdint>

namespace aegis::service {

class DeviceAckRegistry;
class IngestWorker;

// 协议服务共享上下文：由 DeviceService 提供，生命周期覆盖所有协议服务。
struct DeviceServiceContext {
    QThread* thread = nullptr;                 // 通信线程
    IngestWorker* ingest = nullptr;            // 收包/摘要/采集 worker（归属通信线程）
    DeviceAckRegistry* acks = nullptr;         // 命令应答等待表
    const core::DeviceConfig* config = nullptr; // 设备通道配置
    std::atomic<bool>* hexLogging = nullptr;   // HEX 诊断开关
    std::atomic<qint64>* lastInboundMs = nullptr; // 最近入站时间（worker 写）
};

// =============================================================================
// DeviceProtocolService —— 单一设备协议类型的独立服务基类
//
// 每种连接模式（Custom/Modbus/OPC UA/SCPI/MQTT/EtherNet/IP/SECS）各自实现一个
// 子类，负责该协议的连接参数、客户端生命周期、命令/版本查询、心跳与清理；
// DeviceService 只作为协调器做模式切换、重连调度和公共接口转发。
// =============================================================================
class DeviceProtocolService : public QObject {
    Q_OBJECT

public:
    explicit DeviceProtocolService(const DeviceServiceContext& ctx, QObject* parent = nullptr);
    ~DeviceProtocolService() override = default;

    virtual void close() = 0;
    virtual void reopen() = 0;
    virtual bool sendCommand(test::DeviceCommand command, int channel, int value,
                             int timeoutMs, quint8& status) = 0;
    virtual bool queryText(const QString& cmd, int timeoutMs,
                           QString* value, QString* errorMessage) = 0;
    virtual int sampleRateHz() const = 0;

    // 心跳：只有自定义协议需要主动发 Ping；其他协议默认空实现。
    virtual void sendHeartbeat() {}
    // OPC UA 订阅在静态工况下可能长时间无事件，不按入站静默判断超时。
    virtual bool supportsInboundTimeout() const { return true; }

    // 运动控制仅自定义协议支持；默认返回明确的“不支持”错误。
    virtual test::MotionOutcome runMotion(const test::MotionSpec& spec);
    virtual void abortMotion() {}

    // 共享线程析构时在通信线程内释放协议客户端。
    virtual void shutdownOnThread() = 0;

signals:
    void opened(const QString& detail, const QString& logText);
    void closed(const QString& logText);
    void errorOccurred(const QString& logText);
    void logMessage(const QString& message);

protected:
    template <typename Client>
    void prepareClient(Client* client)
    {
        if (client == nullptr)
            return;
        if (ctx_.thread != nullptr) {
            client->moveToThread(ctx_.thread);
            QObject::connect(ctx_.thread, &QThread::finished, client, &QObject::deleteLater);
        }
    }

    template <typename Client>
    void destroyClientOnThread(Client*& client)
    {
        if (client == nullptr)
            return;
        Client* target = client;
        client = nullptr;
        if (ctx_.thread != nullptr && ctx_.thread->isRunning()
            && QThread::currentThread() != ctx_.thread) {
            QMetaObject::invokeMethod(target, [target] { target->deleteLater(); },
                                      Qt::BlockingQueuedConnection);
        } else {
            target->deleteLater();
        }
    }

    std::uint16_t nextSeq() { return nextSeq_.fetch_add(1); }
    std::uint16_t allocTransaction()
    {
        return static_cast<std::uint16_t>(0x8000 | (nextSeq_.fetch_add(1) & 0x7FFF));
    }
    bool isHexLogging() const;
    qint64 lastInboundAgeMs() const;

    DeviceServiceContext ctx_;
    std::atomic<std::uint16_t> nextSeq_{1};
};

} // namespace aegis::service
