#include "service/discovery/discovery_service.h"

#include "protocol/eip_identity.h"
#include "protocol/frame.h"
#include "protocol/frame_codec.h"
#include "protocol/mqtt_packet.h"

#include <QElapsedTimer>
#include <QDebug>
#include <QDir>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSerialPortInfo>
#include <QTcpSocket>
#include <QTimer>
#include <QUdpSocket>

#include <algorithm>
#include <cmath>
#include <utility>

namespace aegis::service {

namespace {

constexpr int kEipTimeoutMs = 800;
constexpr int kModbusTimeoutMs = 500;
constexpr int kScpiTimeoutMs = 800;
constexpr int kMqttTimeoutMs = 1500;
constexpr int kOpcUaTimeoutMs = 800;
constexpr int kCustomTimeoutMs = 800;

quint16 defaultPortFor(const QString& protocol)
{
    const QString proto = protocol.toLower();
    if (proto == QLatin1String("modbustcp") || proto == QLatin1String("modbus"))
        return 502;
    if (proto == QLatin1String("scpi"))
        return 5025;
    if (proto == QLatin1String("mqtt"))
        return 1883;
    if (proto == QLatin1String("opcua"))
        return 4840;
    if (proto == QLatin1String("ethernetip") || proto == QLatin1String("eip"))
        return 44818;
    return 9527; // 自定义帧协议默认端口
}

int remainingMs(const QElapsedTimer& timer, int timeoutMs)
{
    return std::max(1, timeoutMs - static_cast<int>(timer.elapsed()));
}

QString vendorName(quint16 vendorId)
{
    switch (vendorId) {
    case 1:
        return QStringLiteral("Allen-Bradley/Rockwell");
    case 2:
        return QStringLiteral("Namco");
    case 5:
        return QStringLiteral("Rockwell Automation");
    case 47:
        return QStringLiteral("OMRON");
    case 90:
        return QStringLiteral("Schneider Electric");
    default:
        return QStringLiteral("Vendor %1").arg(vendorId);
    }
}

// 读取一段 TCP 响应，直到凑够 minBytes 或超时。
QByteArray readTcpAtLeast(QTcpSocket& socket, int timeoutMs, int minBytes)
{
    QByteArray buffer;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (!socket.waitForReadyRead(remainingMs(timer, timeoutMs)))
            break;
        buffer.append(socket.readAll());
        if (buffer.size() >= minBytes)
            break;
    }
    if (socket.bytesAvailable() > 0)
        buffer.append(socket.readAll());
    return buffer;
}

// EtherNet/IP：UDP ListIdentity。
void probeEip(const DiscoveryTarget& target, int timeoutMs, DiscoveryResult* out)
{
    QUdpSocket socket;
    if (!socket.bind(QHostAddress(QHostAddress::AnyIPv4), 0))
        return;

    const quint16 port = target.port != 0 ? target.port : defaultPortFor(QStringLiteral("ethernetIp"));
    if (socket.writeDatagram(protocol::buildListIdentityRequest(),
                             QHostAddress(target.host), port) < 0) {
        return;
    }

    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (!socket.waitForReadyRead(remainingMs(timer, timeoutMs)))
            break;
        while (socket.hasPendingDatagrams()) {
            const qint64 pending = socket.pendingDatagramSize();
            if (pending <= 0)
                break;
            QByteArray reply(static_cast<int>(pending), Qt::Uninitialized);
            const qint64 read = socket.readDatagram(reply.data(), reply.size());
            if (read <= 0)
                continue;
            reply.resize(static_cast<int>(read));

            protocol::EipIdentity identity;
            if (!protocol::parseListIdentityReply(reply, &identity) || !identity.valid)
                continue;

            out->reachable = true;
            out->vendor = vendorName(identity.vendorId);
            out->model = identity.productName;
            out->serial = QString::number(identity.serial);
            out->version = QStringLiteral("%1.%2")
                               .arg(identity.revisionMajor)
                               .arg(identity.revisionMinor);
            out->port = port;
            out->confidence = 0.95;
            out->endpoint.clear();
            return;
        }
    }
}

