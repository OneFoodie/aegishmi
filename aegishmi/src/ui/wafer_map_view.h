#pragma once // 头文件保护

#include <QPointF>
#include <QSize>
#include <QTransform>
#include <QVector>
#include <QWidget>

namespace aegis::ui {

// =============================================================================
// WaferMapView —— 2D 晶圆图（自绘）
//
// 用途：半导体探针台/晶圆测试的可视化。用网格表示一颗颗 die：
//   未测（深灰）/ 通过（绿）/ 失败（红），当前点位加高亮边框。
// 不使用 3D：现场关心"测到哪、哪颗坏"，平面网格信息密度最高。
//
// 数据接口：resetWafer() 换片、markDie() 记录单点结果、setCurrentDie() 高亮。
// 点击格子发出 dieClicked(x, y)，供上层显示该点明细。
// =============================================================================
class WaferMapView : public QWidget {
    Q_OBJECT

public:
    enum class DieState : quint8 { Untested = 0, Pass = 1, Fail = 2 };

    explicit WaferMapView(QWidget* parent = nullptr);

    void setGridSize(int columns, int rows);
    void resetWafer(int waferNo = 0);
    void markDie(int x, int y, bool pass);
    void setCurrentDie(int x, int y);

    int columns() const { return columns_; }
    int rows() const { return rows_; }
    int waferNo() const { return waferNo_; }
    int testedCount() const { return passed_ + failed_; }
    int passedCount() const { return passed_; }
    int failedCount() const { return failed_; }
    int totalCount() const { return columns_ * rows_; }

    QSize sizeHint() const override;
    QSize minimumSizeHint() const override;

signals:
    void dieClicked(int x, int y);

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void contextMenuEvent(QContextMenuEvent* event) override;

private:
    QRect gridRect() const;
    QTransform viewTransform() const;
    bool exportCsv(const QString& path) const;

    int columns_ = 10;
    int rows_ = 10;
    int waferNo_ = 0;
    int currentX_ = -1;
    int currentY_ = -1;
    int passed_ = 0;
    int failed_ = 0;
    qreal zoom_ = 1.0;
    QPointF pan_;
    bool panning_ = false;
    QPoint lastMouse_;
    QVector<QVector<DieState>> cells_;
};

} // namespace aegis::ui
