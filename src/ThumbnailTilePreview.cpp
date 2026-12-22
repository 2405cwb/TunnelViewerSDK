#include "ThumbnailTilePreview.h"
#include "AsyncImageLoader.h"
#include <algorithm>

ThumbnailTilePreview::ThumbnailTilePreview(const QSharedPointer<ThumbnailTileDatabase>& database,
    QObject* owner, const std::function<void()>& notify)
    : m_database(database), m_owner(owner), m_notify(notify), m_cache(AsyncImageLoader::instance()->previewCache()),
      m_region(), m_visibleRegion(), m_adjustments(), m_displayAdjustments(), m_demandKey(),
      m_cells(), m_seen(), m_cacheGeneration(m_cache->generation()), m_active(false), m_refine(false), m_retry()
{
    m_retry.setSingleShot(true);
    if (owner) connect(owner,&QObject::destroyed,this,&ThumbnailTilePreview::release);
    connect(&m_retry,&QTimer::timeout,this,&ThumbnailTilePreview::refresh);
}

ThumbnailTilePreview::~ThumbnailTilePreview()
{
    release();
}

bool ThumbnailTilePreview::isValid() const
{
    return !m_database.isNull() && m_database->isValid();
}

void ThumbnailTilePreview::updateRegion(const QRectF& region, double scale, const QRectF& visibleRegion)
{
    if (!isValid()) return;
    m_region = region.intersected(QRectF(QPointF(),m_database->totalSize()));
    if (m_region.isEmpty()) { release(); return; }
    m_active = true;
    m_visibleRegion = visibleRegion.isEmpty()
        ? (m_database->progressivePreview()?QRectF():m_region) : visibleRegion.intersected(m_region);
    m_adjustments = AsyncImageLoader::instance()->thumbnailAdjustmentsKey();
    const QPixmap cached=m_cache->overview(*m_database,m_adjustments);
    const QSize overview = cached.isNull() ? m_cache->overviewSize(*m_database) : cached.size();
    const double density = qMin(overview.width()/qreal(m_database->totalSize().width()),overview.height()/qreal(m_database->totalSize().height()));
    m_refine = scale > density * 0.9;
    int firstCol,lastCol,firstRow,lastRow;
    if(!m_database->geometry()->range(m_region,firstCol,lastCol,firstRow,lastRow)){release();return;}
    const QString demand = QStringLiteral("%1|%2|%3|%4|%5|").arg(firstCol).arg(lastCol).arg(firstRow).arg(lastRow).arg(m_refine) + m_adjustments;
    if (demand != m_demandKey) { m_seen.clear(); m_demandKey = demand; }
    m_cells.clear();
    if (m_refine)
    {
        for (int row=firstRow; row<=lastRow; ++row)
            for (int col=firstCol; col<=lastCol; ++col) m_cells.append(QPoint(col,row));
        const QPointF center = m_visibleRegion.isEmpty() ? m_region.center() : m_visibleRegion.center();
        std::sort(m_cells.begin(),m_cells.end(),[this,center](const QPoint& a,const QPoint& b)
        {
            const QRectF ra=m_database->tileRect(a.x(),a.y()), rb=m_database->tileRect(b.x(),b.y());
            const bool va=ra.intersects(m_visibleRegion), vb=rb.intersects(m_visibleRegion);
            if (va!=vb) return va;
            const QPointF da=ra.center()-center, db=rb.center()-center;
            return QPointF::dotProduct(da,da)<QPointF::dotProduct(db,db);
        });
    }
    refresh();
}

