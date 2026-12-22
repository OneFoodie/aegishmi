#include "infra/backends/modbus_tcp_protocol_client.h"

#include "service/discovery/discovery_service.h" // DiscoveryTarget / DiscoveryResult

// 第三方库头文件只允许出现在本适配层，且不修改上游源码。
#include <modbus-tcp.h>

#include <QDateTime>
#include <QJsonObject>
#include <QJsonValue>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <cmath>

namespace aegis::infra {

namespace {

constexpr int kDefaultPort = 502;
constexpr int kDefaultPollMs = 20;
constexpr int kDefaultRegisterCount = 6;
constexpr int kMaxRegisterCount = 125; // FC04 单次读取上限
constexpr int kMaxConsecutiveFailures = 5;

int optionInt(const QJsonObject& options, const QString& key, int fallback, int minimum,
              int maximum)
{
    const QJsonValue value = options.value(key);
    if (!value.isDouble())
        return fallback;
    return std::clamp(value.toInt(fallback), minimum, maximum);
}

double optionDouble(const QJsonObject& options, const QString& key, double fallback)
{
    const QJsonValue value = options.value(key);
    if (!value.isDouble())
        return fallback;
    const double parsed = value.toDouble(fallback);
    return std::isfinite(parsed) && parsed != 0.0 ? parsed : fallback;
}

QString describeError(const QString& action, int error)
{
    return QStringLiteral("%1：%2").arg(action,
                                        QString::fromLatin1(modbus_strerror(error)));
}

// =============================================================================
// ModbusTcpProtocolClient —— libmodbus 进程内实现
//
// 轮询：按 pollMs 用 FC04 读取 startAddress 起的 registerCount 个输入寄存器，
//       寄存器按有符号 16 位解释后乘 scale 作为一次采样发出；
// 写入：SET_VOUT → voutRegister，SET_IOUT → ioutRegister（FC06）；
// 错误：读失败按次数累计，连续 5 次断开并通知 closed，避免界面长期假在线。
// 线程：libmodbus 上下文非线程安全，对象必须固定在同一线程内使用。
// =============================================================================
class ModbusTcpProtocolClient final : public service::IProtocolClient {
public:
    explicit ModbusTcpProtocolClient(QObject* parent = nullptr)
        : IProtocolClient(parent)
        , pollTimer_(new QTimer(this))
    {
        connect(pollTimer_, &QTimer::timeout, this, &ModbusTcpProtocolClient::poll);
    }

    ~ModbusTcpProtocolClient() override
    {
        release();
    }

    bool open(const service::LinkSpec& spec, QString* error) override;
    void close() override;
    bool write(const service::CommandRequest& command, QString* error) override;
    bool queryText(const QString& query, QString* reply, QString* error,
                   int timeoutMs) override;

private:
    void poll();
    void release();
    void handleFailure(const QString& reason);

