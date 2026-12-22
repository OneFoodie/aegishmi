#include "ui/scsi_storage_panel.h"

#include "ui/theme.h"

#include <QAbstractItemView>
#include <QApplication>
#include <QByteArray>
#include <QButtonGroup>
#include <QClipboard>
#include <QColor>
#include <QComboBox>
#include <QElapsedTimer>
#include <QFont>
#include <QFrame>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QStringList>
#include <QStyle>
#include <QTableWidget>
#include <QTableWidgetItem>
#include <QTime>
#include <QTreeWidget>
#include <QTreeWidgetItem>
#include <QVBoxLayout>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstring>

#ifdef Q_OS_WIN
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <winioctl.h>
#  include <ntddscsi.h>
#  include <malloc.h>
#endif

namespace aegis::ui {

namespace {

constexpr int kMaxTransferBytes = 4 * 1024 * 1024;

struct ScsiRequest {
    QByteArray cdb;
    int transferBytes = 0;
    int direction = 0; // 0 无数据，1 DATA IN，2 DATA OUT
    int timeoutSeconds = 30;
};

bool rawOpcodeMayMutate(quint8 opcode)
{
    switch (opcode) {
    case 0x04: // FORMAT UNIT
    case 0x1B: // START STOP UNIT
    case 0x1E: // PREVENT ALLOW MEDIUM REMOVAL
    case 0x2A: // WRITE(10)
    case 0x41: // WRITE SAME(10)
    case 0x42: // UNMAP
    case 0x4C: // LOG SELECT
    case 0x55: // MODE SELECT(10)
    case 0x5F: // PERSISTENT RESERVE OUT
    case 0x8A: // WRITE(16)
    case 0x93: // WRITE SAME(16)
    case 0xB5: // SECURITY PROTOCOL OUT
        return true;
    default:
        return opcode >= 0xC0; // 厂商自定义区域按危险命令处理
    }
}

struct ScsiResult {
    bool ioOk = false;
    quint8 scsiStatus = 0;
    QString error;
    QByteArray data;
    QByteArray sense;
    qint64 elapsedMs = 0;

    bool good() const { return ioOk && scsiStatus == 0; }
    int senseKey() const
    {
        return sense.size() > 2 ? (static_cast<unsigned char>(sense.at(2)) & 0x0F) : -1;
    }
    int asc() const
    {
        return sense.size() > 12 ? static_cast<unsigned char>(sense.at(12)) : -1;
    }
    int ascq() const
    {
        return sense.size() > 13 ? static_cast<unsigned char>(sense.at(13)) : -1;
    }
};

#ifdef Q_OS_WIN
QString formatWinError(DWORD code)
{
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM
            | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    QString text = length > 0 && buffer != nullptr
        ? QString::fromWCharArray(buffer, static_cast<int>(length)).trimmed()
        : QStringLiteral("错误码 %1").arg(code);
    if (buffer != nullptr)
        LocalFree(buffer);
    return text;
}

bool isProcessElevated()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation,
                                        sizeof(elevation), &size);
    CloseHandle(token);
    return ok && elevation.TokenIsElevated != 0;
}

int physicalDriveNumber(const QString& path)
{
    QString value = path.trimmed();
    if (value.startsWith(QStringLiteral("\\\\.\\"), Qt::CaseInsensitive))
        value = value.mid(4);
    if (!value.startsWith(QStringLiteral("PhysicalDrive"), Qt::CaseInsensitive))
        return -1;
    bool ok = false;
    const int number = value.mid(13).toInt(&ok);
    return ok ? number : -1;
}

bool diskHasMountedVolume(int diskNumber)
{
    if (diskNumber < 0)
        return false;
    DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if ((drives & (1u << i)) == 0)
            continue;
        const char letter = static_cast<char>('A' + i);
        const QByteArray volume = QByteArray("\\\\.\\") + letter + ":";
        HANDLE handle = CreateFileA(volume.constData(), 0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            continue;
        unsigned char buffer[1024]{};
        DWORD returned = 0;
        const BOOL ok = DeviceIoControl(handle, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                                        nullptr, 0, buffer, sizeof(buffer),
                                        &returned, nullptr);
        CloseHandle(handle);
        if (!ok || returned < sizeof(VOLUME_DISK_EXTENTS))
            continue;
        const auto* extents = reinterpret_cast<const VOLUME_DISK_EXTENTS*>(buffer);
        const size_t maxExtents =
            (returned - offsetof(VOLUME_DISK_EXTENTS, Extents)) / sizeof(DISK_EXTENT);
        const DWORD count = std::min<DWORD>(extents->NumberOfDiskExtents,
                                            static_cast<DWORD>(maxExtents));
        for (DWORD k = 0; k < count; ++k) {
            if (extents->Extents[k].DiskNumber == static_cast<DWORD>(diskNumber))
                return true;
        }
    }
    return false;
}

ScsiResult executeScsi(const QString& path, const ScsiRequest& request)
{
    ScsiResult result;
    QElapsedTimer timer;
    timer.start();

    // Windows 对物理磁盘的 SCSI 透传（包括 INQUIRY 等只读命令）要求句柄带写权限，
    // 因此以 GENERIC_READ | GENERIC_WRITE 打开；实际写保护由只读锁与二次确认保证。
    const QByteArray nativePath = path.toLocal8Bit();
    HANDLE disk = CreateFileA(nativePath.constData(), GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (disk == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        result.elapsedMs = timer.elapsed();
        result.error = QStringLiteral("打开 %1 失败：%2（%3），请以管理员身份运行")
                           .arg(path, formatWinError(error))
                           .arg(error);
        return result;
    }

    struct Command {
        SCSI_PASS_THROUGH_DIRECT spt{};
        UCHAR sense[32]{};
    };

    Command command{};
    command.spt.Length = sizeof(SCSI_PASS_THROUGH_DIRECT);
    command.spt.CdbLength = static_cast<UCHAR>(std::min<int>(request.cdb.size(), 16));
    command.spt.SenseInfoLength = sizeof(command.sense);
    command.spt.SenseInfoOffset = static_cast<UCHAR>(offsetof(Command, sense));
    command.spt.DataIn = request.direction == 1 ? SCSI_IOCTL_DATA_IN
                       : request.direction == 2 ? SCSI_IOCTL_DATA_OUT
                                                : SCSI_IOCTL_DATA_UNSPECIFIED;
    command.spt.DataTransferLength = static_cast<ULONG>(request.transferBytes);
    command.spt.TimeOutValue = static_cast<ULONG>(std::clamp(request.timeoutSeconds, 1, 300));

    void* buffer = nullptr;
    if (request.transferBytes > 0) {
        buffer = _aligned_malloc(static_cast<size_t>(request.transferBytes), 4096);
        if (buffer == nullptr) {
            CloseHandle(disk);
            result.elapsedMs = timer.elapsed();
            result.error = QStringLiteral("数据缓冲区分配失败");
            return result;
        }
        std::memset(buffer, request.direction == 2 ? 0xA5 : 0,
                    static_cast<size_t>(request.transferBytes));
    }
    command.spt.DataBuffer = buffer;
    if (command.spt.CdbLength > 0)
        std::memcpy(command.spt.Cdb, request.cdb.constData(),
                    static_cast<size_t>(command.spt.CdbLength));

    DWORD returned = 0;
    const BOOL ok = DeviceIoControl(disk, IOCTL_SCSI_PASS_THROUGH_DIRECT,
                                    &command, sizeof(command),
                                    &command, sizeof(command),
                                    &returned, nullptr);
    result.elapsedMs = timer.elapsed();
    if (!ok) {
        const DWORD error = GetLastError();
        result.error = QStringLiteral("DeviceIoControl 失败：%1（%2）")
                           .arg(formatWinError(error))
                           .arg(error);
    } else {
        result.ioOk = true;
        result.scsiStatus = command.spt.ScsiStatus;
        result.sense = QByteArray(reinterpret_cast<const char*>(command.sense),
                                  static_cast<int>(sizeof(command.sense)));
        if (result.good() && request.direction == 1
            && request.transferBytes > 0 && buffer != nullptr) {
            result.data = QByteArray(static_cast<const char*>(buffer),
                                     request.transferBytes);
        }
    }

    if (buffer != nullptr)
        _aligned_free(buffer);
    CloseHandle(disk);
    return result;
}
#else
bool isProcessElevated() { return false; }
int physicalDriveNumber(const QString&) { return -1; }
bool diskHasMountedVolume(int) { return true; }
ScsiResult executeScsi(const QString&, const ScsiRequest&)
{
    ScsiResult result;
    result.error = QStringLiteral("当前平台不支持本机 SCSI 透传");
    return result;
}
#endif

ScsiRequest inquiryRequest()
{
    ScsiRequest request;
    request.cdb = QByteArray::fromHex("120000006000");
    request.transferBytes = 96;
    request.direction = 1;
    return request;
}

ScsiRequest readyRequest()
{
    ScsiRequest request;
    request.cdb = QByteArray::fromHex("000000000000");
    return request;
}

ScsiRequest capacityRequest()
{
    ScsiRequest request;
    request.cdb = QByteArray::fromHex("25000000000000000000");
    request.transferBytes = 8;
    request.direction = 1;
    return request;
}

ScsiRequest lbaBlocksRequest(quint8 opcode, quint32 lba, quint16 blocks,
                             int transferBytes, int direction)
{
    ScsiRequest request;
    request.cdb = QByteArray(10, '\0');
    request.cdb[0] = static_cast<char>(opcode);
    request.cdb[2] = static_cast<char>((lba >> 24) & 0xFF);
    request.cdb[3] = static_cast<char>((lba >> 16) & 0xFF);
    request.cdb[4] = static_cast<char>((lba >> 8) & 0xFF);
    request.cdb[5] = static_cast<char>(lba & 0xFF);
    request.cdb[7] = static_cast<char>((blocks >> 8) & 0xFF);
    request.cdb[8] = static_cast<char>(blocks & 0xFF);
    request.transferBytes = transferBytes;
    request.direction = direction;
    return request;
}

ScsiRequest readWriteRequest(bool write, quint32 lba, quint16 blocks, int transferBytes)
{
    return lbaBlocksRequest(write ? 0x2A : 0x28, lba, blocks, transferBytes, write ? 2 : 1);
}

ScsiRequest senseRequest()
{
    ScsiRequest request;
    request.cdb = QByteArray::fromHex("030000001200");
    request.transferBytes = 18;
    request.direction = 1;
    return request;
}

ScsiRequest syncCacheRequest()
{
    ScsiRequest request;
    request.cdb = QByteArray::fromHex("35000000000000000000");
    return request;
}

quint32 readBe32(const char* p)
{
    const auto* b = reinterpret_cast<const unsigned char*>(p);
    return (quint32(b[0]) << 24) | (quint32(b[1]) << 16)
         | (quint32(b[2]) << 8) | quint32(b[3]);
}

QString formatBytes(quint64 bytes)
{
    const double value = static_cast<double>(bytes);
    if (bytes >= 1024ull * 1024ull * 1024ull * 1024ull)
        return QStringLiteral("%1 TB").arg(value / (1024.0 * 1024.0 * 1024.0 * 1024.0), 0, 'f', 1);
    if (bytes >= 1024ull * 1024ull * 1024ull)
        return QStringLiteral("%1 GB").arg(value / (1024.0 * 1024.0 * 1024.0), 0, 'f', 1);
    if (bytes >= 1024ull * 1024ull)
        return QStringLiteral("%1 MB").arg(value / (1024.0 * 1024.0), 0, 'f', 1);
    if (bytes >= 1024ull)
        return QStringLiteral("%1 KB").arg(value / 1024.0, 0, 'f', 1);
    return QStringLiteral("%1 B").arg(bytes);
}

QString formatHex(const QByteArray& data, int maxBytes = 128)
{
    const int count = std::min(static_cast<int>(data.size()), maxBytes);
    QStringList lines;
    for (int offset = 0; offset < count; offset += 16) {
        QStringList parts;
        const int lineEnd = std::min(count, offset + 16);
        for (int i = offset; i < lineEnd; ++i) {
            QString byte = QString::number(static_cast<unsigned char>(data.at(i)), 16)
                               .toUpper()
                               .rightJustified(2, QLatin1Char('0'));
            if (i > offset && (i - offset) % 8 == 0)
                byte.prepend(QStringLiteral("  "));
            else if (i > offset)
                byte.prepend(QLatin1Char(' '));
            parts.append(byte);
        }
        lines.append(parts.join(QString()));
    }
    if (data.size() > maxBytes)
        lines.append(QStringLiteral("… 共 %1 字节").arg(data.size()));
    return lines.join(QLatin1Char('\n'));
}

void clearLayout(QLayout* layout)
{
    while (QLayoutItem* item = layout->takeAt(0)) {
        if (QWidget* widget = item->widget())
            delete widget;
        delete item;
    }
}

QFrame* makeCard(QWidget* parent)
{
    auto* frame = new QFrame(parent);
    frame->setProperty("role", QStringLiteral("card"));
    return frame;
}

QLabel* makeCaption(const QString& text, QWidget* parent)
{
    auto* label = new QLabel(text, parent);
    label->setProperty("role", QStringLiteral("scsiMetaLabel"));
    return label;
}

QString senseStatusText(const ScsiResult& result)
{
    const QString key = result.senseKey() >= 0
        ? QString::number(result.senseKey(), 16).rightJustified(2, QLatin1Char('0')).toUpper()
        : QStringLiteral("--");
    return QStringLiteral("CHECK CONDITION · SK=0x%1").arg(key);
}

} // namespace

