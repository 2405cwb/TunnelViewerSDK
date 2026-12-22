#include "hnTextureViewportWidget.h"
#include <QOpenGLFunctions>
#include <QOpenGLContext>
#include <QCache>
#include <QPainter>
#include <QPaintEngine>
#include <QMutex>
#include <QMutexLocker>
#include <cstring>
#include "TunnelSectionItem.h"

#if defined(Q_OS_WIN) && QT_VERSION == QT_VERSION_CHECK(5, 8, 0)
#include <qt_windows.h>
#include <private/qopenglcontext_p.h>
// Qt 5.8 没有公开纹理容量接口；仅本编译单元访问该版本缓存，不改 Qt DLL。
#pragma push_macro("private")
#define private public
#include <private/qopengltexturecache_p.h>
#pragma pop_macro("private")
#endif

int hnViewerTextureBudget::limitMiB(qint64 nDemandMiB, qint64 nPhysicalMiB, qint64 nFreeMiB, qint64 nUsedMiB, int nGpuMiB) const
{
    // 超出高清需求的余量用于预览底图和边缘新瓦片，按 64 MiB 取整，不预分配。
    if (nDemandMiB <= 0) return 64;
    qint64 nTarget = ((nDemandMiB + 128 + 63) / 64) * 64;

    // 总量受物理内存和可查询的独立显存共同限制，给桌面及其余模块留出空间。
    nTarget = qMin(nTarget, qMin<qint64>(4096, nPhysicalMiB / 6));
    if (nGpuMiB > 0) nTarget = qMin(nTarget, qint64(nGpuMiB) * 2 / 3);

    // 已驻留部分不能再次从空闲内存扣减。低于保留线时主动回收，恢复后只使用一半余量。
    qint64 nReserve = qBound<qint64>(1024, nPhysicalMiB / 16, 2048);
    qint64 nHeadroom = nFreeMiB - nReserve;
    qint64 nCap = nUsedMiB + nHeadroom / 2;
    if (nHeadroom < 0) nCap = nUsedMiB + nHeadroom - 128;
    return int(qMax<qint64>(64, qMin(nTarget, nCap)));
}

hnTextureViewportWidget::hnTextureViewportWidget(QWidget* parent)
    : QOpenGLWidget(parent), m_pressureTimer(), m_nDemandMiB(0), m_nPendingMiB(0), m_nGpuMiB(0), m_bScreenTiles(false), m_projections(64 * 1024)
{
    // 静止时也检查系统内存压力，不依赖用户继续滚动触发回收。
    m_pressureTimer.setInterval(2000);
    connect(&m_pressureTimer, &QTimer::timeout, this, &hnTextureViewportWidget::refreshLimit);
}

hnTextureViewportWidget::~hnTextureViewportWidget()
{
    // 切回软件视口时，旧上下文仍可能和其他控件共享缓存。
    setTextureDemand(0);
}

void hnTextureViewportWidget::updateTextureDemand(const QSet<TunnelSectionItem*>& items, const QRectF& visibleRect)
{
    // 按实际解码尺寸统计，边缘残块不按整块收费；待加载部分按同段最大块估算。
    qint64 nImageBytes = 0;
    qint64 nVisibleBytes = 0;
    for (TunnelSectionItem* pItem : items)
    {
        if (!pItem || pItem->m_loadedTiles.isEmpty() || !pItem->getSource()
            || pItem->getSource()->sourceMode() != ImageSourceMode::TileDatabase)
        {
            continue;
        }
        int nLeft, nRight, nTop, nBottom;
        if (!pItem->calcVisibleRange(visibleRect, nLeft, nRight, nTop, nBottom))
        {
            continue;
        }
        qint64 nLargest = 0;
        for (const QPixmap& tile : qAsConst(pItem->m_loadedTiles))
        {
            qint64 nBytes = qint64(tile.width()) * tile.height() * tile.depth() / 8;
            nImageBytes += nBytes;
            nLargest = qMax(nLargest, nBytes);
        }
        qint64 nCount = qint64(nRight - nLeft + 1) * (nBottom - nTop + 1);
        nVisibleBytes += nLargest * qMin<qint64>(nCount, pItem->MAX_LOADED_TILES);
    }
    setTextureDemand(nImageBytes, nVisibleBytes);
}

void hnTextureViewportWidget::initializeGL()
{
    // 跨屏或重建上下文后重新识别显存；共享内存显卡仍受系统预算约束。
    QOpenGLWidget::initializeGL();
    m_nGpuMiB = 0;
    if (context()->hasExtension(QByteArrayLiteral("GL_NVX_gpu_memory_info")))
    {
        GLint nDedicatedKiB = 0;
        context()->functions()->glGetIntegerv(0x9047, &nDedicatedKiB);
        if (nDedicatedKiB > 0) m_nGpuMiB = nDedicatedKiB / 1024;
    }
    if (m_nDemandMiB > 0) refreshLimit();
}

