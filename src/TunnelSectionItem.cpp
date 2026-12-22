#include <QSqlDatabase>
#include <QDebug>
#include <QSqlQuery>
#include "../include/RoadCameraBrightness.h"
#include <QVariant>
#include <QUuid>
#include "TunnelSectionItem.h"
#include "hnTextureViewportWidget.h"
#include "AsyncImageLoader.h"
#include <QGraphicsScene>
#include <QGraphicsView>
#include <QPainter>
#include <QStyleOptionGraphicsItem>
#include <QtMath>
#include <algorithm>

struct TileLoadCandidate
{
    TileKey key;
    bool visible;
    qreal distance;
    bool operator<(const TileLoadCandidate& other) const
    {
        if (visible != other.visible) return visible;
        if (distance != other.distance) return distance < other.distance;
        if (key.y != other.key.y) return key.y < other.key.y;
        return key.x < other.key.x;
    }
};

TunnelSectionItem::TunnelSectionItem(AbstractTileSource* source, QGraphicsItem* parent, bool bPriority)
    : QObject(), QGraphicsItem(parent), m_bPriority(bPriority), m_roadPreviewTicket(0), m_roadPreviewKey(), m_tilePreview(), m_source(source), m_id(0)
{
    // 通用图片源保留原请求协议，数据库优先队列仅由宿主显式启用。
    if (!m_bPriority)
    {
        QSize size = m_source->totalSize();
        m_width = size.width();
        m_height = size.height();
        m_geometry=m_source->tileGeometry();
        m_tileSize=qMax(m_source->tileSize(),m_geometry->maximumSpan());
        if (m_source->usesTiledThumbnails())
            m_tilePreview.reset(new ThumbnailTilePreview(m_source->thumbnailTileDatabase(), this, [this]() { update(); }));

        if (m_tileSize <= 0) {
            m_tileSize = qMax(1, qMax((int)m_width, (int)m_height));
        }

        // 开启设备坐标缓存，对静态图元有一定性能提升
     //   setCacheMode(DeviceCoordinateCache);


        m_isThumbLoading = false;
        m_shouldKeepThumbnail = false;
        setFlag(QGraphicsItem::ItemUsesExtendedStyleOption, true);
        connect(AsyncImageLoader::instance(), &AsyncImageLoader::sigImageAdjustmentsChanged,
            this, [this]() { unloadAll(); m_thumbnail=QPixmap(); m_isThumbLoading=false; update(); });

        connect(AsyncImageLoader::instance(), &AsyncImageLoader::sigThumbnailLoaded,
            this, [this](const QString& path, QPixmap pix) {
            // 核对：是当前这个数据源的缩略图吗？整图源和数据库源都会走这个 key。
            if (path == m_source->thumbnailCacheKey()) {
                m_isThumbLoading = false;
                if (!m_shouldKeepThumbnail) return; // 如果还没加载完就移出屏幕了，直接丢弃

                m_thumbnail = pix;
                update(); // 刷新界面，画上缩略图
            }
        });

        //   监听高清切片加载信号
        connect(AsyncImageLoader::instance(), &AsyncImageLoader::sigImageLoaded,
            this, [this](const QString& path, QPixmap pix) {

            //
            if (m_pendingPaths.contains(path)) {

                // B. 取出对应的物理坐标 (同时从账本中删除，防止内存堆积)
                TileKey key = m_pendingPaths.take(path);

                if (!pix.isNull()) {
                    // 防爆显存锁
                    if (m_loadedTiles.size() > MAX_LOADED_TILES) {
                        return;
                    }
                    m_loadedTiles.insert(key, pix);
                    update(); // 刷新界面
                    emit sigTilesUpdated();
                }
            }
        });

        return;
    }
    connect(AsyncImageLoader::instance(), &AsyncImageLoader::sigBrightnessChanged,
        this, [this](int) { unloadAll(); update(); });
    const QSize size = m_source->totalSize();
    m_width = size.width();
    m_height = size.height();
    if (!m_source->deferGeometryLoading()) ensureGeometry();
    else setProperty("hnRoadLoadTrace", true);

    // 否则 Qt 5.8 exposedRect 默认是整张大图，屏幕外缓存瓦片也进入绘制分支。
    setFlag(QGraphicsItem::ItemUsesExtendedStyleOption, true);
    m_retryClock.start();
    m_refillTimer.setSingleShot(true);
    m_refillTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_refillTimer, &QTimer::timeout, this, &TunnelSectionItem::refillMissingTiles);
    // 切换到预览档会清理高清切片，整图缩略图的重试须独立计时。
    m_thumbnailRetryTimer.setSingleShot(true);
    m_thumbnailRetryTimer.setTimerType(Qt::PreciseTimer);
    connect(&m_thumbnailRetryTimer, &QTimer::timeout, this, &TunnelSectionItem::ensureThumbnailRequested);
    connect(AsyncImageLoader::instance(), &AsyncImageLoader::sigThumbnailReady,
        this, &TunnelSectionItem::onThumbnailReady);
    connect(AsyncImageLoader::instance(), &AsyncImageLoader::sigImageReady,
        this, &TunnelSectionItem::onImageReady);
}

// 仅可见图片或明确的定位/导出操作触发读取，不在创建全工程图层时打开图片库。
bool TunnelSectionItem::ensureGeometry() const
{
    if(m_source->deferGeometryLoading())
    {
        TunnelSectionItem* self=const_cast<TunnelSectionItem*>(this);
        TileGeometryLoader* loader=AsyncImageLoader::instance()->geometryLoader();
        if(geometryReady() && m_geometryVersionClock.isValid() && m_geometryVersionClock.elapsed()>=1000)
        {
            m_geometryVersionClock.restart();
            if(loader->sourceStamp(m_source->getDbPath())!=m_geometryStamp)
            {
                self->unloadAll();self->releaseThumbnail();m_tilePreview.clear();m_geometry.clear();
                m_source->resetPreparedGeometry();m_geometryRetryAt=0;
            }
        }
        if(geometryReady())return true;
        if(m_retryClock.elapsed()<m_geometryRetryAt)return false;
        if(!m_geometryLoading){m_geometryLoading=true;++m_geometryTicket;}
        if(!loader->request(m_source->getDbPath(),m_source->totalSize(),m_source->cachedTileSize(),self,
            std::bind(&TunnelSectionItem::onGeometryReady,self,m_geometryTicket,std::placeholders::_1),m_geometryPriority))
        {
            m_geometryLoading=false;m_geometryRetryAt=m_retryClock.elapsed()+200;
            if(!self->m_refillTimer.isActive())self->m_refillTimer.start(200);
        }
        return geometryReady();
    }
    if (!m_geometry.isNull()) return m_geometry->isValid();
    m_geometry = m_source->tileGeometry();
    if (!m_geometry->isValid())
    {
        if (m_browseTrace) m_browseTrace->record(QStringLiteral(u"\u7f51\u683c\u8bfb\u53d6\u5931\u8d25"), -1, m_geometry->error());
        return false;
    }
    m_tileSize = qMax(m_source->tileSize(), m_geometry->maximumSpan());
    if (m_source->usesTiledThumbnails())
    {
        TunnelSectionItem* self = const_cast<TunnelSectionItem*>(this);
        m_tilePreview.reset(new ThumbnailTilePreview(m_source->thumbnailTileDatabase(), self, [self]() { self->update(); }));
    }
    return true;
}