ScsiStoragePanel::ScsiStoragePanel(QWidget* parent)
    : QWidget(parent)
{
    registerCommands();
    registerCatalog();
    buildUi();
    updateLockUi();
    populateCatalog();
    if (!catalog_.isEmpty())
        selectCatalogEntry(0);
}

void ScsiStoragePanel::registerCommands()
{
    auto add = [this](const QString& key, CommandSpec spec) {
        commands_.insert(key, std::move(spec));
    };

    add(QStringLiteral("inquiry"), {
        QStringLiteral("INQUIRY"),
        QStringLiteral("0x12"),
        QStringLiteral("查询设备厂商、型号、固件版本等基本信息"),
        QStringLiteral("12 00 00 00 60 00"),
        QStringLiteral("—"),
        QStringLiteral("—"),
        QStringLiteral("96 B"),
        QStringLiteral("30 s"),
        {{QStringLiteral("厂商"), QStringLiteral("--")},
         {QStringLiteral("型号"), QStringLiteral("--")},
         {QStringLiteral("固件版本"), QStringLiteral("--")},
         {QStringLiteral("返回长度"), QStringLiteral("--")}}
    });

    add(QStringLiteral("ready"), {
        QStringLiteral("TEST UNIT READY"),
        QStringLiteral("0x00"),
        QStringLiteral("检查设备是否就绪，不传输数据"),
        QStringLiteral("00 00 00 00 00 00"),
        QStringLiteral("—"),
        QStringLiteral("—"),
        QStringLiteral("0 B"),
        QStringLiteral("30 s"),
        {{QStringLiteral("设备状态"), QStringLiteral("--")},
         {QStringLiteral("Sense"), QStringLiteral("--")},
         {QStringLiteral("返回长度"), QStringLiteral("--")},
         {QStringLiteral("设备"), QStringLiteral("LUN 0")}}
    });

    add(QStringLiteral("request_sense"), {
        QStringLiteral("REQUEST SENSE"),
        QStringLiteral("0x03"),
        QStringLiteral("读取最近一次命令产生的 Sense 错误详情"),
        QStringLiteral("03 00 00 00 12 00"),
        QStringLiteral("—"),
        QStringLiteral("—"),
        QStringLiteral("18 B"),
        QStringLiteral("30 s"),
        {{QStringLiteral("Sense Key"), QStringLiteral("--")},
         {QStringLiteral("ASC/ASCQ"), QStringLiteral("--")},
         {QStringLiteral("返回长度"), QStringLiteral("--")},
         {QStringLiteral("Sense 数据"), QStringLiteral("--")}}
    });

    add(QStringLiteral("capacity"), {
        QStringLiteral("READ CAPACITY(10)"),
        QStringLiteral("0x25"),
        QStringLiteral("查询最后 LBA 和逻辑块大小"),
        QStringLiteral("25 00 00 00 00 00 00 00 00 00"),
        QStringLiteral("—"),
        QStringLiteral("—"),
        QStringLiteral("8 B"),
        QStringLiteral("30 s"),
        {{QStringLiteral("最后 LBA"), QStringLiteral("--")},
         {QStringLiteral("块大小"), QStringLiteral("--")},
         {QStringLiteral("总容量"), QStringLiteral("--")},
         {QStringLiteral("返回长度"), QStringLiteral("--")}}
    });

    add(QStringLiteral("read"), {
        QStringLiteral("READ(10)"),
        QStringLiteral("0x28"),
        QStringLiteral("按 32 位 LBA 读取指定块数的数据"),
        QStringLiteral("28 00 00 00 00 00 00 00 01 00"),
        QStringLiteral("0"),
        QStringLiteral("1"),
        QStringLiteral("4 KB"),
        QStringLiteral("30 s"),
        {{QStringLiteral("起始 LBA"), QStringLiteral("0")},
         {QStringLiteral("块数"), QStringLiteral("1")},
         {QStringLiteral("数据方向"), QStringLiteral("DATA IN")},
         {QStringLiteral("返回长度"), QStringLiteral("--")}}
    });

    add(QStringLiteral("write"), {
        QStringLiteral("WRITE(10)"),
        QStringLiteral("0x2A"),
        QStringLiteral("按 32 位 LBA 写入数据块（安全策略禁止向真实设备执行）"),
        QStringLiteral("2A 00 00 00 00 00 00 00 01 00"),
        QStringLiteral("0"),
        QStringLiteral("1"),
        QStringLiteral("4 KB"),
        QStringLiteral("30 s"),
        {{QStringLiteral("起始 LBA"), QStringLiteral("0")},
         {QStringLiteral("块数"), QStringLiteral("1")},
         {QStringLiteral("数据方向"), QStringLiteral("DATA OUT")},
         {QStringLiteral("写入模式"), QStringLiteral("0xA5 填充")}}
    });

    add(QStringLiteral("sync_cache"), {
        QStringLiteral("SYNCHRONIZE CACHE(10)"),
        QStringLiteral("0x35"),
        QStringLiteral("刷写设备写缓存到持久介质"),
        QStringLiteral("35 00 00 00 00 00 00 00 00 00"),
        QStringLiteral("—"),
        QStringLiteral("—"),
        QStringLiteral("0 B"),
        QStringLiteral("60 s"),
        {{QStringLiteral("缓存状态"), QStringLiteral("--")},
         {QStringLiteral("返回长度"), QStringLiteral("--")},
         {QStringLiteral("数据方向"), QStringLiteral("无数据")},
         {QStringLiteral("设备"), QStringLiteral("LUN 0")}}
    });

    add(QStringLiteral("verify"), {
        QStringLiteral("VERIFY(10)"),
        QStringLiteral("0x2F"),
        QStringLiteral("校验指定 LBA 范围的数据可读性与完整性"),
        QStringLiteral("2F 00 00 00 00 00 00 00 01 00"),
        QStringLiteral("0"),
        QStringLiteral("1"),
        QStringLiteral("0 B"),
        QStringLiteral("60 s"),
        {{QStringLiteral("起始 LBA"), QStringLiteral("0")},
         {QStringLiteral("块数"), QStringLiteral("1")},
         {QStringLiteral("校验结果"), QStringLiteral("--")},
         {QStringLiteral("返回长度"), QStringLiteral("--")}}
    });

    add(QStringLiteral("raw"), {
        QStringLiteral("原始 CDB 执行"),
        QStringLiteral("手动"),
        QStringLiteral("手动编辑 6/10/12/16 字节 CDB；仅允许只读/无数据查询，修改类 CDB 强制拦截"),
        QStringLiteral("12 00 00 00 60 00"),
        QStringLiteral("—"),
        QStringLiteral("—"),
        QStringLiteral("96"),
        QStringLiteral("30"),
        {{QStringLiteral("CDB 长度"), QStringLiteral("--")},
         {QStringLiteral("数据方向"), QStringLiteral("--")},
         {QStringLiteral("传输长度"), QStringLiteral("--")},
         {QStringLiteral("返回长度"), QStringLiteral("--")}}
    });
}

