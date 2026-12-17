#pragma once

#include "core/device_config.h"
#include "engine/link_runtime.h"
#include "engine/protocol_handler.h"
#include "engine/time_wheel.h"
#include "service/device_manager.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QtGlobal>

#include <memory>

class QTcpSocket;
class QTimer;

namespace aegis::engine {

class CommandBroker;
class SampleQueue;

struct LinkInit {
    quint32 key = 0;
    quint32 deviceKey = 0;
    bool mainLink = true;
    QString deviceId;
    QString linkId;
    QString role;
    QString deviceName;
    service::LinkSpec spec;
    std::shared_ptr<const core::DeviceConfig> config;
    std::shared_ptr<LinkRuntime> runtime;
};

// I/O 分片：每个分片独立线程/事件循环，承载大量轻量链路。
// 所有 socket 与协议处理器都归属分片线程；定时与重连由分片统一 tick 驱动。
class IoShard : public QObject {
    Q_OBJECT

public:
    IoShard(int index, SampleQueue* queue, CommandBroker* broker,
            QObject* parent = nullptr);
    ~IoShard() override;

    int index() const { return index_; }
    int linkCount() const { return links_.size(); }

    // 线程启动后调用：在分片线程内启动统一 tick 定时器。
    void start();

    // 以下方法在分片线程内执行（由 IoEngine 通过 queued invoke 投递）。
    void addLink(const LinkInit& init);
    void removeLink(quint32 key);
    void connectLink(quint32 key, const service::LinkSpec& spec);
    void disconnectLink(quint32 key, bool manual);
    void closeAll();
    void sendCommand(quint32 key, quint64 requestId, test::DeviceCommand command,
                     int channel, int value);
    void queryText(quint32 key, quint64 requestId, const QString& cmd, int timeoutMs);
    void shutdown();

signals:
    void connectionChanged(quint32 key, bool connected, const QString& detail);
    void connectResult(quint32 key, bool ok, const QString& detail);
    void logMessage(quint32 key, const QString& message);

private:
    struct Link {
        LinkInit init;
        LinkContext context;
        QTcpSocket* socket = nullptr;
        std::unique_ptr<ProtocolHandler> handler;
        bool connected = false;
        bool connecting = false;
        bool manual = false;
        quint64 attemptToken = 0;
        TimeWheel::TimerId connectTimer = 0;
        TimeWheel::TimerId reconnectTimer = 0;
        int reconnectAttempt = 0;
        qint64 lastInboundMs = 0;
    };

    void onTick();
    void refreshContext(Link& link);
    void createHandler(Link& link);
    void startConnect(Link& link, qint64 nowMs);
    void onSocketConnected(quint32 key);
    void onSocketReadyRead(quint32 key);
    void onSocketDisconnected(quint32 key);
    void onSocketError(quint32 key);
    void failConnect(Link& link, const QString& detail);
    void scheduleReconnect(Link& link, qint64 nowMs);
    void emitLog(Link& link, const QString& message);

    int index_ = 0;
    SampleQueue* queue_ = nullptr;
    CommandBroker* broker_ = nullptr;
    QHash<quint32, Link*> links_;
    TimeWheel wheel_;
    QTimer* tickTimer_ = nullptr;
    bool shuttingDown_ = false;
};

} // namespace aegis::engine
