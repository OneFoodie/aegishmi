#include "service/protocol/protocol_registry.h"

#include "infra/scpi_client.h"          // SCPI 本地客户端（仅此适配层可见）
#include "service/discovery/discovery_service.h"  // DiscoveryTarget / DiscoveryResult

#ifdef AEGIS_HAS_LIBMODBUS
#include "infra/backends/modbus_tcp_protocol_client.h" // Modbus 适配（libmodbus 动态库）
#endif

#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonObject>
#include <QMetaObject>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <utility>

namespace aegis::service {

namespace {

constexpr int kScpiDefaultPort = 5025;
constexpr int kScpiProbeTimeoutMs = 800;

// =============================================================================
// ScpiProtocolClient —— SCPI 本地实现（包装 infra::ScpiClient）
//
// 只读：周期查询命令解析出的数值乘 scale 后作为一次采样发出；
// 写入命令显式返回 Unsupported，不静默成功。
// =============================================================================
class ScpiProtocolClient final : public IProtocolClient {
    Q_OBJECT

public:
    explicit ScpiProtocolClient(QObject* parent = nullptr)
        : IProtocolClient(parent)
        , client_(new infra::ScpiClient(this))
    {
        connect(client_, &infra::ScpiClient::opened, this, [this] {
            connected_ = true;
            emit opened();
        });
        connect(client_, &infra::ScpiClient::closed, this, [this] {
            connected_ = false;
            emit closed(QStringLiteral("仪器连接断开"));
        });
        connect(client_, &infra::ScpiClient::failed, this, [this](const QString& reason) {
            connected_ = false;
            emit logMessage(QStringLiteral("SCPI 错误：") + reason);
        });
        // 轮询读数没有设备时标，用主机接收时刻并在注释中标注。
        connect(client_, &infra::ScpiClient::measurement, this, [this](double value) {
            emit valuesUpdated(QVector<double>{value * scale_},
                               QDateTime::currentMSecsSinceEpoch());
        });
    }

    bool open(const LinkSpec& spec, QString* error) override;
    void close() override;
    bool write(const CommandRequest& command, QString* error) override;
    bool queryText(const QString& query, QString* reply, QString* error,
                   int timeoutMs) override;

private:
    infra::ScpiClient* client_ = nullptr;
    double scale_ = 1.0;
    bool connected_ = false;
    quint16 nextTransaction_ = 1;
};

bool ScpiProtocolClient::open(const LinkSpec& spec, QString* error)
{
    if (error != nullptr)
        error->clear();

    scale_ = (std::isfinite(spec.scpiScale) && spec.scpiScale != 0.0)
                 ? spec.scpiScale
                 : 1.0;
    const QString host = spec.host.trimmed().isEmpty() ? QStringLiteral("127.0.0.1")
                                                       : spec.host.trimmed();
    const quint16 port = spec.port != 0 ? spec.port : quint16(kScpiDefaultPort);
    const QString query = spec.scpiQuery.trimmed().isEmpty()
                              ? QStringLiteral("MEAS:VOLT:DC?")
                              : spec.scpiQuery.trimmed();
    const int pollMs = std::clamp(spec.scpiPollMs, 50, 5000);

    QMetaObject::invokeMethod(client_, [client = client_, host, port, query, pollMs] {
        client->setPolling(query, pollMs);
        client->open(host, port);
    }, Qt::QueuedConnection);
    return true;
}

void ScpiProtocolClient::close()
{
    connected_ = false;
    QMetaObject::invokeMethod(client_, [client = client_] { client->close(); },
                              Qt::QueuedConnection);
}

bool ScpiProtocolClient::write(const CommandRequest& command, QString* error)
{
    Q_UNUSED(command)
    if (error != nullptr)
        *error = QStringLiteral("SCPI 驱动为只读，不支持写入命令（%1）")
                     .arg(linkErrorText(LinkError::Unsupported));
    return false;
}

bool ScpiProtocolClient::queryText(const QString& query, QString* reply, QString* error,
                                   int timeoutMs)
{
    auto fail = [error](const QString& reason) {
        if (error != nullptr)
            *error = reason;
        return false;
    };

    if (error != nullptr)
        error->clear();
    if (reply != nullptr)
        reply->clear();
    if (!connected_)
        return fail(QStringLiteral("SCPI 未连接"));

    const QString command = query.trimmed().isEmpty() ? QStringLiteral("*IDN?")
                                                      : query.trimmed();
    const quint16 transaction = nextTransaction_++;
    const int waitMs = std::clamp(timeoutMs, 1, 60000);

    bool done = false;
    bool ok = false;
    QString response;
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, &loop, [&loop] { loop.quit(); });
    // 接收方上下文用 &loop：客户端在其它线程时信号会排队回本线程处理。
    const QMetaObject::Connection conn = connect(
        client_, &infra::ScpiClient::queryCompleted, &loop,
        [&](quint16 tx, bool success, const QString& text) {
            if (tx != transaction)
                return;
            done = true;
            ok = success;
            response = text.trimmed();
            loop.quit();
        });