void ScsiStoragePanel::registerCatalog()
{
    auto add = [this](const QString& category, const QString& name, const QString& opcode,
                      const QString& description, const QString& execKey = QString(),
                      const QString& cdbTemplate = QString()) {
        catalog_.append({category, name, opcode, description, execKey, cdbTemplate});
    };

    const QString base = QStringLiteral("基础通用");
    add(base, QStringLiteral("INQUIRY"), QStringLiteral("0x12"),
        QStringLiteral("查询厂商、型号、固件版本"), QStringLiteral("inquiry"));
    add(base, QStringLiteral("TEST UNIT READY"), QStringLiteral("0x00"),
        QStringLiteral("检查设备是否就绪"), QStringLiteral("ready"));
    add(base, QStringLiteral("REQUEST SENSE"), QStringLiteral("0x03"),
        QStringLiteral("读取最近一次命令的 Sense 错误详情"), QStringLiteral("request_sense"));
    add(base, QStringLiteral("REPORT LUNS"), QStringLiteral("0xA0"),
        QStringLiteral("查询设备支持的逻辑单元列表"), QString(),
        QStringLiteral("A0 00 00 00 00 00 00 00 00 10 00 00"));
    add(base, QStringLiteral("REPORT DEVICE IDENTIFIER"), QStringLiteral("0xA3"),
        QStringLiteral("查询设备唯一标识"), QString(),
        QStringLiteral("A3 00 00 00 00 00 00 00 00 20 00 00"));
    add(base, QStringLiteral("REPORT SUPPORTED OPERATION CODES"), QStringLiteral("0xA3/0x0C"),
        QStringLiteral("查询设备实际支持的 CDB 操作码"), QString(),
        QStringLiteral("A3 0C 00 00 00 00 00 00 00 40 00 00"));
    add(base, QStringLiteral("SEND DIAGNOSTIC"), QStringLiteral("0x1D"),
        QStringLiteral("触发设备自检 / 诊断"), QString(),
        QStringLiteral("1D 00 00 00 00 00"));
    add(base, QStringLiteral("RECEIVE DIAGNOSTIC RESULTS"), QStringLiteral("0x1C"),
        QStringLiteral("读取设备诊断结果"), QString(),
        QStringLiteral("1C 00 00 00 40 00"));

    const QString block = QStringLiteral("块读写");
    add(block, QStringLiteral("READ(10)"), QStringLiteral("0x28"),
        QStringLiteral("32 位 LBA 读取数据块"), QStringLiteral("read"));
    add(block, QStringLiteral("WRITE(10)"), QStringLiteral("0x2A"),
        QStringLiteral("32 位 LBA 写入数据块（安全策略禁止执行）"), QStringLiteral("write"));
    add(block, QStringLiteral("READ(16)"), QStringLiteral("0x88"),
        QStringLiteral("64 位 LBA 读取数据块"), QString(),
        QStringLiteral("88 00 00 00 00 00 00 00 00 00 00 00 00 00 01 00"));
    add(block, QStringLiteral("WRITE(16)"), QStringLiteral("0x8A"),
        QStringLiteral("64 位 LBA 写入数据块"), QString(),
        QStringLiteral("8A 00 00 00 00 00 00 00 00 00 00 00 00 00 01 00"));
    add(block, QStringLiteral("READ CAPACITY(10)"), QStringLiteral("0x25"),
        QStringLiteral("查询最后 LBA 与块大小"), QStringLiteral("capacity"));
    add(block, QStringLiteral("READ CAPACITY(16)"), QStringLiteral("0x9E/0x10"),
        QStringLiteral("查询大容量磁盘容量与块大小"), QString(),
        QStringLiteral("9E 10 00 00 00 00 00 00 00 00 00 00 00 20 00 00"));
    add(block, QStringLiteral("SYNCHRONIZE CACHE(10)"), QStringLiteral("0x35"),
        QStringLiteral("刷写设备写缓存"), QStringLiteral("sync_cache"));
    add(block, QStringLiteral("SYNCHRONIZE CACHE(16)"), QStringLiteral("0x91"),
        QStringLiteral("16 字节 CDB 刷新写缓存"), QString(),
        QStringLiteral("91 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00"));
    add(block, QStringLiteral("VERIFY(10)"), QStringLiteral("0x2F"),
        QStringLiteral("校验指定 LBA 范围数据"), QStringLiteral("verify"));
    add(block, QStringLiteral("WRITE SAME(10)"), QStringLiteral("0x41"),
        QStringLiteral("用相同数据填充多个块"), QString(),
        QStringLiteral("41 00 00 00 00 00 00 00 01 00"));
    add(block, QStringLiteral("UNMAP"), QStringLiteral("0x42"),
        QStringLiteral("通知 SSD 回收无效块（TRIM）"), QString(),
        QStringLiteral("42 00 00 00 00 00 00 00 00 00"));

    const QString media = QStringLiteral("介质与模式");
    add(media, QStringLiteral("MODE SENSE(10)"), QStringLiteral("0x5A"),
        QStringLiteral("读取设备模式参数 / 缓存策略"), QString(),
        QStringLiteral("5A 00 3F 00 00 00 00 00 00 40"));
    add(media, QStringLiteral("MODE SELECT(10)"), QStringLiteral("0x55"),
        QStringLiteral("设置设备模式参数"), QString(),
        QStringLiteral("55 10 00 00 00 00 00 00 00 00"));
    add(media, QStringLiteral("READ DEFECT DATA(10)"), QStringLiteral("0x37"),
        QStringLiteral("读取介质缺陷列表"), QString(),
        QStringLiteral("37 00 00 00 00 00 00 00 00 40"));
    add(media, QStringLiteral("START STOP UNIT"), QStringLiteral("0x1B"),
        QStringLiteral("启动 / 停止 / 卸载介质"), QString(),
        QStringLiteral("1B 00 00 00 01 00"));
    add(media, QStringLiteral("PREVENT ALLOW MEDIUM REMOVAL"), QStringLiteral("0x1E"),
        QStringLiteral("锁定或解锁可移动介质"), QString(),
        QStringLiteral("1E 00 00 00 01 00"));
    add(media, QStringLiteral("FORMAT UNIT"), QStringLiteral("0x04"),
        QStringLiteral("格式化介质（危险）"), QString(),
        QStringLiteral("04 00 00 00 00 00"));

    const QString diag = QStringLiteral("诊断与日志");
    add(diag, QStringLiteral("LOG SENSE"), QStringLiteral("0x4D"),
        QStringLiteral("读取设备日志页（错误计数 / 温度等）"), QString(),
        QStringLiteral("4D 00 00 00 00 00 00 00 00 40"));
    add(diag, QStringLiteral("LOG SELECT"), QStringLiteral("0x4C"),
        QStringLiteral("写入 / 复位设备日志页"), QString(),
        QStringLiteral("4C 00 00 00 00 00 00 00 00 00"));
    add(diag, QStringLiteral("CHANGE DEFINITION"), QStringLiteral("0x40"),
        QStringLiteral("修改介质格式定义"), QString(),
        QStringLiteral("40 00 00 00 00 00 00 00 00 00"));
    add(diag, QStringLiteral("PERSISTENT RESERVE IN"), QStringLiteral("0x5E"),
        QStringLiteral("读取持久预留状态（集群共享盘）"), QString(),
        QStringLiteral("5E 00 00 00 00 00 00 00 00 40"));
    add(diag, QStringLiteral("PERSISTENT RESERVE OUT"), QStringLiteral("0x5F"),
        QStringLiteral("设置 / 清除持久预留"), QString(),
        QStringLiteral("5F 00 00 00 00 00 00 00 00 00"));
    add(diag, QStringLiteral("SECURITY PROTOCOL IN"), QStringLiteral("0xA2"),
        QStringLiteral("读取安全协议 / 自加密盘信息"), QString(),
        QStringLiteral("A2 00 00 00 00 00 00 00 00 40 00 00"));
    add(diag, QStringLiteral("SECURITY PROTOCOL OUT"), QStringLiteral("0xB5"),
        QStringLiteral("下发安全协议 / 密钥管理命令"), QString(),
        QStringLiteral("B5 00 00 00 00 00 00 00 00 00 00 00"));

    const QString optical = QStringLiteral("光驱与磁带");
    add(optical, QStringLiteral("READ TOC"), QStringLiteral("0x43"),
        QStringLiteral("读取光盘目录 / 轨道信息"), QString(),
        QStringLiteral("43 00 00 00 00 00 00 00 40 00"));
    add(optical, QStringLiteral("GET CONFIGURATION"), QStringLiteral("0x46"),
        QStringLiteral("读取光驱能力与配置"), QString(),
        QStringLiteral("46 00 00 00 00 00 00 00 40 00 00 00"));
    add(optical, QStringLiteral("GET EVENT STATUS NOTIFICATION"), QStringLiteral("0x4A"),
        QStringLiteral("读取介质 / 托盘事件状态"), QString(),
        QStringLiteral("4A 00 00 00 10 00 00 00 10 00"));
    add(optical, QStringLiteral("REWIND"), QStringLiteral("0x01"),
        QStringLiteral("磁带倒带到起点"), QString(),
        QStringLiteral("01 00 00 00 00 00"));
    add(optical, QStringLiteral("LOCATE(10)"), QStringLiteral("0x2B"),
        QStringLiteral("磁带到指定块 / 文件位置"), QString(),
        QStringLiteral("2B 00 00 00 00 00 00 00 00 00"));
    add(optical, QStringLiteral("SPACE"), QStringLiteral("0x11"),
        QStringLiteral("磁带按块 / 文件前后移动"), QString(),
        QStringLiteral("11 00 00 00 00 00"));
    add(optical, QStringLiteral("READ POSITION"), QStringLiteral("0x34"),
        QStringLiteral("读取磁带当前位置"), QString(),
        QStringLiteral("34 00 00 00 00 00 00 00 00 00"));

    const QString vendor = QStringLiteral("厂商扩展");
    add(vendor, QStringLiteral("VENDOR SPECIFIC"), QStringLiteral("0xC0~0xFF"),
        QStringLiteral("厂商自定义命令区域（需参考设备手册）"), QString(),
        QStringLiteral("C0 00 00 00 00 00"));

    const QString custom = QStringLiteral("自定义");
    add(custom, QStringLiteral("原始 CDB 执行"), QStringLiteral("手动"),
        QStringLiteral("手动编辑 6/10/12/16 字节 CDB；仅允许只读/无数据查询，修改类 CDB 强制拦截"),
        QStringLiteral("raw"), QStringLiteral("12 00 00 00 60 00"));
}

