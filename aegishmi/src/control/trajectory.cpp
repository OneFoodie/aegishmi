#include "control/trajectory.h"

#include <algorithm> // std::clamp / std::min
#include <cmath>     // std::sqrt / std::fabs / std::isfinite

namespace aegis::control {

namespace {

// 单拍时长上限：控制线程偶发卡顿（系统调度抖动）时不让单步跨度过大，
// 避免参考轨迹瞬间跳变把执行器打飞。
constexpr double kMaxStepSeconds = 0.05;

} // namespace

bool Trajectory::start(double from, double to, double vMax, double aMax,
                       double jerk, Profile profile)
{
    // ---- 参数防御：非法输入直接判定"已完成"，不产生任何运动 ----
    if (!std::isfinite(from) || !std::isfinite(to) || !std::isfinite(vMax)
        || !std::isfinite(aMax) || vMax <= 0.0 || aMax <= 0.0) {
        pos_ = from;
        vel_ = 0.0;
        lastAccel_ = 0.0;
        target_ = to;
        planned_ = false;
        done_ = true;
        totalTime_ = 0.0;
        return false;
    }

    // S 曲线必须有合法 jerk；缺失时退化为梯形，保证调用方总能得到可用轨迹。
    if (profile == Profile::SCurve && !(jerk > 0.0)) {
        profile = Profile::Trapezoid;
        jerk = 0.0;
    }

    profile_ = profile;
    target_ = to;
    distance_ = to - from;
    vMax_ = vMax;
    aMax_ = aMax;
    jerk_ = profile == Profile::SCurve ? jerk : 0.0;

    pos_ = from;
    vel_ = 0.0;
    lastAccel_ = 0.0;
    elapsed_ = 0.0;
    planned_ = true;

    // 位移为 0：视为已在目标（返回 false 提示"无需运动"）。
    if (std::fabs(distance_) < 1e-12) {
        pos_ = target_;
        done_ = true;
        totalTime_ = 0.0;
        return false;
    }

    done_ = false;

    // 收敛吸附阈值：按位移比例，运动越远允许的末段静差越大（数量级远小于采样步长）。
    snapPos_ = std::max(std::fabs(distance_) * 1e-9, 1e-12);

    // ---- 粗估总时长（仅供显示）----
    // 峰值速度受 vMax 与"三角形减速"双重限制：sqrt(2*a*D) 是走完 D 所需的
    // 三角形峰值（加速一段立即减速）。加速段总时长 ≈ 2 * peak / aMax，
    // 匀速段 = 剩余距离 / peak；S 曺线另加 jerk 相位的延长。
    const double peak = std::min(vMax_, std::sqrt(std::fabs(distance_) * aMax_));
    if (peak > 0.0) {
        double tAccel = peak / aMax_;
        if (jerk_ > 0.0)
            tAccel += aMax_ / jerk_; // 加加速度段占用的时间（粗略）
        const double cruiseDist = std::fabs(distance_) - peak * peak / aMax_;
        totalTime_ = 2.0 * tAccel
                     + (cruiseDist > 0.0 ? cruiseDist / peak : 0.0);
    } else {
        totalTime_ = 0.0;
    }
    return true;
}

bool Trajectory::sample(double dt, double* pos, double* vel)
{
    if (!planned_) {
        if (pos != nullptr)
            *pos = pos_;
        if (vel != nullptr)
            *vel = vel_;
        return false; // 从未规划（或规划失败）
    }
    if (done_) {
        if (pos != nullptr)
            *pos = target_; // 已到位：恒返回目标值
        if (vel != nullptr)
            *vel = 0.0;
        return true;
    }

    if (!(dt > 0.0)) {
        if (pos != nullptr)
            *pos = pos_;
        if (vel != nullptr)
            *vel = vel_;
        return true;
    }
    dt = std::min(dt, kMaxStepSeconds);
    elapsed_ += dt;

    // ---- 1) 期望速度：朝向目标，受 vMax 与刹停距离约束 ----
    const double remaining = target_ - pos_;
    const double linearRegion = 2.0 * aMax_ * dt * dt;
    double vDesired;
    if (std::fabs(remaining) <= linearRegion) {
        // 近目标线性收敛：每拍走剩余的一半，几何衰减、无振荡。
        vDesired = 0.5 * remaining / dt;
    } else {
        const double rdir = remaining > 0.0 ? 1.0 : -1.0;
        const double speedLimit = std::sqrt(2.0 * aMax_ * std::fabs(remaining));
        vDesired = rdir * std::min(vMax_, speedLimit);
    }

    // ---- 2) 期望加速度（速度误差比例控制），限幅到 aMax ----
    const double aDesired = std::clamp((vDesired - vel_) / dt, -aMax_, aMax_);

    // ---- 3) jerk 限制（S 曺线）或直接跳变（梯形）----
    double aCmd;
    if (jerk_ > 0.0) {
        const double maxDelta = jerk_ * dt;
        aCmd = std::clamp(aDesired, lastAccel_ - maxDelta, lastAccel_ + maxDelta);
    } else {
        aCmd = aDesired;
    }
    lastAccel_ = aCmd;

    // ---- 4) 半隐式欧拉积分：先更新速度再更新位置 ----
    vel_ = std::clamp(vel_ + aCmd * dt, -vMax_, vMax_);
    pos_ += vel_ * dt;

    // ---- 5) 收敛判定 ----
    if (std::fabs(target_ - pos_) <= snapPos_) {
        pos_ = target_; // 吸附到目标，消除末段静差
        vel_ = 0.0;
        lastAccel_ = 0.0;
        done_ = true;
    } else if (totalTime_ > 0.0 && elapsed_ > totalTime_ * 3.0 + 1.0) {
        // 兜底：长时间未收敛（数值异常）直接吸附，避免参考轨迹悬而不决。
        pos_ = target_;
        vel_ = 0.0;
        lastAccel_ = 0.0;
        done_ = true;
    }

    // 输出本拍推进后的设定值（含末拍吸附），保证 done() 时 pos == target()。
    if (pos != nullptr)
        *pos = pos_;
    if (vel != nullptr)
        *vel = vel_;
    return true;
}

} // namespace aegis::control