    timer.start(waitMs + 200);
    QMetaObject::invokeMethod(client_, [client = client_, transaction, command, waitMs] {
        client->query(transaction, command.toLatin1(), waitMs);
    }, Qt::QueuedConnection);
    loop.exec();
    disconnect(conn);

    if (!done)
        return fail(QStringLiteral("SCPI 查询无响应（%1）")
                        .arg(linkErrorText(LinkError::Timeout)));
    if (!ok)
        return fail(QStringLiteral("SCPI 查询失败（%1）")
                        .arg(linkErrorText(LinkError::DeviceError)));
    if (reply != nullptr)
        *reply = response;
    return true;
}

// SCPI 探测：*IDN? 返回"厂商,型号,序列号,固件版本"。
void probeScpi(const DiscoveryTarget& target, DiscoveryResult* out)
{
    if (out == nullptr)
        return;

    QTcpSocket socket;
    const quint16 port = target.port != 0 ? target.port : quint16(kScpiDefaultPort);
    socket.connectToHost(target.host, port);
    if (!socket.waitForConnected(500))
        return;
    socket.write("*IDN?\n");
    if (!socket.waitForBytesWritten(300))
        return;

    QByteArray buffer;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < kScpiProbeTimeoutMs) {
        if (buffer.contains('\n'))
            break;
        const int remain = std::max(
            1, kScpiProbeTimeoutMs - static_cast<int>(timer.elapsed()));
        if (!socket.waitForReadyRead(remain))
            break;
        buffer.append(socket.readAll());
    }

    const QList<QByteArray> parts = buffer.trimmed().split(',');
    if (parts.isEmpty() || parts.first().trimmed().isEmpty())
        return;

    out->protocol = QStringLiteral("scpi");
    out->host = target.host;
    out->port = port;
    out->vendor = QString::fromLatin1(parts.value(0)).trimmed();
    if (parts.size() > 1)
        out->model = QString::fromLatin1(parts.value(1)).trimmed();
    if (parts.size() > 2)
        out->serial = QString::fromLatin1(parts.value(2)).trimmed();
    if (parts.size() > 3)
        out->version = QString::fromLatin1(parts.value(3)).trimmed();
    out->reachable = true;
    out->confidence = 0.9;
}

// =============================================================================
// ScpiProtocolDriver —— SCPI 驱动（BackendKind::Local 唯一实现）
// =============================================================================
class ScpiProtocolDriver final : public ProtocolDriver {
public:
    QString key() const override { return QStringLiteral("scpi"); }

    ProtocolCapabilities capabilities() const override
    {
        ProtocolCapabilities caps;
        caps.readable = true;
        caps.writable = false;
        caps.versionReadable = true;
        caps.discoverable = true;
        caps.eventDriven = false;
        caps.defaultPort = kScpiDefaultPort;
        return caps;
    }

