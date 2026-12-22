#pragma once // 头文件保护

#include "service/device/device_manager.h" // DeviceSpec（结果实例化用）

#include <QObject>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QVector>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

class QTimer; // 扫描心跳定时器（定义在 .cpp）

namespace aegis::service {

// =============================================================================
// DiscoveryTarget —— 一次探测目标（协议 + 地址 + 端口）
// =============================================================================
struct DiscoveryTarget {
    QString protocol;   // custom / modbusTcp / modbusRtu / scpi / mqtt / opcUa / ethernetIp
    QString host;       // IP、主机名或串口名（COM3）
    quint16 port = 0;   // 0 表示使用该协议的默认端口
    int unitId = 1;     // Modbus 站号
};

// =============================================================================
// DiscoveryResult —— 探测结果（只读探测得到的身份信息）
// =============================================================================
struct DiscoveryResult {
    QString protocol;
    QString host;
    quint16 port = 0;
    int unitId = 1;
    QString vendor;
    QString model;
    QString version;
    QString serial;
    QString endpoint;      // OPC UA 端点（可选）
    double confidence = 0.0; // 置信度：0~1，协议有效应答越高
    bool reachable = false;

    // 去重键：protocol + host + port + serial。
    QString key() const;
};

// =============================================================================
// DiscoveryService —— 发现式入网
//
// 探测方式（全部只读，不写 PLC/设备）：
//   EtherNet/IP UDP 44818 ListIdentity → 厂商/型号/版本/序列号
//   Modbus TCP 502 FC43/14              → 厂商/型号/版本
//   SCPI 5025 *IDN?                     → 厂商/型号/序列号/固件
//   MQTT 1883 retained aegis/discovery/+→ 自报 id/型号
//   OPC UA 4840 建连                    → endpoint
//   自定义帧 9527 ReadVersion           → 版本
//   串口 QSerialPortInfo                 → COM 口/描述
//
// 调度：QThreadPool 32 线程 + 令牌桶限速（默认 200 连接/秒），可取消；
// 结果按 key 去重后通过 resultReady 逐个回主线程。
// 生命周期：所有方法在对象所属线程（主线程）调用；析构会等待探测线程收尾。
// =============================================================================
class DiscoveryService : public QObject {
    Q_OBJECT

public:
    explicit DiscoveryService(QObject* parent = nullptr);
    ~DiscoveryService() override;

    // 白/黑名单：支持 * 通配符（如 192.168.1.*）。白名单非空时只探测命中项；
    // 黑名单优先于白名单。
    void setWhitelist(const QStringList& patterns) { whitelist_ = patterns; }
    void setBlacklist(const QStringList& patterns) { blacklist_ = patterns; }

    // 连接建立速率上限（令牌桶），默认 200 次/秒。
    void setMaxConnectionsPerSecond(int perSecond);
    // 覆盖单次探测超时（毫秒）；0 表示按各协议默认值。
    void setTimeoutMs(int ms) { timeoutMs_ = ms; }

    // 开始扫描一批目标（会先取消上一轮）。
    void scan(const QVector<DiscoveryTarget>& targets);
    // 取消当前扫描：未开始的任务直接丢弃，进行中的任务超时后退出。
    void cancel();

    // 枚举本机串口（免网络探测，可直接加入 scan）。
    static QVector<DiscoveryTarget> serialTargets();

    // 把探测结果实例化成设备配置（id 为空时自动生成稳定 id）。
    static DeviceSpec makeSpec(const DiscoveryResult& result, const QString& id = QString());
    // 原子写入 fleet.d/<id>.json（QSaveFile：写临时文件后原子替换）。
    static bool writeFleetDevice(const QString& fleetDir, const DeviceSpec& spec,
                                 QString* error = nullptr);

signals:
    void resultReady(const aegis::service::DiscoveryResult& result);
    void progress(int done, int total);
    void finished(int found, bool canceled);
    void logMessage(const QString& message);

private:
    friend class DiscoveryProbe;

    void probe(const DiscoveryTarget& target, int generation);
    void throttle(int generation);
    bool isCanceled(int generation) const
    {
        return canceledGeneration_.load(std::memory_order_relaxed) == generation;
    }
    bool hostAllowed(const QString& host) const;
    void publishResult(const DiscoveryResult& result, int generation);
    void finishOne(int generation);
    int foundCount() const;

    QThreadPool pool_;
    QStringList whitelist_;
    QStringList blacklist_;
    int timeoutMs_ = 0;

    // 令牌桶
    std::mutex rateMutex_;
    std::condition_variable rateCv_;
    double tokens_ = 200.0;
    std::chrono::steady_clock::time_point lastRefill_ = std::chrono::steady_clock::now();
    std::atomic<int> ratePerSecond_{200};

    // 轮次与进度：generation 防止上一轮迟到任务污染本轮计数。
    std::atomic<int> generation_{0};
    std::atomic<int> canceledGeneration_{-1};
    std::atomic<int> done_{0};
    int total_ = 0;

    mutable std::mutex resultsMutex_;
    QVector<DiscoveryResult> results_;
    QVector<QString> resultKeys_;

    // 扫描心跳：每 2 秒打一行进度日志，用于区分"主线程卡死"与"进程被外部结束"。
    QTimer* heartbeat_ = nullptr;
    std::atomic<int> publishedCount_{0};
};

} // namespace aegis::service

Q_DECLARE_METATYPE(aegis::service::DiscoveryResult)