void ThumbnailTilePreview::refresh()
{
    if (!m_active || m_owner.isNull()) return;
    m_retry.stop();
    if (m_cacheGeneration!=m_cache->generation()) { m_cacheGeneration=m_cache->generation(); m_seen.clear(); }
    if (m_database->progressivePreview())
        m_cache->setVisibleRegion(this, m_database, m_visibleRegion, m_adjustments);
    m_seen.unite(m_cache->takeCompleted(this));
    QSet<QString> jobs;
    const QPixmap overview = m_cache->overview(*m_database,m_adjustments);
    if (!overview.isNull()) m_displayAdjustments=m_adjustments;
    else if(!m_database->progressivePreview())
    {
        const QString key=m_cache->requestOverview(m_database,m_adjustments,this,[this]() { if (m_active && !m_owner.isNull()) { refresh(); m_notify(); } },!m_visibleRegion.isEmpty());
        if (!key.isEmpty()) jobs.insert(key);
        else m_retry.start(2000);
    }
    // 概览完整出现后再细化；请求失败、移动、缩放均不会把已有底图清空。
    if (m_refine && (!overview.isNull() || m_database->progressivePreview()))
    {
        QList<QPoint> missing;
        for (const QPoint& cell:m_cells)
        {
            const QString key=m_cache->tileKey(*m_database,cell,m_adjustments);
            if (!m_cache->tile(*m_database,cell,m_adjustments,this).isNull()) m_seen.insert(key);
            else
            {
                // 屏幕内缺块必须补齐；本轮预读过的屏幕外块被淘汰后不循环重读。
                const bool visible = m_database->progressivePreview()
                    && m_database->tileRect(cell.x(),cell.y()).intersects(m_visibleRegion);
                if (visible || !m_seen.contains(key)) missing.append(cell);
            }
        }
        jobs.unite(m_cache->requestDetails(m_database,missing,m_visibleRegion,m_adjustments,this,[this]() { if (m_active && !m_owner.isNull()) { refresh(); m_notify(); } }));
        if (!missing.isEmpty() && jobs.isEmpty()) m_retry.start(2000);
    }
    m_cache->retain(this,jobs);
}

void ThumbnailTilePreview::release()
{
    m_active=false; m_retry.stop(); m_cells.clear(); m_seen.clear(); m_demandKey.clear();
    m_cache->releaseVisibleRegion(this);
    m_cache->retain(this,QSet<QString>());
    // 不删除共享概览或细节；返回时可以同步显示，而非重新排队发布缓存。
}

bool ThumbnailTilePreview::draw(QPainter* painter, const QRectF& sourceRect, const QRectF& targetRect,
    bool reverseX, bool reverseY) const
{
    if (!isValid() || !painter || sourceRect.isEmpty() || targetRect.isEmpty()) return false;
    QString adjustments=m_adjustments;
    QPixmap overview=m_cache->overview(*m_database,adjustments);
    if (overview.isNull() && !m_displayAdjustments.isEmpty())
    {
        adjustments=m_displayAdjustments;
        overview=m_cache->overview(*m_database,adjustments);
    }
    if (overview.isNull() && !m_database->progressivePreview()) return false;
    painter->save();
    painter->setClipRect(targetRect,Qt::IntersectClip);
    painter->translate(reverseX ? targetRect.right() : targetRect.left(),reverseY ? targetRect.bottom() : targetRect.top());
    painter->scale((reverseX ? -1 : 1)*targetRect.width()/sourceRect.width(),(reverseY ? -1 : 1)*targetRect.height()/sourceRect.height());
    painter->translate(-sourceRect.left(),-sourceRect.top());
    const QRectF full(QPointF(),m_database->totalSize());
    bool drawn = !overview.isNull();
    if(!overview.isNull())painter->drawPixmap(full,overview,overview.rect());
    if (m_refine)
    {
        const QRectF clipped=sourceRect.intersected(full);
        int firstCol,lastCol,firstRow,lastRow;
        if(!m_database->geometry()->range(clipped,firstCol,lastCol,firstRow,lastRow)){painter->restore();return false;}
        for(int row=firstRow;row<=lastRow;++row)
        {
            for(int col=firstCol;col<=lastCol;++col)
            {
                const QPixmap tile=m_cache->tile(*m_database,QPoint(col,row),adjustments,this);
                if (!tile.isNull())
                {
                    painter->drawPixmap(m_database->tileRect(col,row),tile,tile.rect());
                    drawn = true;
                }
            }
        }
    }
    painter->restore();
    return drawn;
}


bool ThumbnailTilePreview::hasVisiblePreview() const
{
    if(!isValid())return false;
    if(!m_cache->overview(*m_database,m_adjustments).isNull())return true;
    int left,right,top,bottom;
    const QRectF region=m_visibleRegion.isEmpty()?m_region:m_visibleRegion;
    if(!m_database->geometry()->range(region,left,right,top,bottom))return false;
    for(int row=top;row<=bottom;++row)for(int col=left;col<=right;++col)
        if(m_cache->tile(*m_database,QPoint(col,row),m_adjustments,this).isNull())return false;
    return true;
}
