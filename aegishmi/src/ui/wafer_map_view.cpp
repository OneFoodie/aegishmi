#include "ui/wafer_map_view.h"

#include <QContextMenuEvent>
#include <QFile>
#include <QFileDialog>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QStringConverter>
#include <QTextStream>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace aegis::ui {
namespace {
const QColor kBackground(0x0d, 0x11, 0x16);
const QColor kCellUntested(0x1b, 0x22, 0x2c);
const QColor kCellPass(0x2f, 0x9e, 0x76);
const QColor kCellFail(0xb4, 0x43, 0x3f);
const QColor kCurrent(0x3d, 0xdc, 0x97);
const QColor kText(0xcf, 0xd8, 0xe3);
const QColor kMuted(0x88, 0x92, 0xa0);

constexpr int kMaxGridSize = 64;
constexpr qreal kMinZoom = 1.0;
constexpr qreal kMaxZoom = 5.0;
constexpr qreal kZoomStep = 1.15;
} // namespace

WaferMapView::WaferMapView(QWidget* parent)
    : QWidget(parent)
{
    setMinimumSize(280, 320);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setToolTip(QStringLiteral("晶圆图：滚轮缩放，中键拖动平移，右键导出 PNG/CSV"));
    resetWafer(0);
}

void WaferMapView::setGridSize(int columns, int rows)
{
    columns_ = std::clamp(columns, 1, kMaxGridSize);
    rows_ = std::clamp(rows, 1, kMaxGridSize);
    resetWafer(waferNo_);
}

void WaferMapView::resetWafer(int waferNo)
{
    waferNo_ = waferNo;
    passed_ = 0;
    failed_ = 0;
    currentX_ = -1;
    currentY_ = -1;
    cells_ = QVector<QVector<DieState>>(
        rows_, QVector<DieState>(columns_, DieState::Untested));
    update();
}

void WaferMapView::markDie(int x, int y, bool pass)
{
    if (x < 0 || y < 0 || x >= columns_ || y >= rows_)
        return;
    DieState& cell = cells_[y][x];
    if (cell == DieState::Untested) {
        if (pass)
            ++passed_;
        else
            ++failed_;
    }
    else if (cell == DieState::Pass && !pass) {
        --passed_;
        ++failed_;
    }
    else if (cell == DieState::Fail && pass) {
        --failed_;
        ++passed_;
    }
    cell = pass ? DieState::Pass : DieState::Fail;
    update();
}

void WaferMapView::setCurrentDie(int x, int y)
{
    if (x < 0 || y < 0 || x >= columns_ || y >= rows_) {
        currentX_ = -1;
        currentY_ = -1;
    }
    else {
        currentX_ = x;
        currentY_ = y;
    }
    update();
}

QSize WaferMapView::sizeHint() const
{
    return QSize(360, 400);
}

QSize WaferMapView::minimumSizeHint() const
{
    return QSize(280, 320);
}

QRect WaferMapView::gridRect() const
{
    // 顶部留 26px 标题，底部留 30px 图例；网格保持正方形并居中。
    const int top = 30;
    const int bottom = 34;
    const int side = std::min(width() - 24, height() - top - bottom);
    const int size = std::max(60, side);
    const int left = (width() - size) / 2;
    return QRect(left, top, size, size);
}

QTransform WaferMapView::viewTransform() const
{
    const QPointF center = gridRect().center();
    QTransform transform;
    transform.translate(center.x() + pan_.x(), center.y() + pan_.y());
    transform.scale(zoom_, zoom_);
    transform.translate(-center.x(), -center.y());
    return transform;
}

void WaferMapView::paintEvent(QPaintEvent*)
{
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.fillRect(rect(), kBackground);

    painter.setPen(kText);
    QFont titleFont = font();
    titleFont.setBold(true);
    titleFont.setPointSizeF(titleFont.pointSizeF() + 0.5);
    painter.setFont(titleFont);
    painter.drawText(QRect(12, 4, width() - 24, 22), Qt::AlignLeft | Qt::AlignVCenter,
                     QStringLiteral("晶圆图 · 第 %1 片").arg(waferNo_));

    const QRect grid = gridRect();
    const qreal cellW = static_cast<qreal>(grid.width()) / columns_;
    const qreal cellH = static_cast<qreal>(grid.height()) / rows_;
    const qreal gap = std::max<qreal>(1.0, std::min(cellW, cellH) * 0.08);

    QFont cellFont = font();
    cellFont.setPointSizeF(std::max(6.0, cellFont.pointSizeF() - 3.0));

    // 网格区域单独裁剪并应用缩放/平移，标题与图例保持固定。
    painter.save();
    painter.setClipRect(QRect(0, 26, width(), std::max(1, height() - 26 - 30)));
    painter.setTransform(viewTransform(), true);
    painter.setFont(cellFont);

    for (int y = 0; y < rows_; ++y) {
        for (int x = 0; x < columns_; ++x) {
            const QRectF cell(grid.left() + x * cellW + gap * 0.5,
                              grid.top() + y * cellH + gap * 0.5,
                              cellW - gap, cellH - gap);
            QColor color = kCellUntested;
            if (cells_[y][x] == DieState::Pass)
                color = kCellPass;
            else if (cells_[y][x] == DieState::Fail)
                color = kCellFail;

            QPainterPath path;
            path.addRoundedRect(cell, 2.0, 2.0);
            painter.fillPath(path, color);

            if (x == currentX_ && y == currentY_) {
                painter.setPen(QPen(kCurrent, 2.0 / std::max<qreal>(1.0, zoom_)));
                painter.setBrush(Qt::NoBrush);
                painter.drawPath(path);
            }
        }
    }
    painter.restore();

    // 图例与统计
    const QRect legend(12, grid.bottom() + 8, width() - 24, 20);
    const auto drawSwatch = [&painter, &legend](int offset, const QColor& color,
                                                const QString& text) {
        const QRectF box(legend.left() + offset, legend.top() + 4, 10, 10);
        painter.fillRect(box, color);
        painter.setPen(kMuted);
        painter.drawText(QRectF(box.right() + 4, legend.top(), 70, 18),
                         Qt::AlignLeft | Qt::AlignVCenter, text);
    };
    drawSwatch(0, kCellPass, QStringLiteral("通过"));
    drawSwatch(78, kCellFail, QStringLiteral("失败"));
    drawSwatch(156, kCellUntested, QStringLiteral("未测"));

    painter.setPen(kMuted);
    painter.drawText(legend, Qt::AlignRight | Qt::AlignVCenter,
                     QStringLiteral("已测 %1/%2")
                         .arg(testedCount())
                         .arg(totalCount()));
}

