// =============================================================================
// TstMotion —— 实时闭环运动控制测试
//
// 覆盖点：
//   - PID：比例方向、输出限幅、条件积分抗饱和
//   - S 曲线轨迹：收敛到目标、速度不超限、终点速度归零
//   - SetpointStream / FeedbackStream 负载编解码可逆
//   - 端到端：MotionController（1kHz 线程）+ 进程内模拟轴 → 到位 Settled
//
// 模拟轴与 simulator/fleet_server.cpp 使用同一套 1ms 物理模型
// （dv/dt = acc - damp*v，velocity 一阶 tau=10ms），保证控制器增益匹配。
// =============================================================================
#include <QtTest>

#include "control/motion_controller.h"
#include "control/pid.h"
#include "control/trajectory.h"
#include "protocol/frame.h"
#include "protocol/frame_codec.h"

#include <QHash>
#include <QTcpServer>
#include <QTcpSocket>

#include <cmath>

using namespace aegis;

namespace {

// 进程内模拟轴：收到 SetpointStream 推进 1ms 并立即回发 FeedbackStream（回显 tUs）。
class SimAxis : public QObject {
    Q_OBJECT
public:
    explicit SimAxis(QObject* parent = nullptr)
        : QObject(parent)
    {
        connect(&server_, &QTcpServer::newConnection, this, [this] {
            while (QTcpSocket* socket = server_.nextPendingConnection()) {
                auto* codec = new protocol::FrameCodec;
                codecs_.insert(socket, codec);
                connect(socket, &QTcpSocket::readyRead, this, [this, socket, codec] {
                    const QByteArray data = socket->readAll();
                    codec->feed(reinterpret_cast<const std::uint8_t*>(data.constData()),
                                static_cast<std::size_t>(data.size()),
                                [this, socket](const protocol::Frame& frame) {
                                    handle(socket, frame);
                                });
                });
                connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
                    delete codecs_.take(socket);
                    socket->deleteLater();
                });
            }
        });
    }

    ~SimAxis() override { qDeleteAll(codecs_); }

    bool listen() { return server_.listen(QHostAddress::LocalHost, 0); }
    quint16 port() const { return server_.serverPort(); }

private:
    void handle(QTcpSocket* socket, const protocol::Frame& frame)
    {
        using namespace protocol;
        if (frame.type != FrameType::SetpointStream)
            return;

        SetpointPayload setpoint;
        if (!decodeSetpointPayload(frame.payload, setpoint))
            return;

        // ---- 1ms 轴模型（与 fleet_server.cpp 一致）----
        constexpr double dt = 0.001;
        constexpr double damp = 2.0;
        constexpr double velTau = 0.010;
        switch (setpoint.mode) {
        case StreamMode::Torque: {
            const double acc = static_cast<double>(setpoint.value);
            vel_ += (acc - damp * vel_) * dt;
            break;
        }
        case StreamMode::Velocity: {
            const double target = static_cast<double>(setpoint.value);
            vel_ += (target - vel_) * (dt / velTau);
            break;
        }
        case StreamMode::Stop:
            vel_ += (-damp * vel_) * dt;
            break;
        default:
            break;
        }
        pos_ += vel_ * dt;

        FeedbackPayload feedback;
        feedback.streamSeq = setpoint.streamSeq;
        feedback.tUs = setpoint.tUs; // 回显：控制器据此计算 RTT
        feedback.pos = static_cast<std::int32_t>(std::llround(pos_));
        feedback.vel = static_cast<std::int32_t>(std::llround(vel_));
        feedback.current = 0;
        feedback.status = 0x01; // bit0 使能

        const auto bytes = FrameCodec::encode(
            Frame{frame.seq, FrameType::FeedbackStream, encodeFeedbackPayload(feedback)});
        socket->write(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<qint64>(bytes.size()));
        socket->flush();
    }

    QTcpServer server_;
    QHash<QTcpSocket*, protocol::FrameCodec*> codecs_;
    double pos_ = 0.0;
    double vel_ = 0.0;
};

} // namespace

