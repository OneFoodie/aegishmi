// =============================================================================
// tst_device_model.cpp —— 1000 台设备虚拟列表模型性能与增量更新测试
// =============================================================================
#include <QtTest>

#include <QElapsedTimer>
#include <QSignalSpy>

#include "ui/device_list_model.h"

using namespace aegis::ui;

class TstDeviceModel : public QObject {
    Q_OBJECT

private slots:
    void thousandRowsResetAndO1Update();
};

void TstDeviceModel::thousandRowsResetAndO1Update()
{
    DeviceListModel model;
    QStringList ids;
    QStringList names;
    QStringList tips;
    for (int i = 0; i < 1000; ++i) {
        ids.append(QStringLiteral("dev%1").arg(i + 1));
        names.append(QStringLiteral("设备-%1").arg(i + 1));
        tips.append(QStringLiteral("127.0.0.1:%1").arg(10000 + i));
    }

    QElapsedTimer timer;
    timer.start();
    model.resetRows(ids, names, tips);
    const qint64 resetMs = timer.elapsed();
    QCOMPARE(model.rowCount(), 1000);
    QVERIFY2(resetMs < 200, qPrintable(QStringLiteral("reset 耗时 %1 ms").arg(resetMs)));

    QCOMPARE(model.index(0, 0).data(Qt::DisplayRole).toString(),
             QStringLiteral("○ 设备-1"));
    QCOMPARE(model.index(0, 0).data(DeviceListModel::DeviceIdRole).toString(),
             QStringLiteral("dev1"));

    const int row = model.rowForId(QStringLiteral("dev500"));
    QCOMPARE(row, 499);
    QCOMPARE(model.deviceIdAt(row), QStringLiteral("dev500"));

    QSignalSpy spy(&model, &QAbstractItemModel::dataChanged);
    QElapsedTimer updateTimer;
    updateTimer.start();
    model.setDeviceState(QStringLiteral("dev500"), true, true);
    const qint64 updateMs = updateTimer.elapsed();
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).toModelIndex().row(), 499);
    QVERIFY(updateMs < 20);

    const QModelIndex index = model.index(499, 0);
    QCOMPARE(index.data(Qt::DisplayRole).toString(), QStringLiteral("● 设备-500 ⚠"));
    QVERIFY(index.data(DeviceListModel::ConnectedRole).toBool());
    QVERIFY(index.data(DeviceListModel::AlarmedRole).toBool());

    // 状态未变化时不再发 dataChanged。
    model.setDeviceState(QStringLiteral("dev500"), true, true);
    QCOMPARE(spy.count(), 1);
}

QTEST_GUILESS_MAIN(TstDeviceModel)
#include "tst_device_model.moc"