void WaferMapView::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::MiddleButton) {
        panning_ = true;
        lastMouse_ = event->pos();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }

    QPointF mapped = event->pos();
    if (zoom_ > kMinZoom + 0.001)
        mapped = viewTransform().inverted().map(mapped);

    const QRect grid = gridRect();
    if (!grid.contains(mapped.toPoint())) {
        QWidget::mousePressEvent(event);
        return;
    }
    const qreal cellW = static_cast<qreal>(grid.width()) / columns_;
    const qreal cellH = static_cast<qreal>(grid.height()) / rows_;
    const int x = static_cast<int>((mapped.x() - grid.left()) / cellW);
    const int y = static_cast<int>((mapped.y() - grid.top()) / cellH);
    if (x >= 0 && y >= 0 && x < columns_ && y < rows_)
        emit dieClicked(x, y);
}

void WaferMapView::mouseMoveEvent(QMouseEvent* event)
{
    if (!panning_) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    pan_ += event->pos() - lastMouse_;
    lastMouse_ = event->pos();
    update();
    event->accept();
}

void WaferMapView::mouseReleaseEvent(QMouseEvent* event)
{
    if (panning_ && event->button() == Qt::MiddleButton) {
        panning_ = false;
        unsetCursor();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void WaferMapView::wheelEvent(QWheelEvent* event)
{
    const qreal steps = event->angleDelta().y() / 120.0;
    if (qFuzzyCompare(steps, 0.0)) {
        event->ignore();
        return;
    }
    zoom_ = std::clamp(zoom_ * std::pow(kZoomStep, steps), kMinZoom, kMaxZoom);
    if (zoom_ <= kMinZoom + 0.001) {
        zoom_ = kMinZoom;
        pan_ = QPointF();
    }
    update();
    event->accept();
}

void WaferMapView::contextMenuEvent(QContextMenuEvent* event)
{
    QMenu menu(this);
    QAction* reset = menu.addAction(QStringLiteral("重置缩放"));
    QAction* png = menu.addAction(QStringLiteral("导出 PNG…"));
    QAction* csv = menu.addAction(QStringLiteral("导出数据 CSV…"));
    QAction* chosen = menu.exec(event->globalPos());
    if (chosen == nullptr)
        return;

    if (chosen == reset) {
        zoom_ = kMinZoom;
        pan_ = QPointF();
        update();
        return;
    }
    if (chosen == png) {
        const QString path = QFileDialog::getSaveFileName(
            this, QStringLiteral("导出晶圆图"),
            QStringLiteral("wafer_%1.png").arg(waferNo_), QStringLiteral("PNG 图片 (*.png)"));
        if (path.isEmpty())
            return;
        grab().save(path, "PNG");
        return;
    }
    if (chosen == csv) {
        const QString path = QFileDialog::getSaveFileName(
            this, QStringLiteral("导出晶圆数据"),
            QStringLiteral("wafer_%1.csv").arg(waferNo_), QStringLiteral("CSV 文件 (*.csv)"));
        if (!path.isEmpty())
            exportCsv(path);
    }
}

bool WaferMapView::exportCsv(const QString& path) const
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return false;
    QTextStream out(&file);
    out.setEncoding(QStringConverter::Utf8);
    out << "x,y,state\n";
    for (int y = 0; y < rows_; ++y) {
        for (int x = 0; x < columns_; ++x) {
            const DieState state = cells_[y][x];
            const char* text = state == DieState::Pass ? "PASS"
                               : state == DieState::Fail ? "FAIL"
                                                         : "UNTESTED";
            out << x << ',' << y << ',' << text << '\n';
        }
    }
    return true;
}

} // namespace aegis::ui