bool TunnelSectionItem::requestGeometry(int priority) const
{
    m_geometryPriority=priority;
    if (priority == 0) const_cast<TunnelSectionItem*>(this)->traceVisibility(true);
    return ensureGeometry();
}
void TunnelSectionItem::onGeometryReady(quint64 ticket,const TileGeometryLoader::Result& result)
{
    if(ticket!=m_geometryTicket)return;
    m_geometryLoading=false;
    if (m_browseTrace) m_browseTrace->record(QStringLiteral(u"\u6d4f\u89c8\u6536\u5230\u7f51\u683c\u7ed3\u679c"), -1, result.error);
    TileGeometryLoader* loader=AsyncImageLoader::instance()->geometryLoader();
    if(!result.error.isEmpty() || !result.geometry || !result.geometry->isValid()
        || loader->sourceStamp(m_source->getDbPath())!=result.stamp)
    {
        m_geometryError=result.error.isEmpty()?QStringLiteral(u"\u56fe\u7247\u5e93\u53d1\u751f\u53d8\u5316\u6216\u65e0\u6cd5\u8bfb\u53d6\uff0c\u8bf7\u7a0d\u540e\u91cd\u8bd5\u3002"):result.error;
        m_geometryRetryAt=m_retryClock.elapsed()+2000;
        if (m_browseTrace) m_browseTrace->record(QStringLiteral(u"\u5f02\u6b65\u7f51\u683c\u5931\u8d25"), -1, m_geometryError);
        if(!m_refillTimer.isActive())m_refillTimer.start(2000);
        update();return;
    }
    m_geometryError.clear();m_geometryRetryAt=0;m_geometry=result.geometry;m_geometryStamp=result.stamp;
    m_geometryVersionClock.start();
    m_source->acceptPreparedGeometry(result.geometry,result.thumbnails,result.tileSize);
    m_tileSize=qMax(result.tileSize,result.geometry->maximumSpan());
    if(result.thumbnails && result.thumbnails->isValid())
        m_tilePreview.reset(new ThumbnailTilePreview(result.thumbnails,this,std::bind(&TunnelSectionItem::notifyPreviewReady,this)));
    update();emit sigGeometryReady();
}
void TunnelSectionItem::traceVisibility(bool visible)
{
    if (!m_source->deferGeometryLoading()) return;
    if (!visible)
    {
        if (m_browseTrace) m_browseTrace->record(QStringLiteral(u"\u79bb\u5f00\u5f53\u524d\u56fe\u7247"), -1,
            QStringLiteral(u"\u66fe\u753b\u51fa\u7f29\u7565\u56fe=%1 \u66fe\u753b\u51fa\u5b8c\u6574\u89c6\u53e3\u7f29\u7565\u56fe=%2").arg(m_traceFirstPreview).arg(m_traceFullPreview));
        m_browseTrace.clear();
        return;
    }
    if (m_browseTrace) return;
    m_browseTrace = RoadLoadTrace::begin(m_source->getDbPath(), QStringLiteral(u"\u6d4f\u89c8\u53ef\u89c1"),
        QStringLiteral(u"\u7f51\u683c\u5df2\u5c31\u7eea=%1 \u6574\u56fe\u7f29\u7565\u5df2\u7f13\u5b58=%2 \u9ad8\u6e05\u7f13\u5b58\u5757\u6570=%3")
        .arg(geometryReady()).arg(!m_thumbnail.isNull()).arg(m_loadedTiles.size()));
    m_traceFirstPreview = false;
    m_traceFullPreview = false;
    m_traceFirstHighTile = false;
}
void TunnelSectionItem::notifyPreviewReady()
{
    update();emit sigPreviewReady();
}
bool TunnelSectionItem::hasPreview() const
{
    // 公路只有完整底图就绪后才开放高清请求，避免半幅细节被误判为首显完成。
    if(m_source->deferGeometryLoading())return !m_thumbnail.isNull();
    return !m_thumbnail.isNull() || (!m_tilePreview.isNull() && m_tilePreview->hasVisiblePreview()) || m_thumbnailRetryAt>0;
}
void TunnelSectionItem::suspendHighResolutionRequests()
{
    if(geometryReady())m_refillTimer.stop();
    m_targetTiles.clear();m_neededKeys.clear();m_visibleKeys.clear();m_pendingPaths.clear();
    AsyncImageLoader::instance()->retainImageRequests(this,QSet<QString>());
}

TunnelSectionItem::~TunnelSectionItem()
{
    if (m_bPriority)
    {
        hnRoadBrowseCache::instance()->cancel(this);
        AsyncImageLoader::instance()->geometryLoader()->cancel(this);
    }
    m_tilePreview.clear();

    m_refillTimer.stop();
    AsyncImageLoader::instance()->cancelRequests(this);
    delete m_source;
}

QRectF TunnelSectionItem::boundingRect() const
{
    QRectF rect=originalRect();
    if (hasLaneAlignment())
    {
        const qreal left=m_laneAlignment->map(pos().x())-pos().x();
        const qreal right=m_laneAlignment->map(pos().x()+m_width)-pos().x();
        rect=rect.united(QRectF(left,0,right-left,m_height));
    }
    return rect;
}

