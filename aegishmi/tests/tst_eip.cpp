#include <QJsonArray>
#include <QJsonObject>
#include <QtTest>

#include "infra/eip_client.h"
#include "protocol/eip_cip.h"
#include "servers/eip_server.h"

using namespace aegis;

class TstEip : public QObject {
    Q_OBJECT

private slots:
    void packetRoundTrip();
    void cipReplyParsing();
    void clientReadsAndWritesTags();
};

void TstEip::packetRoundTrip()
{
    protocol::eip::Header header;
    header.command = protocol::eip::RegisterSession;
    header.session = 0x11223344;
    header.context[0] = 0x21;
    const QByteArray body = protocol::eip::registerSessionBody();

    QByteArray buffer = protocol::eip::encodePacket(header, body);

    protocol::eip::Header parsed;
    QByteArray parsedBody;
    QVERIFY(protocol::eip::takePacket(buffer, parsed, parsedBody));
    QVERIFY(buffer.isEmpty());
    QCOMPARE(static_cast<int>(parsed.command),
             static_cast<int>(protocol::eip::RegisterSession));
    QCOMPARE(parsed.session, 0x11223344u);
    QCOMPARE(static_cast<quint8>(parsed.context[0]), quint8(0x21));
    QCOMPARE(parsedBody, body);
}

void TstEip::cipReplyParsing()
{
    // 模拟 Read Tag 应答：服务 0xCC、状态 0、类型 REAL、2 个元素。
    QByteArray data;
    data.append(static_cast<char>(0xCC));
    data.append('\0');
    data.append('\0');
    data.append(static_cast<char>(protocol::eip::TypeReal & 0xFF));
    data.append(static_cast<char>((protocol::eip::TypeReal >> 8) & 0xFF));
    data.append(char(2));
    data.append('\0');
    data.append(protocol::eip::encodeReal(12.5F));
    data.append(protocol::eip::encodeReal(-3.0F));

    protocol::eip::CipReply reply;
    QVERIFY(protocol::eip::parseCipReply(data, reply));
    QVERIFY(reply.ok);
    QCOMPARE(reply.typeCode, static_cast<quint16>(protocol::eip::TypeReal));
    QCOMPARE(reply.elements, quint16(2));
    QCOMPARE(reply.values.size(), 2);
    QCOMPARE(reply.values.at(0), 12.5);
    QCOMPARE(reply.values.at(1), -3.0);
}

void TstEip::clientReadsAndWritesTags()
{
    double vout = 5000.0;
    double iout = 1000.0;

    sim::EipServer server;
    sim::SimModel model;
    model.voutMv = [&vout] { return vout; };
    model.ioutMa = [&iout] { return iout; };
    model.setVoutMv = [&vout](double value) { vout = value; };
    model.setIoutMa = [&iout](double value) { iout = value; };
    server.setModel(model);
    QVERIFY(server.listen(0));

    infra::EipClient client;
    QVector<double> lastValues;
    int valueCount = 0;
    int writeOkCount = 0;
    int writeCount = 0;
    quint8 lastWriteStatus = 0;
    bool writeFailed = false;
    QString versionText;

    connect(&client, &infra::EipClient::valuesUpdated, this,
            [&](const QVector<double>& values) {
                lastValues = values;
                ++valueCount;
            });
    connect(&client, &infra::EipClient::writeCompleted, this,
            [&](quint16, bool ok, quint8 status) {
                ++writeCount;
                lastWriteStatus = status;
                if (ok)
                    ++writeOkCount;
                else if (status != 0xFF)
                    writeFailed = true;
            });
    connect(&client, &infra::EipClient::readCompleted, this,
            [&](quint16, bool ok, const QString& value) {
                if (ok)
                    versionText = value;
            });

    QJsonObject options;
    options.insert(QStringLiteral("pollMs"), 50);
    options.insert(QStringLiteral("tags"),
                   QJsonArray{QStringLiteral("CH0"), QStringLiteral("CH1")});

    client.open(QStringLiteral("127.0.0.1"), server.port(), options);

    QTRY_VERIFY_WITH_TIMEOUT(lastValues.size() == 2
                                && qFuzzyCompare(lastValues.at(0), 5000.0),
                            3000);
    QCOMPARE(lastValues.at(0), 5000.0);
    QCOMPARE(lastValues.at(1), 1000.0);

    client.writeTag(0x8001, QStringLiteral("Aegis.Vout"),
                    protocol::eip::TypeReal, 4200.0);
    QTRY_VERIFY_WITH_TIMEOUT(writeCount > 0, 2000);
    QVERIFY2(writeOkCount > 0,
             qPrintable(QStringLiteral("writeCount=%1 lastStatus=0x%2")
                            .arg(writeCount)
                            .arg(lastWriteStatus, 2, 16, QLatin1Char('0'))));
    QTRY_VERIFY_WITH_TIMEOUT(qFuzzyCompare(vout, 4200.0), 2000);

    client.readTag(0x8002, QStringLiteral("Aegis.Version"));
    QTRY_VERIFY_WITH_TIMEOUT(!versionText.isEmpty(), 2000);
    QVERIFY(versionText.contains(QStringLiteral("AegisSim")));

    // 写一个不存在的标签，适配器返回 0x05（路径目标不存在）。
    client.writeTag(0x8003, QStringLiteral("NoSuchTag"),
                    protocol::eip::TypeReal, 1.0);
    QTRY_VERIFY_WITH_TIMEOUT(writeFailed, 2000);

    client.close();
    server.stop();
}

QTEST_GUILESS_MAIN(TstEip)

#include "tst_eip.moc"