// Modbus TCP：FC43/MEI 14 Read Device Identification（basic 级）。
void probeModbusTcp(const DiscoveryTarget& target, int timeoutMs, DiscoveryResult* out)
{
    QTcpSocket socket;
    const quint16 port = target.port != 0 ? target.port : defaultPortFor(QStringLiteral("modbusTcp"));
    socket.connectToHost(target.host, port);
    if (!socket.waitForConnected(std::min(timeoutMs, 500)))
        return;

    // MBAP(7) + PDU(4)：事务号、协议号、长度、单元号 + FC43/MEI/ReadDevId/ObjectId
    QByteArray request(11, '\0');
    request[1] = 0x01; // transaction id
    // protocol id = 0
    request[5] = 0x05; // length = unit(1) + PDU(4)
    request[6] = static_cast<char>(0xFF); // unit id
    request[7] = static_cast<char>(0x2B); // FC43
    request[8] = static_cast<char>(0x0E); // MEI type
    request[9] = static_cast<char>(0x01); // Read Device ID
    request[10] = static_cast<char>(0x00); // object id 0
    socket.write(request);
    if (!socket.waitForBytesWritten(300))
        return;

    QByteArray buffer;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (buffer.size() >= 6) {
            const int length = (static_cast<quint8>(buffer.at(4)) << 8)
                               | static_cast<quint8>(buffer.at(5));
            if (buffer.size() >= 6 + length)
                break;
        }
        if (!socket.waitForReadyRead(remainingMs(timer, timeoutMs)))
            break;
        buffer.append(socket.readAll());
    }

    // MBAP 7 字节 + PDU: 0x2B 0x0E 0x01 conformity more next count
    if (buffer.size() < 15)
        return;
    if (static_cast<quint8>(buffer.at(7)) != 0x2B
        || static_cast<quint8>(buffer.at(8)) != 0x0E) {
        return;
    }

    const int objectCount = static_cast<quint8>(buffer.at(13));
    int offset = 14;
    QString productCode;
    QString productName;
    QString modelName;
    for (int i = 0; i < objectCount && offset + 2 <= buffer.size(); ++i) {
        const int objectId = static_cast<quint8>(buffer.at(offset));
        const int length = static_cast<quint8>(buffer.at(offset + 1));
        if (offset + 2 + length > buffer.size())
            break;
        const QString text =
            QString::fromLatin1(buffer.constData() + offset + 2, length).trimmed();
        switch (objectId) {
        case 0x00:
            out->vendor = text;
            break;
        case 0x01:
            productCode = text;
            break;
        case 0x02:
            // 版本对象：major, minor 两个字节
            if (length >= 2) {
                const int major = static_cast<quint8>(buffer.at(offset + 2));
                const int minor = static_cast<quint8>(buffer.at(offset + 3));
                out->version = QStringLiteral("%1.%2").arg(major).arg(minor);
            }
            break;
        case 0x04:
            productName = text;
            break;
        case 0x05:
            modelName = text;
            break;
        default:
            break;
        }
        offset += 2 + length;
    }

    out->model = !modelName.isEmpty() ? modelName
                 : (!productName.isEmpty() ? productName : productCode);
    // 基础级设备识别没有序列号对象，用产品代码兜底，保证端口段内多台设备 id 唯一。
    if (out->serial.isEmpty() && !productCode.isEmpty())
        out->serial = productCode;
    out->port = port;
    out->reachable = true;
    out->confidence = 0.9;
}