void TunnelSectionItem::paintOriginal(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget)
{
    // 数据库连续浏览使用按视口调度的加载策略。
    if (!m_bPriority) return standardPaintOriginal(painter, option, widget);
    // 非主图绘制没有该视口，保留原始绘制路径。
    hnTextureViewportWidget* pViewport = dynamic_cast<hnTextureViewportWidget*>(widget);
    traceVisibility(true);
    // 公路整图预览独立于高清网格，网格未完成时也可以先画完整底图。
    if (m_source->deferGeometryLoading()) ensureThumbnailRequested();
    const bool ready = ensureGeometry();
    if (!ready && (m_thumbnail.isNull() || hasLaneAlignment()))
    {
        painter->fillRect(option->exposedRect, QColor(50,50,50));
        QFont font=painter->font();font.setPointSizeF(12.0/qMax(0.001,qAbs(painter->worldTransform().m11())));
        painter->save();painter->setFont(font);
        painter->drawText(option->exposedRect, Qt::AlignCenter, m_geometryError.isEmpty()
            ? QStringLiteral(u"\u6b63\u5728\u52a0\u8f7d\u56fe\u7247...") : QStringLiteral(u"\u56fe\u7247\u8bfb\u53d6\u5931\u8d25\uff0c\u6b63\u5728\u91cd\u8bd5..."));
        painter->restore();
        return;
    }
    QRectF exposedRect = option->exposedRect.intersected(originalRect());
    if (exposedRect.isEmpty()) return;
    const bool hMirrored = m_source->isHMirrored();
    const bool vMirrored = m_source->isVMirrored();
    painter->save();
    painter->translate(hMirrored ? m_width : 0, vMirrored ? m_height : 0);
    painter->scale(hMirrored ? -1.0 : 1.0, vMirrored ? -1.0 : 1.0);
    if (hMirrored) exposedRect.moveLeft(m_width - exposedRect.right());
    if (vMirrored) exposedRect.moveTop(m_height - exposedRect.bottom());
    if (!m_source->deferGeometryLoading() && m_tilePreview.isNull() && m_thumbnail.isNull())
        m_thumbnail = AsyncImageLoader::instance()->cachedDatabaseThumbnail(m_source->getThumbnailImage());
    bool previewDrawn = false;
    if (!m_tilePreview.isNull())
    {
        // 细节瓦片始终覆盖完整底图，缓存淘汰和异步加载不会露出黑块。
        if (!m_thumbnail.isNull())
        {
            const qreal sx=m_thumbnail.width()/m_width,sy=m_thumbnail.height()/m_height;
            painter->drawPixmap(exposedRect,m_thumbnail,QRectF(exposedRect.x()*sx,exposedRect.y()*sy,exposedRect.width()*sx,exposedRect.height()*sy));
            previewDrawn=true;
        }
        else painter->fillRect(exposedRect, QColor(50, 50, 50));
        if (!m_source->deferGeometryLoading() || !m_thumbnail.isNull())
            previewDrawn = m_tilePreview->draw(painter, exposedRect, exposedRect) || previewDrawn;
    }
    else
    {
    if (!m_thumbnail.isNull())
    {
        const qreal sx = m_thumbnail.width() / m_width;
        const qreal sy = m_thumbnail.height() / m_height;
        const QRectF sourceRect(exposedRect.x() * sx, exposedRect.y() * sy,
            exposedRect.width() * sx, exposedRect.height() * sy);
        painter->drawPixmap(exposedRect, m_thumbnail, sourceRect);
        previewDrawn = true;
    }
    else
    {
        painter->fillRect(exposedRect, QColor(50, 50, 50));
        ensureThumbnailRequested();
    }
    }
    if (m_browseTrace && previewDrawn)
    {
        if (!m_traceFirstPreview)
        {
            m_traceFirstPreview = true;
            m_browseTrace->record(QStringLiteral(u"\u9996\u5757\u7f29\u7565\u56fe\u753b\u51fa"), m_browseTrace->nanoseconds());
        }
        if (!m_traceFullPreview && (!m_thumbnail.isNull() || (!m_tilePreview.isNull() && m_tilePreview->hasVisiblePreview())))
        {
            m_traceFullPreview = true;
            m_browseTrace->record(QStringLiteral(u"\u5f53\u524d\u89c6\u53e3\u7f29\u7565\u56fe\u5b8c\u6574\u753b\u51fa"), m_browseTrace->nanoseconds());
        }
    }
    for (auto it = m_loadedTiles.constBegin(); it != m_loadedTiles.constEnd(); ++it)
    {
        const QPixmap& pix = it.value();
        if (pix.isNull()) continue;
        const QRectF tileRect=m_geometry->tileRect(m_geometry->columnAt(it.key().x),m_geometry->rowAt(it.key().y));
        if (exposedRect.intersects(tileRect))
        {
            // 只有显存或系统预算不足时才复用物理像素投影，原始瓦片始终保留。
            if (!pViewport || !pViewport->drawScreenTile(painter, tileRect, pix))
            {
                painter->drawPixmap(tileRect, pix, pix.rect());
            }
            if (m_browseTrace && !m_traceFirstHighTile)
            {
                m_traceFirstHighTile = true;
                m_browseTrace->record(QStringLiteral(u"\u9996\u5757\u9ad8\u6e05\u56fe\u753b\u51fa"), m_browseTrace->nanoseconds());
            }
        }
    }
    paintCameraBrightness(painter, exposedRect);
    painter->restore();
}

void TunnelSectionItem::readCameraBands()
{
    if (m_cameraRowsRead || !m_source->deferGeometryLoading())
        return;

    // 起止像素行均包含在内；同一个相机编号可以出现在不同车道。
    const QString connection = QUuid::createUuid().toString();
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(m_source->getDbPath());
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (db.open())
        {
            m_cameraRowsRead = true;
            m_cameraBands = RoadCameraBrightness::readBands(db, QSize(m_width, m_height));
        }
    }
    QSqlDatabase::removeDatabase(connection);
}

QStringList TunnelSectionItem::cameraBrightnessKeys()
{
    readCameraBands();
    QStringList keys;
    for (const auto& band : m_cameraBands)
        keys.append(band.first);
    return keys;
}

void TunnelSectionItem::paintCameraBrightness(QPainter* painter, const QRectF& exposedRect)
{
    if (!scene() || !m_source->deferGeometryLoading())
        return;
    const QVariantMap levels = scene()->property("roadCameraBrightness").toMap();
    if (levels.isEmpty())
        return;
    readCameraBands();

    // 沿用影像的绘图变换，使亮度范围跟随镜像和车道对齐。
    for (const auto& band : m_cameraBands)
    {
        const int value = qBound(-100, levels.value(band.first).toInt(), 100);
        const QRectF rect = exposedRect.intersected(band.second);
        if (value == 0 || rect.isEmpty())
            continue;
        painter->fillRect(rect, RoadCameraBrightness::overlayColor(value));
    }
}

void TunnelSectionItem::setLoadingContext(const QRectF& visibleSceneRect,
    const QPointF& movement, qint64 memoryBytes)
{
    traceVisibility(sceneBoundingRect().intersects(visibleSceneRect));
    m_visibleSceneRect = visibleSceneRect;
    m_movement = movement;
    m_memoryBytes = qMax<qint64>(0, memoryBytes);
}

int TunnelSectionItem::visibleTileCount(const QRectF& sceneRect)
{
    int startCol, endCol, startRow, endRow;
    if (!calcVisibleRange(sceneRect, startCol, endCol, startRow, endRow)) return 0;
    return (endCol - startCol + 1) * (endRow - startRow + 1);
}

qint64 TunnelSectionItem::residentBytes() const
{
    qint64 bytes = 0;
    for (const QPixmap& pix : m_loadedTiles)
        bytes += qint64(pix.width()) * pix.height() * qMax(1, pix.depth() / 8);
    return bytes;
}

