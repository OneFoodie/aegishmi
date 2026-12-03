#pragma once // 头文件保护

namespace aegis::control {

// =============================================================================
// Trajectory —— 单轴点到点轨迹生成（梯形速度 / S 曲线）
//
// 用途：实时闭环里给定目标位置，按周期采样出"位置设定值 + 速度前馈"，
//       让执行器平滑起停，而不是阶跃到目标（阶跃会打满输出、引起冲击与超调）。
//
// 实现方式：闭环参考生成器 —— 每拍根据"剩余距离"计算期望速度
//   vDesired = sign(r) * min(vMax, sqrt(2 * aMax * |r|))   （刹停距离约束）
// 近目标区域改用线性收敛（每步走剩余的一半），保证有限拍内收敛不振荡。
// 期望加速度经 jerk 限制（S 曲线）或直接跳变（梯形）后积分出设定值。
//
// 使用方式：
//   1. start(from, to, vMax, aMax, jerk, profile) 规划一次运动；
//   2. 每个控制周期调 sample(dt, &pos, &vel) 取设定值；
//   3. done() 为 true 后停在目标位置。
// 参数非法时 start 返回 false 并置 done；位移为 0 也返回 false（视为已在目标）。
// =============================================================================
class Trajectory {
public:
    enum class Profile {
        Trapezoid, // 梯形速度（加速度直接跳变）
        SCurve,    // S 曲线（jerk 限制，加速度连续变化）
    };

    // 发起一次规划。from/to 为位置，vMax>0、aMax>0；SCurve 需 jerk>0。
    // 返回 false 表示参数非法或位移为 0（此时 done() 为 true，sample 直接给目标值）。
    bool start(double from, double to, double vMax, double aMax,
               double jerk = 0.0, Profile profile = Profile::SCurve);

    // 采样：dt 为本拍时长（秒）。未规划返回 false；已 done 时返回目标值。
    bool sample(double dt, double* pos, double* vel);

    bool done() const { return done_; }
    double position() const { return pos_; }
    double velocity() const { return vel_; }
    double target() const { return target_; }

    // 规划时粗估的总时长（秒），供界面显示；实际以 done() 为准。
    double duration() const { return totalTime_; }

private:
    Profile profile_ = Profile::SCurve;
    double target_ = 0.0;
    double distance_ = 0.0; // 带符号位移
    double vMax_ = 0.0;
    double aMax_ = 0.0;
    double jerk_ = 0.0;     // 0 = 梯形（无 jerk 限制）

    double totalTime_ = 0.0; // 粗估总时长
    double snapPos_ = 1e-9; // 收敛吸附阈值（按位移比例）

    // 运行期状态
    double pos_ = 0.0;
    double vel_ = 0.0;
    double lastAccel_ = 0.0; // 上一拍加速度（jerk 限制用）
    double elapsed_ = 0.0;
    bool done_ = true;
    bool planned_ = false;
};

} // namespace aegis::control