void ScsiStoragePanel::buildUi()
{
    setObjectName(QStringLiteral("scsiStoragePanel"));
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(12);

    // ---- 节点身份栏 ----
    QFrame* header = makeCard(this);
    auto* headerLayout = new QHBoxLayout(header);
    headerLayout->setContentsMargins(16, 12, 16, 12);
    headerLayout->setSpacing(16);

    auto* identity = new QVBoxLayout();
    identity->setSpacing(4);
    auto* eyebrow = new QHBoxLayout();
    eyebrow->setSpacing(8);
    auto* tag = new QLabel(QStringLiteral("SCSI 节点"), header);
    tag->setProperty("role", QStringLiteral("scsiTag"));
    nodeState_ = new QLabel(QStringLiteral("就绪"), header);
    nodeState_->setProperty("role", QStringLiteral("status"));
    const bool elevated = isProcessElevated();
    setStatusTone(nodeState_, elevated ? StatusTone::Ok : StatusTone::Warn);
    if (!elevated) {
        nodeState_->setText(QStringLiteral("需要管理员"));
        nodeState_->setToolTip(QStringLiteral("本机 SCSI 透传需要以管理员权限运行"));
    }
    eyebrow->addWidget(tag);
    eyebrow->addWidget(nodeState_);
    eyebrow->addStretch(1);

    title_ = new QLabel(QStringLiteral("本机 SCSI 存储设备"), header);
    title_->setProperty("role", QStringLiteral("scsiTitle"));
    QString defaultPath = qEnvironmentVariable("AEGIS_SCSI_DEVICE");
    if (defaultPath.trimmed().isEmpty())
        defaultPath = QStringLiteral("\\\\.\\PhysicalDrive0");
    pathEdit_ = new QLineEdit(defaultPath, header);
    pathEdit_->setObjectName(QStringLiteral("scsiDevicePathEdit"));
    pathEdit_->setProperty("role", QStringLiteral("scsiSub"));
    pathEdit_->setToolTip(QStringLiteral(
        "目标物理磁盘路径，例如 \\\\.\\PhysicalDrive0；需要管理员权限，建议仅在独立测试盘上执行写入"));
    identity->addLayout(eyebrow);
    identity->addWidget(title_);
    identity->addWidget(pathEdit_);

    auto* metrics = new QHBoxLayout();
    metrics->setSpacing(16);
    auto makeMetric = [header, metrics](const QString& caption, QLabel*& valueLabel,
                                         const QString& initial) {
        auto* col = new QVBoxLayout();
        col->setSpacing(2);
        col->addWidget(makeCaption(caption, header));
        valueLabel = new QLabel(initial, header);
        valueLabel->setProperty("role", QStringLiteral("scsiMetaValue"));
        col->addWidget(valueLabel);
        metrics->addLayout(col);
    };
    makeMetric(QStringLiteral("块大小"), blockSizeValue_, QStringLiteral("--"));
    makeMetric(QStringLiteral("容量"), capacityValue_, QStringLiteral("--"));
    makeMetric(QStringLiteral("权限"), permissionValue_,
               elevated ? QStringLiteral("管理员") : QStringLiteral("普通用户"));

    lockButton_ = new QPushButton(QStringLiteral("只读锁 · 已开启"), header);
    lockButton_->setObjectName(QStringLiteral("scsiReadonlyButton"));
    lockButton_->setProperty("role", QStringLiteral("scsiLock"));
    lockButton_->setCheckable(true);
    lockButton_->setChecked(true);
    lockButton_->setCursor(Qt::PointingHandCursor);
    connect(lockButton_, &QPushButton::toggled, this, [this](bool checked) {
        readOnly_ = checked;
        updateLockUi();
        if (!currentKey_.isEmpty())
            selectCommand(currentKey_);
        else if (currentCatalogIndex_ >= 0)
            selectCatalogEntry(currentCatalogIndex_);
    });
    metrics->addWidget(lockButton_);

    headerLayout->addLayout(identity, 1);
    headerLayout->addLayout(metrics);
    root->addWidget(header);

    // ---- 中部工作区：左侧命令集 / 中部命令台 / 右侧执行结果 ----
    auto* workspace = new QHBoxLayout();
    workspace->setSpacing(12);

    QFrame* catalogCard = makeCard(this);
    auto* catalogLayout = new QVBoxLayout(catalogCard);
    catalogLayout->setContentsMargins(14, 14, 14, 14);
    catalogLayout->setSpacing(10);

    auto* catalogHead = new QHBoxLayout();
    auto* catalogTitle = new QLabel(QStringLiteral("SCSI 命令集"), catalogCard);
    catalogTitle->setProperty("role", QStringLiteral("scsiCardTitle"));
    auto* catalogCount = makeCaption(QStringLiteral("%1 个命令").arg(catalog_.size()),
                                     catalogCard);
    catalogHead->addWidget(catalogTitle);
    catalogHead->addStretch(1);
    catalogHead->addWidget(catalogCount);
    catalogLayout->addLayout(catalogHead);

    categoryCombo_ = new QComboBox(catalogCard);
    categoryCombo_->setObjectName(QStringLiteral("scsiCategoryCombo"));
    categoryCombo_->addItem(QStringLiteral("全部命令"));
    QStringList categories;
    for (const CatalogEntry& entry : catalog_) {
        if (!categories.contains(entry.category))
            categories.append(entry.category);
    }
    for (const QString& category : categories)
        categoryCombo_->addItem(category);
    categoryCombo_->setToolTip(QStringLiteral("按功能分类筛选 SCSI 命令"));
    connect(categoryCombo_, &QComboBox::currentTextChanged,
            this, &ScsiStoragePanel::filterCatalog);
    catalogLayout->addWidget(categoryCombo_);

    catalogTree_ = new QTreeWidget(catalogCard);
    catalogTree_->setObjectName(QStringLiteral("scsiCatalogTree"));
    catalogTree_->setColumnCount(3);
    catalogTree_->setHeaderLabels({QStringLiteral("命令"), QStringLiteral("操作码"),
                                   QStringLiteral("功能描述")});
    catalogTree_->setUniformRowHeights(false);
    catalogTree_->setWordWrap(true);
    catalogTree_->setTextElideMode(Qt::ElideRight);
    catalogTree_->setSelectionMode(QAbstractItemView::SingleSelection);
    catalogTree_->setRootIsDecorated(true);
    catalogTree_->setAlternatingRowColors(false);
    catalogTree_->header()->setSectionResizeMode(0, QHeaderView::Interactive);
    catalogTree_->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    catalogTree_->header()->setSectionResizeMode(2, QHeaderView::Stretch);
    catalogTree_->setColumnWidth(0, 150);
    catalogTree_->setToolTip(
        QStringLiteral("深色加粗命令已接入真实执行，其余为命令目录与 CDB 模板参考"));
    catalogLayout->addWidget(catalogTree_, 1);
    workspace->addWidget(catalogCard, 5);

    QFrame* commandCard = makeCard(this);
    auto* commandLayout = new QVBoxLayout(commandCard);
    commandLayout->setContentsMargins(14, 14, 14, 14);
    commandLayout->setSpacing(10);

    auto* commandHead = new QHBoxLayout();
    commandTitle_ = new QLabel(QStringLiteral("SCSI 命令台"), commandCard);
    commandTitle_->setProperty("role", QStringLiteral("scsiCardTitle"));
    auto* codeBadge = new QLabel(QStringLiteral("IOCTL_SCSI_PASS_THROUGH_DIRECT"), commandCard);
    codeBadge->setProperty("role", QStringLiteral("scsiCodeBadge"));
    commandHead->addWidget(commandTitle_);
    commandHead->addStretch(1);
    commandHead->addWidget(codeBadge);
    commandLayout->addLayout(commandHead);

    commandDesc_ = new QLabel(QStringLiteral("选择左侧命令集查看 CDB 与执行参数"), commandCard);
    commandDesc_->setProperty("role", QStringLiteral("hint"));
    commandDesc_->setWordWrap(true);
    commandLayout->addWidget(commandDesc_);

    auto* fields = new QGridLayout();
    fields->setHorizontalSpacing(8);
    fields->setVerticalSpacing(4);
    auto addField = [this, commandCard, fields](int column, const QString& caption,
                                               const QString& value, bool readOnly,
                                               const QString& objectName) {
        auto* captionLabel = makeCaption(caption, commandCard);
        auto* edit = new QLineEdit(value, commandCard);
        edit->setObjectName(objectName);
        edit->setReadOnly(readOnly);
        edit->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        fields->addWidget(captionLabel, 0, column);
        fields->addWidget(edit, 1, column);
        return edit;
    };
    lbaEdit_ = addField(0, QStringLiteral("LBA"), QStringLiteral("—"), false,
                        QStringLiteral("scsiLbaEdit"));
    blocksEdit_ = addField(1, QStringLiteral("块数"), QStringLiteral("—"), false,
                           QStringLiteral("scsiBlocksEdit"));
    bytesEdit_ = addField(2, QStringLiteral("传输长度"), QStringLiteral("96 B"), true,
                          QStringLiteral("scsiBytesEdit"));
    timeoutEdit_ = addField(3, QStringLiteral("超时"), QStringLiteral("30 s"), true,
                            QStringLiteral("scsiTimeoutEdit"));
    for (int c = 0; c < 4; ++c)
        fields->setColumnStretch(c, 1);
    commandLayout->addLayout(fields);

    auto* cdbRow = new QHBoxLayout();
    cdbRow->setSpacing(8);
    auto* cdbCaption = makeCaption(QStringLiteral("CDB"), commandCard);
    cdbLabel_ = new QLineEdit(commandCard);
    cdbLabel_->setObjectName(QStringLiteral("scsiCdbLabel"));
    cdbLabel_->setProperty("role", QStringLiteral("scsiCdb"));
    cdbLabel_->setReadOnly(true);
    cdbLabel_->setToolTip(QStringLiteral("CDB 十六进制字节；原始 CDB 模式下可手动编辑，最多 16 字节"));
    cdbRow->addWidget(cdbCaption);
    cdbRow->addWidget(cdbLabel_, 1);
    commandLayout->addLayout(cdbRow);

    auto* directionRow = new QHBoxLayout();
    directionRow->setSpacing(8);
    directionRow->addWidget(makeCaption(QStringLiteral("数据方向"), commandCard));
    directionCombo_ = new QComboBox(commandCard);
    directionCombo_->setObjectName(QStringLiteral("scsiDirectionCombo"));
    directionCombo_->addItem(QStringLiteral("无数据"), 0);
    directionCombo_->addItem(QStringLiteral("DATA IN"), 1);
    directionCombo_->addItem(QStringLiteral("DATA OUT"), 2);
    directionCombo_->setToolTip(QStringLiteral("原始 CDB 模式下指定是否传输数据及方向"));
    directionCombo_->setEnabled(false);
    directionRow->addWidget(directionCombo_, 1);
    connect(directionCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            [this](int) {
                if (currentKey_ == QStringLiteral("raw") && dangerBanner_ != nullptr) {
                    const bool out = directionCombo_->currentData().toInt() == 2;
                    dangerBanner_->setVisible(out);
                }
            });
    commandLayout->addLayout(directionRow);

    dangerBanner_ = new QFrame(commandCard);
    dangerBanner_->setProperty("role", QStringLiteral("scsiDanger"));
    auto* dangerLayout = new QHBoxLayout(dangerBanner_);
    dangerLayout->setContentsMargins(10, 7, 10, 7);
    dangerText_ = new QLabel(
        QStringLiteral("WRITE(10) 会直接修改测试盘数据，执行前请确认目标磁盘与 LBA"),
        dangerBanner_);
    dangerText_->setWordWrap(true);
    dangerText_->setProperty("role", QStringLiteral("scsiDangerText"));
    dangerLayout->addWidget(dangerText_);
    commandLayout->addWidget(dangerBanner_);

    auto* actions = new QHBoxLayout();
    actions->setSpacing(8);
    executeButton_ = makeButton(QStringLiteral("执行命令"), QStringLiteral("primary"),
                                commandCard);
    executeButton_->setObjectName(QStringLiteral("scsiExecuteButton"));
    executeButton_->setCursor(Qt::PointingHandCursor);
    auto* copyButton = makeButton(QStringLiteral("复制 CDB"), QString(), commandCard);
    copyButton->setCursor(Qt::PointingHandCursor);
    connect(executeButton_, &QPushButton::clicked, this, &ScsiStoragePanel::executeCurrent);
    connect(copyButton, &QPushButton::clicked, this, [this] {
        QApplication::clipboard()->setText(cdbLabel_->text());
        emit logMessage(QStringLiteral("已复制 SCSI CDB：%1").arg(cdbLabel_->text()));
    });
    actions->addWidget(executeButton_);
    actions->addWidget(copyButton);
    actions->addStretch(1);
    commandLayout->addLayout(actions);
    commandLayout->addStretch(1);
    workspace->addWidget(commandCard, 4);

    QFrame* resultCard = makeCard(this);
    auto* resultLayout = new QVBoxLayout(resultCard);
    resultLayout->setContentsMargins(16, 14, 16, 14);
    resultLayout->setSpacing(10);

    auto* resultHead = new QHBoxLayout();
    auto* resultTitle = new QLabel(QStringLiteral("执行结果"), resultCard);
    resultTitle->setProperty("role", QStringLiteral("scsiCardTitle"));
    statusPill_ = new QLabel(QStringLiteral("READY · 待执行"), resultCard);
    statusPill_->setObjectName(QStringLiteral("scsiStatusPill"));
    statusPill_->setProperty("role", QStringLiteral("status"));
    setStatusTone(statusPill_, StatusTone::Neutral);
    resultHead->addWidget(resultTitle);
    resultHead->addStretch(1);
    resultHead->addWidget(statusPill_);
    resultLayout->addLayout(resultHead);

    kvGrid_ = new QGridLayout();
    kvGrid_->setHorizontalSpacing(8);
    kvGrid_->setVerticalSpacing(8);
    kvGrid_->setColumnStretch(0, 1);
    kvGrid_->setColumnStretch(1, 1);
    resultLayout->addLayout(kvGrid_);

    auto* hexBox = new QFrame(resultCard);
    hexBox->setProperty("role", QStringLiteral("scsiHexBox"));
    auto* hexLayout = new QVBoxLayout(hexBox);
    hexLayout->setContentsMargins(10, 8, 10, 8);
    hexLayout->setSpacing(6);
    auto* hexHead = new QHBoxLayout();
    hexHead->addWidget(makeCaption(QStringLiteral("返回数据"), hexBox));
    hexHead->addStretch(1);
    hexMeta_ = makeCaption(QString(), hexBox);
    hexHead->addWidget(hexMeta_);
    hexLayout->addLayout(hexHead);
    hexData_ = new QLabel(hexBox);
    hexData_->setProperty("role", QStringLiteral("scsiHex"));
    hexData_->setWordWrap(true);
    hexData_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    hexLayout->addWidget(hexData_);
    resultLayout->addWidget(hexBox);
    resultLayout->addStretch(1);
    workspace->addWidget(resultCard, 4);

    root->addLayout(workspace);

    // ---- 最近命令 ----
    QFrame* logCard = makeCard(this);
    auto* logLayout = new QVBoxLayout(logCard);
    logLayout->setContentsMargins(16, 12, 16, 12);
    logLayout->setSpacing(8);
    auto* logHead = new QHBoxLayout();
    auto* logTitle = new QLabel(QStringLiteral("最近命令"), logCard);
    logTitle->setProperty("role", QStringLiteral("scsiCardTitle"));
    auto* logMeta = makeCaption(QStringLiteral("本机透传 · 禁止修改类 CDB"), logCard);
    logHead->addWidget(logTitle);
    logHead->addStretch(1);
    logHead->addWidget(logMeta);
    logLayout->addLayout(logHead);

    recentTable_ = new QTableWidget(0, 5, logCard);
    recentTable_->setObjectName(QStringLiteral("scsiRecentTable"));
    recentTable_->setHorizontalHeaderLabels(
        {QStringLiteral("时间"), QStringLiteral("命令"), QStringLiteral("LBA / 块"),
         QStringLiteral("状态"), QStringLiteral("延迟")});
    recentTable_->verticalHeader()->setVisible(false);
    recentTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    recentTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    recentTable_->horizontalHeader()->setStretchLastSection(false);
    recentTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    recentTable_->setSelectionMode(QAbstractItemView::NoSelection);
    recentTable_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    recentTable_->setMaximumHeight(150);
    logLayout->addWidget(recentTable_);

    root->addWidget(logCard);
}