// 高清始终解码原始分辨率；缩小显示交给绘制阶段，禁止按视图比例二次降采样。
void TunnelSectionItem::updateVisibleTiles(const QRectF& sceneRect,
    double displayScale, double thresholdScale)
{
    // 数据库连续浏览使用按视口调度的加载策略。
    if (!m_bPriority) return standardUpdateVisibleTiles(sceneRect, displayScale, thresholdScale);
    if (m_decodeDivisor != 1)
    {
        unloadAll();
        m_decodeDivisor = 1;
    }
    int startCol, endCol, startRow, endRow;
    if (displayScale < thresholdScale
        || !calcVisibleRange(sceneRect, startCol, endCol, startRow, endRow))
    {
        unloadAll();
        return;
    }
    m_visibleKeys.clear();
    QRectF localVisible = sourceVisibleRect(mapFromScene(m_visibleSceneRect.isEmpty()
        ? sceneRect : m_visibleSceneRect).boundingRect()).intersected(boundingRect());
    QPointF center = originalLocal(mapFromScene(m_visibleSceneRect.isEmpty() ? sceneRect.center() : m_visibleSceneRect.center()));
    if (m_source->isHMirrored()) { localVisible.moveLeft(m_width-localVisible.right()); center.setX(m_width-center.x()); }
    if (m_source->isVMirrored()) { localVisible.moveTop(m_height-localVisible.bottom()); center.setY(m_height-center.y()); }
    // 半块方向偏置只影响邻近加载顺序，不改变图片坐标或里程。
    const qreal length = qSqrt(m_movement.x() * m_movement.x() + m_movement.y() * m_movement.y());
    if (length > 0.0) center += m_movement * (m_tileSize * 0.5 / length);
    QList<TileLoadCandidate> candidates;
    for (int row = startRow; row <= endRow; ++row)
    {
        for (int col = startCol; col <= endCol; ++col)
        {
            TileLoadCandidate candidate;
            candidate.key = TileKey(m_geometry->columnStart(col),m_geometry->rowStart(row));
            const QRectF tileRect=m_geometry->tileRect(col,row);
            candidate.visible = !localVisible.isEmpty() && tileRect.intersects(localVisible);
            const QPointF delta = tileRect.center() - center;
            candidate.distance = delta.x() * delta.x() + delta.y() * delta.y();
            if (candidate.visible) m_visibleKeys.insert(candidate.key);
            candidates.append(candidate);
        }
    }
    std::sort(candidates.begin(), candidates.end());
    const qint64 tileBytes = qint64((m_tileSize+m_decodeDivisor-1)/m_decodeDivisor) * ((m_tileSize+m_decodeDivisor-1)/m_decodeDivisor) * 4;
    const int budgetCount = int(qMin<qint64>(MAX_LOADED_TILES, m_memoryBytes / tileBytes));
    // 原版单图元上限 200 不扩大；预算优先保证可见切片，限制额外预加载。
    m_residentLimit = qMin(MAX_LOADED_TILES, qMax(m_visibleKeys.size(), budgetCount));
    m_targetTiles.clear();
    m_neededKeys.clear();
    QSet<QString> wantedPaths;
    for (const TileLoadCandidate& candidate : candidates)
    {
        if (m_targetTiles.size() >= m_residentLimit) break;
        m_targetTiles.append(candidate.key);
        m_neededKeys.insert(candidate.key);
        wantedPaths.insert(tilePath(candidate.key));
    }
    auto pending = m_pendingPaths.begin();
    while (pending != m_pendingPaths.end())
    {
        if (!wantedPaths.contains(pending.key())) pending = m_pendingPaths.erase(pending);
        else ++pending;
    }
    auto failed = m_failedUntil.begin();
    while (failed != m_failedUntil.end())
    {
        if (!wantedPaths.contains(failed.key())) failed = m_failedUntil.erase(failed);
        else ++failed;
    }
    AsyncImageLoader::instance()->retainImageRequests(this, wantedPaths);
    processGarbageCollection(startCol, endCol, startRow, endRow);
    requestMissingTiles(true);
}

// 使用实际可见区域重新求切片范围，不能以任意预取切片的存在代表整屏高清。
bool TunnelSectionItem::isOriginalRegionReady(const QRectF& sceneRect)
{
    if (m_decodeDivisor != 1) return false;
    int startCol, endCol, startRow, endRow;
    if (!calcVisibleRange(sceneRect, startCol, endCol, startRow, endRow)) return false;
    for (int row = startRow; row <= endRow; row++)
    {
        for (int col = startCol; col <= endCol; col++)
        {
            TileKey key(m_geometry->columnStart(col), m_geometry->rowStart(row));
            if (!m_loadedTiles.contains(key) || m_loadedTiles.value(key).isNull()) return false;
        }
    }
    return true;
}

bool TunnelSectionItem::calcVisibleRange(const QRectF& sceneRect,
    int& startCol, int& endCol, int& startRow, int& endRow)
{
    if (!ensureGeometry()) return false;
    QRectF local = sourceVisibleRect(mapFromScene(sceneRect).boundingRect());
    if (m_source->isHMirrored()) local.moveLeft(m_width-local.right());
    if (m_source->isVMirrored()) local.moveTop(m_height-local.bottom());
    const QRectF intersect = local.intersected(boundingRect());
    if (intersect.isEmpty() || m_width <= 0 || m_height <= 0) return false;
    return m_geometry->range(intersect,startCol,endCol,startRow,endRow);
}

QString TunnelSectionItem::tilePath(const TileKey& key) const
{
    return QStringLiteral("%1|%2|%3|lod=%4").arg(m_source->getDbPath())
        .arg(m_geometry->columnAt(key.x)).arg(m_geometry->rowAt(key.y)).arg(m_decodeDivisor)+m_geometry->cacheSuffix();
}

void TunnelSectionItem::requestMissingTiles(bool reprioritize)
{
    bool retryNeeded = false;
    for (const TileKey& key : m_targetTiles)
    {
        if (m_loadedTiles.contains(key)) continue;
        const QString path = tilePath(key);
        if (m_failedUntil.value(path, 0) > m_retryClock.elapsed())
        {
            retryNeeded = true;
            continue;
        }
        if (m_pendingPaths.contains(path) && !reprioritize) continue;
        if (!m_pendingPaths.contains(path))
        {
            if (m_pendingPaths.size() >= MAX_CONCURRENT_REQUESTS) continue;
            m_pendingPaths.insert(path, key);
        }
        // 已排队项也更新优先级，反向移动时不沿用上一帧的优先级。
        AsyncImageLoader::instance()->requestImage(path, this, m_visibleKeys.contains(key) ? 0 : 20);
    }
    if (retryNeeded && !m_refillTimer.isActive()) m_refillTimer.start(2000);
}

void TunnelSectionItem::refillMissingTiles()
{
    if (m_source->deferGeometryLoading())
    {
        if (m_shouldKeepThumbnail) ensureThumbnailRequested();
        if (!ensureGeometry()) return;
    }
    requestMissingTiles(false);
}

void TunnelSectionItem::onImageReady(QObject* consumer, const QString& path, QPixmap pix)
{
    if (consumer != this || !m_pendingPaths.contains(path)) return;
    const TileKey key = m_pendingPaths.take(path);
    if (!m_neededKeys.contains(key)) return;
    if (!pix.isNull())
    {
        m_failedUntil.remove(path);
        m_loadedTiles.insert(key, pix);
        update();
        emit sigTilesUpdated();
    }
    else
    {
        m_failedUntil.insert(path, m_retryClock.elapsed() + 2000);
    }
    // 限流窗口随完成事件自动补齐，静止时超过 50 张也不会停在第一批。
    m_refillTimer.start(0);
}

