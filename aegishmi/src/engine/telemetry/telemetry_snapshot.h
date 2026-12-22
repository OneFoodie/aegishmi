#pragma once

#include "service/device/device_summary.h"
#include "storage/system_repository.h"

#include <QMetaType>
#include <QString>
#include <QVector>
#include <QtGlobal>

namespace aegis::engine {

// 每 200ms 发布的不可变 UI 快照（仅含聚合计数与变化链路）。
struct TelemetrySnapshot {
    quint64 sequence = 0;
    qint64 timestampMs = 0;
    int totalLinks = 0;
    int onlineLinks = 0;
    int withDataLinks = 0;
    std::uint64_t totalFrames = 0;
    std::uint64_t totalBytes = 0;
    std::uint64_t droppedChunks = 0;
    QVector<quint32> changedLinks; // 连接/首帧状态发生变化的链路 key
};

struct SummaryBatchItem {
    QString deviceId;
    aegis::service::DeviceSummary summary;
};

struct AlarmSignalItem {
    bool raised = false;
    QString deviceId;
    int alarmId = 0;
    aegis::storage::AlarmRecord record;
};

} // namespace aegis::engine

Q_DECLARE_METATYPE(aegis::engine::TelemetrySnapshot)