void ScsiStoragePanel::setKv(const QVector<QPair<QString, QString>>& kv)
{
    if (kvGrid_ == nullptr)
        return;
    clearLayout(kvGrid_);
    for (int i = 0; i < kv.size(); ++i) {
        auto* item = new QFrame(this);
        item->setProperty("role", QStringLiteral("scsiKv"));
        auto* layout = new QVBoxLayout(item);
        layout->setContentsMargins(9, 7, 9, 7);
        layout->setSpacing(2);
        auto* caption = new QLabel(kv.at(i).first, item);
        caption->setProperty("role", QStringLiteral("scsiKvLabel"));
        auto* value = new QLabel(kv.at(i).second, item);
        value->setProperty("role", QStringLiteral("scsiKvValue"));
        value->setWordWrap(true);
        layout->addWidget(caption);
        layout->addWidget(value);
        kvGrid_->addWidget(item, i / 2, i % 2);
    }
}

void ScsiStoragePanel::populateCatalog()
{
    if (catalogTree_ == nullptr)
        return;
    catalogTree_->clear();
    QHash<QString, QTreeWidgetItem*> categoryItems;
    for (int i = 0; i < catalog_.size(); ++i) {
        const CatalogEntry& entry = catalog_.at(i);
        QTreeWidgetItem* parent = categoryItems.value(entry.category, nullptr);
        if (parent == nullptr) {
            parent = new QTreeWidgetItem(catalogTree_);
            parent->setText(0, entry.category);
            parent->setFlags(parent->flags() & ~Qt::ItemIsSelectable);
            for (int col = 0; col < 3; ++col) {
                QFont font = parent->font(col);
                font.setBold(true);
                parent->setFont(col, font);
            }
            categoryItems.insert(entry.category, parent);
        }
        auto* item = new QTreeWidgetItem(parent);
        item->setText(0, entry.name);
        item->setText(1, entry.opcode);
        item->setText(2, entry.description);
        item->setData(0, Qt::UserRole, i);
        item->setToolTip(2, entry.description);
        if (!entry.execKey.isEmpty()) {
            item->setForeground(0, QColor(QStringLiteral("#263238")));
            QFont font = item->font(0);
            font.setBold(true);
            item->setFont(0, font);
        }
    }
    for (int i = 0; i < catalogTree_->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = catalogTree_->topLevelItem(i);
        item->setText(1, QStringLiteral("%1 项").arg(item->childCount()));
    }
    catalogTree_->expandAll();
    connect(catalogTree_, &QTreeWidget::currentItemChanged, this,
            [this](QTreeWidgetItem* current, QTreeWidgetItem*) {
                if (current == nullptr)
                    return;
                const int index = current->data(0, Qt::UserRole).toInt();
                if (index >= 0 && index < catalog_.size())
                    selectCatalogEntry(index);
            });
    if (catalogTree_->topLevelItemCount() > 0
        && catalogTree_->topLevelItem(0)->childCount() > 0) {
        catalogTree_->setCurrentItem(catalogTree_->topLevelItem(0)->child(0));
    }
}

void ScsiStoragePanel::filterCatalog(const QString& category)
{
    if (catalogTree_ == nullptr)
        return;
    const bool all = category == QStringLiteral("全部命令");
    for (int i = 0; i < catalogTree_->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = catalogTree_->topLevelItem(i);
        item->setHidden(!all && item->text(0) != category);
        if (!item->isHidden() && all)
            item->setExpanded(true);
    }
}

void ScsiStoragePanel::selectCatalogEntry(int index)
{
    if (index < 0 || index >= catalog_.size())
        return;
    currentCatalogIndex_ = index;
    const CatalogEntry& entry = catalog_.at(index);
    commandDesc_->setText(entry.description);

    if (!entry.execKey.isEmpty() && commands_.contains(entry.execKey)) {
        selectCommand(entry.execKey);
        return;
    }

    currentKey_.clear();
    commandTitle_->setText(entry.name);
    lbaEdit_->setEnabled(false);
    blocksEdit_->setEnabled(false);
    lbaEdit_->setText(QStringLiteral("—"));
    blocksEdit_->setText(QStringLiteral("—"));
    bytesEdit_->setReadOnly(true);
    timeoutEdit_->setReadOnly(true);
    bytesEdit_->setText(QStringLiteral("—"));
    timeoutEdit_->setText(QStringLiteral("30 s"));
    cdbLabel_->setReadOnly(true);
    cdbLabel_->setText(entry.cdbTemplate.isEmpty() ? QStringLiteral("—") : entry.cdbTemplate);
    directionCombo_->setEnabled(false);
    directionCombo_->setCurrentIndex(directionCombo_->findData(0));
    dangerBanner_->setVisible(false);

    if (executeButton_ != nullptr) {
        executeButton_->setEnabled(false);
        executeButton_->setToolTip(QStringLiteral("该命令当前仅展示，尚未接入真实执行"));
    }
    statusPill_->setText(QStringLiteral("INFO · 仅目录展示"));
    setStatusTone(statusPill_, StatusTone::Neutral);
    setKv({{QStringLiteral("命令"), entry.name},
           {QStringLiteral("操作码"), entry.opcode},
           {QStringLiteral("分类"), entry.category},
           {QStringLiteral("执行状态"), QStringLiteral("仅目录展示")}});
    hexMeta_->setText(QStringLiteral("--"));
    hexData_->setText(entry.description);
}

void ScsiStoragePanel::selectCommand(const QString& key)
{
    if (!commands_.contains(key))
        return;
    currentKey_ = key;
    const CommandSpec& spec = commands_.value(key);

    if (key == QStringLiteral("raw")) {
        commandTitle_->setText(QStringLiteral("原始 CDB 执行 · 手动"));
        commandDesc_->setText(spec.description);
        cdbLabel_->setReadOnly(false);
        cdbLabel_->setText(QStringLiteral("12 00 00 00 60 00"));
        lbaEdit_->setEnabled(false);
        blocksEdit_->setEnabled(false);
        lbaEdit_->setText(QStringLiteral("—"));
        blocksEdit_->setText(QStringLiteral("—"));
        bytesEdit_->setReadOnly(false);
        bytesEdit_->setText(QStringLiteral("96"));
        timeoutEdit_->setReadOnly(false);
        timeoutEdit_->setText(QStringLiteral("30"));
        directionCombo_->setEnabled(true);
        directionCombo_->setCurrentIndex(directionCombo_->findData(1));
        dangerText_->setText(
            QStringLiteral("安全策略：禁止向真实设备发送 DATA OUT 或修改类操作码 CDB"));
        dangerBanner_->setVisible(false);
        setKv(spec.pendingKv);
        if (executeButton_ != nullptr) {
            executeButton_->setEnabled(true);
            executeButton_->setToolTip(QStringLiteral("发送手动编辑的只读/无数据 CDB"));
        }
        statusPill_->setText(QStringLiteral("READY · 待执行"));
        setStatusTone(statusPill_, StatusTone::Neutral);
        hexMeta_->setText(QStringLiteral("--"));
        hexData_->setText(
            QStringLiteral("编辑 CDB 后点击“执行命令”；仅允许只读/无数据查询，修改类 CDB 将被拦截"));
        return;
    }

    commandTitle_->setText(QStringLiteral("%1 · %2").arg(spec.name, spec.opcode));
    commandDesc_->setText(spec.description);
    cdbLabel_->setReadOnly(true);
    lbaEdit_->setEnabled(true);
    blocksEdit_->setEnabled(true);
    bytesEdit_->setReadOnly(true);
    timeoutEdit_->setReadOnly(true);
    lbaEdit_->setText(spec.lba);
    blocksEdit_->setText(spec.blocks);
    bytesEdit_->setText(spec.bytes);
    timeoutEdit_->setText(spec.timeout);
    cdbLabel_->setText(spec.cdb);
    directionCombo_->setEnabled(false);
    int direction = 0;
    if (key == QStringLiteral("inquiry") || key == QStringLiteral("request_sense")
        || key == QStringLiteral("capacity") || key == QStringLiteral("read")) {
        direction = 1;
    } else if (key == QStringLiteral("write")) {
        direction = 2;
    }
    directionCombo_->setCurrentIndex(directionCombo_->findData(direction));
    dangerText_->setText(
        QStringLiteral("WRITE(10) 会直接修改测试盘数据，执行前请确认目标磁盘与 LBA"));
    dangerBanner_->setVisible(key == QStringLiteral("write"));
    setKv(spec.pendingKv);
    if (executeButton_ != nullptr) {
        const bool allowed = key != QStringLiteral("write");
        executeButton_->setEnabled(allowed);
        executeButton_->setToolTip(
            allowed ? QStringLiteral("发送当前 CDB 到目标物理磁盘")
                    : QStringLiteral("安全限制：禁止向真实设备发送修改类 CDB"));
    }

    hexMeta_->setText(QStringLiteral("--"));
    if (key == QStringLiteral("write")) {
        statusPill_->setText(QStringLiteral("BLOCKED · 禁止修改真实设备"));
        setStatusTone(statusPill_, StatusTone::Warn);
        hexData_->setText(
            QStringLiteral("WRITE(10) 已禁止执行：HMI 不允许向真实物理磁盘发送修改类 CDB 命令"));
    } else {
        statusPill_->setText(QStringLiteral("READY · 待执行"));
        setStatusTone(statusPill_, StatusTone::Neutral);
        hexData_->setText(QStringLiteral("点击“执行命令”发送 CDB"));
    }
}

