#include "control/motion_controller.h"

#include "control/pid.h"          // 位置环/速度环
#include "control/trajectory.h"   // S 曲线轨迹
#include "protocol/frame.h"       // Setpoint/Feedback 负载与编解码
#include "protocol/frame_codec.h" // 帧编解码

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QMutexLocker>
#include <QTcpSocket>
#include <QThread>

#include <algorithm> // std::clamp / std::max
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <thread>

#ifdef Q_OS_WIN
// timeBeginPeriod：把系统时钟粒度提到 1ms，保证控制线程 sleep 精度。
// NOMINMAX 必须在 windows.h 之前：避免 min/max 宏破坏 std::min/max/std::clamp。
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>
#endif

namespace aegis::control {

namespace {

using protocol::FeedbackPayload;
using protocol::Frame;
using protocol::FrameCodec;
using protocol::FrameType;
using protocol::SetpointPayload;
using protocol::StreamMode;

// ---- 控制周期与保护 ----
constexpr double kPeriodSeconds = 0.001;              // 1kHz
// 首帧反馈之前的启动宽限：连接建立/设备唤醒/线程调度可能让第一帧往返超过
// watchdogMs，这段窗口内不按看门狗判定，持续无反馈仍由整体超时兜底。
constexpr qint64 kFirstFeedbackGraceNs = 100'000'000LL; // 100ms
constexpr qint64 kConnectTimeoutNs = 3'000'000'000LL; // 控制通道连接 3s 超时
constexpr double kMaxDtSeconds = 0.05;                // dt 钳位：防调度卡顿导致积分爆炸

// ---- 级联 PID 增益（与模拟器轴模型配套，见 fleet_server.cpp）----
// 速度环（内环）：对象 dv/dt = acc - damp*v（damp=2），Kp=100 → 极点≈-102（tau≈10ms）；
// 位置环（外环）：Kp=20 → 带宽 20rad/s，与内环分离约 5 倍，保证稳定。
// velocity 模式下设备一阶跟随（tau=10ms），位置环直接闭合，同样稳定。
constexpr double kPosKp = 20.0;
constexpr double kVelKp = 100.0;
constexpr double kVelKi = 2000.0;

// 数值转 int32 时的饱和钳位（防 llround 溢出）。
std::int32_t toI32(double value, double limit)
{
    return static_cast<std::int32_t>(std::llround(std::clamp(value, -limit, limit)));
}

// =============================================================================
// MotionWorker —— 实时控制核心（纯 C++，不依赖 Qt 事件循环）
//
// 运行在 MotionLoop 的专用线程里：
//   - applyCommands：把门面投递的异步命令（连接/启动/停止）落到本线程状态；
//   - drainSocket  ：轮询 TCP 缓冲，解析 FeedbackStream（DATA 等帧直接忽略）；
//   - controlStep  ：1kHz 控制拍 —— 轨迹采样 → 位置环 → 速度环 → 发设定值，
//                    并做看门狗 / 超时 / 到位判定。
// 状态变化经回调通知门面（门面信号从控制线程发射，Qt 按接收者线程排队）。
// =============================================================================
class MotionWorker {
public:
    using PhaseCallback = std::function<void(MotionPhase, const QString&)>;
    using LogCallback = std::function<void(const QString&)>;

    MotionWorker(std::shared_ptr<MotionSharedState> shared,
                 std::shared_ptr<MotionCommandChannel> commands)
        : shared_(std::move(shared))
        , commands_(std::move(commands))
    {
        clock_.start();
    }

    void setCallbacks(PhaseCallback onPhase, LogCallback onLog)
    {
        onPhase_ = std::move(onPhase);
        onLog_ = std::move(onLog);
    }

    // 每拍调用一次（由 MotionLoop 的调度循环驱动）。
    void tick()
    {
        applyCommands();
        pollConnection();
        drainSocket();

        if (socket_ == nullptr || socket_->state() != QAbstractSocket::ConnectedState)
            return;
        if (phase_ != MotionPhase::Running)
            return;

        controlStep();
    }