void TunnelSectionItem::processGarbageCollection(int startCol, int endCol, int startRow, int endRow)
{
    // 数据库连续浏览使用按视口调度的加载策略。
    if (!m_bPriority) return standardProcessGarbageCollection(startCol, endCol, startRow, endRow);
    int oldAllowance = qMax(0, m_residentLimit - m_neededKeys.size());
    bool changed = false;
    auto it = m_loadedTiles.begin();
    while (it != m_loadedTiles.end())
    {
        if (m_neededKeys.contains(it.key()))
        {
            ++it;
            continue;
        }
        const int col = m_geometry->columnAt(it.key().x);
        const int row = m_geometry->rowAt(it.key().y);
        const bool nearby = col >= startCol - GC_KEEP_MARGIN && col <= endCol + GC_KEEP_MARGIN
            && row >= startRow - GC_KEEP_MARGIN && row <= endRow + GC_KEEP_MARGIN;
        if (nearby && oldAllowance > 0)
        {
            --oldAllowance;
            ++it;
        }
        else
        {
            it = m_loadedTiles.erase(it);
            changed = true;
        }
    }
    if (changed)
    {
        update();
        emit sigTilesUpdated();
    }
}

void TunnelSectionItem::requestRoadPreview(int priority)
{
    // 命中内存时同步取共享像素；未命中时只提交后台请求，绘制函数不读数据库。
    if (!m_source->deferGeometryLoading()) return;
    m_shouldKeepThumbnail=true;
    int brightness=AsyncImageLoader::instance()->brightness();
    QString key=hnRoadBrowseCache::instance()->sourceStamp(m_source->getDbPath())+QString::number(brightness);
    QPixmap cached=hnRoadBrowseCache::instance()->preview(m_source->getDbPath(),m_source->totalSize(),brightness);
    if (!cached.isNull())
    {
        m_thumbnail=cached;m_thumbnailBrightness=brightness;m_thumbnailRetryAt=0;m_isThumbLoading=false;m_roadPreviewKey=key;
        return;
    }
    if (m_retryClock.elapsed()<m_thumbnailRetryAt && key==m_roadPreviewKey) return;
    if (key!=m_roadPreviewKey)
    {
        hnRoadBrowseCache::instance()->cancel(this);m_roadPreviewTicket++;m_isThumbLoading=false;m_roadPreviewKey=key;
    }
    quint64 ticket=m_roadPreviewTicket;
    m_isThumbLoading=true;
    hnRoadBrowseCache::instance()->request(m_source->getDbPath(),m_source->totalSize(),brightness,this,
        [this,ticket,brightness](const QPixmap& pix)
        {
            if(ticket!=m_roadPreviewTicket || !m_shouldKeepThumbnail)return;
            m_isThumbLoading=false;
            if(pix.isNull())
            {
                m_thumbnailRetryAt=m_retryClock.elapsed()+2000;
                if(!m_refillTimer.isActive())m_refillTimer.start(2000);
                return;
            }
            m_thumbnail=pix;m_thumbnailBrightness=brightness;m_thumbnailRetryAt=0;
            notifyPreviewReady();
        },priority);
}

void TunnelSectionItem::ensureThumbnailRequested()
{
    // 数据库连续浏览使用按视口调度的加载策略。
    if (!m_bPriority) return standardEnsureThumbnailRequested();
    if(m_source->deferGeometryLoading())
    {
        requestRoadPreview(sceneBoundingRect().intersects(m_visibleSceneRect)?0:10);
        return;
    }
    if (!ensureGeometry()) return;
    if (!m_tilePreview.isNull()) return;

    m_shouldKeepThumbnail = true;
    const int brightness = AsyncImageLoader::instance()->brightness();
    if (m_thumbnailBrightness != brightness)
    {
        AsyncImageLoader::instance()->retainDatabaseThumbnails(this, QSet<QString>());
        m_thumbnail = QPixmap();
        m_isThumbLoading = false;
        m_thumbnailRetryAt = 0;
        m_thumbnailBrightness = brightness;
    }
    if (!m_thumbnail.isNull() || m_isThumbLoading) return;
    const qint64 retryDelay = m_thumbnailRetryAt - m_retryClock.elapsed();
    if (retryDelay > 0)
    {
        if (!m_thumbnailRetryTimer.isActive()) m_thumbnailRetryTimer.start(int(retryDelay));
        return;
    }
    m_isThumbLoading = true;
    AsyncImageLoader::instance()->requestDatabaseThumbnail(m_source->getThumbnailImage(), QSize(2048, 2048),
        this, sceneBoundingRect().intersects(m_visibleSceneRect) ? 0 : 20);
}

void TunnelSectionItem::onThumbnailReady(QObject* consumer, const QString& path, QPixmap pix)
{
    if (consumer != this || path != m_source->getThumbnailImage()) return;
    m_isThumbLoading = false;
    if (!m_shouldKeepThumbnail) return;
    if (pix.isNull())
    {
        m_thumbnailRetryAt = m_retryClock.elapsed() + 2000;
        m_thumbnailRetryTimer.start(2000);
    }
    else
    {
        m_thumbnailRetryAt = 0;
        m_thumbnailRetryTimer.stop();
        m_thumbnail = pix;
        notifyPreviewReady();
    }
}

void TunnelSectionItem::releaseThumbnail()
{
    // 数据库连续浏览使用按视口调度的加载策略。
    if (!m_bPriority) return standardReleaseThumbnail();
    traceVisibility(false);
    if(m_source->deferGeometryLoading())
    {
        hnRoadBrowseCache::instance()->cancel(this);m_roadPreviewTicket++;
    }
    if(m_source->deferGeometryLoading() && m_geometryLoading)
    {
        AsyncImageLoader::instance()->geometryLoader()->cancel(this);
        m_geometryLoading=false;++m_geometryTicket;
    }
    if (!m_tilePreview.isNull()) m_tilePreview->release();

    m_thumbnailRetryTimer.stop();
    m_shouldKeepThumbnail = false;
    m_isThumbLoading = false;
    m_thumbnail = QPixmap();
    AsyncImageLoader::instance()->retainDatabaseThumbnails(this, QSet<QString>());
}

void TunnelSectionItem::unloadAll()
{
    // 数据库连续浏览使用按视口调度的加载策略。
    if (!m_bPriority) return standardUnloadAll();
    m_refillTimer.stop();
    m_targetTiles.clear();
    m_neededKeys.clear();
    m_visibleKeys.clear();
    m_failedUntil.clear();
    m_pendingPaths.clear();
    AsyncImageLoader::instance()->retainImageRequests(this, QSet<QString>());
    if (!m_loadedTiles.isEmpty())
    {
        m_loadedTiles.clear();
        update();
        emit sigTilesUpdated();
    }
}

QString TunnelSectionItem::getImageName() const
{
    return m_source->oriImageName();
}

