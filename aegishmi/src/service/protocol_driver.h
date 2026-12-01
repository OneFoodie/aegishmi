#pragma once // 头文件保护

#include "test/device_command.h" // DeviceCommand（命令字）

#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVector>

#include <cstdint>

namespace aegis::service {

struct LinkSpec;        // 链路参数（service/device_manager.h）
struct DiscoveryTarget; // 探测目标（service/discovery_service.h）
struct DiscoveryResult; // 探测结果（service/discovery_service.h）

// =============================================================================
// ProtocolCapabilities —— 协议能力声明（docs/03 第 14 章）
//
// 能力直接驱动界面与发现流程：不可写协议隐藏设定值步骤，
// 不可发现协议不进入发现目标。
// =============================================================================
struct ProtocolCapabilities {
    bool readable = true;        // 可采集数据
    bool writable = false;       // 可下发命令（默认只读）
    bool versionReadable = false; // 可读版本号
    bool discoverable = false;   // 可被 DiscoveryService 探测
    bool eventDriven = false;    // 设备主动推送（订阅），而非轮询
    int defaultPort = 0;         // 默认端口；0 表示无网络端口
};

// 客户端实现形态：进程内第三方库 / 边车进程 / 本地实现（仅 custom、SCPI）。
enum class BackendKind { InProcessLibrary, Sidecar, Local };

inline QString backendKindText(BackendKind kind)
{
    switch (kind) {
    case BackendKind::InProcessLibrary:
        return QStringLiteral("library");
    case BackendKind::Sidecar:
        return QStringLiteral("sidecar");
    case BackendKind::Local:
        return QStringLiteral("local");
    }
    return QStringLiteral("unknown");
}

// 链路错误分类：适配层把库错误码统一映射到这里，禁止静默成功。
enum class LinkError {
    None,
    Timeout,
    Refused,
    Dns,
    Protocol,
    Auth,
    DeviceError,
    Busy,
    Unsupported,
    SidecarDown,
};

inline QString linkErrorText(LinkError error)
{
    switch (error) {
    case LinkError::None:
        return QStringLiteral("无错误");
    case LinkError::Timeout:
        return QStringLiteral("超时");
    case LinkError::Refused:
        return QStringLiteral("连接被拒");
    case LinkError::Dns:
        return QStringLiteral("地址解析失败");
    case LinkError::Protocol:
        return QStringLiteral("协议错误");
    case LinkError::Auth:
        return QStringLiteral("鉴权失败");
    case LinkError::DeviceError:
        return QStringLiteral("设备返回错误");
    case LinkError::Busy:
        return QStringLiteral("链路忙");
    case LinkError::Unsupported:
        return QStringLiteral("不支持的操作");
    case LinkError::SidecarDown:
        return QStringLiteral("边车不可用");
    }
    return QStringLiteral("未知错误");
}

// 写入命令：命令字 + 通道 + 数值（单位随命令，见 test/device_command.h）。
struct CommandRequest {
    test::DeviceCommand command = test::DeviceCommand::Unknown;
    int channel = 0;
    int value = 0;
};

// =============================================================================
// IProtocolClient —— 平台与协议实现之间的唯一契约
//
// DeviceService、ui/ 只依赖本接口；第三方库头文件只允许出现在适配层。
// valuesUpdated 必须携带设备时标（无时标的协议用主机接收时刻），入环前统一毫秒。
// =============================================================================
class IProtocolClient : public QObject {
    Q_OBJECT

public:
    explicit IProtocolClient(QObject* parent = nullptr)
        : QObject(parent)
    {
    }
    ~IProtocolClient() override = default;

    // 打开链路（异步，结果通过 opened / closed / logMessage 通知）。
    virtual bool open(const LinkSpec& spec, QString* error) = 0;
    virtual void close() = 0;
    // 下发命令；不支持写入的协议返回 false 并写 error（Unsupported）。
    virtual bool write(const CommandRequest& command, QString* error) = 0;
    // 文本查询（版本号/仪器读数）；成功时 reply 为去掉首尾空白的响应。
    virtual bool queryText(const QString& query, QString* reply, QString* error,
                           int timeoutMs = 1000) = 0;

signals:
    void opened();
    void closed(const QString& reason);
    // 一次采样（values 按通道顺序，单位已转换为通道单位）。
    void valuesUpdated(const QVector<double>& values, qint64 deviceMs);
    void logMessage(const QString& text);
};

// =============================================================================
// ProtocolDriver —— 协议驱动（静态注册到 ProtocolRegistry）
//
// createClient 按 backend 创建实现；驱动不支持的 backend 返回 nullptr。
// =============================================================================
class ProtocolDriver {
public:
    virtual ~ProtocolDriver() = default;

    virtual QString key() const = 0; // "scpi" / "modbusTcp" / "s7" ...
    virtual ProtocolCapabilities capabilities() const = 0;
    virtual QJsonObject optionSchema() const = 0;
    virtual IProtocolClient* createClient(BackendKind kind, QObject* parent) = 0;
    virtual bool probe(const DiscoveryTarget& target, DiscoveryResult* out) const = 0;
};

} // namespace aegis::service
