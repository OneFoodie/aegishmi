#pragma once

#include <QHash>
#include <QVector>
#include <QWidget>

class QComboBox;
class QFrame;
class QGridLayout;
class QLabel;
class QLineEdit;
class QPushButton;
class QTableWidget;
class QTreeWidget;
class QTreeWidgetItem;

namespace aegis::ui {

// =============================================================================
// ScsiStoragePanel —— 本机 SCSI 存储设备独立页
//
// 页面结构：节点身份栏 + 左侧 SCSI 命令集（按功能分组并附描述）+ 中部命令台 +
// 右侧执行结果 + 最近命令。可执行命令通过 Windows IOCTL_SCSI_PASS_THROUGH_DIRECT
// 向本机物理磁盘发送真实 SCSI 命令；未接入执行的命令仍展示操作码、功能描述与 CDB 模板。
// =============================================================================
class ScsiStoragePanel : public QWidget {
    Q_OBJECT

public:
    explicit ScsiStoragePanel(QWidget* parent = nullptr);

signals:
    void logMessage(const QString& message);

private:
    struct CommandSpec {
        QString name;
        QString opcode;
        QString description;
        QString cdb;
        QString lba;
        QString blocks;
        QString bytes;
        QString timeout;
        QVector<QPair<QString, QString>> pendingKv;
    };

    struct CatalogEntry {
        QString category;
        QString name;
        QString opcode;
        QString description;
        QString execKey; // 非空表示已接入真实执行
        QString cdbTemplate;
    };

    void buildUi();
    void registerCommands();
    void registerCatalog();
    void populateCatalog();
    void filterCatalog(const QString& category);
    void selectCatalogEntry(int index);
    void selectCommand(const QString& key);
    void updateLockUi();
    void executeCurrent();
    void executeRawCdb(const QString& path);
    void setKv(const QVector<QPair<QString, QString>>& kv);
    void appendLogRow(const QString& command, const QString& lbaAndBlocks,
                      const QString& status, const QString& tone, const QString& latency);

    QHash<QString, CommandSpec> commands_;
    QVector<CatalogEntry> catalog_;
    QString currentKey_;
    int currentCatalogIndex_ = -1;
    bool readOnly_ = true;
    quint32 cachedBlockSize_ = 0;
    quint32 cachedLastLba_ = 0;
    QString cachedCapacityPath_;

    QLabel* nodeState_ = nullptr;
    QLabel* title_ = nullptr;
    QLineEdit* pathEdit_ = nullptr;
    QPushButton* lockButton_ = nullptr;
    QLabel* blockSizeValue_ = nullptr;
    QLabel* capacityValue_ = nullptr;
    QLabel* permissionValue_ = nullptr;

    QComboBox* categoryCombo_ = nullptr;
    QTreeWidget* catalogTree_ = nullptr;
    QLabel* commandTitle_ = nullptr;
    QLabel* commandDesc_ = nullptr;
    QPushButton* executeButton_ = nullptr;
    QLineEdit* lbaEdit_ = nullptr;
    QLineEdit* blocksEdit_ = nullptr;
    QLineEdit* bytesEdit_ = nullptr;
    QLineEdit* timeoutEdit_ = nullptr;
    QLineEdit* cdbLabel_ = nullptr;
    QComboBox* directionCombo_ = nullptr;
    QFrame* dangerBanner_ = nullptr;
    QLabel* dangerText_ = nullptr;

    QLabel* statusPill_ = nullptr;
    QGridLayout* kvGrid_ = nullptr;
    QLabel* hexMeta_ = nullptr;
    QLabel* hexData_ = nullptr;
    QTableWidget* recentTable_ = nullptr;
};

} // namespace aegis::ui
