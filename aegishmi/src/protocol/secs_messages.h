#pragma once // 头文件保护

#include <QtGlobal>

// =============================================================================
// SECS-II 消息号常量（SEMI E5）
//
// 目的：避免代码里出现 `stream == 1`、`function == 42` 这类裸数字。
// 用法：`if (stream == secs::kStreamControl && function == secs::kS2F42)`。
// 说明：函数号在不同 Stream 下会重复（如 S5F1 / S10F1），因此统一带 Sx 前缀。
// =============================================================================
namespace aegis::protocol::secs {

// ---- Stream ----
inline constexpr quint8 kStreamStatus = 1;    // S1：状态与通信
inline constexpr quint8 kStreamControl = 2;   // S2：设备控制与诊断
inline constexpr quint8 kStreamAlarm = 5;     // S5：报警
inline constexpr quint8 kStreamEvent = 6;     // S6：事件报告
inline constexpr quint8 kStreamRecipe = 7;    // S7：配方（Process Program）
inline constexpr quint8 kStreamTerminal = 10; // S10：终端消息

// ---- Function ----
// S1
inline constexpr quint8 kS1F1 = 1;   // Are You Online
inline constexpr quint8 kS1F2 = 2;   // On Line Data
inline constexpr quint8 kS1F3 = 3;   // Status Variable Request
inline constexpr quint8 kS1F4 = 4;   // Status Variable Data
inline constexpr quint8 kS1F13 = 13; // Establish Communications Request
inline constexpr quint8 kS1F14 = 14; // Establish Communications Request Acknowledge
inline constexpr quint8 kS1F17 = 17; // Request ON-LINE
inline constexpr quint8 kS1F18 = 18; // Request ON-LINE Acknowledge
// S2
inline constexpr quint8 kS2F33 = 33; // Define Report
inline constexpr quint8 kS2F34 = 34; // Define Report Acknowledge
inline constexpr quint8 kS2F35 = 35; // Link Event Report
inline constexpr quint8 kS2F36 = 36; // Link Event Report Acknowledge
inline constexpr quint8 kS2F37 = 37; // Enable/Disable Event Report
inline constexpr quint8 kS2F38 = 38; // Enable/Disable Event Report Acknowledge
inline constexpr quint8 kS2F41 = 41; // Host Command
inline constexpr quint8 kS2F42 = 42; // Host Command Acknowledge
// S5
inline constexpr quint8 kS5F1 = 1; // Alarm Report Send
inline constexpr quint8 kS5F2 = 2; // Alarm Report Acknowledge
// S6
inline constexpr quint8 kS6F11 = 11; // Event Report Send
inline constexpr quint8 kS6F12 = 12; // Event Report Acknowledge
// S7
inline constexpr quint8 kS7F3 = 3; // Process Program Send
inline constexpr quint8 kS7F4 = 4; // Process Program Send Acknowledge
inline constexpr quint8 kS7F5 = 5; // Process Program Request
inline constexpr quint8 kS7F6 = 6; // Process Program Data
// S10
inline constexpr quint8 kS10F1 = 1; // Terminal Request
inline constexpr quint8 kS10F2 = 2; // Terminal Request Acknowledge
inline constexpr quint8 kS10F3 = 3; // Terminal Display, Single
inline constexpr quint8 kS10F4 = 4; // Terminal Display, Single Acknowledge

// S2F42 HCACK / S7F4 ACKC7 常用取值
inline constexpr quint8 kHcackOk = 0;              // 接受
inline constexpr quint8 kHcackUnsupported = 1;     // 命令不支持
inline constexpr quint8 kHcackStateNotAllowed = 2; // 当前状态不允许
inline constexpr quint8 kHcackInvalidParameter = 4; // 参数无效
inline constexpr quint8 kAckc7Ok = 0;              // 配方接受
inline constexpr quint8 kAckc7Invalid = 1;         // PPID 无效

// S1F18 ONLACK
inline constexpr quint8 kOnlackOk = 0;       // 接受
inline constexpr quint8 kOnlackDenied = 1;   // 拒绝
inline constexpr quint8 kOnlackNotReady = 2; // 设备未就绪

} // namespace aegis::protocol::secs
