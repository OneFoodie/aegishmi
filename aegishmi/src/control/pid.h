#pragma once // 头文件保护

#include <algorithm> // std::clamp：输出与积分限幅

#include <cmath> // std::isfinite：防御 NaN 污染控制量

namespace aegis::control {

// =============================================================================
// Pid —— 位置式 PID，带输出限幅与抗积分饱和（条件积分）
//
// 实时闭环里的三条铁律，这里逐条落实：
//   1. 输出必须限幅：执行器（电机驱动）有物理上限，超限就是失控；
//   2. 积分必须限幅：设定值大偏差时积分会无限累积，回差瞬间猛冲（windup）；
//   3. 微分对测量值微分：设定值阶跃时不会产生"微分尖峰"打坏执行器。
//
// 全部为头文件内联的轻量计算，无堆分配、无锁，可直接放进实时控制线程。
// =============================================================================
class Pid {
public:
    struct Gains {
        double kp = 0.0;
        double ki = 0.0;
        double kd = 0.0;
    };

    Pid() = default;

    Pid(double kp, double ki, double kd, double outMin, double outMax)
    {
        configure(kp, ki, kd, outMin, outMax);
    }

    void configure(double kp, double ki, double kd, double outMin, double outMax)
    {
        gains_ = {kp, ki, kd};
        outMin_ = outMin;
        outMax_ = outMax;
        // 积分限幅与输出限幅同量级：积分项不该独自撑满输出。
        iMin_ = outMin;
        iMax_ = outMax;
    }

    // 积分限幅单独可调（外环常见"输出限幅大、积分限幅小"的场合）。
    void setIntegralLimit(double min, double max)
    {
        iMin_ = min;
        iMax_ = max;
    }

    void reset()
    {
        integral_ = 0.0;
        prevMeasurement_ = 0.0;
        hasPrev_ = false;
    }

    // 一步 PID：setpoint 为设定值，measurement 为测量值，dt 为本周期时长（秒）。
    // 返回限幅后的控制量。dt<=0 或非有限时按 0 增益处理（退化为纯 P）。
    double update(double setpoint, double measurement, double dt)
    {
        const double error = setpoint - measurement;
        if (!std::isfinite(error) || !std::isfinite(measurement))
            return 0.0; // 传感器数据异常：输出零，等数据恢复

        // ---- 比例 ----
        double output = gains_.kp * error;

        // ---- 积分（条件积分：输出饱和且误差同向时暂停累积）----
        const bool saturating = (lastOutput_ >= outMax_ && error > 0.0)
                                || (lastOutput_ <= outMin_ && error < 0.0);
        if (gains_.ki != 0.0 && dt > 0.0 && !saturating) {
            integral_ = std::clamp(integral_ + error * dt, iMin_, iMax_);
        }
        output += gains_.ki * integral_;

        // ---- 微分（对测量值微分，避免设定值阶跃产生尖峰）----
        if (gains_.kd != 0.0 && dt > 0.0 && hasPrev_) {
            const double derivative = (measurement - prevMeasurement_) / dt;
            output -= gains_.kd * derivative; // 测量增大 → 抑制输出
        }
        prevMeasurement_ = measurement;
        hasPrev_ = true;

        // ---- 输出限幅 ----
        lastOutput_ = std::clamp(output, outMin_, outMax_);
        return lastOutput_;
    }

    const Gains& gains() const { return gains_; }
    double integral() const { return integral_; }
    double lastOutput() const { return lastOutput_; }

private:
    Gains gains_{};
    double outMin_ = -1e18;
    double outMax_ = 1e18;
    double iMin_ = -1e18;
    double iMax_ = 1e18;

    double integral_ = 0.0;
    double prevMeasurement_ = 0.0;
    bool hasPrev_ = false;
    double lastOutput_ = 0.0; // 条件积分需要知道上一拍是否已饱和
};

} // namespace aegis::control