void TunnelSectionItem::updateThumbnailRegion(const QRectF& sceneRect, double scale, const QRectF& visibleSceneRect)
{
    // 数据库连续浏览使用按视口调度的加载策略。
    if (!m_bPriority) return standardUpdateThumbnailRegion(sceneRect, scale, visibleSceneRect);
    if (m_source->deferGeometryLoading())
    {
        ensureThumbnailRequested();
        // 完整底图尚未就绪时，不派发大量细节块与首显争抢资源。
        if(m_thumbnail.isNull())return;
    }
    if (!ensureGeometry() || m_tilePreview.isNull()) return;
    QRectF localRect = sourceVisibleRect(mapFromScene(sceneRect).boundingRect());
    if (m_source->isHMirrored()) localRect.moveLeft(m_width - localRect.right());
    if (m_source->isVMirrored()) localRect.moveTop(m_height - localRect.bottom());
    QRectF localVisible;
    if (!visibleSceneRect.isEmpty())
    {
        localVisible=sourceVisibleRect(mapFromScene(visibleSceneRect).boundingRect());
        if (m_source->isHMirrored()) localVisible.moveLeft(m_width-localVisible.right());
        if (m_source->isVMirrored()) localVisible.moveTop(m_height-localVisible.bottom());
    }
    m_tilePreview->updateRegion(localRect,scale,localVisible);
}


QRectF TunnelSectionItem::originalRect() const
{
    return QRectF(0,0,m_width,m_height);
}
qreal TunnelSectionItem::laneBoundary() const
{
    // 数据库setting.y优先；旧库保留兼容分界。
    if (!ensureGeometry()) return qQNaN();
    const qreal boundary=m_geometry->laneSeparator();
    return m_source->isVMirrored() ? m_height-boundary : boundary;
}
int TunnelSectionItem::laneAt(qreal y) const
{
    const qreal boundary=laneBoundary();
    if(!qIsFinite(boundary))return -1;
    const bool upper=y<boundary;
    return m_source->isVMirrored() ? (upper ? 1 : 0) : (upper ? 0 : 1);
}
void TunnelSectionItem::setLaneAlignment(const QSharedPointer<LaneAlignment>& model)
{
    prepareGeometryChange();m_laneAlignment=model;update();
}
QPointF TunnelSectionItem::alignedLocal(const QPointF& point) const
{
    if(hasLaneAlignment() && !ensureGeometry())return QPointF(qQNaN(),qQNaN());
    if (!hasLaneAlignment() || laneAt(point.y())==m_laneAlignment->referenceLane) return point;
    return QPointF(m_laneAlignment->map(pos().x()+point.x())-pos().x(),point.y());
}
QPointF TunnelSectionItem::originalLocal(const QPointF& point) const
{
    if(hasLaneAlignment() && !ensureGeometry())return QPointF(qQNaN(),qQNaN());
    if (!hasLaneAlignment() || laneAt(point.y())==m_laneAlignment->referenceLane) return point;
    return QPointF(m_laneAlignment->map(pos().x()+point.x(),true)-pos().x(),point.y());
}
QRectF TunnelSectionItem::sourceVisibleRect(const QRectF& display) const
{
    if (!hasLaneAlignment()) return display.intersected(originalRect());
    if(!ensureGeometry())return QRectF();
    QRectF result;
    for (int band=0;band<2;++band)
    {
        const qreal top=band==0 ? 0 : laneBoundary(),bottom=band==0 ? laneBoundary() : m_height;
        QRectF part=display.intersected(QRectF(boundingRect().left(),top,boundingRect().width(),bottom-top));
        if (part.isEmpty()) continue;
        const QPointF left=originalLocal(QPointF(part.left(),part.center().y()));
        const QPointF right=originalLocal(QPointF(part.right(),part.center().y()));
        part=QRectF(left.x(),part.top(),right.x()-left.x(),part.height()).intersected(originalRect());
        if (!part.isEmpty()) result=result.isEmpty() ? part : result.united(part);
    }
    return result;
}
QVector<LaneDrawingPiece> TunnelSectionItem::drawingPieces(const QRectF& display) const
{
    QVector<LaneDrawingPiece> result;
    if(!ensureGeometry())return result;
    for (int band=0;band<2;++band)
    {
        const qreal top=band==0 ? 0 : laneBoundary(),bottom=band==0 ? laneBoundary() : m_height;
        const QRectF visible=sourceVisibleRect(display.intersected(QRectF(boundingRect().left(),top,boundingRect().width(),bottom-top)))
            .intersected(QRectF(0,top,m_width,bottom-top));
        if (visible.isEmpty()) continue;
        const bool moving=hasLaneAlignment() && laneAt(visible.center().y())!=m_laneAlignment->referenceLane;
        QVector<qreal> cuts;
        if (moving) cuts=m_laneAlignment->cuts(pos().x()+visible.left(),pos().x()+visible.right());
        else {cuts.append(pos().x()+visible.left());cuts.append(pos().x()+visible.right());}
        for (int i=1;i<cuts.size();++i)
        {
            const qreal left=cuts[i-1]-pos().x(),right=cuts[i]-pos().x();
            const qreal destLeft=moving ? m_laneAlignment->map(cuts[i-1])-pos().x() : left;
            const qreal destRight=moving ? m_laneAlignment->map(cuts[i])-pos().x() : right;
            LaneDrawingPiece piece;piece.source=QRectF(left,visible.top(),right-left,visible.height());
            piece.target=QRectF(destLeft,visible.top(),destRight-destLeft,visible.height());
            piece.transform=QTransform((destRight-destLeft)/(right-left),0,0,1,destLeft-left*(destRight-destLeft)/(right-left),0);
            result.append(piece);
        }
    }
    return result;
}
void TunnelSectionItem::paint(QPainter* painter,const QStyleOptionGraphicsItem* option,QWidget* widget)
{
    if (!ensureGeometry() || !hasLaneAlignment()) {paintOriginal(painter,option,widget);return;}
    const QVector<LaneDrawingPiece> pieces=drawingPieces(option->exposedRect);
    for (const LaneDrawingPiece& piece : pieces)
    {
        painter->save();painter->setClipRect(piece.target,Qt::IntersectClip);
        painter->setWorldTransform(piece.transform,true);
        QStyleOptionGraphicsItem sourceOption(*option);sourceOption.exposedRect=piece.source;
        paintOriginal(painter,&sourceOption,widget);painter->restore();
    }
}
void TunnelSectionItem::renderAlignedRegion(QPainter* painter,const QRectF& sceneRect,bool thumbnail) const
{
    if (!ensureGeometry()) return;
    const QString connection=QUuid::createUuid().toString();
    {
    QSqlDatabase db;
    if(!thumbnail){db=QSqlDatabase::addDatabase("QSQLITE",connection);db.setDatabaseName(m_source->getDbPath());db.setConnectOptions("QSQLITE_OPEN_READONLY");if(!db.open()){db=QSqlDatabase();QSqlDatabase::removeDatabase(connection);return;}}
    QSqlQuery query(db);
    if(!thumbnail)query.prepare("SELECT data FROM tiles WHERE col=? AND row=?");
    painter->save();painter->translate(pos());
    const QVector<LaneDrawingPiece> pieces=drawingPieces(sceneRect.translated(-pos()));
    for (const LaneDrawingPiece& piece : pieces)
    {
        painter->save();painter->setClipRect(piece.target,Qt::IntersectClip);painter->setWorldTransform(piece.transform,true);
        if (thumbnail) m_source->drawThumbnailRegion(painter,piece.source,piece.source);
        else
        {
            QRectF read=piece.source;
            if (m_source->isHMirrored()) read.moveLeft(m_width-read.right());
            if (m_source->isVMirrored()) read.moveTop(m_height-read.bottom());
            int firstCol,lastCol,firstRow,lastRow;
            if(!m_geometry->range(read,firstCol,lastCol,firstRow,lastRow)){painter->restore();continue;}
            for (int row=firstRow;row<=lastRow;++row) for (int col=firstCol;col<=lastCol;++col)
            {
                query.bindValue(0,col);query.bindValue(1,row);
                if(!query.exec() || !query.next())continue;
                QImage image=QImage::fromData(query.value(0).toByteArray());
                if (image.isNull()) continue;
                QRectF rect=m_geometry->tileRect(col,row);
                if (m_source->isHMirrored()) rect.moveLeft(m_width-rect.right());
                if (m_source->isVMirrored()) rect.moveTop(m_height-rect.bottom());
                painter->drawImage(rect,image.mirrored(m_source->isHMirrored(),m_source->isVMirrored()));
            }
        }
        painter->restore();
    }
    painter->restore();
    if(db.isValid())db.close();
    }
    if(!thumbnail)QSqlDatabase::removeDatabase(connection);
}

