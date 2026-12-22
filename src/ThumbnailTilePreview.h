#pragma once

#include "ThumbnailPreviewCache.h"
#include <QPointer>
#include <QTimer>
#include <functional>

// 保留完整概览作为底图；细节只引用共享缓存，不随视口移动清空图像。
class ThumbnailTilePreview : public QObject
{
public:
    ThumbnailTilePreview(const QSharedPointer<ThumbnailTileDatabase>& database, QObject* owner, const std::function<void()>& notify);
    ~ThumbnailTilePreview() override;
    bool isValid() const;
    bool hasVisiblePreview() const;
    void updateRegion(const QRectF& region, double scale, const QRectF& visibleRegion = QRectF());
    void release();
    bool draw(QPainter* painter, const QRectF& sourceRect, const QRectF& targetRect, bool reverseX = false, bool reverseY = false) const;
private:
    void refresh();
    QSharedPointer<ThumbnailTileDatabase> m_database;
    QPointer<QObject> m_owner;
    std::function<void()> m_notify;
    ThumbnailPreviewCache* m_cache;
    QRectF m_region;
    QRectF m_visibleRegion;
    QString m_adjustments;
    QString m_displayAdjustments;
    QString m_demandKey;
    QList<QPoint> m_cells;
    QSet<QString> m_seen;
    quint64 m_cacheGeneration;
    bool m_active;
    bool m_refine;
    QTimer m_retry;
};
