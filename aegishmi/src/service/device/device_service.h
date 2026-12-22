#pragma once // 头文件保护

#include "core/chunk_ring_buffer.h" // 分块环形缓冲
#include "core/device_config.h"     // 设备通道配置
#include "service/device/device_ack_registry.h"
#include "service/device/device_stats.h"   // 运行统计快照
#include "service/device/device_summary.h" // 1 秒摘要
#include "service/device/ingest_worker.h"  // 共享收包/摘要/采集 worker
#include "test/test_device.h"       // ITestDevice：测试引擎依赖的设备抽象

#include <QByteArray>
#include <QJsonObject> // 协议专属参数（MQTT/EIP/SECS）
#include <QObject>     // Qt 对象基类（信号槽）
#include <QPair>       // S2F41 CPVAL 参数对
#include <QString>     // 日志/状态文本
#include <QStringList> // 探针台文本状态（Lot/Wafer/Recipe）
#include <QVector>     // Modbus 寄存器值

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

class QThread;
class QTimer;

namespace aegis::engine {
class EngineFacade; // v2 引擎门面（代理模式使用）
}

namespace aegis::service {

class DeviceProtocolService;
class SecsDeviceService;

// 通信协议类型：自定义帧协议 / Modbus TCP / Modbus RTU / OPC UA / SCPI 仪器 /
//              MQTT / EtherNet/IP / SECS-GEM（HSMS-SS）。
enum class ConnectionMode {
    CustomProtocol,
    ModbusTcp,
    ModbusRtu,
    OpcUa,
    Scpi,
    Mqtt,
    EthernetIp,
    Secs,
};

// =============================================================================
// DeviceService —— 设备服务协调器（公共门面）
//
// 职责：
//   1. 维护共享通信线程、收包 worker、采样窗口与统计缓存
//   2. 按连接模式创建并委托独立的协议服务（Custom/Modbus/OPC UA/SCPI/MQTT/EIP/SECS）
//   3. 统一处理协议切换、断线重连、链路心跳与 v2 引擎代理
//   4. 通过信号向界面/测试引擎暴露统一接口
//
// 线程模型：
//   - DeviceService 与其协议服务对象住在主线程
//   - 各协议客户端与 IngestWorker 被 moveToThread 到 thread_
//   - 入站数据在 thread_ 内同线程直连 IngestWorker
//   - 只有低频状态/摘要/统计信号以 QueuedConnection 回到主线程
// =============================================================================
class DeviceService : public QObject, public test::ITestDevice {
    Q_OBJECT

public:
    // ioThread 为 nullptr 时自建独占线程（测试/单设备兼容路径）；
    // 传入 IoThreadPool 借出的线程时共享该线程，析构只释放引用、不退出事件循环。
    explicit DeviceService(QObject* parent = nullptr,
                           const core::DeviceConfig& config = core::DeviceConfig::loadActive(),
                           QThread* ioThread = nullptr, bool engineProxy = false);
    ~DeviceService() override;

    // v2 引擎代理模式：不创建线程/协议服务/worker，仅把接口转发给 EngineFacade。
    bool isEngineProxy() const { return engineProxyMode_; }
    void bindEngineProxy(engine::EngineFacade* engine, quint32 key);
    quint32 engineKey() const { return engineKey_; }
    void deliverConnectedChanged(bool connected, const QString& detail);
    void deliverSampleWindowReady(quint64 captureId, int channel,
                                  const QVector<qint16>& samples);
    void deliverSampleWindowFailed(quint64 captureId, const QString& reason);