// SCPI：*IDN? 返回"厂商,型号,序列号,固件版本"。
void probeScpi(const DiscoveryTarget& target, int timeoutMs, DiscoveryResult* out)
{
    QTcpSocket socket;
    const quint16 port = target.port != 0 ? target.port : defaultPortFor(QStringLiteral("scpi"));
    socket.connectToHost(target.host, port);
    if (!socket.waitForConnected(std::min(timeoutMs, 500)))
        return;

    socket.write("*IDN?\n");
    if (!socket.waitForBytesWritten(300))
        return;

    QByteArray buffer;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (buffer.contains('\n'))
            break;
        if (!socket.waitForReadyRead(remainingMs(timer, timeoutMs)))
            break;
        buffer.append(socket.readAll());
    }

    const QList<QByteArray> parts = buffer.trimmed().split(',');
    if (parts.isEmpty() || parts.first().isEmpty())
        return;

    out->vendor = QString::fromLatin1(parts.value(0)).trimmed();
    if (parts.size() > 1)
        out->model = QString::fromLatin1(parts.value(1)).trimmed();
    if (parts.size() > 2)
        out->serial = QString::fromLatin1(parts.value(2)).trimmed();
    if (parts.size() > 3)
        out->version = QString::fromLatin1(parts.value(3)).trimmed();
    out->port = port;
    out->reachable = true;
    out->confidence = 0.9;
}

// MQTT：连 Broker 并订阅保留主题 aegis/discovery/+，等待设备自报。
void probeMqtt(const DiscoveryTarget& target, int timeoutMs, DiscoveryResult* out)
{
    QTcpSocket socket;
    const quint16 port = target.port != 0 ? target.port : defaultPortFor(QStringLiteral("mqtt"));
    socket.connectToHost(target.host, port);
    if (!socket.waitForConnected(std::min(timeoutMs, 600)))
        return;

    const QByteArray clientId =
        QByteArrayLiteral("aegis-disc-")
        + QByteArray::number(QRandomGenerator::global()->bounded(1000000));
    socket.write(protocol::mqtt::encodeConnect(QString::fromLatin1(clientId), QString(),
                                               QString(), 30));
    if (!socket.waitForBytesWritten(300))
        return;

    QByteArray buffer;
    bool subscribed = false;
    bool subAcked = false;
    bool connAcked = false;
    QString retainedModel;
    QString retainedVersion;
    QString retainedSerial;

    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (!socket.waitForReadyRead(remainingMs(timer, timeoutMs)))
            break;
        buffer.append(socket.readAll());

        protocol::mqtt::Frame frame;
        while (protocol::mqtt::takeFrame(buffer, frame)) {
            if (frame.type == protocol::mqtt::ConnAck) {
                quint8 returnCode = 0xFF;
                if (!protocol::mqtt::parseConnAck(frame.payload, returnCode) || returnCode != 0)
                    return;
                connAcked = true;
                socket.write(protocol::mqtt::encodeSubscribe(
                    1, {QStringLiteral("aegis/discovery/+")}, 0));
                subscribed = true;
            } else if (frame.type == protocol::mqtt::SubAck) {
                subAcked = true;
            } else if (frame.type == protocol::mqtt::Publish) {
                protocol::mqtt::PublishMessage message;
                if (!protocol::mqtt::parsePublish(frame.flags, frame.payload, message))
                    continue;
                const QJsonObject object =
                    QJsonDocument::fromJson(message.payload).object();
                retainedModel = object.value(QStringLiteral("model")).toString(
                    object.value(QStringLiteral("name")).toString());
                retainedVersion = object.value(QStringLiteral("version")).toString();
                retainedSerial = object.value(QStringLiteral("serial")).toString(
                    object.value(QStringLiteral("id")).toString());
                out->model = retainedModel;
                out->vendor = object.value(QStringLiteral("vendor")).toString();
                out->version = retainedVersion;
                out->serial = retainedSerial;
                out->port = port;
                out->reachable = true;
                out->confidence = 0.85;
                if (subscribed)
                    socket.write(protocol::mqtt::encodeDisconnect());
                return;
            }
        }
    }

    // Broker 正常应答说明 MQTT 服务可用，但可能没有设备自报（保留消息）。
    if (connAcked && subAcked) {
        out->port = port;
        out->reachable = true;
        out->model = QStringLiteral("MQTT Broker");
        out->confidence = 0.4;
    }
}