    // 线程退出前的清理（仍在控制线程）。
    void shutdown()
    {
        if (phase_ == MotionPhase::Running || phase_ == MotionPhase::Connecting) {
            sendStopFrame();
            setPhase(MotionPhase::Stopped, QString());
        }
        closeSocket();
    }

private:
    // ---- 命令处理（门面 → 控制线程）------------------------------------
    void applyCommands()
    {
        if (commands_->motionStop.exchange(false, std::memory_order_relaxed))
            doStop();

        QString host;
        quint16 port = 0;
        bool doConnect = false;
        bool doDisconnect = false;
        bool doMotion = false;
        MotionRequest request;
        {
            QMutexLocker lock(&commands_->mutex);
            doConnect = commands_->connectPending;
            commands_->connectPending = false;
            host = commands_->host;
            port = commands_->port;
            doDisconnect = commands_->disconnectPending;
            commands_->disconnectPending = false;
            doMotion = commands_->motionPending;
            commands_->motionPending = false;
            if (doMotion)
                request = commands_->request;
        }

        if (doDisconnect)
            closeChannel();
        if (doConnect)
            openChannel(host, port);
        if (doMotion)
            enqueueMotion(request);
    }

    void doStop()
    {
        hasPendingMotion_ = false; // 取消尚未开始的运动
        if (phase_ == MotionPhase::Running || phase_ == MotionPhase::Connecting) {
            sendStopFrame();
            setPhase(MotionPhase::Stopped, QString());
        }
    }

    void enqueueMotion(const MotionRequest& request)
    {
        if (socket_ != nullptr && socket_->state() == QAbstractSocket::ConnectedState) {
            beginMotion(request);
            return;
        }
        // 通道未就绪：挂起，等连接成功后自动开始。
        pendingMotion_ = request;
        hasPendingMotion_ = true;
        setPhase(MotionPhase::Connecting, QString());
    }

    void beginMotion(const MotionRequest& request)
    {
        request_ = request;

        // PID 按本次请求的限幅重新配置并清状态（防止上一次运动的积分残留）。
        posPid_.configure(kPosKp, 0.0, 0.0, -request.maxVelocity, request.maxVelocity);
        velPid_.configure(kVelKp, kVelKi, 0.0, -request.maxAccel, request.maxAccel);
        posPid_.reset();
        velPid_.reset();

        // 轨迹从当前反馈位置出发（未收到过反馈时为 0，闭环会自动拉回）。
        traj_.start(feedbackPos_, request.target, request.maxVelocity, request.maxAccel,
                    request.maxJerk, Trajectory::Profile::SCurve);

        runStartNs_ = clock_.nsecsElapsed();
        lastTickNs_ = 0;
        lastFeedbackNs_ = runStartNs_; // 看门狗宽限：从启动时刻起算
        settleAccumNs_ = 0;
        followingError_ = 0.0;
        maxFollowingError_ = 0.0;
        finalError_ = 0.0;
        framesSent_ = 0;
        framesReceived_ = 0;
        jitterMaxUs_ = 0.0;
        jitterAvgUs_ = 0.0;
        rttMaxUs_ = 0.0;
        rttAvgUs_ = 0.0;

        setPhase(MotionPhase::Running, QString());
    }

    // ---- 控制通道连接 ---------------------------------------------------
    void openChannel(const QString& host, quint16 port)
    {
        if (socket_ != nullptr && socket_->state() == QAbstractSocket::ConnectedState
            && channelHost_ == host && channelPort_ == port) {
            return; // 同地址已连接：不重建（startMotion 每次都会带 connectTo）
        }
        closeSocket();
        channelHost_ = host;
        channelPort_ = port;
        socket_ = new QTcpSocket(); // 控制线程内创建/销毁，无跨线程问题
        socket_->connectToHost(host, port);
        connectStartNs_ = clock_.nsecsElapsed();
        connecting_ = true;
    }

    void closeChannel()
    {
        connecting_ = false;
        closeSocket();
        if (phase_ == MotionPhase::Running || phase_ == MotionPhase::Connecting) {
            hasPendingMotion_ = false;
            setPhase(MotionPhase::Stopped, QString());
        }
    }