void TunnelSectionItem::cancelGeometryRequest()
{
    AsyncImageLoader::instance()->geometryLoader()->cancel(this);
    m_geometryLoading=false;++m_geometryTicket;
}

void TunnelSectionItem::standardPaintOriginal(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget)
{
    // 离屏导出、普通单图与 ImagePack 保持原路径。
    hnTextureViewportWidget* pViewport = dynamic_cast<hnTextureViewportWidget*>(widget);
    if (pViewport && (!m_source || m_source->sourceMode() != ImageSourceMode::TileDatabase))
    {
        pViewport = nullptr;
    }

	//  核心性能引擎：获取当前在屏幕上“真正暴露（可见）”的物理区域
	QRectF exposedRect = option->exposedRect;
	const bool hMirrored = m_source && m_source->isHMirrored();
	const bool vMirrored = m_source && m_source->isVMirrored();
	if (hMirrored || vMirrored) {
		painter->save();
		painter->translate(hMirrored ? m_width : 0, vMirrored ? m_height : 0);
		painter->scale(hMirrored ? -1.0 : 1.0, vMirrored ? -1.0 : 1.0);
        if (hMirrored) exposedRect.moveLeft(m_width - exposedRect.right());
        if (vMirrored) exposedRect.moveTop(m_height - exposedRect.bottom());
	}

	if (m_tilePreview.isNull() && m_thumbnail.isNull()) {
		m_thumbnail = AsyncImageLoader::instance()->getSyncThumbnail(m_source->thumbnailCacheKey());
	}

    if (!m_tilePreview.isNull())
    {
        painter->fillRect(exposedRect, QColor(50, 50, 50));
        m_tilePreview->draw(painter, exposedRect, exposedRect);
    }
    else
    {
	// 1. 底层：绘制缩略图 
	if (!m_thumbnail.isNull()) {
		painter->drawPixmap(originalRect(), m_thumbnail, m_thumbnail.rect());
	}
	else {
		// 如果没图，画个灰底占位 (只填充可见区域，极其省性能)
		painter->fillRect(exposedRect, QColor(50, 50, 50)); 
        ensureThumbnailRequested();
	}

    }
	// 2. 表层：绘制高清切片
	if (!m_loadedTiles.isEmpty()) {
        // 按镜像后的局部坐标裁掉视口外的预取块，避免提交无效纹理。
        if (pViewport && painter->worldTransform().isInvertible())
        {
            exposedRect = exposedRect.intersected(painter->worldTransform().inverted().mapRect(QRectF(widget->rect())));
        }
		QHashIterator<TileKey, QPixmap> i(m_loadedTiles);
		while (i.hasNext()) {
			i.next();
			const TileKey& key = i.key();

			// 计算当前这张切片所在的物理位置和大小
			QRectF tileRect=m_geometry->tileRect(m_geometry->columnAt(key.x),m_geometry->rowAt(key.y));

		 
			if (exposedRect.intersects(tileRect)) {

				if (i.value().isNull() || i.value().width() == 0) {
					// 跳过损坏的空图元
					continue;
				}
				// 1. 获取当前这块切片在内存中的真实像素尺寸
				qreal tileW=m_source->sourceMode()==ImageSourceMode::TileDatabase?tileRect.width():i.value().width();
				qreal tileH=m_source->sourceMode()==ImageSourceMode::TileDatabase?tileRect.height():i.value().height();

				// 2. 在物理世界中划定一个绝对精准的“着陆区”
				QRectF targetRect(key.x, key.y, tileW, tileH);

				// 内存紧张时复用屏幕投影；其他情况仍绘制完整源矩形。
                if (!pViewport || !pViewport->drawScreenTile(painter, targetRect, i.value()))
                {
                    painter->drawPixmap(targetRect, i.value(), i.value().rect());
                }
			}
		}
	}

	if (hMirrored || vMirrored) {
		painter->restore();
	}

	 
	#if 0
	// 只有在 Debug 模式下才编译这部分代码
	painter->save();

	QPen debugPen(Qt::gray, 2); debugPen.setCosmetic(true);
	painter->setPen(debugPen);
	painter->setBrush(Qt::NoBrush);

	// 绘制高清切片网格
	auto it = m_loadedTiles.constBegin();
	while (it != m_loadedTiles.constEnd()) {
		const TileKey& key = it.key();

		// 画切片格子
		painter->drawRect(key.x, key.y, m_tileSize, m_tileSize);

		if (painter->transform().m11() > 0.1) {
			painter->setPen(Qt::yellow);
			painter->drawText(key.x + 10, key.y + 30, QString("%1,%2").arg(key.x).arg(key.y));
			painter->setPen(debugPen);
		}
		++it;
	}

	if (m_loadedTiles.isEmpty()) {
		QPen overPen(Qt::cyan, 4); overPen.setCosmetic(true);
		painter->setPen(overPen);
		painter->drawRect(originalRect());
		painter->drawText(originalRect().center(), "Thumbnail Mode");
	}

	painter->save();
	painter->setPen(QPen(Qt::red, 5));
	painter->setBrush(Qt::NoBrush);
	painter->drawRect(m_debugVisibleRect);

	painter->restore();
	#endif 
}

