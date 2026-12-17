#pragma once // 头文件保护

#include "core/chunk_ring_buffer.h" // 分块环形缓冲
#include "core/device_config.h"     // 设备通道配置
#include "protocol/frame.h"         // 协议常量
#include "service/device_stats.h"   // 运行统计快照
#include "service/device_summary.h" // 1 秒摘要
#include "service/ingest_worker.h"  // 收包/解包 worker 与采样结果槽
#include "test/test_device.h"       // ITestDevice：测试引擎依赖的设备抽象

#include <QHash>       // 待决应答表：按序号索引
#include <QJsonObject> // 协议专属参数（MQTT topic 等）
#include <QObject>  // Qt 对象基类（信号槽）
#include <QPair>    // S2F41 CPVAL 参数对
#include <QString>  // 日志/状态文本
#include <QStringList> // 探针台文本状态（Lot/Wafer/Recipe）
#include <QThread>  // 工作线程：承载 TCP 通信
#include <QVector>  // Modbus 寄存器值

#include <atomic>             // 原子变量：连接状态、命令序号、链路活性
#include <condition_variable> // 等待命令应答
#include <cstdint>            // 定宽整数
#include <memory>             // 按需分配的环形缓冲
#include <mutex>              // 保护应答状态与统计快照
#include <set>                // 已取消的异步采样请求
#include <vector>             // 采集到的采样值

class QTimer; // 心跳定时器（定义在 .cpp，避免头文件引入 QtCore 细节）

namespace aegis::infra {
class TcpTransport;    // 前置声明，避免头文件互相包含
class ModbusTcpClient; // Modbus TCP 主站
class ModbusRtuClient; // Modbus RTU 主站（串口）
class OpcUaClient;     // OPC UA 客户端
class ScpiClient;      // SCPI 仪器客户端（TCP）
class MqttClient;      // MQTT 3.1.1 客户端（TCP）
class EipClient;       // EtherNet/IP CIP 显式报文客户端
class SecsClient;      // SECS/GEM（HSMS-SS）半导体设备客户端
}

namespace aegis::control {
class MotionController; // 实时闭环运动控制门面（懒创建，仅自定义帧协议）
}

namespace aegis::engine {
class EngineFacade; // v2 引擎门面（代理模式使用）
}

namespace aegis::service {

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
// DeviceService —— 设备业务服务（核心协调者）
//
// 职责：
//   1. 管理通信对象与收包 worker 的生命周期、线程归属、断线重连
//   2. 向 IngestWorker 投递原始字节/寄存器/标量值，由 worker 完成解包与入库
//   3. 维护命令应答的事务等待与超时
//   4. 维护连接状态、统计快照，并通过信号通知界面
//
// 线程模型：
//   - DeviceService 本身住在主线程（UI 线程）
//   - 各协议客户端与 IngestWorker 被 moveToThread 到 thread_
//   - 入站数据在 thread_ 内同线程直连 IngestWorker，不再回主线程解包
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

    // v2 引擎代理模式：不创建线程/客户端/worker，仅把接口转发给 EngineFacade。
    bool isEngineProxy() const { return engineProxyMode_; }
    void bindEngineProxy(engine::EngineFacade* engine, quint32 key);
    quint32 engineKey() const { return engineKey_; }
    void deliverConnectedChanged(bool connected, const QString& detail);
    void deliverSampleWindowReady(quint64 captureId, int channel,
                                  const QVector<qint16>& samples);
    void deliverSampleWindowFailed(quint64 captureId, const QString& reason);

