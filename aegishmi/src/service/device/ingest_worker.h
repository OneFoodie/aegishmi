#pragma once // 头文件保护

#include "core/chunk_ring_buffer.h" // 分块环形缓冲（SPSC 生产端）
#include "core/device_config.h"     // 通道数/校准/采样率
#include "protocol/frame_codec.h"   // 自定义帧解码器
#include "service/device/device_stats.h"   // 运行统计快照
#include "service/device/device_summary.h" // 1 秒摘要

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QVector>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

namespace aegis::service {

// =============================================================================
// CaptureResult / CaptureStore —— 采样窗口的跨线程结果槽
//
// worker 完成一次窗口采集后写入 store 并唤醒等待者：
//   - 同步调用（测试引擎/测试代码）：在调用线程等待 condition_variable 后取走；
//   - 异步调用（界面）：worker 发 captureFinished 信号，主线程再取走。
// 同一个 id 只会被一方取走，取走即擦除，避免堆积。
// =============================================================================
struct CaptureResult {
    quint64 id = 0;
    int channel = -1;
    bool ok = false;
    QString error;
    qint64 createdMs = 0;                  // 写入时间（用于清理未消费结果）
    std::vector<std::int16_t> samples;     // 窗口内该通道的采样值
};

struct CaptureStore {
    std::mutex mutex;
    std::condition_variable cv;
    std::map<quint64, CaptureResult> results;

    bool take(quint64 id, CaptureResult& out)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = results.find(id);
        if (it == results.end())
            return false;
        out = std::move(it->second);
        results.erase(it);
        return true;
    }

    // 丢弃长期未被消费的结果，防止异步调用方不处理导致内存增长。
    void prune(qint64 nowMs, qint64 keepMs)
    {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto it = results.begin(); it != results.end();) {
            if (nowMs - it->second.createdMs > keepMs)
                it = results.erase(it);
            else
                ++it;
        }
    }
};

// =============================================================================
// IngestWorker —— 链路收包线程内的唯一"生产者"
//
// 线程约定：
//   - 对象由 DeviceService 创建后 moveToThread(&thread_)，与各协议客户端同线程；
//   - TcpTransport/Modbus/OPC UA/SCPI/MQTT/EIP 的入站信号以 DirectConnection 调用本类槽；
//   - 只有 ChunkRingBuffer::push 和低频信号 emit 会跨线程，其余状态均为线程私有。
// =============================================================================
class IngestWorker : public QObject {
    Q_OBJECT

public:
    IngestWorker(const core::DeviceConfig& config,
                 std::atomic<core::ChunkRingBuffer*>* ring,
                 std::atomic<qint64>* lastInboundMs,
                 std::atomic<bool>* hexLogging,
                 CaptureStore* captureStore,
                 QObject* parent = nullptr);

public slots:
    // 自定义帧协议：原始字节（可能包含 0/1/多帧）。
    void onBytes(const QByteArray& data);
    // Modbus TCP/RTU：一批寄存器值。
    void onRegisters(const QVector<quint16>& registers);
    // OPC UA / SCPI / MQTT / EtherNet/IP：一行标量值。
    void onScalarValues(const QVector<double>& values);
    // SCPI 周期查询：仪器原始值按 scale 换算后写入 CH0。
    void onScpiMeasurement(double value, double scale);

    // 新建连接时重置相对时间轴（Modbus/标量协议用）。
    void resetSession();
    // 输出当前不完整的一秒摘要，并刷新统计快照。
    void flushSummary();

    // 采样窗口：开始/取消。
    void beginCapture(quint64 id, int channel, int windowMs);
    void cancelCapture(quint64 id);

signals:
    void summaryReady(const aegis::service::DeviceSummary& summary);
    void statsSnapshot(const aegis::service::DeviceStats& stats);
    void infoFrame(quint16 seq, const QByteArray& text);
    void ackFrame(quint16 seq, quint8 status);
    void logMessage(const QString& message);
    void captureFinished(quint64 id, int channel, bool ok, const QString& error);

private:
    bool pushChunk(std::uint32_t timestampMs, float startSec,
                   const std::int16_t* interleaved, int pointCount);
    void applyCalibration(std::vector<std::int16_t>& samples) const;
    void accumulateSummary(const std::int16_t* interleaved, int pointCount);
    void publishStats();
    void maybePublishStats();
    void touchInbound();
    void collectCapture(const std::int16_t* interleaved, int pointCount);
    void finishCapture(quint64 id, bool ok, const QString& error, bool allowGrace = false);
    void appendHexLog(const char* prefix, const QByteArray& data);

    core::DeviceConfig config_;
    // SPSC 生产端指针：缓冲按需分配，未分配时为 nullptr（背景链路只算摘要）。
    // 用原子指针发布，保证主线程创建/销毁缓冲与 worker 读取之间的可见性。
    std::atomic<core::ChunkRingBuffer*>* ring_ = nullptr;
    std::atomic<qint64>* lastInboundMs_ = nullptr;
    std::atomic<bool>* hexLogging_ = nullptr;
    CaptureStore* captureStore_ = nullptr;

    protocol::FrameCodec codec_;
    DeviceStats stats_;                          // 线程私有
    qint64 lastStatsPublishMs_ = 0;
    qint64 lastHexLogMs_ = 0;
    qint64 lastMismatchLogMs_ = 0;
    qint64 modbusStartMs_ = 0;                   // 相对时间轴起点

    // ---- 1 秒摘要累加器（线程私有）----
    qint64 summarySec_ = -1;
    QVector<double> summarySum_;
    QVector<int> summaryCount_;
    QVector<int> summaryMin_;
    QVector<int> summaryMax_;

    // ---- 采样窗口（线程私有；结果通过 captureStore_ 交接）----
    struct CaptureSession {
        quint64 id = 0;
        int channel = -1;
        bool active = false;
        bool graceUsed = false;   // 空窗口是否已用过一次宽限
        int windowMs = 1;
        std::chrono::steady_clock::time_point deadline;
        std::vector<std::int16_t> samples;
    } capture_;
};

} // namespace aegis::service