    modbus_t* ctx_ = nullptr;
    QTimer* pollTimer_ = nullptr;
    bool connected_ = false;
    int registerCount_ = kDefaultRegisterCount;
    int startAddress_ = 0;
    int voutRegister_ = 0;
    int ioutRegister_ = 1;
    double scale_ = 1.0;
    int failureCount_ = 0;
};

bool ModbusTcpProtocolClient::open(const service::LinkSpec& spec, QString* error)
{
    if (error != nullptr)
        error->clear();

    // 重复打开视为重连：先释放旧上下文。
    pollTimer_->stop();
    connected_ = false;
    release();

    const QString host = spec.host.trimmed().isEmpty() ? QStringLiteral("127.0.0.1")
                                                       : spec.host.trimmed();
    const int port = spec.port != 0 ? spec.port : kDefaultPort;
    const QJsonObject options = spec.options;
    registerCount_ =
        optionInt(options, QStringLiteral("registerCount"), kDefaultRegisterCount, 1,
                  kMaxRegisterCount);
    startAddress_ = optionInt(options, QStringLiteral("startAddress"), 0, 0, 65535);
    voutRegister_ = optionInt(options, QStringLiteral("voutRegister"), 0, 0, 65535);
    ioutRegister_ = optionInt(options, QStringLiteral("ioutRegister"), 1, 0, 65535);
    scale_ = optionDouble(options, QStringLiteral("scale"), 1.0);
    const int responseTimeoutMs =
        optionInt(options, QStringLiteral("responseTimeoutMs"), 500, 50, 5000);
    failureCount_ = 0;

    ctx_ = modbus_new_tcp(host.toUtf8().constData(), port);
    if (ctx_ == nullptr) {
        if (error != nullptr)
            *error = QStringLiteral("创建 libmodbus 上下文失败");
        return false;
    }
    modbus_set_slave(ctx_, spec.unitId != 0 ? spec.unitId : 1);
    modbus_set_response_timeout(ctx_, quint32(responseTimeoutMs / 1000),
                                quint32((responseTimeoutMs % 1000) * 1000));
    if (modbus_connect(ctx_) != 0) {
        const QString reason = describeError(QStringLiteral("Modbus 连接失败"), errno);
        release();
        if (error != nullptr)
            *error = reason;
        return false;
    }

    connected_ = true;
    emit opened();
    pollTimer_->start(optionInt(options, QStringLiteral("pollMs"), kDefaultPollMs, 10,
                                5000));
    return true;
}

void ModbusTcpProtocolClient::close()
{
    pollTimer_->stop();
    const bool wasConnected = connected_;
    connected_ = false;
    release();
    if (wasConnected)
        emit closed(QStringLiteral("Modbus 链路已关闭"));
}

bool ModbusTcpProtocolClient::write(const service::CommandRequest& command,
                                    QString* error)
{
    auto fail = [error](const QString& reason) {
        if (error != nullptr)
            *error = reason;
        return false;
    };

    if (!connected_ || ctx_ == nullptr)
        return fail(QStringLiteral("Modbus 未连接"));

    int address = -1;
    switch (command.command) {
    case aegis::test::DeviceCommand::SetVout:
        address = voutRegister_;
        break;
    case aegis::test::DeviceCommand::SetIout:
        address = ioutRegister_;
        break;
    default:
        return fail(QStringLiteral("Modbus 仅支持 SET_VOUT/SET_IOUT（%1）")
                        .arg(service::linkErrorText(service::LinkError::Unsupported)));
    }

    const quint16 value = static_cast<quint16>(std::clamp(command.value, 0, 65535));
    if (modbus_write_register(ctx_, address, value) != 1)
        return fail(describeError(QStringLiteral("写寄存器失败"), errno));
    return true;
}

bool ModbusTcpProtocolClient::queryText(const QString& query, QString* reply,
                                        QString* error, int timeoutMs)
{
    Q_UNUSED(query)
    Q_UNUSED(reply)
    Q_UNUSED(timeoutMs)
    if (error != nullptr)
        *error = QStringLiteral("Modbus 不支持文本查询（%1）")
                     .arg(service::linkErrorText(service::LinkError::Unsupported));
    return false;
}

void ModbusTcpProtocolClient::poll()
{
    if (!connected_ || ctx_ == nullptr)
        return;

    QVector<quint16> registers(registerCount_, 0);
    const int read = modbus_read_input_registers(ctx_, startAddress_, registerCount_,
                                                 registers.data());
    if (read != registerCount_) {
        handleFailure(describeError(QStringLiteral("读取输入寄存器失败"), errno));
        return;
    }

    failureCount_ = 0;
    QVector<double> values;
    values.reserve(read);
    // 寄存器按有符号 16 位解释，与自定义协议的 int16 采样口径一致。
    for (int i = 0; i < read; ++i)
        values.append(static_cast<qint16>(registers.at(i)) * scale_);

    emit valuesUpdated(values, QDateTime::currentMSecsSinceEpoch());
}

void ModbusTcpProtocolClient::release()
{
    if (ctx_ == nullptr)
        return;
    modbus_close(ctx_);
    modbus_free(ctx_);
    ctx_ = nullptr;
}

void ModbusTcpProtocolClient::handleFailure(const QString& reason)
{
    ++failureCount_;
    if (failureCount_ == 1 || failureCount_ % kMaxConsecutiveFailures == 0)
        emit logMessage(reason);

    if (failureCount_ >= kMaxConsecutiveFailures) {
        pollTimer_->stop();
        connected_ = false;
        release();
        failureCount_ = 0;
        emit closed(QStringLiteral("Modbus 通信连续失败，已断开"));
    }
}

// Modbus 探测：FC04 读 1 个输入寄存器，读得到即认为链路可达（只读，不写设备）。
bool probeModbusTcp(const service::DiscoveryTarget& target,
                    service::DiscoveryResult* out)
{
    if (out == nullptr)
        return false;

    const int port = target.port != 0 ? target.port : kDefaultPort;
    modbus_t* ctx = modbus_new_tcp(target.host.toUtf8().constData(), port);
    if (ctx == nullptr)
        return false;

    modbus_set_slave(ctx, target.unitId != 0 ? target.unitId : 1);
    modbus_set_response_timeout(ctx, 0, 300000);
    bool reachable = false;
    if (modbus_connect(ctx) == 0) {
        quint16 value = 0;
        reachable = modbus_read_input_registers(ctx, 0, 1, &value) == 1;
        modbus_close(ctx);
    }
    modbus_free(ctx);
    if (!reachable)
        return false;

    out->protocol = QStringLiteral("modbusTcp");
    out->host = target.host;
    out->port = quint16(port);
    out->unitId = target.unitId != 0 ? target.unitId : 1;
    out->reachable = true;
    out->confidence = 0.8;
    return true;
}

// =============================================================================
// ModbusTcpProtocolDriver —— 进程内库实现（BackendKind::InProcessLibrary）
// =============================================================================
class ModbusTcpProtocolDriver final : public service::ProtocolDriver {
public:
    QString key() const override { return QStringLiteral("modbusTcp"); }