class TstMotion : public QObject {
    Q_OBJECT

private slots:
    void pidProportionalAndClamp();
    void pidIntegralWindupGuard();
    void trajectoryConverges();
    void payloadRoundTrip();
    void closedLoopSettles();
};

// ---- PID：比例方向 + 输出限幅 ------------------------------------------------
void TstMotion::pidProportionalAndClamp()
{
    control::Pid pid(10.0, 0.0, 0.0, -100.0, 100.0);
    QVERIFY(std::fabs(pid.update(50.0, 40.0, 0.001) - 100.0) < 1e-9); // 10 * 10
    QVERIFY(std::fabs(pid.update(1000.0, 0.0, 0.001) - 100.0) < 1e-9); // 上限
    QVERIFY(std::fabs(pid.update(-1000.0, 0.0, 0.001) + 100.0) < 1e-9); // 下限
}

// ---- PID：条件积分（输出饱和且误差同向时暂停累积）---------------------------
void TstMotion::pidIntegralWindupGuard()
{
    control::Pid pid(0.0, 100.0, 0.0, -10.0, 10.0); // 纯积分
    pid.reset();

    double out = 0.0;
    for (int i = 0; i < 100; ++i)
        out = pid.update(1.0, 0.0, 0.01); // 每拍 +1，很快顶到上限 10
    QVERIFY(std::fabs(out - 10.0) < 1e-9);

    // 已饱和且误差仍同向：输出保持上限，不再继续 windup。
    for (int i = 0; i < 100; ++i)
        out = pid.update(1.0, 0.0, 0.01);
    QVERIFY(std::fabs(out - 10.0) < 1e-9);

    // 误差反向：立即恢复响应（积分不再锁死）。
    out = pid.update(-1.0, 0.0, 0.01);
    QVERIFY(out < 10.0);
}

// ---- S 曲线轨迹：收敛 + 限速 + 终点静止 --------------------------------------
void TstMotion::trajectoryConverges()
{
    control::Trajectory traj;
    QVERIFY(traj.start(0.0, 10000.0, 20000.0, 100000.0, 1000000.0,
                        control::Trajectory::Profile::SCurve));

    double pos = 0.0;
    double vel = 0.0;
    double maxVel = 0.0;
    int steps = 0;
    while (!traj.done() && steps < 200000) {
        QVERIFY(traj.sample(0.001, &pos, &vel));
        maxVel = std::max(maxVel, std::fabs(vel));
        ++steps;
    }

    QVERIFY(traj.done());
    QVERIFY(std::fabs(pos - 10000.0) < 1e-6); // 终点即目标
    QVERIFY(std::fabs(vel) < 1e-6);           // 终点静止
    QVERIFY(maxVel <= 20000.0 + 1.0);         // 速度不超限
    QVERIFY(steps > 100);                     // 不是瞬间跳变到目标
    QVERIFY(steps < 5000);                    // 也不会拖沓（估算 ~0.7s）
}

