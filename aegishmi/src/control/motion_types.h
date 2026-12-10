#pragma once // 头文件保护

#include <QMetaType> // Q_DECLARE_METATYPE
#include <QString>

#include <cstdint> // std::uint64_t：统计计数

namespace aegis::control {

// =============================================================================
// 运动控制领域类型（引擎 / 设备服务 / 实时控制器共用）
//
// 与界面、协议帧无关：引擎只认这些结构，实时控制器负责把它们变成
// SetpointStream 帧发给设备，再把 FeedbackStream 收回来更新快照。
// =============================================================================

// 运动生命周期。只有 Settled 算成功；Faulted/Stopped 需要上层决定是否重试。
enum class MotionPhase : int {
    Idle,      // 未发起运动
    Connecting,// 已请求、等待控制通道就绪
    Running,   // 控制循环运行中
    Settled,   // 已到位（轨迹完成 + 位置/速度进入容差并保持 settleMs）
    Faulted,   // 故障（看门狗超时 / 断链 / 超时 / 设备故障位）
    Stopped,   // 被外部主动停止
};

// 一次运动请求（引擎 motion 步骤或界面手动点动都走这个结构）。
struct MotionRequest {
    int axis = 0;              // 轴号（当前单轴）
    double target = 0.0;       // 目标位置（计数）
    double maxVelocity = 20000.0; // 速度上限（计数/秒）
    double maxAccel = 100000.0;   // 加速度上限（计数/秒²）
    double maxJerk = 1000000.0;   // 加加速度上限（计数/秒³，S 曲线用）
    double tolerance = 20.0;      // 到位位置容差（计数）
    double velTolerance = 500.0;  // 到位速度容差（计数/秒）
    int settleMs = 200;           // 进入容差后需保持的时长
    int timeoutMs = 5000;         // 整体超时
    double watchdogMs = 5.0;      // 反馈看门狗：超过该时长无反馈判故障
    bool torqueMode = true;       // true=力矩级联（控制环在上位机）；false=速度模式
};

// 控制快照：实时线程每拍更新，引擎/界面跨线程读取（实现方负责加锁或用原子）。
struct MotionSnapshot {
    MotionPhase phase = MotionPhase::Idle;
    double setpoint = 0.0;          // 当前轨迹设定值
    double position = 0.0;          // 设备反馈位置
    double velocity = 0.0;          // 设备反馈速度
    double command = 0.0;           // 当前控制输出（力矩/速度指令）
    double followingError = 0.0;    // 本拍跟随误差 = setpoint - position
    double maxFollowingError = 0.0; // 本次运动的最大跟随误差（判定依据）
    double finalError = 0.0;        // 到位时的静差（Settled 后有效）

    // 运行统计（诊断闭环质量）
    std::uint64_t framesSent = 0;
    std::uint64_t framesReceived = 0;
    double jitterMaxUs = 0.0; // 控制周期最大抖动（微秒）
    double jitterAvgUs = 0.0;
    double rttMaxUs = 0.0;    // 设定值→反馈的最大往返延迟（微秒）
    double rttAvgUs = 0.0;

    QString fault; // Faulted 原因
};

inline const char* motionPhaseText(MotionPhase phase)
{
    switch (phase) {
    case MotionPhase::Idle: return "Idle";
    case MotionPhase::Connecting: return "Connecting";
    case MotionPhase::Running: return "Running";
    case MotionPhase::Settled: return "Settled";
    case MotionPhase::Faulted: return "Faulted";
    case MotionPhase::Stopped: return "Stopped";
    }
    return "Unknown";
}

} // namespace aegis::control

// 注册为 Qt 元类型：phaseChanged 信号跨线程（队列连接）投递时需要。
Q_DECLARE_METATYPE(aegis::control::MotionPhase)
Q_DECLARE_METATYPE(aegis::control::MotionSnapshot)