void hnTextureViewportWidget::setTextureDemand(qint64 nImageBytes, qint64 nVisibleBytes)
{
    // 跟随当前图像工作集增减；退出高清或清空工程时归还默认预算。
    qint64 nDemandMiB = (qMax(nImageBytes, nVisibleBytes) + 1048575) / 1048576;
    qint64 nPendingMiB = nDemandMiB - (nImageBytes + 1048575) / 1048576;
    if (m_nDemandMiB == nDemandMiB && m_nPendingMiB == nPendingMiB) return;
    m_nDemandMiB = nDemandMiB;
    m_nPendingMiB = nPendingMiB;
    if (nDemandMiB == 0) m_pressureTimer.stop();
    else if (!m_pressureTimer.isActive()) m_pressureTimer.start();
    refreshLimit();
}

void hnTextureViewportWidget::refreshLimit()
{
#if defined(Q_OS_WIN) && QT_VERSION == QT_VERSION_CHECK(5, 8, 0)
    // 私有接口必须与运行库严格匹配。每次使用当前上下文，不长期持有 Qt 的缓存地址。
    if (!isValid() || std::strcmp(qVersion(), QT_VERSION_STR) != 0) return;
    MEMORYSTATUSEX memory = {};
    memory.dwLength = sizeof(memory);
    int nLimitMiB = 64;
    bool bAvailable = GlobalMemoryStatusEx(&memory) != FALSE;
    QOpenGLTextureCache* pCache = QOpenGLTextureCache::cacheForContext(context());
    QMutexLocker locker(&pCache->m_mutex);
    if (bAvailable)
    {
        // 同时考虑物理内存与进程还能提交的内存，避免换页文件不足时继续扩张。
        qint64 nFreeMiB = qMin(memory.ullAvailPhys, memory.ullAvailPageFile) / 1048576;
        // 为尚未解码的可见瓦片预留主存，避免先上传半屏再因内存压力全部淘汰。
        nFreeMiB -= m_nPendingMiB;
        qint64 nUsedMiB = pCache->m_cache.totalCost() / 1024;
        hnViewerTextureBudget budget;
        nLimitMiB = budget.limitMiB(m_nDemandMiB, memory.ullTotalPhys / 1048576, nFreeMiB, nUsedMiB, m_nGpuMiB);
    }
    // 工作集放不下时，避免原图纹理按同一顺序反复淘汰。恢复需额外余量，避免临界值来回切换。
    if (m_nDemandMiB == 0) m_bScreenTiles = false;
    else if (nLimitMiB < m_nDemandMiB + 64) m_bScreenTiles = true;
    else if (nLimitMiB >= m_nDemandMiB + 128) m_bScreenTiles = false;
    if (m_bScreenTiles) nLimitMiB = qMin(nLimitMiB, 192);

    // 交给 Qt 在共享组中按原有 LRU 规则释放资源，不直接删除纹理。
    if (pCache->m_cache.maxCost() != nLimitMiB * 1024) pCache->m_cache.setMaxCost(nLimitMiB * 1024);
    // 销毁 QPixmap 可能回调 Qt 的纹理失效逻辑，必须先释放缓存锁。
    locker.unlock();
    if (!m_bScreenTiles) m_projections.clear();
#endif
}

bool hnTextureViewportWidget::drawScreenTile(QPainter* pPainter, const QRectF& target, const QPixmap& original)
{
    // 只复用主图实际屏幕像素。导出、旋转、原大及放大绘制仍走完整原图路径。
    if (!m_bScreenTiles || pPainter->paintEngine()->type() != QPaintEngine::OpenGL2) return false;
    QTransform device = pPainter->deviceTransform();
    if (device.type() > QTransform::TxScale || !device.isInvertible()) return false;
    QRectF projected = device.mapRect(target);
    if (projected.width() >= original.width() || projected.height() >= original.height()) return false;

    // 两边共用相同的物理像素边界；保留原始小数偏移，平移整数像素无需重采样。
    QRect bounds = projected.toRect();
    if (bounds.isEmpty()) return false;
    QRectF aligned = device.inverted().mapRect(QRectF(bounds));
    QRectF local((target.left() - aligned.left()) * qAbs(device.m11()),
        (target.top() - aligned.top()) * qAbs(device.m22()), projected.width(), projected.height());
    qint64 nKey = original.cacheKey();
    bool bSmooth = pPainter->testRenderHint(QPainter::SmoothPixmapTransform);
    hnProjection* pTile = m_projections.object(nKey);
    if (!pTile || pTile->smooth != bSmooth || pTile->rect != local || pTile->pixels.size() != bounds.size())
    {
        // 原图直接按设备分辨率投影一次，缓存不持有原图。超过上限或分配失败则直接绘制。
        int nCostKiB = int((qint64(bounds.width()) * bounds.height() * 4 + 1023) / 1024);
        if (nCostKiB > m_projections.maxCost()) return false;
        QPixmap pixels(bounds.size());
        if (pixels.isNull()) return false;
        pixels.fill(Qt::transparent);
        QPainter raster(&pixels);
        raster.setRenderHint(QPainter::SmoothPixmapTransform, bSmooth);
        raster.drawPixmap(local, original, original.rect());
        raster.end();
        pTile = new hnProjection{local, pixels, bSmooth};
        if (!m_projections.insert(nKey, pTile, nCostKiB)) return false;
    }
    // 最终仍在 OpenGL 视口 1:1 合成，病害和亮度覆盖层由原路径继续绘制。
    pPainter->drawPixmap(aligned, pTile->pixels, pTile->pixels.rect());
    return true;
}
