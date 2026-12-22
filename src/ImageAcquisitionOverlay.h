#pragma once
#include <QPainter>
#include <QRectF>
class TunnelSectionItem;

// 内部栅格绘制器：先生成透明视口图层，再由视图显示；不访问数据库、不创建每块常驻图元。
class ImageAcquisitionOverlay
{
public:
    void draw(QPainter* painter, TunnelSectionItem* item, const QRectF& visibleSceneRect,
        const QRectF& viewportRect, bool cameras, bool tiles, bool labels = true) const;
    void drawLabels(QPainter* painter, TunnelSectionItem* item,
        const QRectF& viewportRect, qreal topMargin = 0) const;
private:
    void drawBadge(QPainter* painter, const QRectF& bounds, const QString& text,
        const QColor& color) const;
};