void TunnelSectionItem::standardUpdateVisibleTiles(const QRectF& sceneRect, double currentScale, double thresholdMultiplier)
{ 
    // 解码尺寸按设备像素计算，避免高 DPI 屏幕提前降级。
    qreal displayScale = currentScale*(hasLaneAlignment() ? m_laneAlignment->maxScale() : 1.0);
    if (scene())
        for (QGraphicsView* view : scene()->views())
            displayScale = qMax(displayScale, currentScale * view->viewport()->devicePixelRatioF());
    const int divisor = m_source->sourceMode() == ImageSourceMode::TileDatabase
        ? (displayScale <= 0.25 ? 4 : displayScale <= 0.5 ? 2 : 1) : 1;
    if (divisor != m_decodeDivisor) { unloadAll(); m_decodeDivisor = divisor; }
	int startCol, endCol, startRow, endRow;

	// 如果完全不可见 (Item 跑出屏幕外了)
	if (!calcVisibleRange(sceneRect, startCol, endCol, startRow, endRow)) {
		unloadAll(); // 卸载高清图
		releaseThumbnail();
		return;
	}

	double baseThreshold = 0.15;

	double finalThreshold = baseThreshold *thresholdMultiplier;

    // 判断：缩放不够大，就降级
    if (currentScale < finalThreshold) {
        unloadAll(); // 卸载所有高清切片
		//ensureThumbnailRequested();
        update();    // 刷新显示缩略图
        return;
    } 
    // =============================================================
    // 3. 计算本帧需要的切片 Key
    // =============================================================
    QSet<TileKey> neededKeys;
    for (int r = startRow; r <= endRow; ++r) {
        for (int c = startCol; c <= endCol; ++c) {
            neededKeys.insert({ m_geometry->columnStart(c),m_geometry->rowStart(r) });
        }
    }

    // =============================================================
    // 4. GC 清理 (先腾地方)
    // =============================================================
    processGarbageCollection(startCol, endCol, startRow, endRow);

	requestMissingTiles(startCol, endCol, startRow, endRow, neededKeys); 

    update();
}

void TunnelSectionItem::standardProcessGarbageCollection(int startCol, int endCol, int startRow, int endRow)
{
    QSet<TileKey> keepKeys;

    // 1. 直接算出带有 Margin 的扩张边界
    int keepStartCol = qMax(0, startCol - GC_KEEP_MARGIN);
    int keepEndCol=qMin(m_geometry->columns()-1,endCol+GC_KEEP_MARGIN);
    int keepStartRow = qMax(0, startRow - GC_KEEP_MARGIN);
    int keepEndRow=qMin(m_geometry->rows()-1,endRow+GC_KEEP_MARGIN);

    // 2. 只需要一次极其干净的二维循环，没有任何重复计算！
    for (int r = keepStartRow; r <= keepEndRow; ++r) {
        for (int c = keepStartCol; c <= keepEndCol; ++c) {
            TileKey key = { m_geometry->columnStart(c),m_geometry->rowStart(r) };

            // 越界检查
            if (key.x < m_width && key.y < m_height) {
                keepKeys.insert(key);
            }
        }
    }
    bool isChanged = false;
    // 3. 执行删除：不在 keepKeys 里的旧切片，统统杀掉
    auto it = m_loadedTiles.begin();
    while (it != m_loadedTiles.end()) {
        if (!keepKeys.contains(it.key())) {
            it = m_loadedTiles.erase(it);
            isChanged = true;
        }
        else {
            ++it;
        }
    }
    if (isChanged) {
        emit sigTilesUpdated();
    }
}

void TunnelSectionItem::standardEnsureThumbnailRequested()
{
    if (!m_tilePreview.isNull()) return;

	m_shouldKeepThumbnail = true;
	if (!m_thumbnail.isNull() || m_isThumbLoading) return;

	m_isThumbLoading = true;
	// 发起异步请求，Loader 会自己判断这是数据库还是普通图片。
	AsyncImageLoader::instance()->requestThumbnail(m_source->thumbnailCacheKey(), QSize(2048, 2048));
}

void TunnelSectionItem::standardReleaseThumbnail()
{
    if (!m_tilePreview.isNull()) m_tilePreview->release();

    m_shouldKeepThumbnail = false;
    if (!m_thumbnail.isNull()) {
        m_thumbnail = QPixmap(); // 💥 释放图元内部的显存占用
    }
}

void TunnelSectionItem::standardUnloadAll()
{
	bool isChanged = false;
    if (!m_loadedTiles.isEmpty()) {
        m_loadedTiles.clear(); // 释放所有 QPixmap 占用的显存
		isChanged = true;
    }
    if (!m_pendingPaths.isEmpty()) {
        m_pendingPaths.clear();
    }
	//releaseThumbnail();
	if (isChanged) {
		emit sigTilesUpdated();
	}
}

void TunnelSectionItem::standardUpdateThumbnailRegion(const QRectF& sceneRect, double scale, const QRectF& visibleSceneRect)
{
    if (m_tilePreview.isNull()) return;
    QRectF localRect = sourceVisibleRect(mapFromScene(sceneRect).boundingRect());
    if (m_source->isHMirrored()) localRect.moveLeft(m_width - localRect.right());
    if (m_source->isVMirrored()) localRect.moveTop(m_height - localRect.bottom());
    QRectF localVisible;
    if (!visibleSceneRect.isEmpty())
    {
        localVisible=sourceVisibleRect(mapFromScene(visibleSceneRect).boundingRect());
        if (m_source->isHMirrored()) localVisible.moveLeft(m_width-localVisible.right());
        if (m_source->isVMirrored()) localVisible.moveTop(m_height-localVisible.bottom());
    }
    m_tilePreview->updateRegion(localRect,scale,localVisible);
}

void TunnelSectionItem::requestMissingTiles(int startCol, int endCol, int startRow, int endRow, QSet<TileKey>& neededKeys)
{
	Q_UNUSED(neededKeys);

    if (m_loadedTiles.size() >= MAX_LOADED_TILES || m_pendingPaths.size() >= MAX_CONCURRENT_REQUESTS)
    {
        return;
    }

    int maxLoadCount = MAX_LOADED_TILES;
    int currentLoadCount = 0;

    for (int r = startRow; r <= endRow; ++r) {
        for (int c = startCol; c <= endCol; ++c) {
			if (currentLoadCount >=maxLoadCount)
			{
				return;
			}
			if (!m_source->hasTile(c, r)) continue;

            TileKey key = { m_geometry->columnStart(c),m_geometry->rowStart(r) };
            if (m_loadedTiles.contains(key)) continue;

			QString requestUri = m_source->tileRequestKey(c, r);
            if (m_source->sourceMode() == ImageSourceMode::TileDatabase) requestUri += QStringLiteral("|lod=%1").arg(m_decodeDivisor)+m_geometry->cacheSuffix();
			if (requestUri.isEmpty()) continue;
			if (m_pendingPaths.contains(requestUri)) continue;

			// 3. 记账：记录 路径 -> 坐标
			m_pendingPaths.insert(requestUri, key);

			// 单图模式下原图很大，只保留在当前 Item 的 m_loadedTiles 中；
			// 数据库切片仍复用全局高清缓存。
			const bool useSharedCache = !(m_source && m_source->sourceMode() == ImageSourceMode::WholeImage);
			AsyncImageLoader::instance()->requestImage(requestUri, useSharedCache);
			currentLoadCount++;
        }
    }
}