    void closeSocket()
    {
        if (socket_ != nullptr) {
            socket_->abort();
            delete socket_;
            socket_ = nullptr;
        }
        codec_.reset();
        connecting_ = false;
    }

    void pollConnection()
    {
        if (socket_ == nullptr || !connecting_)
            return;

        const auto state = socket_->state();
        if (state == QAbstractSocket::ConnectedState) {
            connecting_ = false;
            if (onLog_)
                onLog_(QStringLiteral("运动控制通道已连接 %1:%2")
                           .arg(channelHost_)
                           .arg(channelPort_));
            if (hasPendingMotion_) {
                const MotionRequest request = pendingMotion_;
                hasPendingMotion_ = false;
                beginMotion(request);
            }
            return;
        }

        if (state == QAbstractSocket::UnconnectedState) {
            connecting_ = false;
            const QString reason =
                QStringLiteral("控制通道连接失败：%1").arg(socket_->errorString());
            closeSocket();
            failOrLog(reason);
            return;
        }

        if (clock_.nsecsElapsed() - connectStartNs_ > kConnectTimeoutNs) {
            connecting_ = false;
            const QString reason = QStringLiteral("控制通道连接超时（3 秒）");
            closeSocket();
            failOrLog(reason);
        }
    }

    // 连接失败：有挂起的运动请求则报故障，否则仅记日志。
    void failOrLog(const QString& reason)
    {
        if (hasPendingMotion_) {
            hasPendingMotion_ = false;
            setPhase(MotionPhase::Faulted, reason);
        } else if (onLog_) {
            onLog_(reason);
        }
    }

    // ---- 反馈接收 -------------------------------------------------------
    void drainSocket()
    {
        if (socket_ == nullptr)
            return;
        while (socket_->bytesAvailable() > 0) {
            const QByteArray data = socket_->readAll();
            if (data.isEmpty())
                break;
            codec_.feed(reinterpret_cast<const std::uint8_t*>(data.constData()),
                        static_cast<std::size_t>(data.size()),
                        [this](const Frame& frame) { handleFrame(frame); });
        }
    }

    void handleFrame(const Frame& frame)
    {
        // 本连接只关心流式反馈；模拟器的 DATA/INFO 帧等一律忽略。
        if (frame.type != FrameType::FeedbackStream)
            return;

        FeedbackPayload feedback;
        if (!protocol::decodeFeedbackPayload(frame.payload, feedback))
            return;

        feedbackPos_ = static_cast<double>(feedback.pos);
        feedbackVel_ = static_cast<double>(feedback.vel);
        lastFeedbackNs_ = clock_.nsecsElapsed();
        ++framesReceived_;

        // RTT = 当前时刻 - 设定值帧的 tUs（同一时钟；u32 无符号差自动处理回绕）。
        const quint32 nowUs = static_cast<quint32>(lastFeedbackNs_ / 1000);
        const double rttUs = static_cast<double>(static_cast<quint32>(nowUs - feedback.tUs));
        rttMaxUs_ = std::max(rttMaxUs_, rttUs);
        rttAvgUs_ += (rttUs - rttAvgUs_) * 0.01; // 指数滑动平均
    }