    // 发起 TCP 连接（异步，结果通过 connectedChanged 信号通知）。
    void connectTcp(const QString& host, quint16 port);
    // 以 Modbus TCP 模式连接：按固定周期轮询输入寄存器（地址 0 起 6 个）。
    void connectModbusTcp(const QString& host, quint16 port, int unitId);
    // 以 Modbus RTU 模式连接串口。
    void connectModbusRtu(const QString& portName, int baudRate, int unitId);
    // 以 OPC UA 模式连接：订阅节点（默认 ns=1;s=Channel0..5），节点 0/1 为可写设定值。
    void connectOpcUa(const QString& endpoint);
    // 以 SCPI 仪器模式连接（SCPI-RAW over TCP，默认端口 5025）。
    // measureCommand 为周期查询命令（如 MEAS:VOLT:DC?），结果写入 CH0；
    // scale 用于把仪器单位换算成通道单位（如 V → mV 填 1000）。
    void connectScpi(const QString& host, quint16 port, const QString& measureCommand,
                     int pollMs, double scale = 1.0);
    // 以 MQTT 3.1.1 客户端模式连接：订阅数据/应答/版本主题，向命令主题发布设定值。
    void connectMqtt(const QString& host, quint16 port, const QJsonObject& options);
    // 以 EtherNet/IP（CIP 显式报文）连接：周期 Read Tag 采样，Write Tag 下发设定值。
    void connectEip(const QString& host, quint16 port, const QJsonObject& options);
    // 以 SECS/GEM（HSMS-SS 主动模式）连接：Select → S1F13 → S1F3 轮询，
    // 接收 S6F11 事件与 S5F1 报警；options 见 infra/secs_client.h。
    void connectSecs(const QString& host, quint16 port, const QJsonObject& options);
    // 探针台控制（P0）：请求设备进入 Online-Remote。
    void probeRequestOnline();
    // 探针台安全命令（START/STOP/PAUSE/RESUME/ABORT），必须已处于 Remote。
    // params 为 S2F41 的 CPVAL 参数（如 LOTID / WAFERID / PPID）。
    void probeSendCommand(const QString& cpName,
                          const QVector<QPair<QString, QString>>& params = {});
    // 配方下发（S7F3/S7F4）：PPID + 内容，结果通过 probeRecipeResult 通知。
    void probeDownloadRecipe(const QString& ppid, const QByteArray& content);
    // 终端消息（S10F3/S10F4）：向设备屏幕推送一行文本。
    void probeSendTerminalMessage(const QString& text);
    // 链路不可用（如缺少厂商 VISA 驱动）：只记录日志并通知连接失败，
    // 不影响其它设备/链路的运行。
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

    // 暴露分块环形缓冲给界面消费。
    // 按需分配：首次访问才创建（只有被界面观察/测试的链路才占波形缓冲内存），
    // 后台链路只要没人访问就只算摘要，不分配缓冲。
    // 线程约定：只能在主线程调用（界面定时器/测试主线程）。
    core::ChunkRingBuffer* ring();
    bool hasRing() const;

    // 统计快照（由收包 worker 每秒推送，这里返回值副本，可跨线程安全读取）。
    DeviceStats stats() const;

    // ---- ITestDevice 实现（供测试引擎调用）----
    // 下发命令并同步等待应答；返回 false 表示超时/未连接。
    // 注意：该函数会在引擎线程中阻塞，内部用条件变量等待，不占用 UI 线程。
    bool sendCommand(test::DeviceCommand command, int channel, int value,
                     int timeoutMs, quint8& status,
                     const QString& linkId = QString()) override;

    // 读取设备版本号：SCPI 默认 *IDN?；自定义协议发 ReadVersion 命令；
    // Modbus 读保持寄存器 0x0100 起 12 个（24 字节 ASCII）；OPC UA 读 ns=1;s=FirmwareVersion。
    bool queryText(const QString& cmd, int timeoutMs,
                   QString* value, QString* errorMessage,
                   const QString& linkId = QString()) override;

    // 采集指定通道在 windowMs 内的所有采样点；函数内部阻塞到窗口结束。
    // 线程约定：只允许在测试引擎/测试线程调用，禁止在 UI 线程调用（会阻塞界面）。
    // linkId 由 DeviceManager 的路由对象消费，单个 DeviceService 只负责自己那条链路。
    std::vector<std::int16_t> sampleWindow(int channel, int windowMs,
                                           const QString& linkId = QString()) override;

    // 异步采样：立即返回 captureId，结果通过 sampleWindowReady/Failed 信号回主线程。
    // windowMs 结束后由 worker 收尾；界面/日常点检使用该接口，避免阻塞 UI。
    quint64 requestSampleWindow(int channel, int windowMs);
    void cancelSampleWindow(quint64 captureId);

    // 实际采样率：自定义协议取设备配置，Modbus TCP 50Hz、RTU 20Hz、OPC UA 10Hz（订阅发布）。
    int sampleRateHz(const QString& linkId = QString()) const override;

    // 实时闭环运动控制（motion 步骤）：仅自定义帧协议链路支持。
    // 同步执行直到到位/故障/超时；闭环由独立 1kHz 控制线程完成。
    test::MotionOutcome runMotion(const test::MotionSpec& spec,
                                  const QString& linkId) override;
    // 立即停止进行中的运动（无运动时无副作用）。
    void abortMotion(const QString& linkId) override;

