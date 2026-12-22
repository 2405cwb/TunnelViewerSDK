#pragma once

#include <QOpenGLWidget>
#include <QTimer>
#include <QCache>
#include <QPixmap>
#include <QSet>

class TunnelSectionItem;

// 容量按 MiB 计算；只限制纹理复用，不参与原图解码和高清门槛判断。
class hnViewerTextureBudget
{
public:
    int limitMiB(qint64 nDemandMiB, qint64 nPhysicalMiB, qint64 nFreeMiB, qint64 nUsedMiB, int nGpuMiB) const;
};

// 只在数据库主图有高清瓦片时接管本视口的 Qt 纹理缓存。
class hnTextureViewportWidget : public QOpenGLWidget
{
public:
    explicit hnTextureViewportWidget(QWidget* parent = nullptr);
    ~hnTextureViewportWidget() override;
    void updateTextureDemand(const QSet<TunnelSectionItem*>& items, const QRectF& visibleRect);
    void setTextureDemand(qint64 nImageBytes, qint64 nVisibleBytes = 0);
    bool drawScreenTile(QPainter* pPainter, const QRectF& target, const QPixmap& original);

protected:
    void initializeGL() override;

private:
    void refreshLimit();
    QTimer m_pressureTimer;
    qint64 m_nDemandMiB;
    qint64 m_nPendingMiB;
    int m_nGpuMiB;
    bool m_bScreenTiles;
    // 相同原图在不同缩放或亚像素位置必须重新投影，避免沿用旧帧。
    struct hnProjection
    {
        QRectF rect;
        QPixmap pixels;
        bool smooth;
    };
    QCache<qint64, hnProjection> m_projections;
};