    // ---- 一个控制拍 -----------------------------------------------------
    void controlStep()
    {
        const qint64 nowNs = clock_.nsecsElapsed();

        // 实际周期（首拍用标称值）；抖动 = |实际 - 1ms|。
        double dt = kPeriodSeconds;
        if (lastTickNs_ > 0) {
            dt = static_cast<double>(nowNs - lastTickNs_) / 1e9;
            dt = std::clamp(dt, 0.0001, kMaxDtSeconds);
            const double jitterUs =
                std::fabs(static_cast<double>(nowNs - lastTickNs_) / 1000.0 - 1000.0);
            jitterMaxUs_ = std::max(jitterMaxUs_, jitterUs);
            jitterAvgUs_ += (jitterUs - jitterAvgUs_) * 0.01;
        }
        lastTickNs_ = nowNs;

        // 看门狗：发过设定值后连续无反馈超过 watchdogMs → 故障停机。
        // 首帧反馈到达前使用启动宽限，避免连接/唤醒延迟被误判为"设备失联"；
        // 若设备始终无反馈，下面按 request_.timeoutMs 做整体超时。
        const qint64 watchdogLimitNs =
            framesReceived_ == 0
                ? kFirstFeedbackGraceNs
                : static_cast<qint64>(
                      std::max(request_.watchdogMs, 1.0) * 1e6);
        if (framesSent_ > 0 && nowNs - lastFeedbackNs_ > watchdogLimitNs) {
            enterFault(QStringLiteral("反馈看门狗超时（%1 ms 无反馈）")
                           .arg(static_cast<double>(nowNs - lastFeedbackNs_) / 1e6, 0,
                                'f', 1));
            return;
        }

        // 整体超时。
        if (nowNs - runStartNs_ > static_cast<qint64>(request_.timeoutMs) * 1000000LL) {
            enterFault(QStringLiteral("运动超时（%1 ms）").arg(request_.timeoutMs));
            return;
        }

        // 1) 轨迹采样 → 设定值与速度前馈。
        double setpoint = 0.0;
        double spVel = 0.0;
        traj_.sample(dt, &setpoint, &spVel);

        // 2) 级联控制：位置环 P(+前馈) → 速度指令；速度环 PI → 加速度指令。
        double vCmd = spVel + posPid_.update(setpoint, feedbackPos_, dt);
        vCmd = std::clamp(vCmd, -request_.maxVelocity, request_.maxVelocity);

        double command = vCmd;
        StreamMode mode = StreamMode::Velocity;
        if (request_.torqueMode) {
            command = velPid_.update(vCmd, feedbackVel_, dt);
            command = std::clamp(command, -request_.maxAccel, request_.maxAccel);
            mode = StreamMode::Torque;
        }

        // 3) 下发设定值（不等 ACK，反馈帧隐式确认）。
        //    首帧发出时刻重新起算看门狗：控制线程启动/调度抖动可能让第一拍
        //    晚于 beginMotion 5ms 以上，若沿用 runStartNs_ 会误判为"无反馈"。
        if (framesSent_ == 0)
            lastFeedbackNs_ = nowNs;
        sendSetpoint(mode, command, spVel);

        // 4) 跟随误差统计（判定依据）。
        followingError_ = setpoint - feedbackPos_;
        maxFollowingError_ = std::max(maxFollowingError_, std::fabs(followingError_));

        // 5) 到位判定：轨迹完成 + 位置/速度进入容差并保持 settleMs。
        const bool inPosition =
            std::fabs(request_.target - feedbackPos_) <= request_.tolerance;
        const bool inVelocity = std::fabs(feedbackVel_) <= request_.velTolerance;
        if (traj_.done() && inPosition && inVelocity) {
            settleAccumNs_ += static_cast<qint64>(dt * 1e9);
            if (settleAccumNs_ >= static_cast<qint64>(request_.settleMs) * 1000000LL) {
                finalError_ = std::fabs(request_.target - feedbackPos_);
                sendStopFrame();
                setPhase(MotionPhase::Settled, QString());
                return;
            }
        } else {
            settleAccumNs_ = 0;
        }

        lastSetpoint_ = setpoint;
        lastCommand_ = command;
        publishSnapshot();
    }

    void sendSetpoint(StreamMode mode, double value, double feedforward)
    {
        if (socket_ == nullptr)
            return;

        SetpointPayload payload;
        payload.streamSeq = streamSeq_++;
        payload.tUs = static_cast<quint32>(clock_.nsecsElapsed() / 1000);
        payload.axis = static_cast<std::uint8_t>(request_.axis);
        payload.mode = mode;
        payload.value = toI32(value, 2.1e9);
        payload.ff = toI32(feedforward, 2.1e9);
        payload.flags = 0;

        Frame frame;
        frame.seq = frameSeq_++;
        frame.type = FrameType::SetpointStream;
        frame.payload = protocol::encodeSetpointPayload(payload);
        writeFrame(frame);
        ++framesSent_;
    }