void ScsiStoragePanel::updateLockUi()
{
    if (lockButton_ == nullptr)
        return;
    lockButton_->setText(readOnly_ ? QStringLiteral("只读锁 · 已开启")
                                   : QStringLiteral("只读锁 · 已解除"));
    lockButton_->setProperty("tone", readOnly_ ? QString() : QStringLiteral("warn"));
    lockButton_->style()->unpolish(lockButton_);
    lockButton_->style()->polish(lockButton_);
    lockButton_->update();
}

void ScsiStoragePanel::executeCurrent()
{
    if (!commands_.contains(currentKey_))
        return;
    const CommandSpec& spec = commands_.value(currentKey_);
    const QString path = pathEdit_ != nullptr ? pathEdit_->text().trimmed() : QString();
    auto showError = [this, &spec](const QString& statusText,
                                   const QVector<QPair<QString, QString>>& kv,
                                   const QString& hex, const QString& logStatus,
                                   const QString& logTone, const QString& logMessageText) {
        statusPill_->setText(statusText);
        setStatusTone(statusPill_, StatusTone::Error);
        setKv(kv);
        hexMeta_->setText(QStringLiteral("0 bytes"));
        hexData_->setText(hex);
        appendLogRow(spec.name, QStringLiteral("— / —"), logStatus, logTone,
                     QStringLiteral("—"));
        emit logMessage(logMessageText);
    };

    if (path.isEmpty()) {
        showError(QStringLiteral("ERROR · 未配置磁盘"),
                  {{QStringLiteral("路径"), QStringLiteral("--")},
                   {QStringLiteral("原因"), QStringLiteral("请填写物理磁盘路径")},
                   {QStringLiteral("示例"), QStringLiteral("\\\\.\\PhysicalDrive0")},
                   {QStringLiteral("命令"), spec.name}},
                  QStringLiteral("尚未指定目标物理磁盘"), QStringLiteral("ERROR"),
                  QStringLiteral("danger"), QStringLiteral("SCSI 节点未配置磁盘路径"));
        return;
    }

    if (currentKey_ == QStringLiteral("raw")) {
        executeRawCdb(path);
        return;
    }
    if (currentKey_ == QStringLiteral("write")) {
        statusPill_->setText(QStringLiteral("BLOCKED · 禁止修改真实设备"));
        setStatusTone(statusPill_, StatusTone::Warn);
        setKv({{QStringLiteral("命令"), spec.name},
               {QStringLiteral("原因"), QStringLiteral("HMI 禁止向真实设备发送修改类 CDB")},
               {QStringLiteral("限制"), QStringLiteral("仅允许只读查询命令")},
               {QStringLiteral("路径"), path}});
        hexMeta_->setText(QStringLiteral("0 bytes"));
        hexData_->setText(QStringLiteral("WRITE(10) 已被安全策略拦截"));
        appendLogRow(spec.name, QStringLiteral("— / —"), QStringLiteral("BLOCKED"),
                     QStringLiteral("danger"), QStringLiteral("—"));
        emit logMessage(QStringLiteral("SCSI WRITE(10) 已被安全策略拦截"));
        return;
    }

    const bool usesLba = currentKey_ == QStringLiteral("read")
        || currentKey_ == QStringLiteral("write")
        || currentKey_ == QStringLiteral("verify");
    const bool needsCapacity = currentKey_ == QStringLiteral("capacity")
        || currentKey_ == QStringLiteral("read")
        || currentKey_ == QStringLiteral("write");
    const bool isWrite = currentKey_ == QStringLiteral("write");

    if (isWrite && readOnly_) {
        statusPill_->setText(QStringLiteral("BLOCKED · 只读保护"));
        setStatusTone(statusPill_, StatusTone::Warn);
        setKv({{QStringLiteral("状态"), QStringLiteral("只读保护")},
               {QStringLiteral("路径"), path},
               {QStringLiteral("命令"), QStringLiteral("WRITE(10)")},
               {QStringLiteral("写入模式"), QStringLiteral("0xA5 填充")}});
        hexMeta_->setText(QStringLiteral("0 bytes"));
        hexData_->setText(QStringLiteral("写命令已拦截：请先解除只读锁"));
        appendLogRow(spec.name, QStringLiteral("%1 / %2").arg(lbaEdit_->text(), blocksEdit_->text()),
                     QStringLiteral("BLOCKED"), QStringLiteral("danger"), QStringLiteral("—"));
        emit logMessage(QStringLiteral("SCSI WRITE(10) 被只读锁拦截"));
        return;
    }

    if (isWrite) {
        const auto answer = QMessageBox::warning(
            this, QStringLiteral("确认 SCSI 写入"),
            QStringLiteral("WRITE(10) 会直接修改目标存储设备数据。\n目标：%1\n"
                           "请确认这是独立测试盘，是否继续？").arg(path),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (answer != QMessageBox::Yes)
            return;
        const int diskNumber = physicalDriveNumber(path);
        if (diskNumber >= 0 && diskHasMountedVolume(diskNumber)) {
            statusPill_->setText(QStringLiteral("BLOCKED · 已挂载卷"));
            setStatusTone(statusPill_, StatusTone::Error);
            setKv({{QStringLiteral("目标"), path},
                   {QStringLiteral("磁盘"), QStringLiteral("PhysicalDrive%1").arg(diskNumber)},
                   {QStringLiteral("原因"), QStringLiteral("磁盘包含已挂载卷")},
                   {QStringLiteral("操作"), QStringLiteral("已禁止写入")}});
            hexMeta_->setText(QStringLiteral("0 bytes"));
            hexData_->setText(QStringLiteral("目标磁盘存在已挂载卷，拒绝执行 WRITE(10)"));
            appendLogRow(spec.name, QStringLiteral("%1 / %2").arg(lbaEdit_->text(), blocksEdit_->text()),
                         QStringLiteral("BLOCKED"), QStringLiteral("danger"), QStringLiteral("—"));
            emit logMessage(QStringLiteral("SCSI WRITE(10) 已拒绝：%1 包含已挂载卷").arg(path));
            return;
        }
    }

    quint32 lba = 0;
    quint16 blocks = 0;
    int transferBytes = 0;
    quint32 blockSize = 0;

    if (usesLba) {
        bool lbaOk = false;
        bool blocksOk = false;
        const QString lbaText = lbaEdit_->text().trimmed();
        lba = lbaText.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)
            ? lbaText.mid(2).toUInt(&lbaOk, 16)
            : lbaText.toUInt(&lbaOk, 10);
        blocks = static_cast<quint16>(blocksEdit_->text().trimmed().toUShort(&blocksOk));
        if (!lbaOk || !blocksOk || blocks == 0) {
            showError(QStringLiteral("ERROR · 参数无效"),
                      {{QStringLiteral("LBA"), lbaEdit_->text()},
                       {QStringLiteral("块数"), blocksEdit_->text()},
                       {QStringLiteral("原因"), QStringLiteral("需要非负整数且块数大于 0")},
                       {QStringLiteral("路径"), path}},
                      QStringLiteral("请检查 LBA 与块数输入"), QStringLiteral("ERROR"),
                      QStringLiteral("danger"), QStringLiteral("SCSI 参数无效"));
            return;
        }
    }

    if (needsCapacity) {
        if (cachedBlockSize_ == 0 || cachedCapacityPath_ != path) {
            const ScsiResult cap = executeScsi(path, capacityRequest());
            if (!cap.good()) {
                if (!cap.ioOk) {
                    showError(QStringLiteral("ERROR · 通信失败"),
                              {{QStringLiteral("错误"), cap.error},
                               {QStringLiteral("路径"), path},
                               {QStringLiteral("命令"), QStringLiteral("READ CAPACITY(10)")},
                               {QStringLiteral("耗时"), QStringLiteral("%1 ms").arg(cap.elapsedMs)}},
                              cap.error, QStringLiteral("ERROR"), QStringLiteral("danger"),
                              QStringLiteral("SCSI READ CAPACITY(10) 失败：%1").arg(cap.error));
                } else {
                    const int sk = cap.senseKey();
                    const QString skText = sk >= 0
                        ? QString::number(sk, 16).rightJustified(2, QLatin1Char('0')).toUpper()
                        : QStringLiteral("--");
                    showError(senseStatusText(cap),
                              {{QStringLiteral("命令"), QStringLiteral("READ CAPACITY(10)")},
                               {QStringLiteral("Sense Key"), QStringLiteral("0x%1").arg(skText)},
                               {QStringLiteral("ASC/ASCQ"),
                                QStringLiteral("%1 / %2").arg(cap.asc()).arg(cap.ascq())},
                               {QStringLiteral("路径"), path}},
                              formatHex(cap.sense), QStringLiteral("CHECK"),
                              QStringLiteral("warn"),
                              QStringLiteral("SCSI READ CAPACITY(10) 返回错误"));
                }
                return;
            }
            if (cap.data.size() < 8) {
                showError(QStringLiteral("ERROR · 响应过短"),
                          {{QStringLiteral("返回长度"), QString::number(cap.data.size())},
                           {QStringLiteral("路径"), path},
                           {QStringLiteral("命令"), QStringLiteral("READ CAPACITY(10)")},
                           {QStringLiteral("耗时"), QStringLiteral("%1 ms").arg(cap.elapsedMs)}},
                          QStringLiteral("返回数据不足 8 字节"), QStringLiteral("ERROR"),
                          QStringLiteral("danger"), QStringLiteral("SCSI READ CAPACITY 响应异常"));
                return;
            }
            const quint32 lastLba = readBe32(cap.data.constData());
            blockSize = readBe32(cap.data.constData() + 4);
            if (blockSize == 0) {
                showError(QStringLiteral("ERROR · 块大小无效"),
                          {{QStringLiteral("块大小"), QStringLiteral("0")},
                           {QStringLiteral("路径"), path},
                           {QStringLiteral("命令"), QStringLiteral("READ CAPACITY(10)")},
                           {QStringLiteral("耗时"), QStringLiteral("%1 ms").arg(cap.elapsedMs)}},
                          QStringLiteral("设备返回块大小为 0"), QStringLiteral("ERROR"),
                          QStringLiteral("danger"), QStringLiteral("SCSI 块大小无效"));
                return;
            }
            cachedBlockSize_ = blockSize;
            cachedLastLba_ = lastLba;
            cachedCapacityPath_ = path;
            blockSizeValue_->setText(QStringLiteral("%1 B").arg(blockSize));
            const quint64 totalBytes =
                (static_cast<quint64>(lastLba) + 1ull) * static_cast<quint64>(blockSize);
            capacityValue_->setText(formatBytes(totalBytes));
            if (currentKey_ == QStringLiteral("capacity")) {
                statusPill_->setText(QStringLiteral("GOOD · %1 ms").arg(cap.elapsedMs));
                setStatusTone(statusPill_, StatusTone::Ok);
                setKv({{QStringLiteral("最后 LBA"), QString::number(lastLba)},
                       {QStringLiteral("块大小"), QStringLiteral("%1 B").arg(blockSize)},
                       {QStringLiteral("总容量"), formatBytes(totalBytes)},
                       {QStringLiteral("返回长度"), QStringLiteral("%1 B").arg(cap.data.size())}});
                hexMeta_->setText(QStringLiteral("%1 bytes").arg(cap.data.size()));
                hexData_->setText(formatHex(cap.data));
                appendLogRow(spec.name, QStringLiteral("— / —"), QStringLiteral("GOOD"),
                             QStringLiteral("ok"), QStringLiteral("%1 ms").arg(cap.elapsedMs));
                emit logMessage(QStringLiteral("SCSI READ CAPACITY(10) 成功，块大小 %1 B")
                                    .arg(blockSize));
                return;
            }
        } else {
            blockSize = cachedBlockSize_;
        }

        if (currentKey_ == QStringLiteral("read") || currentKey_ == QStringLiteral("write")) {
            const quint64 bytes = static_cast<quint64>(blockSize) * blocks;
            if (bytes > static_cast<quint64>(kMaxTransferBytes)) {
                showError(QStringLiteral("ERROR · 传输过大"),
                          {{QStringLiteral("传输长度"), formatBytes(bytes)},
                           {QStringLiteral("上限"), formatBytes(kMaxTransferBytes)},
                           {QStringLiteral("块大小"), QStringLiteral("%1 B").arg(blockSize)},
                           {QStringLiteral("路径"), path}},
                          QStringLiteral("单次传输超过 4 MB 上限，请减少块数"),
                          QStringLiteral("ERROR"), QStringLiteral("danger"),
                          QStringLiteral("SCSI 传输长度超出上限"));
                return;
            }
            transferBytes = static_cast<int>(bytes);
            bytesEdit_->setText(formatBytes(bytes));
        }
    }

    ScsiRequest request;
    if (currentKey_ == QStringLiteral("inquiry"))
        request = inquiryRequest();
    else if (currentKey_ == QStringLiteral("ready"))
        request = readyRequest();
    else if (currentKey_ == QStringLiteral("request_sense"))
        request = senseRequest();
    else if (currentKey_ == QStringLiteral("capacity"))
        request = capacityRequest();
    else if (currentKey_ == QStringLiteral("sync_cache"))
        request = syncCacheRequest();
    else if (currentKey_ == QStringLiteral("verify"))
        request = lbaBlocksRequest(0x2F, lba, blocks, 0, 0);
    else
        request = readWriteRequest(isWrite, lba, blocks, transferBytes);

    const ScsiResult result = executeScsi(path, request);
    const QString lbaLog = usesLba
        ? QStringLiteral("%1 / %2").arg(lba).arg(blocks)
        : QStringLiteral("— / —");

    if (!result.ioOk) {
        statusPill_->setText(QStringLiteral("ERROR"));
        setStatusTone(statusPill_, StatusTone::Error);
        setKv({{QStringLiteral("命令"), spec.name},
               {QStringLiteral("路径"), path},
               {QStringLiteral("错误"), result.error},
               {QStringLiteral("耗时"), QStringLiteral("%1 ms").arg(result.elapsedMs)}});
        hexMeta_->setText(QStringLiteral("0 bytes"));
        hexData_->setText(result.error);
        appendLogRow(spec.name, lbaLog, QStringLiteral("ERROR"), QStringLiteral("danger"),
                     QStringLiteral("%1 ms").arg(result.elapsedMs));
        emit logMessage(QStringLiteral("SCSI %1 失败：%2").arg(spec.name, result.error));
        return;
    }

    if (!result.good()) {
        const QString key = result.senseKey() >= 0
            ? QString::number(result.senseKey(), 16).rightJustified(2, QLatin1Char('0')).toUpper()
            : QStringLiteral("--");
        statusPill_->setText(senseStatusText(result));
        setStatusTone(statusPill_, StatusTone::Warn);
        setKv({{QStringLiteral("SCSI 状态"),
                QStringLiteral("CHECK CONDITION (0x%1)")
                    .arg(QString::number(result.scsiStatus, 16).rightJustified(2, QLatin1Char('0')).toUpper())},
               {QStringLiteral("Sense Key"), QStringLiteral("0x%1").arg(key)},
               {QStringLiteral("ASC/ASCQ"),
                QStringLiteral("%1 / %2").arg(result.asc()).arg(result.ascq())},
               {QStringLiteral("耗时"), QStringLiteral("%1 ms").arg(result.elapsedMs)}});
        hexMeta_->setText(QStringLiteral("%1 bytes").arg(result.sense.size()));
        hexData_->setText(formatHex(result.sense));
        appendLogRow(spec.name, lbaLog, QStringLiteral("CHECK"), QStringLiteral("warn"),
                     QStringLiteral("%1 ms").arg(result.elapsedMs));
        emit logMessage(QStringLiteral("SCSI %1 返回 CHECK CONDITION（Sense Key=0x%2）")
                            .arg(spec.name, key));
        return;
    }

    statusPill_->setText(QStringLiteral("GOOD · %1 ms").arg(result.elapsedMs));
    setStatusTone(statusPill_, StatusTone::Ok);
    hexMeta_->setText(QStringLiteral("%1 bytes").arg(result.data.size()));

    if (currentKey_ == QStringLiteral("inquiry")) {
        const QString vendor = QString::fromLatin1(result.data.mid(8, 8)).trimmed();
        const QString product = QString::fromLatin1(result.data.mid(16, 16)).trimmed();
        const QString revision = QString::fromLatin1(result.data.mid(32, 4)).trimmed();
        setKv({{QStringLiteral("厂商"), vendor.isEmpty() ? QStringLiteral("--") : vendor},
               {QStringLiteral("型号"), product.isEmpty() ? QStringLiteral("--") : product},
               {QStringLiteral("固件版本"), revision.isEmpty() ? QStringLiteral("--") : revision},
               {QStringLiteral("返回长度"), QStringLiteral("%1 B").arg(result.data.size())}});
        hexData_->setText(formatHex(result.data));
        if (!vendor.isEmpty() || !product.isEmpty())
            title_->setText(QStringLiteral("本机 SCSI 存储设备 · %1 %2").arg(vendor, product).trimmed());
    } else if (currentKey_ == QStringLiteral("ready")) {
        setKv({{QStringLiteral("设备状态"), QStringLiteral("READY")},
               {QStringLiteral("Sense"), QStringLiteral("无")},
               {QStringLiteral("返回长度"), QStringLiteral("0 B")},
               {QStringLiteral("路径"), path}});
        hexData_->setText(QStringLiteral("无返回数据"));
    } else if (currentKey_ == QStringLiteral("capacity")) {
        if (result.data.size() >= 8) {
            const quint32 lastLba = readBe32(result.data.constData());
            const quint32 blockSize = readBe32(result.data.constData() + 4);
            cachedBlockSize_ = blockSize;
            cachedLastLba_ = lastLba;
            cachedCapacityPath_ = path;
            blockSizeValue_->setText(QStringLiteral("%1 B").arg(blockSize));
            const quint64 totalBytes =
                (static_cast<quint64>(lastLba) + 1ull) * static_cast<quint64>(blockSize);
            capacityValue_->setText(formatBytes(totalBytes));
            setKv({{QStringLiteral("最后 LBA"), QString::number(lastLba)},
                   {QStringLiteral("块大小"), QStringLiteral("%1 B").arg(blockSize)},
                   {QStringLiteral("总容量"), formatBytes(totalBytes)},
                   {QStringLiteral("返回长度"), QStringLiteral("%1 B").arg(result.data.size())}});
        }
        hexData_->setText(formatHex(result.data));
    } else if (currentKey_ == QStringLiteral("read")) {
        setKv({{QStringLiteral("起始 LBA"), QString::number(lba)},
               {QStringLiteral("块数"), QString::number(blocks)},
               {QStringLiteral("数据方向"), QStringLiteral("DATA IN")},
               {QStringLiteral("返回长度"), QStringLiteral("%1 B").arg(result.data.size())}});
        hexData_->setText(formatHex(result.data));
    } else if (currentKey_ == QStringLiteral("write")) {
        setKv({{QStringLiteral("起始 LBA"), QString::number(lba)},
               {QStringLiteral("块数"), QString::number(blocks)},
               {QStringLiteral("数据方向"), QStringLiteral("DATA OUT")},
               {QStringLiteral("写入模式"), QStringLiteral("0xA5 填充")}});
        hexData_->setText(QStringLiteral("WRITE(10) 完成：写入 %1 字节").arg(transferBytes));
    } else if (currentKey_ == QStringLiteral("request_sense")) {
        const bool valid = result.data.size() >= 14;
        const int senseKey = valid
            ? (static_cast<unsigned char>(result.data.at(2)) & 0x0F) : -1;
        const int asc = valid ? static_cast<unsigned char>(result.data.at(12)) : -1;
        const int ascq = valid ? static_cast<unsigned char>(result.data.at(13)) : -1;
        const QString keyText = senseKey >= 0
            ? QString::number(senseKey, 16).rightJustified(2, QLatin1Char('0')).toUpper()
            : QStringLiteral("--");
        setKv({{QStringLiteral("Sense Key"), QStringLiteral("0x%1").arg(keyText)},
               {QStringLiteral("ASC/ASCQ"),
                valid ? QStringLiteral("%1 / %2").arg(asc).arg(ascq) : QStringLiteral("--")},
               {QStringLiteral("返回长度"), QStringLiteral("%1 B").arg(result.data.size())},
               {QStringLiteral("Sense 数据"),
                valid ? formatHex(result.data.left(8)) : QStringLiteral("--")}});
        hexData_->setText(formatHex(result.data));
    } else if (currentKey_ == QStringLiteral("sync_cache")) {
        setKv({{QStringLiteral("缓存状态"), QStringLiteral("CACHE SYNCED")},
               {QStringLiteral("返回长度"), QStringLiteral("0 B")},
               {QStringLiteral("数据方向"), QStringLiteral("无数据")},
               {QStringLiteral("耗时"), QStringLiteral("%1 ms").arg(result.elapsedMs)}});
        hexData_->setText(QStringLiteral("无返回数据"));
    } else if (currentKey_ == QStringLiteral("verify")) {
        setKv({{QStringLiteral("起始 LBA"), QString::number(lba)},
               {QStringLiteral("块数"), QString::number(blocks)},
               {QStringLiteral("校验结果"), QStringLiteral("VERIFIED")},
               {QStringLiteral("返回长度"), QStringLiteral("0 B")}});
        hexData_->setText(QStringLiteral("无返回数据"));
    }

    appendLogRow(spec.name, lbaLog, QStringLiteral("GOOD"), QStringLiteral("ok"),
                 QStringLiteral("%1 ms").arg(result.elapsedMs));
    emit logMessage(QStringLiteral("SCSI %1 成功（%2）")
                        .arg(spec.name)
                        .arg(QStringLiteral("%1 ms").arg(result.elapsedMs)));
}