    // 发起 TCP 连接（异步，结果通过 connectedChanged 信号通知）。
    void connectTcp(const QString& host, quint16 port);
    // 以自定义帧协议连接串口（legacy 通信线程，固定 8N1）。
    void connectCustomSerial(const QString& portName, int baudRate);
    // 以 Modbus TCP 模式连接：按固定周期轮询输入寄存器（地址 0 起 6 个）。
    void connectModbusTcp(const QString& host, quint16 port, int unitId);
    // 以 Modbus RTU 模式连接串口。
    void connectModbusRtu(const QString& portName, int baudRate, int unitId);
    // 以 OPC UA 模式连接：订阅节点（默认 ns=1;s=Channel0..5），节点 0/1 为可写设定值。
    void connectOpcUa(const QString& endpoint);
    // 以 SCPI 仪器模式连接（SCPI-RAW over TCP，默认端口 5025）。
    void connectScpi(const QString& host, quint16 port, const QString& measureCommand,
                     int pollMs, double scale = 1.0);
    // 以 MQTT 3.1.1 客户端模式连接：订阅数据/应答/版本主题，向命令主题发布设定值。
    void connectMqtt(const QString& host, quint16 port, const QJsonObject& options);
    // 以 EtherNet/IP（CIP 显式报文）连接：周期 Read Tag 采样，Write Tag 下发设定值。
    void connectEip(const QString& host, quint16 port, const QJsonObject& options);
    // 以 SECS/GEM（HSMS-SS 主动模式）连接：Select → S1F13 → S1F3 轮询。
    void connectSecs(const QString& host, quint16 port, const QJsonObject& options);
    // 探针台控制（P0）：请求设备进入 Online-Remote。
    void probeRequestOnline();
    // 探针台安全命令（START/STOP/PAUSE/RESUME/ABORT），必须已处于 Remote。
    void probeSendCommand(const QString& cpName,
                          const QVector<QPair<QString, QString>>& params = {});
    // 配方下发（S7F3/S7F4）：PPID + 内容，结果通过 probeRecipeResult 通知。
    void probeDownloadRecipe(const QString& ppid, const QByteArray& content);
    // 终端消息（S10F3/S10F4）：向设备屏幕推送一行文本。
    void probeSendTerminalMessage(const QString& text);
    // 链路不可用（如缺少厂商 VISA 驱动）：只记录日志并通知连接失败。
    void reportLinkUnavailable(const QString& reason);
    // 主动断开（自动判断当前协议）。
    void disconnectDevice();

    // 断线自动重连（默认开启）：连接意外断开后按 1/2/4/8/16/30 秒退避重试。
    void setAutoReconnect(bool enabled) { autoReconnect_ = enabled; }
    bool autoReconnect() const { return autoReconnect_; }

    // 报文诊断：开启后把收发的 HEX 前 96 字节写入日志（低频排障用）。
    void setHexLogging(bool enabled) { hexLogging_ = enabled; }
    bool hexLogging() const { return hexLogging_; }

    // 心跳周期与超时（默认 5s / 15s）。超时按"多久没有入站数据"判定链路假死。
    void setHeartbeatTiming(int intervalMs, int timeoutMs);

    // 当前是否处于连接状态。
    bool isConnected() const;

    // 通道/采样率配置（界面用它显示通道名，测试引擎用它校验通道号）。
    const core::DeviceConfig& config() const { return config_; }

    // 暴露分块环形缓冲给界面消费（按需分配，后台链路只算摘要）。
    core::ChunkRingBuffer* ring();
    bool hasRing() const;

    // 统计快照（由收包 worker 每秒推送，这里返回值副本，可跨线程安全读取）。
    DeviceStats stats() const;

    // ---- ITestDevice 实现（供测试引擎调用）----
    bool sendCommand(test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status,
                     const QString& linkId = QString()) override;

    bool queryText(const QString& cmd, int timeoutMs,
                   QString* value, QString* errorMessage,
                   const QString& linkId = QString()) override;

    std::vector<std::int16_t> sampleWindow(int channel, int windowMs,
                                           const QString& linkId = QString()) override;

    // 异步采样：立即返回 captureId，结果通过 sampleWindowReady/Failed 信号回主线程。
    quint64 requestSampleWindow(int channel, int windowMs);
    void cancelSampleWindow(quint64 captureId);

    // 实际采样率：由当前激活的协议服务决定。
    int sampleRateHz(const QString& linkId = QString()) const override;

    // 实时闭环运动控制（motion 步骤）：仅自定义帧协议链路支持。
    test::MotionOutcome runMotion(const test::MotionSpec& spec,
                                  const QString& linkId) override;
    void abortMotion(const QString& linkId) override;