    service::ProtocolCapabilities capabilities() const override
    {
        service::ProtocolCapabilities caps;
        caps.readable = true;
        caps.writable = true;
        caps.versionReadable = false;
        caps.discoverable = true;
        caps.eventDriven = false;
        caps.defaultPort = kDefaultPort;
        return caps;
    }

    QJsonObject optionSchema() const override
    {
        QJsonObject properties;
        properties.insert(QStringLiteral("host"), field(QStringLiteral("string"),
                                                        QStringLiteral("主机地址"),
                                                        QStringLiteral("127.0.0.1")));
        properties.insert(QStringLiteral("port"), field(QStringLiteral("integer"),
                                                        QStringLiteral("端口"),
                                                        double(kDefaultPort)));
        properties.insert(QStringLiteral("unitId"), field(QStringLiteral("integer"),
                                                          QStringLiteral("站号"), 1.0));
        properties.insert(QStringLiteral("registerCount"),
                          boundedField(QStringLiteral("寄存器数量"), kDefaultRegisterCount, 1,
                                       kMaxRegisterCount));
        properties.insert(QStringLiteral("startAddress"),
                          boundedField(QStringLiteral("起始地址"), 0, 0, 65535));
        properties.insert(QStringLiteral("pollMs"),
                          boundedField(QStringLiteral("轮询周期(ms)"), kDefaultPollMs, 10,
                                       5000));
        properties.insert(QStringLiteral("responseTimeoutMs"),
                          boundedField(QStringLiteral("响应超时(ms)"), 500, 50, 5000));
        properties.insert(QStringLiteral("voutRegister"),
                          boundedField(QStringLiteral("输出电压寄存器"), 0, 0, 65535));
        properties.insert(QStringLiteral("ioutRegister"),
                          boundedField(QStringLiteral("输出电流寄存器"), 1, 0, 65535));

        QJsonObject schema;
        schema.insert(QStringLiteral("type"), QStringLiteral("object"));
        schema.insert(QStringLiteral("properties"), properties);
        return schema;
    }

    service::IProtocolClient* createClient(service::BackendKind kind,
                                           QObject* parent) override
    {
        if (kind != service::BackendKind::InProcessLibrary)
            return nullptr;
        return new ModbusTcpProtocolClient(parent);
    }

    bool probe(const service::DiscoveryTarget& target,
               service::DiscoveryResult* out) const override
    {
        return probeModbusTcp(target, out);
    }

private:
    static QJsonObject field(const QString& type, const QString& title,
                             const QJsonValue& defaultValue)
    {
        QJsonObject object;
        object.insert(QStringLiteral("type"), type);
        object.insert(QStringLiteral("title"), title);
        object.insert(QStringLiteral("default"), defaultValue);
        return object;
    }

    static QJsonObject boundedField(const QString& title, int defaultValue, int minimum,
                                    int maximum)
    {
        QJsonObject object =
            field(QStringLiteral("integer"), title, double(defaultValue));
        object.insert(QStringLiteral("minimum"), minimum);
        object.insert(QStringLiteral("maximum"), maximum);
        return object;
    }
};

} // namespace

std::unique_ptr<service::ProtocolDriver> createModbusTcpDriver()
{
    return std::make_unique<ModbusTcpProtocolDriver>();
}

} // namespace aegis::infra