void ScsiStoragePanel::executeRawCdb(const QString& path)
{
    const CommandSpec& spec = commands_.value(QStringLiteral("raw"));
    auto fail = [this, &spec](const QString& statusText, const QString& reason,
                              const QVector<QPair<QString, QString>>& kv,
                              const QString& tone = QStringLiteral("danger")) {
        statusPill_->setText(statusText);
        setStatusTone(statusPill_, StatusTone::Error);
        setKv(kv);
        hexMeta_->setText(QStringLiteral("0 bytes"));
        hexData_->setText(reason);
        appendLogRow(spec.name, QStringLiteral("— / —"), QStringLiteral("ERROR"), tone,
                     QStringLiteral("—"));
        emit logMessage(QStringLiteral("SCSI 原始 CDB 失败：%1").arg(reason));
    };

    QString compact;
    const QString rawText = cdbLabel_->text().trimmed();
    for (QChar ch : rawText) {
        if (ch.isSpace() || ch == QLatin1Char(',') || ch == QLatin1Char('-')
            || ch == QLatin1Char(':')) {
            continue;
        }
        compact.append(ch);
    }
    if (compact.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive))
        compact = compact.mid(2);
    bool hexValid = !compact.isEmpty() && compact.size() % 2 == 0;
    for (QChar ch : compact) {
        if (!std::isxdigit(static_cast<unsigned char>(ch.toLatin1()))) {
            hexValid = false;
            break;
        }
    }
    if (!hexValid) {
        fail(QStringLiteral("ERROR · CDB 格式无效"),
             QStringLiteral("CDB 必须是由空格分隔的十六进制字节，例如 12 00 00 00 60 00"),
             {{QStringLiteral("输入"), rawText},
              {QStringLiteral("要求"), QStringLiteral("偶数个十六进制字符")},
              {QStringLiteral("示例"), QStringLiteral("12 00 00 00 60 00")},
              {QStringLiteral("路径"), path}});
        return;
    }
    const QByteArray cdb = QByteArray::fromHex(compact.toLatin1());
    if (cdb.size() != 6 && cdb.size() != 10 && cdb.size() != 12 && cdb.size() != 16) {
        fail(QStringLiteral("ERROR · CDB 长度无效"),
             QStringLiteral("当前仅支持 6 / 10 / 12 / 16 字节 CDB，当前为 %1 字节")
                 .arg(cdb.size()),
             {{QStringLiteral("输入"), rawText},
              {QStringLiteral("实际长度"), QString::number(cdb.size())},
              {QStringLiteral("支持长度"), QStringLiteral("6 / 10 / 12 / 16 字节")},
              {QStringLiteral("路径"), path}});
        return;
    }

    const int direction = directionCombo_->currentData().toInt();
    int transferBytes = 0;
    if (direction != 0) {
        QString bytesText = bytesEdit_->text().trimmed();
        bytesText.remove(QLatin1Char(' '));
        bool bytesOk = false;
        transferBytes = bytesText.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)
            ? bytesText.mid(2).toInt(&bytesOk, 16)
            : bytesText.toInt(&bytesOk, 10);
        if (!bytesOk || transferBytes < 0 || transferBytes > kMaxTransferBytes) {
            fail(QStringLiteral("ERROR · 传输长度无效"),
                 QStringLiteral("传输长度必须为 0~%1 字节的整数").arg(kMaxTransferBytes),
                 {{QStringLiteral("输入"), bytesEdit_->text()},
                  {QStringLiteral("上限"), QStringLiteral("4 MB")},
                  {QStringLiteral("CDB"), rawText},
                  {QStringLiteral("路径"), path}});
            return;
        }
    } else {
        bytesEdit_->setText(QStringLiteral("0"));
    }

    int timeoutSeconds = timeoutEdit_->text().trimmed().toInt();
    if (timeoutSeconds <= 0)
        timeoutSeconds = 30;
    timeoutSeconds = std::clamp(timeoutSeconds, 1, 300);

    const quint8 opcode = static_cast<quint8>(cdb.at(0));
    const bool mutating = direction == 2 || rawOpcodeMayMutate(opcode);
    if (mutating) {
        statusPill_->setText(QStringLiteral("BLOCKED · 禁止修改真实设备"));
        setStatusTone(statusPill_, StatusTone::Warn);
        setKv({{QStringLiteral("CDB"), rawText},
               {QStringLiteral("操作码"),
                QStringLiteral("0x%1").arg(QString::number(opcode, 16)
                                                .rightJustified(2, QLatin1Char('0')).toUpper())},
               {QStringLiteral("原因"), QStringLiteral("修改类原始 CDB 被安全策略强制禁止")},
               {QStringLiteral("限制"), QStringLiteral("仅允许 DATA IN / 无数据只读查询")}});
        hexMeta_->setText(QStringLiteral("0 bytes"));
        hexData_->setText(
            QStringLiteral("安全策略：禁止向真实设备发送 DATA OUT 或修改类操作码 CDB"));
        appendLogRow(spec.name, QStringLiteral("— / —"), QStringLiteral("BLOCKED"),
                     QStringLiteral("danger"), QStringLiteral("—"));
        emit logMessage(QStringLiteral("SCSI 原始 CDB 被安全策略拦截（CDB=%1）").arg(rawText));
        return;
    }

    ScsiRequest request;
    request.cdb = cdb;
    request.transferBytes = transferBytes;
    request.direction = direction;
    request.timeoutSeconds = timeoutSeconds;
    const ScsiResult result = executeScsi(path, request);
    const QString cdbLog = QStringLiteral("CDB %1B").arg(cdb.size());

    if (!result.ioOk) {
        statusPill_->setText(QStringLiteral("ERROR"));
        setStatusTone(statusPill_, StatusTone::Error);
        setKv({{QStringLiteral("命令"), spec.name},
               {QStringLiteral("路径"), path},
               {QStringLiteral("错误"), result.error},
               {QStringLiteral("耗时"), QStringLiteral("%1 ms").arg(result.elapsedMs)}});
        hexMeta_->setText(QStringLiteral("0 bytes"));
        hexData_->setText(result.error);
        appendLogRow(spec.name, cdbLog, QStringLiteral("ERROR"), QStringLiteral("danger"),
                     QStringLiteral("%1 ms").arg(result.elapsedMs));
        emit logMessage(QStringLiteral("SCSI 原始 CDB 失败：%1").arg(result.error));
        return;
    }
    if (!result.good()) {
        const QString sk = result.senseKey() >= 0
            ? QString::number(result.senseKey(), 16).rightJustified(2, QLatin1Char('0')).toUpper()
            : QStringLiteral("--");
        statusPill_->setText(senseStatusText(result));
        setStatusTone(statusPill_, StatusTone::Warn);
        setKv({{QStringLiteral("SCSI 状态"),
                QStringLiteral("CHECK CONDITION (0x%1)")
                    .arg(QString::number(result.scsiStatus, 16)
                             .rightJustified(2, QLatin1Char('0')).toUpper())},
               {QStringLiteral("Sense Key"), QStringLiteral("0x%1").arg(sk)},
               {QStringLiteral("ASC/ASCQ"),
                QStringLiteral("%1 / %2").arg(result.asc()).arg(result.ascq())},
               {QStringLiteral("耗时"), QStringLiteral("%1 ms").arg(result.elapsedMs)}});
        hexMeta_->setText(QStringLiteral("%1 bytes").arg(result.sense.size()));
        hexData_->setText(formatHex(result.sense));
        appendLogRow(spec.name, cdbLog, QStringLiteral("CHECK"), QStringLiteral("warn"),
                     QStringLiteral("%1 ms").arg(result.elapsedMs));
        emit logMessage(QStringLiteral("SCSI 原始 CDB 返回 CHECK CONDITION（Sense Key=0x%1）")
                            .arg(sk));
        return;
    }

    const QString directionText = direction == 0 ? QStringLiteral("无数据")
        : direction == 1 ? QStringLiteral("DATA IN") : QStringLiteral("DATA OUT");
    statusPill_->setText(QStringLiteral("GOOD · %1 ms").arg(result.elapsedMs));
    setStatusTone(statusPill_, StatusTone::Ok);
    setKv({{QStringLiteral("CDB 长度"), QStringLiteral("%1 B").arg(cdb.size())},
           {QStringLiteral("数据方向"), directionText},
           {QStringLiteral("传输长度"), formatBytes(static_cast<quint64>(transferBytes))},
           {QStringLiteral("返回长度"), QStringLiteral("%1 B").arg(result.data.size())}});
    hexMeta_->setText(QStringLiteral("%1 bytes").arg(result.data.size()));
    hexData_->setText(direction == 1 && !result.data.isEmpty()
                          ? formatHex(result.data)
                          : QStringLiteral("无返回数据"));
    appendLogRow(spec.name, cdbLog, QStringLiteral("GOOD"), QStringLiteral("ok"),
                 QStringLiteral("%1 ms").arg(result.elapsedMs));
    emit logMessage(QStringLiteral("SCSI 原始 CDB 成功（%1 ms）").arg(result.elapsedMs));
}