    // 链路健康（界面面板使用）：最近一次入站距今毫秒，从未收到返回 -1。
    qint64 lastInboundAgeMs() const;
    // 当前重连尝试次数（0 表示未在重连）。
    int reconnectAttempts() const;

signals:
    void connectedChanged(bool connected, const QString& detail);
    void logMessage(const QString& message);
    void summaryReady(const aegis::service::DeviceSummary& summary);
    void sampleWindowReady(quint64 captureId, int channel, const QVector<qint16>& samples);
    void sampleWindowFailed(quint64 captureId, const QString& reason);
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

private slots:
    // 收包 worker 每秒推送的统计快照。
    void onStatsSnapshot(const aegis::service::DeviceStats& stats);
    // 收包 worker 完成一次采样窗口。
    void onIngestCaptureFinished(quint64 captureId, int channel, bool ok, const QString& error);

private:
    static constexpr int kModeCount = 8;

    DeviceProtocolService* ensureService(ConnectionMode mode);
    void activateService(ConnectionMode mode, DeviceProtocolService* service);
    SecsDeviceService* activeSecsService() const;

    void onProtocolOpened(const QString& detail, const QString& logText);
    void onProtocolClosed(const QString& logText);
    void onProtocolError(const QString& logText);

    // 让收包 worker 输出不完整的一秒摘要（断线/析构时调用）。
    void flushIngestSummary();
    // 共享线程析构：在通信线程内释放所有客户端与收包 worker。
    void shutdownSharedThread();

    // 断线自动重连：安排一次重试（token 用于取消过期定时器）。
    void scheduleReconnect();
    // 用最近一次连接参数重新打开当前协议链路（不重置重试计数）。
    void reopen();
    // 关闭当前协议对应的通信对象。
    void closeCurrentLink();

    // ---- 链路心跳（EQ-03）----
    void startHeartbeat();
    void stopHeartbeat();
    void sendHeartbeat();

    core::DeviceConfig config_;

    // ---- v2 引擎代理模式 ----
    bool engineProxyMode_ = false;
    engine::EngineFacade* engineProxy_ = nullptr;
    quint32 engineKey_ = 0;

    QThread* thread_ = nullptr;                 // 共享通信线程（自建独占 / 线程池借用）
    bool borrowedThread_ = false;               // true：来自 IoThreadPool
    IngestWorker* ingest_ = nullptr;            // 共享收包/摘要/采集 worker
    CaptureStore captureStore_;                 // 采样窗口结果槽
    std::atomic<ConnectionMode> mode_{ConnectionMode::CustomProtocol};

    // 按连接模式惰性创建的独立协议服务；同一时间仅一个为激活状态。
    std::array<std::unique_ptr<DeviceProtocolService>, kModeCount> services_;
    DeviceProtocolService* activeService_ = nullptr;
    DeviceAckRegistry acks_;

    // 分块缓冲：单块最多 512 点，256 个槽位；按需分配（见 ring()）。
    std::unique_ptr<core::ChunkRingBuffer> ring_;
    std::atomic<core::ChunkRingBuffer*> ringPtr_{nullptr};
    std::atomic<bool> connected_{false};

    // ---- 统计快照（worker 每秒写入，主线程读取）----
    mutable std::mutex statsMutex_;
    DeviceStats statsCache_;

    // ---- 异步采样请求 ----
    std::atomic<quint64> nextCaptureId_{1};
    std::set<quint64> canceledCaptures_; // 主线程私有：已取消的异步请求
    std::mutex syncCaptureMutex_;
    std::set<quint64> syncCaptureIds_;

    // ---- 自动重连与报文诊断 ----
    bool autoReconnect_ = true;
    std::atomic<bool> hexLogging_{false};
    bool manualDisconnect_ = false;
    bool reconnectPending_ = false;
    int reconnectAttempt_ = 0;
    int reconnectToken_ = 0;

    // ---- 心跳 ----
    QTimer* heartbeatTimer_ = nullptr; // 周期检查（归属主线程）
    std::atomic<qint64> lastInboundMs_{0}; // 最近一次收到数据的时间（worker 写）
    int heartbeatIntervalMs_ = 5000;   // 心跳周期
    int heartbeatTimeoutMs_ = 15000;   // 无入站数据判定超时
};

} // namespace aegis::service