    // 链路健康（界面面板使用）：最近一次入站距今毫秒，从未收到返回 -1。
    qint64 lastInboundAgeMs() const;
    // 当前重连尝试次数（0 表示未在重连）。
    int reconnectAttempts() const;

signals:
    // 连接状态变化；detail 是给界面显示的文本（"已连接"/"未连接"）。
    void connectedChanged(bool connected, const QString& detail);
    // 一条可展示给用户的日志。
    void logMessage(const QString& message);
    // 每满一秒的通道摘要（min/max/avg/count），供趋势存储。
    void summaryReady(const aegis::service::DeviceSummary& summary);
    // 异步采样完成/失败（从收包线程转发到主线程）。
    void sampleWindowReady(quint64 captureId, int channel, const QVector<qint16>& samples);
    void sampleWindowFailed(quint64 captureId, const QString& reason);
    // 探针台（SECS/GEM）事件：单点测试完成（pass=false 表示该点失败）。
    void probeEvent(int waferNo, int dieX, int dieY, bool pass);
    // 探针台实时指标：卡盘温度、接触电阻、当前点位（来自 S1F3 采集值）。
    void probeMetrics(double chuckTemp, double contactR, int waferNo, int dieX, int dieY);
    // 探针台 S1F3 原始状态：numbers 与 texts 与 SVID 列表顺序对应。
    void probeStatus(const QVector<double>& numbers, const QStringList& texts);
    // 探针台报警（S5F1）：set=true 报警发生，false 清除。
    void probeAlarm(quint32 alid, bool set, const QString& text);
    // 探针台控制结果：ONLINE 请求与远程命令。
    void probeOnlineResult(bool accepted, quint8 ack);
    void probeCommandResult(const QString& cpName, bool accepted, const QString& detail);
    void probeRecipeResult(const QString& ppid, bool accepted, quint8 ackc7);
    // 配方回读校验（S7F5/S7F6）：match=false 时 detail 说明差异。
    void probeRecipeVerified(const QString& ppid, bool match, const QString& detail);
    // 终端消息：设备推送（S10F1/S10F3）与上位机下发结果（S10F4）。
    void probeTerminalMessage(const QString& text);
    void probeTerminalSent(bool accepted);

private slots:
    // 写操作完成（Modbus 写寄存器 / OPC UA 写节点），用于唤醒 sendCommand。
    void onWriteCompleted(quint16 transaction, bool ok, quint8 status);
    // Modbus 读保持寄存器完成（版本号），用于唤醒 queryText。
    void onModbusReadCompleted(quint16 transaction, bool ok, const QVector<quint16>& registers);
    // OPC UA 读字符串节点完成（版本号），用于唤醒 queryText。
    void onOpcUaReadCompleted(quint16 transaction, bool ok, const QString& text);
    // SCPI 查询完成（transaction 为 0 表示周期轮询，不参与命令应答）。
    void onScpiQueryCompleted(quint16 transaction, bool ok, const QString& response);
    // 自定义协议的 Info/Ack 帧（由收包 worker 解包后转来），唤醒命令等待者。
    void onCustomInfoFrame(quint16 seq, const QByteArray& text);
    void onCustomAckFrame(quint16 seq, quint8 status);
    // 收包 worker 每秒推送的统计快照。
    void onStatsSnapshot(const aegis::service::DeviceStats& stats);
    // 收包 worker 完成一次采样窗口。
    void onIngestCaptureFinished(quint64 captureId, int channel, bool ok, const QString& error);

private:
    // ---- 命令应答（按序号精确匹配）----
    // 发送前登记等待槽，收到应答后投递结果，超时则清理，避免残留。
    void registerAck(quint16 seq);
    // 等待指定序号的应答；超时返回 false，并回收等待槽。
    bool waitForAck(quint16 seq, int timeoutMs, quint8* status, QString* text);
    // 把应答投递给等待该序号的线程；无等待者则丢弃。
    void deliverAck(quint16 seq, quint8 status, const QString& text);

    // 让收包 worker 输出不完整的一秒摘要（断线/析构时调用）。
    void flushIngestSummary();
    // 共享线程析构：在通信线程内摘除所有对象并停用波形缓冲，避免悬空回调。
    void shutdownSharedThread();

    // 断线自动重连：安排一次重试（token 用于取消过期定时器）。
    void scheduleReconnect();
    // 用最近一次连接参数重新打开链路（不重置重试计数）。
    void reopen();
    // 关闭当前协议对应的通信对象（不改变重连/手动断开标记）。
    void closeCurrentLink();

    // ---- 链路心跳（EQ-03）----
    // 连接建立后每 5 秒检查一次：自定义协议主动发 Ping 帧；
    // 任意协议超过 15 秒没有任何入站数据即判定链路假死，走断线重连流程。
    void startHeartbeat();
    void stopHeartbeat();
    void sendHeartbeat();

    core::DeviceConfig config_; // 通道数/采样率/通道名

    // ---- v2 引擎代理模式 ----
    bool engineProxyMode_ = false;
    engine::EngineFacade* engineProxy_ = nullptr;
    quint32 engineKey_ = 0;

