#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QString>
#include <QStringList>
#include <QVector>

namespace aegis::ui {

// 设备列表模型：1000 台设备只维护轻量行数据，按 id 索引 O(1) 更新，
// 仅对变化行发 dataChanged，替代逐项 QListWidgetItem。
class DeviceListModel : public QAbstractListModel {
    Q_OBJECT

public:
    enum Role {
        DeviceIdRole = Qt::UserRole + 1,
        ConnectedRole,
        AlarmedRole,
        TooltipRole,
    };

    explicit DeviceListModel(QObject* parent = nullptr);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;

    void resetRows(const QStringList& ids, const QStringList& names,
                   const QStringList& tooltips);
    int rowForId(const QString& id) const;
    QString deviceIdAt(int row) const;
    // 更新连接/报警状态；状态未变化时不发信号。
    void setDeviceState(const QString& id, bool connected, bool alarmed);
    int count() const { return rows_.size(); }

private:
    struct Row {
        QString id;
        QString name;
        QString tooltip;
        bool connected = false;
        bool alarmed = false;
    };

    QVector<Row> rows_;
    QHash<QString, int> indexById_;
};

} // namespace aegis::ui
