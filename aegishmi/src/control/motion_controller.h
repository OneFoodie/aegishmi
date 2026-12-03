#pragma once // 头文件保护

#include "control/motion_types.h" // MotionRequest / MotionSnapshot / MotionPhase

#include <QMutex>
#include <QObject>
#include <QString>

#include <atomic>
#include <memory> // std::shared_ptr：门面与控制线程共享状态

namespace aegis::control {

class MotionLoop; // 控制循环实现（.cpp 内定义，QThread 子类，跑专用线程）

// =============================================================================
// 共享快照：MotionLoop 每个控制拍写入，门面/引擎随时可读（互斥锁保护）。
// =============================================================================
struct MotionSharedState {
    mutable QMutex mutex;
    MotionSnapshot data;
};

// =============================================================================
// 命令传递区：门面置位原子标志/写入请求，控制线程每拍检查后取走。
// 只有真正有命令时才碰互斥锁，控制拍开销恒定。
// =============================================================================
struct MotionCommandChannel {
    mutable QMutex mutex;
    bool connectPending = false;
    QString host;
    quint16 port = 0;
    bool disconnectPending = false;
    bool motionPending = false;
    MotionRequest request;
    std::atomic<bool> motionStop{false}; // 停止当前运动
    std::atomic<bool> stopFlag{false};   // 控制线程退出标志
};

// =============================================================================
// MotionController —— 实时闭环运动控制门面
//
// 线程模型：
//   - 本对象（门面）住在创建它的线程（DeviceService / 引擎线程）；
//   - 内部 MotionLoop（QThread，TimeCritical 优先级）运行控制循环：
//     不用 Qt 事件循环，"processEvents 搬运 socket 通知 + 控制拍 +
//     绝对截止时刻调度（粗睡+细自旋）"，周期 1ms；
//   - 对外接口全部异步（原子标志 + 互斥锁传递命令），不阻塞调用方；
//   - 快照经 MotionSharedState 互斥锁共享，任意线程可读。
//
// 控制结构（torqueMode）：
//   轨迹设定值 ──► 位置环 P(+速度前馈) ──► 速度环 PI ──► 加速度指令 ──► 设备
//        ▲                                                            │
//        └────────────── 反馈位置/速度 ◄───────────────────────────────┘
// velocityMode 时简化为：位置环输出直接作为速度指令下发（设备一阶跟随）。
//
// 保护：反馈看门狗（连续无反馈停机）、整体超时、指令限幅、到位判定。
// Windows 下控制线程调用 timeBeginPeriod(1)，保证 Sleep 粒度为 1ms。
// =============================================================================
class MotionController : public QObject {
    Q_OBJECT

public:
    explicit MotionController(QObject* parent = nullptr);
    ~MotionController() override;

    // 建立控制通道（异步，可重复调用；同地址已连接不重建）。
    void connectTo(const QString& host, quint16 port);
    // 关闭控制通道（异步）。
    void disconnectChannel();

    // 发起一次运动（异步，线程安全）。进行中的运动会被替换；
    // 通道未就绪时请求挂起，连接成功后自动开始。
    void startMotion(const MotionRequest& request);

    // 主动停止：发送 Stop 帧、输出置零，阶段变为 Stopped（Idle 时不变）。
    void stopMotion();

    // 当前快照（线程安全；未启动时返回 Idle 快照）。
    MotionSnapshot snapshot() const;

    // 是否处于 Connecting/Running（运动进行中）。
    bool isRunning() const;

signals:
    // 阶段变化（Settled / Faulted / Stopped ...），跨线程队列投递。
    void phaseChanged(aegis::control::MotionPhase phase);
    // 可展示日志（故障原因、连接事件）。
    void logMessage(const QString& message);

private:
    friend class MotionLoop;

    std::shared_ptr<MotionSharedState> shared_;
    std::shared_ptr<MotionCommandChannel> commands_;
    MotionLoop* loop_ = nullptr; // QThread 子类：控制线程本体，析构时 join
};

} // namespace aegis::control
