#pragma once

#include "core/device_config.h"
#include "engine/core/link_runtime.h"
#include "engine/core/time_wheel.h"
#include "engine/protocol/protocol_handler.h"
#include "engine/transport/iocp_transport.h"
#include "service/device/device_manager.h"

#include <QHash>
#include <QObject>
#include <QString>
#include <QtGlobal>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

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

// I/O 分片：独立原生 IOCP 线程，承载大量轻量链路。
// 传输层使用 ConnectEx + WSARecv/WSASend 异步操作，不再使用 QTcpSocket；
// 上层 ProtocolHandler 与 EngineFacade 接口保持不变。
class IoShard : public QObject {
    Q_OBJECT

public:
    IoShard(int index, SampleQueue* queue, CommandBroker* broker,
            QObject* parent = nullptr);
    ~IoShard() override;

    int index() const { return index_; }
    int linkCount() const { return linkCount_.load(std::memory_order_relaxed); }
    void start() {}

    // 线程安全：统一投递到本分片的 IOCP 线程执行。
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
        std::unique_ptr<ProtocolHandler> handler;
        bool connected = false;
        bool connecting = false;
        bool manual = false;
        bool aborting = false;
        bool pendingRemove = false;
        quint64 attemptToken = 0;
        TimeWheel::TimerId connectTimer = 0;
        TimeWheel::TimerId reconnectTimer = 0;
        int reconnectAttempt = 0;
        qint64 lastInboundMs = 0;

        // ---- 原生 socket / IOCP 状态 ----
        quintptr sock = 0;
        IoOverlapped connectOv;
        IoOverlapped recvOv;
        IoOverlapped sendOv;
        int pendingOps = 0;
        bool recvPending = false;
        bool sendPending = false;
        quint32 connectBytes = 0;
        quint32 recvBytes = 0;
        quint32 recvFlags = 0;
        quint32 sendBytes = 0;
        char recvBuf[16384] = {};
        // sendActive 为当前正在异步发送的稳定缓冲；发送期间不修改其内存。
        std::vector<char> sendActive;
        std::vector<char> sendQueue;
        std::size_t sendSent = 0;
    };

    void post(std::function<void()> fn);
    void run();
    void processCommands();
    void handleCompletion(const IocpCompletion& completion);
    void tick(qint64 nowMs);

    void refreshContext(Link& link);
    void createHandler(Link& link);
    void addLinkInternal(const LinkInit& init);
    void removeLinkInternal(quint32 key);
    void connectLinkInternal(quint32 key, const service::LinkSpec& spec);
    void disconnectLinkInternal(quint32 key, bool manual);
    void closeAllInternal();
    void sendCommandInternal(quint32 key, quint64 requestId, test::DeviceCommand command,
                             int channel, int value);
    void queryTextInternal(quint32 key, quint64 requestId, const QString& cmd,
                           int timeoutMs);

    void startConnect(Link& link, qint64 nowMs);
    void failConnect(Link& link, const QString& detail);
    void onDisconnected(Link& link, const QString& detail);
    void abortSocket(Link& link);
    void maybeFinalizeSocket(Link& link);
    void scheduleReconnect(Link& link, qint64 nowMs);
    bool startRecv(Link& link, QString* error = nullptr);
    void flushSend(Link& link);
    void sendData(quint32 key, const QByteArray& data);
    void emitLog(Link& link, const QString& message);
    void processDeferredRemovals();
    void performShutdown();

    int index_ = 0;
    SampleQueue* queue_ = nullptr;
    CommandBroker* broker_ = nullptr;
    void* iocp_ = nullptr;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> accepting_{true};
    std::atomic<bool> shuttingDown_{false};
    std::atomic<bool> shutdownStarted_{false};
    std::atomic<int> linkCount_{0};
    bool shutdownPerformed_ = false; // 仅 IOCP 线程访问

    std::mutex commandMutex_;
    std::deque<std::function<void()>> commands_;
    QHash<quint32, Link*> links_; // 仅 IOCP 线程访问
    TimeWheel wheel_;
    char wakeSentinel_ = 0;
};

} // namespace aegis::engine