void probeOpcUa(const DiscoveryTarget& target, int timeoutMs, DiscoveryResult* out)
{
    QTcpSocket socket;
    const quint16 port = target.port != 0 ? target.port : defaultPortFor(QStringLiteral("opcUa"));
    socket.connectToHost(target.host, port);
    if (!socket.waitForConnected(timeoutMs))
        return;

    out->endpoint = QStringLiteral("opc.tcp://%1:%2").arg(target.host).arg(port);
    out->port = port;
    out->model = QStringLiteral("OPC UA Server");
    out->reachable = true;
    out->confidence = 0.5;
}

// 自定义帧：发送 ReadVersion，等待 Info 帧文本。
void probeCustom(const DiscoveryTarget& target, int timeoutMs, DiscoveryResult* out)
{
    QTcpSocket socket;
    const quint16 port = target.port != 0 ? target.port : defaultPortFor(QStringLiteral("custom"));
    socket.connectToHost(target.host, port);
    if (!socket.waitForConnected(std::min(timeoutMs, 500)))
        return;

    protocol::Frame request;
    request.seq = 1;
    request.type = protocol::FrameType::Command;
    request.payload = protocol::encodeCommandPayload(
        protocol::CommandPayload{protocol::CommandId::ReadVersion, 0, 0});
    const std::vector<std::uint8_t> bytes = protocol::FrameCodec::encode(request);
    socket.write(reinterpret_cast<const char*>(bytes.data()),
                 static_cast<qint64>(bytes.size()));
    if (!socket.waitForBytesWritten(300))
        return;

    protocol::FrameCodec codec;
    QByteArray buffer;
    bool found = false;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs && !found) {
        if (!socket.waitForReadyRead(remainingMs(timer, timeoutMs)))
            break;
        buffer.append(socket.readAll());
        codec.feed(reinterpret_cast<const std::uint8_t*>(buffer.constData()),
                   static_cast<std::size_t>(buffer.size()),
                   [out, &found](const protocol::Frame& frame) {
                       if (frame.type != protocol::FrameType::Info)
                           return;
                       const QString text = QString::fromUtf8(
                           reinterpret_cast<const char*>(frame.payload.data()),
                           static_cast<int>(frame.payload.size())).trimmed();
                       if (text.isEmpty())
                           return;
                       // 身份串格式与 SCPI *IDN? 一致：厂商,型号,序列号,版本。
                       // 模拟器 1000 台虚拟设备靠序列号区分，makeSpec 据此生成唯一 id。
                       const QList<QString> parts = text.split(QLatin1Char(','));
                       out->vendor = parts.value(0).trimmed();
                       if (parts.size() > 1)
                           out->model = parts.value(1).trimmed();
                       if (parts.size() > 2)
                           out->serial = parts.value(2).trimmed();
                       out->version = parts.size() > 3 ? parts.value(3).trimmed() : text;
                       out->reachable = true;
                       out->confidence = 0.85;
                       found = true;
                   });
        buffer.clear(); // feed 已消费全部字节
    }
    out->port = port;
}

void probeSerial(const DiscoveryTarget& target, DiscoveryResult* out)
{
    for (const QSerialPortInfo& info : QSerialPortInfo::availablePorts()) {
        if (info.portName().compare(target.host, Qt::CaseInsensitive) != 0)
            continue;
        out->model = info.description().isEmpty() ? info.portName() : info.description();
        out->vendor = QStringLiteral("Serial Port");
        out->reachable = true;
        out->confidence = 0.3;
        return;
    }
}

// 按协议选择默认探测超时。
int defaultTimeoutFor(const QString& protocol)
{
    const QString proto = protocol.toLower();
    if (proto == QLatin1String("ethernetip") || proto == QLatin1String("eip"))
        return kEipTimeoutMs;
    if (proto == QLatin1String("modbustcp") || proto == QLatin1String("modbus"))
        return kModbusTimeoutMs;
    if (proto == QLatin1String("scpi"))
        return kScpiTimeoutMs;
    if (proto == QLatin1String("mqtt"))
        return kMqttTimeoutMs;
    if (proto == QLatin1String("opcua"))
        return kOpcUaTimeoutMs;
    return kCustomTimeoutMs;
}

