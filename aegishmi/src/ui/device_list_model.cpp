#include "ui/device_list_model.h"

#include <QColor>

namespace aegis::ui {

DeviceListModel::DeviceListModel(QObject* parent)
    : QAbstractListModel(parent)
{
}

int DeviceListModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : rows_.size();
}

QVariant DeviceListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= rows_.size())
        return QVariant();
    const Row& row = rows_.at(index.row());
    switch (role) {
    case Qt::DisplayRole:
        return QStringLiteral("%1 %2%3")
            .arg(row.connected ? QStringLiteral("●") : QStringLiteral("○"),
                 row.name,
                 row.alarmed ? QStringLiteral(" ⚠") : QString());
    case Qt::ForegroundRole:
        if (row.alarmed)
            return QColor(0xE6, 0x7E, 0x22);
        if (row.connected)
            return QColor(0x27, 0xAE, 0x60);
        return QColor(0x60, 0x60, 0x60);
    case Qt::ToolTipRole:
        return row.tooltip;
    case DeviceIdRole:
        return row.id;
    case ConnectedRole:
        return row.connected;
    case AlarmedRole:
        return row.alarmed;
    case TooltipRole:
        return row.tooltip;
    default:
        return QVariant();
    }
}

void DeviceListModel::resetRows(const QStringList& ids, const QStringList& names,
                                const QStringList& tooltips)
{
    beginResetModel();
    rows_.clear();
    indexById_.clear();
    rows_.reserve(ids.size());
    for (int i = 0; i < ids.size(); ++i) {
        Row row;
        row.id = ids.at(i);
        row.name = i < names.size() ? names.at(i) : row.id;
        row.tooltip = i < tooltips.size() ? tooltips.at(i) : QString();
        rows_.append(row);
        indexById_.insert(row.id, i);
    }
    endResetModel();
}

int DeviceListModel::rowForId(const QString& id) const
{
    return indexById_.value(id, -1);
}

QString DeviceListModel::deviceIdAt(int row) const
{
    if (row < 0 || row >= rows_.size())
        return QString();
    return rows_.at(row).id;
}

void DeviceListModel::setDeviceState(const QString& id, bool connected, bool alarmed)
{
    const auto it = indexById_.constFind(id);
    if (it == indexById_.constEnd())
        return;
    Row& row = rows_[it.value()];
    if (row.connected == connected && row.alarmed == alarmed)
        return;
    row.connected = connected;
    row.alarmed = alarmed;
    const QModelIndex changed = index(it.value(), 0);
    emit dataChanged(changed, changed, {Qt::DisplayRole, Qt::ForegroundRole});
}

} // namespace aegis::ui
