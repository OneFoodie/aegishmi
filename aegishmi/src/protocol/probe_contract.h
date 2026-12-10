#pragma once // 头文件保护

#include <QtGlobal>

// =============================================================================
// 探针台 SVID / CEID / ALID 契约（对应 docs/05 第 10.6 节）
//
// S1F3 应答按配置的 SVID 顺序返回 20 项，下面的 ValueIndex 就是各项下标；
// 上位机、服务层与模拟器共用同一份定义，避免出现 values.at(2) 这类裸数字。
// =============================================================================
namespace aegis::protocol::probe {

// S1F3 的 20 个 SVID 下标
enum ValueIndex : int {
    kDieX = 0,        // 点位 X
    kDieY = 1,        // 点位 Y
    kChuckTemp = 2,   // 卡盘温度（实际）
    kContactR = 3,    // 接触电阻
    kWaferNo = 4,     // 晶圆序号
    kTempSet = 5,     // 温度设定
    kCardUsage = 6,   // 探针卡使用次数
    kCardLife = 7,    // 探针卡寿命次数
    kForce = 8,       // 针压
    kCleanCount = 9,  // 清针次数
    kChuckX = 10,     // 卡盘 X
    kChuckY = 11,     // 卡盘 Y
    kChuckZ = 12,     // 卡盘 Z
    kTheta = 13,      // 卡盘 θ
    kVacuum = 14,     // 真空吸附
    kControlState = 15, // GEM 控制状态
    kProcessState = 16, // 运行状态
    kLotId = 17,      // Lot ID（文本）
    kWaferId = 18,    // Wafer ID（文本）
    kRecipe = 19,     // Recipe（文本）
};

inline constexpr int kValueCount = 20;

// S6F11 事件 CEID
inline constexpr quint32 kCeidDieDone = 2002;   // 单点测试完成
inline constexpr quint32 kCeidWaferDone = 2003; // 整片完成

// S5F1 报警 ALID
inline constexpr quint32 kAlidContactR = 3001;     // 接触电阻异常
inline constexpr quint32 kAlidInjectedBase = 4000; // 故障注入报警起始编号

// GEM 状态值（SVID 15 / 16）
enum ControlState : int {
    kOffline = 1,
    kOnlineLocal = 2,
    kOnlineRemote = 3,
};
enum ProcessState : int {
    kIdle = 1,
    kExecuting = 2,
    kPaused = 3,
    kError = 4,
};

// 探针台网格
inline constexpr int kGridColumns = 10;
inline constexpr int kGridRows = 10;

} // namespace aegis::protocol::probe