    void sendStopFrame()
    {
        if (socket_ == nullptr)
            return;
        SetpointPayload payload;
        payload.streamSeq = streamSeq_++;
        payload.tUs = static_cast<quint32>(clock_.nsecsElapsed() / 1000);
        payload.axis = static_cast<std::uint8_t>(request_.axis);
        payload.mode = StreamMode::Stop;
        Frame frame;
        frame.seq = frameSeq_++;
        frame.type = FrameType::SetpointStream;
        frame.payload = protocol::encodeSetpointPayload(payload);
        writeFrame(frame);
    }

    void writeFrame(const Frame& frame)
    {
        const std::vector<std::uint8_t> bytes = FrameCodec::encode(frame);
        socket_->write(reinterpret_cast<const char*>(bytes.data()),
                       static_cast<qint64>(bytes.size()));
        socket_->flush(); // 无事件循环：主动推入内核，避免滞留到下一拍
    }

    // ---- 状态与快照 -----------------------------------------------------
    void enterFault(const QString& reason)
    {
        sendStopFrame();
        setPhase(MotionPhase::Faulted, reason);
    }

    void setPhase(MotionPhase phase, const QString& fault)
    {
        const bool changed = (phase_ != phase) || (fault_ != fault);
        phase_ = phase;
        fault_ = fault;
        publishSnapshot();
        if (changed && onPhase_)
            onPhase_(phase, fault);
    }

    void publishSnapshot()
    {
        QMutexLocker lock(&shared_->mutex);
        MotionSnapshot& snapshot = shared_->data;
        snapshot.phase = phase_;
        snapshot.setpoint = lastSetpoint_;
        snapshot.position = feedbackPos_;
        snapshot.velocity = feedbackVel_;
        snapshot.command = lastCommand_;
        snapshot.followingError = followingError_;
        snapshot.maxFollowingError = maxFollowingError_;
        snapshot.finalError = finalError_;
        snapshot.framesSent = framesSent_;
        snapshot.framesReceived = framesReceived_;
        snapshot.jitterMaxUs = jitterMaxUs_;
        snapshot.jitterAvgUs = jitterAvgUs_;
        snapshot.rttMaxUs = rttMaxUs_;
        snapshot.rttAvgUs = rttAvgUs_;
        snapshot.fault = fault_;
    }

    std::shared_ptr<MotionSharedState> shared_;
    std::shared_ptr<MotionCommandChannel> commands_;
    PhaseCallback onPhase_;
    LogCallback onLog_;

    QElapsedTimer clock_; // 单调时钟：周期/看门狗/RTT 全部基于它

    // 控制通道（仅本线程访问）
    QTcpSocket* socket_ = nullptr;
    FrameCodec codec_;
    QString channelHost_;
    quint16 channelPort_ = 0;
    bool connecting_ = false;
    qint64 connectStartNs_ = 0;

    // 运动状态
    MotionRequest request_;
    MotionPhase phase_ = MotionPhase::Idle;
    QString fault_;
    Trajectory traj_;
    Pid posPid_;
    Pid velPid_;
    bool hasPendingMotion_ = false;
    MotionRequest pendingMotion_;

    // 反馈与统计
    double feedbackPos_ = 0.0;
    double feedbackVel_ = 0.0;
    qint64 runStartNs_ = 0;
    qint64 lastTickNs_ = 0;
    qint64 lastFeedbackNs_ = 0;
    qint64 settleAccumNs_ = 0;
    double followingError_ = 0.0;
    double maxFollowingError_ = 0.0;
    double finalError_ = 0.0;
    double lastSetpoint_ = 0.0;
    double lastCommand_ = 0.0;
    std::uint32_t streamSeq_ = 0;
    std::uint16_t frameSeq_ = 0;
    std::uint64_t framesSent_ = 0;
    std::uint64_t framesReceived_ = 0;
    double jitterMaxUs_ = 0.0;
    double jitterAvgUs_ = 0.0;
    double rttMaxUs_ = 0.0;
    double rttAvgUs_ = 0.0;
};

} // namespace

// =============================================================================
// MotionLoop —— 专用控制线程
//
// 不使用 Qt 事件循环的定时器：每拍 processEvents（搬运 socket 通知）→
// worker.tick() → 绝对截止时刻调度（粗睡 + 细自旋）补偿 1ms 周期，防误差累积。
// =============================================================================
class MotionLoop : public QThread {
public:
    MotionLoop(std::shared_ptr<MotionSharedState> shared,
               std::shared_ptr<MotionCommandChannel> commands, MotionController* facade)
        : shared_(std::move(shared))
        , commands_(std::move(commands))
        , facade_(facade)
    {
    }