// 协议分派：各扫描任务的只读探测统一入口。
void probeTarget(const DiscoveryTarget& target, int timeoutMs, DiscoveryResult* result)
{
    if (result == nullptr)
        return;

    const QString proto = target.protocol.toLower();
    const int timeout = timeoutMs > 0 ? timeoutMs : defaultTimeoutFor(proto);
    if (proto == QLatin1String("ethernetip") || proto == QLatin1String("eip")) {
        probeEip(target, timeout, result);
    } else if (proto == QLatin1String("modbustcp") || proto == QLatin1String("modbus")) {
        probeModbusTcp(target, timeout, result);
    } else if (proto == QLatin1String("scpi")) {
        probeScpi(target, timeout, result);
    } else if (proto == QLatin1String("mqtt")) {
        probeMqtt(target, timeout, result);
    } else if (proto == QLatin1String("opcua")) {
        probeOpcUa(target, timeout, result);
    } else if (proto == QLatin1String("custom")) {
        probeCustom(target, timeout, result);
    }
}

} // namespace

// 探测任务：在线程池中执行一次只读探测。
class DiscoveryProbe : public QRunnable {
public:
    DiscoveryProbe(DiscoveryService* service, DiscoveryTarget target, int generation)
        : service_(service)
        , target_(std::move(target))
        , generation_(generation)
    {
    }

    void run() override { service_->probe(target_, generation_); }

private:
    DiscoveryService* service_ = nullptr;
    DiscoveryTarget target_;
    int generation_ = 0;
};

QString DiscoveryResult::key() const
{
    return protocol.toLower() + QLatin1Char('|') + host + QLatin1Char('|')
        + QString::number(port) + QLatin1Char('|') + serial;
}

DiscoveryService::DiscoveryService(QObject* parent)
    : QObject(parent)
{
    pool_.setMaxThreadCount(32);
}

DiscoveryService::~DiscoveryService()
{
    canceledGeneration_.store(generation_.load(), std::memory_order_relaxed);
    rateCv_.notify_all();
    pool_.clear();
    // 进行中的探测都带超时（最长 1.5s），这里等待收尾，避免任务回调已销毁对象。
    pool_.waitForDone(5000);
}

void DiscoveryService::setMaxConnectionsPerSecond(int perSecond)
{
    ratePerSecond_.store(std::max(1, perSecond));
}

QVector<DiscoveryTarget> DiscoveryService::serialTargets()
{
    QVector<DiscoveryTarget> targets;
    for (const QSerialPortInfo& info : QSerialPortInfo::availablePorts()) {
        DiscoveryTarget target;
        target.protocol = QStringLiteral("modbusRtu");
        target.host = info.portName();
        targets.append(target);
    }
    return targets;
}

void DiscoveryService::scan(const QVector<DiscoveryTarget>& targets)
{
    cancel();

    const int generation = generation_.load() + 1;
    generation_.store(generation);
    canceledGeneration_.store(-1);
    done_.store(0);
    total_ = targets.size();
    {
        std::lock_guard<std::mutex> lock(resultsMutex_);
        results_.clear();
        resultKeys_.clear();
    }

    if (total_ == 0) {
        emit progress(0, 0);
        emit finished(0, false);
        return;
    }

    // 扫描心跳：即使外部把进程杀掉，也能从日志判断停在哪一步。
    if (heartbeat_ == nullptr) {
        heartbeat_ = new QTimer(this);
        heartbeat_->setInterval(2000);
        connect(heartbeat_, &QTimer::timeout, this, [this] {
            qInfo("[发现] 进行中 %d/%d，已找到 %d 个设备",
                  done_.load(), total_, foundCount());
        });
    }
    publishedCount_.store(0);
    heartbeat_->start();
    qInfo("[发现] 开始提交探测任务：共 %d 个目标", total_);

    int serialCount = 0;
    int networkCount = 0;
    for (const DiscoveryTarget& target : targets) {
        // 串口枚举是即时操作，不需要占用线程池与限速令牌。
        const QString proto = target.protocol.toLower();
        const bool serial = proto == QLatin1String("modbusrtu")
            || proto == QLatin1String("serial");
        if (serial) {
            DiscoveryResult result;
            result.protocol = target.protocol;
            result.host = target.host;
            result.unitId = target.unitId;
            probeSerial(target, &result);
            if (result.reachable)
                publishResult(result, generation);
            finishOne(generation);
            ++serialCount;
            continue;
        }
        pool_.start(new DiscoveryProbe(this, target, generation));
        ++networkCount;
    }
    qInfo("[发现] 探测任务已提交：网络 %d 个，串口 %d 个", networkCount, serialCount);
}

