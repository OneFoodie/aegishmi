#include "service/device/services/device_protocol_service.h"

#include <QDateTime>

#include <algorithm>

namespace aegis::service {

DeviceProtocolService::DeviceProtocolService(const DeviceServiceContext& ctx, QObject* parent)
    : QObject(parent)
    , ctx_(ctx)
{
}

bool DeviceProtocolService::isHexLogging() const
{
    return ctx_.hexLogging != nullptr
        && ctx_.hexLogging->load(std::memory_order_relaxed);
}

qint64 DeviceProtocolService::lastInboundAgeMs() const
{
    if (ctx_.lastInboundMs == nullptr)
        return -1;
    const qint64 lastInbound = ctx_.lastInboundMs->load(std::memory_order_relaxed);
    if (lastInbound <= 0)
        return -1;
    return std::max<qint64>(0, QDateTime::currentMSecsSinceEpoch() - lastInbound);
}

test::MotionOutcome DeviceProtocolService::runMotion(const test::MotionSpec&)
{
    test::MotionOutcome outcome;
    outcome.error = QStringLiteral("运动控制仅支持自定义帧协议链路");
    return outcome;
}

} // namespace aegis::service
