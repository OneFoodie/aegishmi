#include <QJsonObject>
#include <QtTest>

#include "infra/mqtt_client.h"
#include "protocol/mqtt_packet.h"
#include "servers/mqtt_broker.h"

using namespace aegis;

class TstMqtt : public QObject {
    Q_OBJECT

private slots:
    void remainingLengthBoundaries();
    void topicMatching();
    void publishRoundTrip();
    void partialFrameWaitsForMoreBytes();
    void clientSubscribesAndPublishes();
};

void TstMqtt::remainingLengthBoundaries()
{
    const QList<int> lengths{0, 1, 127, 128, 16383, 16384, 2097151};
    for (int expected : lengths) {
        QByteArray encoded;
        protocol::mqtt::appendRemainingLength(encoded, expected);

        int decoded = -1;
        int bytesUsed = 0;
        QVERIFY2(protocol::mqtt::decodeRemainingLength(encoded, 0, decoded, bytesUsed),
                 qPrintable(QStringLiteral("decode failed for %1").arg(expected)));
        QCOMPARE(decoded, expected);
        QCOMPARE(bytesUsed, encoded.size());
    }
}

void TstMqtt::topicMatching()
{
    using protocol::mqtt::topicMatches;
    QVERIFY(topicMatches(QStringLiteral("aegis/data"), QStringLiteral("aegis/data")));
    QVERIFY(topicMatches(QStringLiteral("aegis/+"), QStringLiteral("aegis/data")));
    QVERIFY(topicMatches(QStringLiteral("aegis/#"), QStringLiteral("aegis/dev/1/data")));
    QVERIFY(!topicMatches(QStringLiteral("aegis/+"), QStringLiteral("aegis/dev/1")));
    QVERIFY(!topicMatches(QStringLiteral("aegis/data"), QStringLiteral("other/data")));
}

void TstMqtt::publishRoundTrip()
{
    protocol::mqtt::PublishMessage message;
    message.topic = QStringLiteral("aegis/data");
    message.payload = QByteArrayLiteral("{\"ch0\":5000}");
    message.qos = 1;
    message.packetId = 7;
    message.retain = true;

    const QByteArray packet = protocol::mqtt::encodePublish(message);

    QByteArray buffer = packet;
    protocol::mqtt::Frame frame;
    QVERIFY(protocol::mqtt::takeFrame(buffer, frame));
    QCOMPARE(static_cast<int>(frame.type), static_cast<int>(protocol::mqtt::Publish));
    QVERIFY(buffer.isEmpty());

    protocol::mqtt::PublishMessage parsed;
    QVERIFY(protocol::mqtt::parsePublish(frame.flags, frame.payload, parsed));
    QCOMPARE(parsed.topic, message.topic);
    QCOMPARE(parsed.payload, message.payload);
    QCOMPARE(parsed.packetId, message.packetId);
    QCOMPARE(parsed.qos, 1);
    QVERIFY(parsed.retain);
}

void TstMqtt::partialFrameWaitsForMoreBytes()
{
    protocol::mqtt::PublishMessage message;
    message.topic = QStringLiteral("a");
    message.payload = QByteArrayLiteral("0123456789");
    const QByteArray packet = protocol::mqtt::encodePublish(message);

    QByteArray buffer = packet.left(packet.size() - 1);
    protocol::mqtt::Frame frame;
    QVERIFY(!protocol::mqtt::takeFrame(buffer, frame));

    buffer = packet;
    QVERIFY(protocol::mqtt::takeFrame(buffer, frame));
}

void TstMqtt::clientSubscribesAndPublishes()
{
    double vout = 5000.0;
    double iout = 1000.0;

    sim::MqttBroker broker;
    sim::SimModel model;
    model.voutMv = [&vout] { return vout; };
    model.ioutMa = [&iout] { return iout; };
    model.setVoutMv = [&vout](double value) { vout = value; };
    model.setIoutMa = [&iout](double value) { iout = value; };
    broker.setModel(model);
    QVERIFY(broker.listen(0));

    infra::MqttClient client;
    QVector<double> lastValues;
    int valueCount = 0;
    int writeOkCount = 0;
    QString readText;

    connect(&client, &infra::MqttClient::valuesUpdated, this,
            [&](const QVector<double>& values) {
                lastValues = values;
                ++valueCount;
            });
    connect(&client, &infra::MqttClient::writeCompleted, this,
            [&](quint16, bool ok, quint8) {
                if (ok)
                    ++writeOkCount;
            });
    connect(&client, &infra::MqttClient::readCompleted, this,
            [&](quint16, bool ok, const QString& value) {
                if (ok)
                    readText = value;
            });

    QJsonObject options;
    options.insert(QStringLiteral("dataTopic"), QStringLiteral("aegis/data"));
    options.insert(QStringLiteral("cmdTopic"), QStringLiteral("aegis/cmd"));
    options.insert(QStringLiteral("ackTopic"), QStringLiteral("aegis/ack"));
    options.insert(QStringLiteral("versionTopic"), QStringLiteral("aegis/version"));
    options.insert(QStringLiteral("qos"), 1);

    client.open(QStringLiteral("127.0.0.1"), broker.port(), options);

    QTRY_VERIFY_WITH_TIMEOUT(valueCount > 0, 3000);
    QCOMPARE(lastValues.value(0), 5000.0);
    QCOMPARE(lastValues.value(1), 1000.0);

    client.requestText(11, 1000);
    QTRY_VERIFY_WITH_TIMEOUT(!readText.isEmpty(), 2000);
    QVERIFY(readText.contains(QStringLiteral("AegisSim")));

    client.publishCommand(
        12, QByteArrayLiteral("aegis/cmd"),
        QByteArrayLiteral("{\"cmd\":\"SET_VOUT\",\"value\":4200}"), 1);
    QTRY_VERIFY_WITH_TIMEOUT(writeOkCount > 0, 2000);
    QTRY_VERIFY_WITH_TIMEOUT(qFuzzyCompare(vout, 4200.0), 2000);

    client.close();
    broker.stop();
}

QTEST_GUILESS_MAIN(TstMqtt)

#include "tst_mqtt.moc"
