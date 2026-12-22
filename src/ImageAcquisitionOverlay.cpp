#include "ImageAcquisitionOverlay.h"
#include "TunnelSectionItem.h"
#include <QLineF>
#include <QFontMetricsF>
#include <QtMath>

void ImageAcquisitionOverlay::drawBadge(QPainter* painter,const QRectF& bounds,
    const QString& text,const QColor& color) const
{
    painter->setPen(QPen(color,1.0));painter->setBrush(QColor(17,24,32,225));
    painter->drawRoundedRect(bounds,4,4);painter->setPen(color);
    painter->drawText(bounds.adjusted(8,0,-8,0),Qt::AlignVCenter|Qt::AlignLeft,text);
}
void ImageAcquisitionOverlay::draw(QPainter* painter,TunnelSectionItem* item,
    const QRectF& visibleSceneRect,const QRectF& viewportRect,bool cameras,bool tiles,bool labels) const
{
    if(!painter || !item || (!cameras && !tiles))return;
    AbstractTileSource* source=item->getSource();
    if(!source)return;

    if (source->sourceMode() != ImageSourceMode::TileDatabase) return;
    const auto geometry=source->deferGeometryLoading()?source->cachedGeometry():source->tileGeometry();
    if(geometry.isNull() || !geometry->isValid())return;
    const QSize size=source->totalSize();
    QRectF visible=item->sourceVisibleRect(item->mapFromScene(visibleSceneRect).boundingRect()).intersected(item->originalRect());
    if(source->isHMirrored())visible.moveLeft(size.width()-visible.right());
    if(source->isVMirrored())visible.moveTop(size.height()-visible.bottom());
    int firstCol,lastCol,firstRow,lastRow;
    if(!geometry->range(visible,firstCol,lastCol,firstRow,lastRow))return;
    const QTransform world=painter->worldTransform();
    const auto screenPoint=[item,world](qreal x,qreal y){return world.map(item->mapToScene(item->alignedLocal(QPointF(x,y))));};
    const QRectF clip=world.mapRect(item->sceneBoundingRect()).intersected(viewportRect);
    painter->save();painter->resetTransform();painter->setClipRect(clip,Qt::IntersectClip);
    QFont font=painter->font();font.setPixelSize(12);font.setWeight(QFont::DemiBold);painter->setFont(font);
    painter->setRenderHint(QPainter::Antialiasing,true);
    const QColor laneColor(255,203,87),tileColor(87,224,185),outline(8,16,24,205);
    if(tiles)
    {
        QVector<QLineF> grid;
        for(int col=firstCol;col<=lastCol+1;++col)
        {
            qreal x=geometry->columnStart(col);if(source->isHMirrored())x=size.width()-x;
            grid.append(QLineF(screenPoint(x,0),screenPoint(x,item->laneBoundary()-0.001)));
            grid.append(QLineF(screenPoint(x,item->laneBoundary()+0.001),screenPoint(x,size.height())));
        }
        for(int row=firstRow;row<=lastRow+1;++row)
        {
            qreal y=geometry->rowStart(row);if(source->isVMirrored())y=size.height()-y;
            grid.append(QLineF(screenPoint(0,y),screenPoint(size.width(),y)));
        }
        painter->setBrush(Qt::NoBrush);painter->setPen(QPen(outline,3,Qt::DashLine));painter->drawLines(grid);
        painter->setPen(QPen(tileColor,1.2,Qt::DashLine));painter->drawLines(grid);
        for(int row=firstRow;row<=lastRow;++row)for(int col=firstCol;col<=lastCol;++col)
        {
            QRectF cell=geometry->tileRect(col,row);
            if(source->isHMirrored())cell.moveLeft(size.width()-cell.right());
            if(source->isVMirrored())cell.moveTop(size.height()-cell.bottom());
            // 分界穿过一个切片时，标签归属它下部的实际显示半区。
            const QPointF top=screenPoint(cell.left(),cell.top()+0.001),bottom=screenPoint(cell.right(),cell.bottom()-0.001);
            const QRectF target=QRectF(top,bottom).normalized();
            if(target.width()<130 || target.height()<52)continue;
            const QString text=QStringLiteral(u"\u884c %1 \u00b7 \u5217 %2").arg(row).arg(col);
            const QRectF badge(target.left()+6,target.bottom()-26,QFontMetricsF(font).width(text)+16,20);
            if(clip.intersects(badge))drawBadge(painter,badge,text,tileColor);
        }
        // 蓝色实线标出每个数据库整图，绿色虚线仍表示内部切片。
        painter->setBrush(Qt::NoBrush);
        for(int band=0;band<2;++band)
        {
            const qreal top=band==0?0:item->laneBoundary();
            const qreal bottom=band==0?item->laneBoundary():size.height();
            const QRectF frameRect(QRectF(screenPoint(0,top+0.001),screenPoint(size.width(),bottom-0.001)).normalized());
            painter->setPen(QPen(outline,5)); painter->drawRect(frameRect);
            painter->setPen(QPen(QColor(90,180,255),2.4)); painter->drawRect(frameRect);
        }
    }
    const qreal y=item->laneBoundary();
    const QLineF boundary(world.map(item->mapToScene(QPointF(0,y))),world.map(item->mapToScene(QPointF(size.width(),y))));
    painter->setBrush(Qt::NoBrush);painter->setPen(QPen(outline,6));painter->drawLine(boundary);
    painter->setPen(QPen(laneColor,3));painter->drawLine(boundary);painter->restore();
    if(labels)drawLabels(painter,item,viewportRect);
}
void ImageAcquisitionOverlay::drawLabels(QPainter* painter,TunnelSectionItem* item,
    const QRectF& viewportRect,qreal topMargin) const
{
    if(!painter || !item || !item->getSource())return;
    const QTransform world=painter->worldTransform();
    painter->save();painter->resetTransform();painter->setClipRect(viewportRect,Qt::IntersectClip);
    QFont font=painter->font();font.setPixelSize(12);font.setWeight(QFont::DemiBold);painter->setFont(font);
    painter->setRenderHint(QPainter::Antialiasing,true);const QColor color(255,203,87);
    const qreal height=item->originalRect().height(),width=item->originalRect().width(),boundary=item->laneBoundary();
    for(int band=0;band<2;++band)
    {
        const qreal top=band==0?0:boundary,bottom=band==0?boundary:height;
        const QPointF a=item->mapToScene(item->alignedLocal(QPointF(0,top+0.001)));
        const QPointF b=item->mapToScene(item->alignedLocal(QPointF(width,bottom-0.001)));
        const QRectF screen=world.mapRect(QRectF(a,b).normalized());
        const qreal x=qMax(viewportRect.left(),screen.left())+8,y=qMax(screen.top()+6,viewportRect.top()+topMargin+6);
        const QString text=item->laneAt((top+bottom)/2)==0?QStringLiteral(u"\u8d85\u8f66\u9053"):QStringLiteral(u"\u884c\u8f66\u9053");
        const qreal labelWidth=QFontMetricsF(font).width(text)+16;
        if(qMin(screen.bottom(),viewportRect.bottom())-y>=26 && x+labelWidth<viewportRect.right())
            drawBadge(painter,QRectF(x,y,labelWidth,24),text,color);
    }
    const qreal screenY=world.map(item->mapToScene(QPointF(0,boundary))).y();
    const qreal x=qMax(viewportRect.left(),world.map(item->mapToScene(QPointF(0,boundary))).x())+8;
    if(screenY>=viewportRect.top()+topMargin+28 && screenY<=viewportRect.bottom() && x+104<viewportRect.right())
        drawBadge(painter,QRectF(x,screenY-28,104,24),QStringLiteral(u"\u8f66\u9053\u5206\u754c"),color);
    painter->restore();
}
