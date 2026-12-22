#pragma once

#include "core/device_config.h"
#include "engine/core/link_runtime.h"
#include "service/device/device_manager.h" // LinkSpec / DeviceSpec 兼容字段
#include "test/device_command.h"

#include <QByteArray>
#include <QString>
#include <QVector>
#include <QtGlobal>

#include <functional>
#include <memory>

namespace aegis::engine {

class SampleQueue;
class CommandBroker;

// 分片线程内一条链路的上下文：协议处理器只通过这里读写 socket/统计/队列。
struct LinkContext {
    quint32 key = 0;
    quint32 deviceKey = 0;
    bool mainLink = true;
    QString deviceId;
    QString linkId;
    QString deviceName;
    service::LinkSpec spec;
    std::shared_ptr<const core::DeviceConfig> config;
    std::shared_ptr<LinkRuntime> runtime;
    SampleQueue* queue = nullptr;
    CommandBroker* broker = nullptr;
    qint64 lastDataMs = 0;
    quint16 nextSeq = 1;
    bool transportConnected = false;
    std::function<void(const QByteArray&)> send; // 由分片传输层注入（IOCP 异步写）
    std::function<void(const QString&)> log;

    int channelCount() const
    {
        return config != nullptr ? qMax(1, config->channelCount) : 1;
    }

    void sendBytes(const QByteArray& data);
    void complete(quint64 requestId, bool ok, quint8 status = 0,
                  const QString& text = QString());
    void logLine(const QString& message);
};

// 协议处理器接口：连接建立、字节流解析、周期回调与命令下发。
class ProtocolHandler {
public:
    virtual ~ProtocolHandler() = default;

    void bind(LinkContext* context) { ctx_ = context; }
    virtual void onConnected() = 0;
    virtual void onBytes(const QByteArray& data) = 0;
    virtual void onTick(qint64 nowMs) { Q_UNUSED(nowMs); }
    virtual void sendCommand(quint64 requestId, test::DeviceCommand command,
                             int channel, int value);
    virtual void queryText(quint64 requestId, const QString& cmd, int timeoutMs);
    virtual void reset() {}

protected:
    void pushScalars(const QVector<double>& values, const QVector<int>* fieldChannels = nullptr);
    void pushRegisters(const QVector<quint16>& registers);
    void pushInterleaved(const std::int16_t* data, int points, int channels,
                         quint32 timestampMs, float startSec, qint64 wallMs);
    void pushSample(const std::int16_t* data, int points, quint32 timestampMs,
                    float startSec, qint64 wallMs);
    void applyCalibration(std::vector<std::int16_t>& samples) const;

    LinkContext* ctx_ = nullptr;
};

} // namespace aegis::engine