void DiscoveryService::cancel()
{
    canceledGeneration_.store(generation_.load(), std::memory_order_relaxed);
    rateCv_.notify_all();
    // 不清理线程池：已排队任务会立刻看到取消标记并快速收尾，
    // 这样 done 计数仍能走满，finished(canceled=true) 一定会发出。
}

void DiscoveryService::throttle(int generation)
{
    std::unique_lock<std::mutex> lock(rateMutex_);
    for (;;) {
        if (isCanceled(generation))
            return;

        const auto now = std::chrono::steady_clock::now();
        const double elapsedSec =
            std::chrono::duration<double>(now - lastRefill_).count();
        lastRefill_ = now;
        const double rate = static_cast<double>(ratePerSecond_.load());
        tokens_ = std::min(rate, tokens_ + elapsedSec * rate);
        if (tokens_ >= 1.0) {
            tokens_ -= 1.0;
            return;
        }
        rateCv_.wait_for(lock, std::chrono::milliseconds(20));
    }
}

bool DiscoveryService::hostAllowed(const QString& host) const
{
    const auto matches = [&host](const QStringList& patterns) {
        for (const QString& pattern : patterns) {
            const QRegularExpression expression(
                QRegularExpression::wildcardToRegularExpression(pattern),
                QRegularExpression::CaseInsensitiveOption);
            if (expression.match(host).hasMatch())
                return true;
        }
        return false;
    };

    if (!blacklist_.isEmpty() && matches(blacklist_))
        return false;
    if (whitelist_.isEmpty())
        return true;
    return matches(whitelist_);
}

void DiscoveryService::probe(const DiscoveryTarget& target, int generation)
{
    if (isCanceled(generation)) {
        finishOne(generation);
        return;
    }
    if (!hostAllowed(target.host)) {
        finishOne(generation);
        return;
    }

    throttle(generation);
    if (isCanceled(generation)) {
        finishOne(generation);
        return;
    }

    DiscoveryResult result;
    result.protocol = target.protocol;
    result.host = target.host;
    result.port = target.port;
    result.unitId = target.unitId;

    probeTarget(target, timeoutMs_, &result);

    if (result.reachable && generation == generation_.load(std::memory_order_relaxed))
        publishResult(result, generation);
    finishOne(generation);
}

void DiscoveryService::publishResult(const DiscoveryResult& result, int generation)
{
    // 上一轮迟到的任务不能污染本轮结果。
    if (generation != generation_.load(std::memory_order_relaxed))
        return;

    {
        std::lock_guard<std::mutex> lock(resultsMutex_);
        const QString key = result.key();
        if (resultKeys_.contains(key))
            return;
        resultKeys_.append(key);
        results_.append(result);
    }

    const DiscoveryResult copy = result;
    const int published = publishedCount_.fetch_add(1) + 1;
    if (published <= 3)
        qInfo("[发现] 命中 %s %s:%u（%s）", qUtf8Printable(result.protocol),
              qUtf8Printable(result.host), result.port, qUtf8Printable(result.model));
    QMetaObject::invokeMethod(this, [this, copy] {
        emit resultReady(copy);
    }, Qt::QueuedConnection);
}