void ScsiStoragePanel::appendLogRow(const QString& command, const QString& lbaAndBlocks,
                                    const QString& status, const QString& tone,
                                    const QString& latency)
{
    if (recentTable_ == nullptr)
        return;

    auto makeItem = [](const QString& text) {
        auto* item = new QTableWidgetItem(text);
        item->setFont(QFont(QStringLiteral("Consolas"), 9));
        return item;
    };

    recentTable_->insertRow(0);
    recentTable_->setItem(0, 0, makeItem(QTime::currentTime().toString(QStringLiteral("HH:mm:ss"))));
    recentTable_->setItem(0, 1, makeItem(command));
    recentTable_->setItem(0, 2, makeItem(lbaAndBlocks));
    auto* statusItem = makeItem(status);
    const QColor statusColor = tone == QLatin1String("ok") ? QColor(QStringLiteral("#2e7d5b"))
        : tone == QLatin1String("warn") ? QColor(QStringLiteral("#a35f00"))
                                        : QColor(QStringLiteral("#b3261e"));
    statusItem->setForeground(statusColor);
    recentTable_->setItem(0, 3, statusItem);
    recentTable_->setItem(0, 4, makeItem(latency));

    while (recentTable_->rowCount() > 4)
        recentTable_->removeRow(recentTable_->rowCount() - 1);
}

} // namespace aegis::ui