    QJsonObject optionSchema() const override
    {
        QJsonObject host;
        host.insert(QStringLiteral("type"), QStringLiteral("string"));
        host.insert(QStringLiteral("title"), QStringLiteral("主机地址"));
        host.insert(QStringLiteral("default"), QStringLiteral("127.0.0.1"));

        QJsonObject port;
        port.insert(QStringLiteral("type"), QStringLiteral("integer"));
        port.insert(QStringLiteral("title"), QStringLiteral("端口"));
        port.insert(QStringLiteral("default"), kScpiDefaultPort);

        QJsonObject query;
        query.insert(QStringLiteral("type"), QStringLiteral("string"));
        query.insert(QStringLiteral("title"), QStringLiteral("周期查询命令"));
        query.insert(QStringLiteral("default"), QStringLiteral("MEAS:VOLT:DC?"));

        QJsonObject pollMs;
        pollMs.insert(QStringLiteral("type"), QStringLiteral("integer"));
        pollMs.insert(QStringLiteral("title"), QStringLiteral("轮询周期(ms)"));
        pollMs.insert(QStringLiteral("minimum"), 50);
        pollMs.insert(QStringLiteral("maximum"), 5000);
        pollMs.insert(QStringLiteral("default"), 100);

        QJsonObject scale;
        scale.insert(QStringLiteral("type"), QStringLiteral("number"));
        scale.insert(QStringLiteral("title"), QStringLiteral("换算系数"));
        scale.insert(QStringLiteral("default"), 1.0);

        QJsonObject transport;
        transport.insert(QStringLiteral("type"), QStringLiteral("string"));
        transport.insert(QStringLiteral("title"), QStringLiteral("传输方式"));
        transport.insert(QStringLiteral("default"), QStringLiteral("tcp"));
        transport.insert(QStringLiteral("enum"),
                         QJsonArray{QStringLiteral("tcp"), QStringLiteral("visa"),
                                    QStringLiteral("usbtmc")});

        QJsonObject properties;
        properties.insert(QStringLiteral("host"), host);
        properties.insert(QStringLiteral("port"), port);
        properties.insert(QStringLiteral("scpiQuery"), query);
        properties.insert(QStringLiteral("scpiPollMs"), pollMs);
        properties.insert(QStringLiteral("scpiScale"), scale);
        properties.insert(QStringLiteral("transport"), transport);

        QJsonObject schema;
        schema.insert(QStringLiteral("type"), QStringLiteral("object"));
        schema.insert(QStringLiteral("properties"), properties);
        return schema;
    }

    IProtocolClient* createClient(BackendKind kind, QObject* parent) override
    {
        if (kind != BackendKind::Local)
            return nullptr;
        return new ScpiProtocolClient(parent);
    }

    bool probe(const DiscoveryTarget& target, DiscoveryResult* out) const override
    {
        probeScpi(target, out);
        return out != nullptr && out->reachable;
    }
};

} // namespace

ProtocolRegistry& ProtocolRegistry::instance()
{
    static ProtocolRegistry registry;
    return registry;
}

ProtocolRegistry::ProtocolRegistry()
{
    // 静态注册：编译期表，不扫描用户目录。
    registerDriver(std::make_unique<ScpiProtocolDriver>());
#ifdef AEGIS_HAS_LIBMODBUS
    registerDriver(infra::createModbusTcpDriver());
#endif
}

QString ProtocolRegistry::normalize(const QString& key)
{
    return key.trimmed().toLower();
}

bool ProtocolRegistry::registerDriver(std::unique_ptr<ProtocolDriver> driver)
{
    if (!driver)
        return false;
    const QString key = normalize(driver->key());
    if (key.isEmpty() || drivers_.contains(key))
        return false;
    drivers_.insert(key, std::shared_ptr<ProtocolDriver>(std::move(driver)));
    return true;
}

ProtocolDriver* ProtocolRegistry::find(const QString& key) const
{
    return drivers_.value(normalize(key)).get();
}

QStringList ProtocolRegistry::keys() const
{
    QStringList list = drivers_.keys();
    list.sort();
    return list;
}

ProtocolCapabilities ProtocolRegistry::capabilities(const QString& key) const
{
    ProtocolDriver* driver = find(key);
    if (driver != nullptr)
        return driver->capabilities();

    ProtocolCapabilities caps;
    caps.readable = false;
    return caps;
}

QJsonObject ProtocolRegistry::optionSchema(const QString& key) const
{
    ProtocolDriver* driver = find(key);
    return driver != nullptr ? driver->optionSchema() : QJsonObject{};
}

IProtocolClient* ProtocolRegistry::createClient(const QString& key, BackendKind kind,
                                                QObject* parent, QString* error) const
{
    if (error != nullptr)
        error->clear();

    ProtocolDriver* driver = find(key);
    if (driver == nullptr) {
        if (error != nullptr)
            *error = QStringLiteral("未知协议驱动：%1").arg(key);
        return nullptr;
    }

    IProtocolClient* client = driver->createClient(kind, parent);
    if (client == nullptr && error != nullptr)
        *error = QStringLiteral("驱动 %1 不支持 backend=%2")
                     .arg(driver->key(), backendKindText(kind));
    return client;
}

} // namespace aegis::service

#include "protocol_registry.moc"