void DiscoveryService::finishOne(int generation)
{
    if (generation != generation_.load(std::memory_order_relaxed))
        return; // 上一轮迟到的任务，忽略

    const int done = done_.fetch_add(1) + 1;
    const bool canceled = isCanceled(generation);
    QMetaObject::invokeMethod(this, [this, done, canceled] {
        emit progress(done, total_);
        // 每完成 10% 打一行，确认主线程仍在处理事件。
        if (done == 1 || done == total_ || done % qMax(1, total_ / 10) == 0)
            qInfo("[发现] 进度 %d/%d", done, total_);
        if (done >= total_) {
            if (heartbeat_ != nullptr)
                heartbeat_->stop();
            emit finished(foundCount(), canceled);
        }
    }, Qt::QueuedConnection);
}

int DiscoveryService::foundCount() const
{
    std::lock_guard<std::mutex> lock(resultsMutex_);
    return results_.size();
}

DeviceSpec DiscoveryService::makeSpec(const DiscoveryResult& result, const QString& id)
{
    DeviceSpec spec;
    spec.protocol = result.protocol;
    spec.host = result.host;
    spec.port = result.port;
    spec.unitId = result.unitId;
    spec.autoConnect = true;
    spec.name = result.model.isEmpty() ? result.host : result.model;
    // 同型号的大批虚拟设备（如 1000 台 DMM）靠序列号区分显示名。
    if (!result.serial.isEmpty())
        spec.name += QLatin1Char(' ') + result.serial;

    if (result.protocol.compare(QLatin1String("opcUa"), Qt::CaseInsensitive) == 0
        && !result.endpoint.isEmpty()) {
        spec.endpoint = result.endpoint;
    }

    if (!id.isEmpty()) {
        spec.id = id;
        return spec;
    }

    const QString suffix = !result.serial.isEmpty() ? result.serial : result.host;
    QString safe = QStringLiteral("%1_%2").arg(result.protocol.toLower(), suffix);
    safe.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]")),
                 QStringLiteral("_"));
    spec.id = safe;
    return spec;
}

bool DiscoveryService::writeFleetDevice(const QString& fleetDir, const DeviceSpec& spec,
                                        QString* error)
{
    if (fleetDir.isEmpty() || spec.id.isEmpty()) {
        if (error != nullptr)
            *error = QStringLiteral("设备目录或设备 id 为空");
        return false;
    }

    QDir dir(fleetDir);
    if (!dir.exists() && !QDir().mkpath(fleetDir)) {
        if (error != nullptr)
            *error = QStringLiteral("无法创建设备目录：%1").arg(fleetDir);
        return false;
    }

    QJsonObject object;
    object.insert(QStringLiteral("id"), spec.id);
    object.insert(QStringLiteral("name"), spec.name);
    object.insert(QStringLiteral("protocol"), spec.protocol);
    object.insert(QStringLiteral("host"), spec.host);
    object.insert(QStringLiteral("port"), static_cast<int>(spec.port));
    object.insert(QStringLiteral("unitId"), spec.unitId);
    object.insert(QStringLiteral("baudRate"), spec.baudRate);
    object.insert(QStringLiteral("autoConnect"), spec.autoConnect);
    if (!spec.endpoint.isEmpty())
        object.insert(QStringLiteral("endpoint"), spec.endpoint);
    if (!spec.options.isEmpty())
        object.insert(QStringLiteral("options"), spec.options);

    // QSaveFile：写临时文件后原子替换，避免半写入把清单写坏。
    QSaveFile file(dir.filePath(spec.id + QStringLiteral(".json")));
    if (!file.open(QIODevice::WriteOnly)) {
        if (error != nullptr)
            *error = file.errorString();
        return false;
    }
    file.write(QJsonDocument(object).toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        if (error != nullptr)
            *error = file.errorString();
        return false;
    }
    return true;
}

} // namespace aegis::service
