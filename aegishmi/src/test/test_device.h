#pragma once // 头文件保护

#include "test/device_command.h"

#include <QDateTime>
#include <QString>
#include <QThread>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace aegis::test {

// =============================================================================
// ITestDevice —— 测试引擎依赖的设备抽象
//
// 为什么用抽象而不是直接调用 DeviceService？
//   - 单元测试可以注入 Mock，不需要真实设备/模拟器
//   - 以后换通信方式（TCP/串口/Modbus）不影响引擎
// =============================================================================

// =============================================================================
// motion 步骤的数据结构
//
// 与 control::MotionRequest / MotionSnapshot 对应，但定义在测试抽象层：
// 引擎只依赖这两个纯数据结构，不依赖具体的实时控制实现。
// =============================================================================
struct MotionSpec {
    int axis = 0;              // 轴号（0~255）
    int target = 0;            // 目标位置
    int maxVelocity = 20000;   // 速度上限
    int maxAccel = 100000;     // 加速度上限
    int maxJerk = 1000000;     // 加加速度上限（S 曲线）
    int tolerance = 20;        // 到位容差
    int settleMs = 200;        // 进入容差后需持续的时间
    int timeoutMs = 5000;      // 整体超时
    bool torqueMode = true;    // true = 力矩（加速度）闭环；false = 速度指令
};

struct MotionOutcome {
    bool ok = false;                // true = 在超时内到位（Settled）
    double finalError = 0.0;        // 到位后的最终误差
    double maxFollowingError = 0.0; // 全程最大跟随误差
    double rttMaxUs = 0.0;          // 反馈往返延迟峰值
    QString error;                  // 失败原因（ok = false 时非空）
};

class ITestDevice {
public:
    virtual ~ITestDevice() = default;

    // 下发命令并等待应答。
    //   command/channel/value：命令内容
    //   timeoutMs：等待应答的超时
    //   status：返回设备应答的状态码（0 表示成功）
    //   linkId：目标链路（空表示主链路），多链路设备据此路由
    // 返回 false 表示超时、断线或发送失败。
    virtual bool sendCommand(DeviceCommand command, int channel, int value,
                             int timeoutMs, quint8& status,
                             const QString& linkId = QString()) = 0;

    // 读取设备文本信息（主要用于固件/软件版本号）。
    //   cmd：查询命令；为空时由实现方选择协议默认命令
    //        （SCPI 为 *IDN?，自定义协议为 READ_VERSION）
    //   value：成功时写入设备返回的原始文本（已去掉首尾空白）
    //   linkId：目标链路（空表示主链路）
    // 返回 false 表示不支持该协议、超时或设备返回错误。
    virtual bool queryText(const QString& cmd, int timeoutMs,
                           QString* value, QString* errorMessage,
                           const QString& linkId = QString()) = 0;

    // 采集指定通道在 windowMs 时间窗口内的所有采样值。
    // 实现方负责阻塞到窗口结束并返回数据；数据不足（掉线）时返回空或少量数据。
    //   linkId：目标链路（空表示主链路），多链路设备据此路由到对应链路采集
    virtual std::vector<std::int16_t> sampleWindow(int channel, int windowMs,
                                                   const QString& linkId = QString()) = 0;

    // 指定链路的实际采样率（Hz）。自定义协议为 10kHz，Modbus 轮询为 50Hz。
    // 引擎用它判断"采样窗口内应收到多少点"，避免用固定 10kHz 误判 Modbus 数据不足。
    virtual int sampleRateHz(const QString& linkId = QString()) const = 0;

    // 单点测量：等待一个采样周期后返回该通道的平均值（辅助链路常用）。
    // 默认实现基于 sampleWindow，各协议无需单独实现。
    //   timeoutMs：最长等待，<=0 时按一个采样周期计算
    // 窗口至少 20ms：照顾定时器抖动，避免 10kHz 链路在 10ms 窗口内一帧都没收到。
    virtual bool measureOnce(int channel, int timeoutMs, double* value,
                             QString* errorMessage, const QString& linkId = QString())
    {
        const int rate = sampleRateHz(linkId);
        int windowMs = std::max(20, 1000 / std::max(1, rate));
        if (timeoutMs > 0)
            windowMs = std::min(windowMs, timeoutMs);
        windowMs = std::max(10, windowMs);

        const std::vector<std::int16_t> samples = sampleWindow(channel, windowMs, linkId);
        if (samples.empty()) {
            if (errorMessage != nullptr)
                *errorMessage = QStringLiteral("单点测量未采集到数据");
            return false;
        }

        double sum = 0.0;
        for (const auto sample : samples)
            sum += sample;
        if (value != nullptr)
            *value = sum / static_cast<double>(samples.size());
        return true;
    }

    // ---- 实时闭环运动控制（motion 步骤）----
    // 同步执行一次运动直到到位/故障/超时（引擎线程阻塞，控制由独立线程完成）。
    // 默认实现返回"不支持"，仅自定义帧协议链路覆写。
    virtual MotionOutcome runMotion(const MotionSpec& spec, const QString& linkId)
    {
        Q_UNUSED(spec)
        Q_UNUSED(linkId)
        MotionOutcome outcome;
        outcome.error = QStringLiteral("当前链路不支持运动控制");
        return outcome;
    }

    // 立即停止进行中的运动（引擎收到停止请求时调用；无运动时无副作用）。
    virtual void abortMotion(const QString& linkId = QString())
    {
        Q_UNUSED(linkId)
    }
};

// =============================================================================
// ITestClock —— 时间抽象
//
// 引擎里的 delay 与耗时统计都走这个接口。
// 测试时注入 MockClock 可以把 300ms 等待变成"瞬间完成 + 虚拟时间前进"，
// 既快又不会因为机器负载导致时序波动。
// =============================================================================
class ITestClock {
public:
    virtual ~ITestClock() = default;
    virtual void sleepMs(int ms) = 0;
    virtual qint64 nowMs() = 0;
};

// 生产环境使用的真实时钟。
class RealClock final : public ITestClock {
public:
    void sleepMs(int ms) override
    {
        if (ms > 0)
            QThread::msleep(static_cast<unsigned long>(ms));
    }

    qint64 nowMs() override { return QDateTime::currentMSecsSinceEpoch(); }
};

} // namespace aegis::test