    void run() override
    {
#ifdef Q_OS_WIN
        timeBeginPeriod(1); // 系统时钟粒度 1ms，保证 sleep 精度
#endif
        MotionWorker worker(shared_, commands_);
        worker.setCallbacks(
            [this](MotionPhase phase, const QString& fault) {
                // 控制线程发射门面信号：Qt 按接收者线程自动排队，跨线程安全。
                // facade 在本线程 join 之后才析构，此处不会悬空。
                emit facade_->phaseChanged(phase);
                if (!fault.isEmpty())
                    emit facade_->logMessage(fault);
            },
            [this](const QString& message) { emit facade_->logMessage(message); });

        QElapsedTimer scheduler;
        scheduler.start();
        qint64 nextDeadlineUs = 1000; // 第一拍在 1ms 处

        while (!commands_->stopFlag.load(std::memory_order_relaxed)) {
            if (QCoreApplication::instance() != nullptr)
                QCoreApplication::processEvents(QEventLoop::AllEvents, 0);
            worker.tick();

            // 绝对截止调度：粗睡到 deadline 前 1ms，再让出剩余时间片。
            for (;;) {
                const qint64 nowUs = scheduler.nsecsElapsed() / 1000;
                const qint64 remainUs = nextDeadlineUs - nowUs;
                if (remainUs <= 0)
                    break;
                if (remainUs > 1500)
                    std::this_thread::sleep_for(std::chrono::microseconds(remainUs - 1000));
                else
                    std::this_thread::yield();
            }
            // 卡顿兜底：落后超过 5ms 直接重新对齐，避免补偿性连发。
            const qint64 nowUs = scheduler.nsecsElapsed() / 1000;
            if (nowUs - nextDeadlineUs > 5000)
                nextDeadlineUs = nowUs;
            nextDeadlineUs += 1000;
        }

        worker.shutdown();
#ifdef Q_OS_WIN
        timeEndPeriod(1);
#endif
    }

private:
    std::shared_ptr<MotionSharedState> shared_;
    std::shared_ptr<MotionCommandChannel> commands_;
    MotionController* facade_;
};

// =============================================================================
// MotionController 门面
// =============================================================================

MotionController::MotionController(QObject* parent)
    : QObject(parent)
    , shared_(std::make_shared<MotionSharedState>())
    , commands_(std::make_shared<MotionCommandChannel>())
{
    loop_ = new MotionLoop(shared_, commands_, this);
    loop_->start(QThread::TimeCriticalPriority);
}

MotionController::~MotionController()
{
    commands_->stopFlag.store(true, std::memory_order_relaxed);
    if (loop_ != nullptr) {
        loop_->wait(); // join：控制线程退出后才释放（信号回调依赖此顺序）
        delete loop_;
        loop_ = nullptr;
    }
}

void MotionController::connectTo(const QString& host, quint16 port)
{
    QMutexLocker lock(&commands_->mutex);
    commands_->host = host;
    commands_->port = port;
    commands_->connectPending = true;
}

void MotionController::disconnectChannel()
{
    QMutexLocker lock(&commands_->mutex);
    commands_->disconnectPending = true;
}

void MotionController::startMotion(const MotionRequest& request)
{
    QMutexLocker lock(&commands_->mutex);
    commands_->request = request;
    commands_->motionPending = true;
}

void MotionController::stopMotion()
{
    commands_->motionStop.store(true, std::memory_order_relaxed);
}

MotionSnapshot MotionController::snapshot() const
{
    QMutexLocker lock(&shared_->mutex);
    return shared_->data;
}

bool MotionController::isRunning() const
{
    const MotionPhase phase = snapshot().phase;
    return phase == MotionPhase::Connecting || phase == MotionPhase::Running;
}

} // namespace aegis::control