    QThread* thread_ = nullptr;                         // 通信线程（自建独占 / 线程池借用）
    bool borrowedThread_ = false;                       // true：来自 IoThreadPool，析构只释放引用
    IngestWorker* ingest_ = nullptr;                    // 收包/解包/摘要/采集（归属通信线程）
    CaptureStore captureStore_;                         // 采样窗口结果槽（worker 写，主线程/引擎线程读）
    infra::TcpTransport* transport_ = nullptr;          // 自定义协议通信对象（归属 thread_）
    infra::ModbusTcpClient* modbus_ = nullptr;          // Modbus TCP 主站（归属 thread_）
    infra::ModbusRtuClient* rtu_ = nullptr;             // Modbus RTU 主站（归属 thread_）
    infra::OpcUaClient* opcua_ = nullptr;               // OPC UA 客户端（归属 thread_）
    infra::ScpiClient* scpi_ = nullptr;                 // SCPI 仪器客户端（归属 thread_）
    infra::MqttClient* mqtt_ = nullptr;                 // MQTT 客户端（归属 thread_）
    infra::EipClient* eip_ = nullptr;                   // EtherNet/IP 客户端（归属 thread_）
    infra::SecsClient* secs_ = nullptr;                 // SECS/GEM 客户端（归属 thread_）
    std::atomic<ConnectionMode> mode_{ConnectionMode::CustomProtocol};
    // 实时运动控制（motion 步骤首个调用时才创建，避免每台设备都开 1kHz 线程）。
    control::MotionController* motion_ = nullptr;
    // 分块缓冲：单块最多 512 点，256 个槽位（约 2.5 秒 @10kHz）。
    // 32 通道时约 8 MB，6 通道时约 1.5 MB。按需分配（见 ring()）。
    std::unique_ptr<core::ChunkRingBuffer> ring_;
    std::atomic<core::ChunkRingBuffer*> ringPtr_{nullptr}; // worker 读取的发布指针
    std::atomic<bool> connected_{false};                // 当前连接状态（跨线程读取）

    // ---- 统计快照（worker 每秒写入，主线程读取）----
    mutable std::mutex statsMutex_;
    DeviceStats statsCache_;

    // ---- 异步采样请求 ----
    std::atomic<quint64> nextCaptureId_{1};
    std::set<quint64> canceledCaptures_; // 主线程私有：已取消的异步请求
    // 同步等待中的采样 id：主线程收到 captureFinished 时跳过取走，
    // 由等待线程自行取数，避免两边竞争同一个结果。
    std::mutex syncCaptureMutex_;
    std::set<quint64> syncCaptureIds_;

    // ---- 命令应答等待 ----
    std::atomic<std::uint16_t> nextSeq_{1}; // 命令帧序号
    std::mutex ackMutex_;                   // 保护待决应答表
    std::condition_variable ackCv_;         // 收到应答时唤醒等待线程
    // 单个等待槽：序号 -> 该次请求的结果。
    struct AckSlot {
        bool received = false;
        quint8 status = 0xFF;
        QString text;
    };
    // 待决应答表。同一链路可能同时有测试命令、版本查询在途，
    // 按序号精确定位，避免后发起者覆盖先发起者的应答。
    QHash<quint16, AckSlot> pendingAcks_;

    // ---- 自动重连与报文诊断 ----
    bool autoReconnect_ = true;
    std::atomic<bool> hexLogging_{false}; // worker 读取，主线程写入
    bool manualDisconnect_ = false;
    bool reconnectPending_ = false;   // 已有一次重连在排队，避免重复定时
    int reconnectAttempt_ = 0;
    int reconnectToken_ = 0;          // 每次安排/取消都会自增，过期定时器自动失效
    QString lastHost_;
    quint16 lastPort_ = 0;
    int lastUnitId_ = 1;
    QString lastSerialPort_;
    int lastBaudRate_ = 115200;
    QString lastEndpoint_;
    QString lastScpiQuery_ = QStringLiteral("MEAS:VOLT:DC?");
    int lastScpiPollMs_ = 100;
    std::atomic<double> lastScpiScale_{1.0};
    QJsonObject lastMqttOptions_;
    int lastMqttRateHz_ = 10;
    QJsonObject lastEipOptions_;
    QJsonObject lastSecsOptions_; // SECS 连接参数（设备 ID/SVID/CEID 等）
    int lastEipRateHz_ = 10;

    // ---- 心跳 ----
    QTimer* heartbeatTimer_ = nullptr; // 周期检查（归属主线程）
    std::atomic<qint64> lastInboundMs_{0}; // 最近一次收到数据的时间（worker 写，主线程读）
    int heartbeatIntervalMs_ = 5000;   // 心跳周期
    int heartbeatTimeoutMs_ = 15000;   // 无入站数据判定超时
};

} // namespace aegis::service