// ---- 流式负载编解码可逆 ------------------------------------------------------
void TstMotion::payloadRoundTrip()
{
    using namespace protocol;

    SetpointPayload set;
    set.streamSeq = 0xDEADBEEF;
    set.tUs = 123456789;
    set.axis = 3;
    set.mode = StreamMode::Torque;
    set.value = -123456;
    set.ff = 654321;
    set.flags = 0x05;

    const auto bytes = encodeSetpointPayload(set);
    QCOMPARE(static_cast<int>(bytes.size()), 19);
    SetpointPayload decoded;
    QVERIFY(decodeSetpointPayload(bytes, decoded));
    QCOMPARE(static_cast<qint64>(decoded.streamSeq), static_cast<qint64>(set.streamSeq));
    QCOMPARE(static_cast<qint64>(decoded.tUs), static_cast<qint64>(set.tUs));
    QCOMPARE(static_cast<int>(decoded.axis), static_cast<int>(set.axis));
    QCOMPARE(static_cast<int>(decoded.mode), static_cast<int>(set.mode));
    QCOMPARE(static_cast<qint64>(decoded.value), static_cast<qint64>(set.value));
    QCOMPARE(static_cast<qint64>(decoded.ff), static_cast<qint64>(set.ff));
    QCOMPARE(static_cast<int>(decoded.flags), static_cast<int>(set.flags));

    FeedbackPayload fb;
    fb.streamSeq = 42;
    fb.tUs = 1000;
    fb.pos = -98765;
    fb.vel = 3210;
    fb.current = -1234;
    fb.status = 0x07;

    const auto fbBytes = encodeFeedbackPayload(fb);
    QCOMPARE(static_cast<int>(fbBytes.size()), 19);
    FeedbackPayload fbDecoded;
    QVERIFY(decodeFeedbackPayload(fbBytes, fbDecoded));
    QCOMPARE(static_cast<qint64>(fbDecoded.streamSeq), static_cast<qint64>(fb.streamSeq));
    QCOMPARE(static_cast<qint64>(fbDecoded.tUs), static_cast<qint64>(fb.tUs));
    QCOMPARE(static_cast<qint64>(fbDecoded.pos), static_cast<qint64>(fb.pos));
    QCOMPARE(static_cast<qint64>(fbDecoded.vel), static_cast<qint64>(fb.vel));
    QCOMPARE(static_cast<int>(fbDecoded.current), static_cast<int>(fb.current));
    QCOMPARE(static_cast<int>(fbDecoded.status), static_cast<int>(fb.status));

    // 非法负载（长度不足）必须被拒绝。
    const std::vector<std::uint8_t> truncated(bytes.begin(), bytes.end() - 1);
    QVERIFY(!decodeSetpointPayload(truncated, decoded));
}

// ---- 端到端：1kHz 控制线程 + 模拟轴 → 到位 ----------------------------------
void TstMotion::closedLoopSettles()
{
    SimAxis axis;
    QVERIFY(axis.listen());

    control::MotionController controller;
    controller.connectTo(QStringLiteral("127.0.0.1"), axis.port());

    control::MotionRequest request;
    request.target = 5000.0;
    request.maxVelocity = 20000.0;
    request.maxAccel = 100000.0;
    request.maxJerk = 1000000.0;
    request.tolerance = 20.0;
    request.settleMs = 100;
    request.timeoutMs = 5000;
    // 进程内模拟轴由测试线程的 processEvents 驱动，往返延迟受调度影响，
    // 5ms 的现场看门狗在这里过紧；放宽到 100ms 只影响本用例的故障判定。
    request.watchdogMs = 100.0;
    request.torqueMode = true;
    controller.startMotion(request);

    // 本线程 processEvents：驱动 SimAxis 的收发；控制在独立线程完成。
    bool settled = false;
    QString detail;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 8000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        const control::MotionSnapshot snapshot = controller.snapshot();
        if (snapshot.phase == control::MotionPhase::Settled) {
            settled = true;
            QVERIFY2(snapshot.finalError <= request.tolerance,
                     qPrintable(QStringLiteral("finalError=%1（容差 %2）")
                                    .arg(snapshot.finalError)
                                    .arg(request.tolerance)));
            QVERIFY(snapshot.framesSent > 0);
            QVERIFY(snapshot.framesReceived > 0);
            QVERIFY(snapshot.maxFollowingError < 5000.0); // 跟随误差有界
            break;
        }
        if (snapshot.phase == control::MotionPhase::Faulted
            || snapshot.phase == control::MotionPhase::Stopped) {
            detail = snapshot.fault.isEmpty() ? control::motionPhaseText(snapshot.phase)
                                              : snapshot.fault;
            break;
        }
        QThread::msleep(1);
    }

    QVERIFY2(settled, qPrintable(detail.isEmpty()
                                   ? QStringLiteral("运动未在 8 秒内到位")
                                   : detail));
}

QTEST_GUILESS_MAIN(TstMotion)
#include "tst_motion.moc"
