#include <qstring.h>
#ifndef TUNNELSECTIONITEM_H
#define TUNNELSECTIONITEM_H
#include "ThumbnailTilePreview.h"
#include "TileGeometryLoader.h"
#include "../include/LaneAlignment.h"
#include <QTransform>
struct LaneDrawingPiece { QRectF source; QRectF target; QTransform transform; };

#include <QGraphicsObject>
#include <QPixmap>
#include <QHash>
#include <QDir>
#include <QJsonObject>
#include <QJsonDocument> 
#include <QTimer>
#include <QElapsedTimer>
#include <QSet>
#include "..\include\AbstractTileSource.h"


// 自定义哈希键结构，用于标识唯一的切片 (x, y)
struct TileKey {
	TileKey()
	{
		x = 0;
		y = 0;
	}

	TileKey(int nx, int ny)
	{
		x = nx;
		y = ny;
	}
    int x;
    int y;
    bool operator==(const TileKey& other) const {
        return x == other.x && y == other.y;
    }
};

// 全局哈希函数，配合 QHash 使用
inline uint qHash(const TileKey& key, uint seed = 0) {
    return qHash(key.x, seed) ^ qHash(key.y, seed);
}

/**
 * @brief 隧道图层段 Item
 * 负责管理单个大图（Section）的显示。
 * 核心功能：LOD（细节层次）、视锥剔除（Frustum Culling）、异步分块加载。
 */
class TunnelSectionItem :public QObject, public QGraphicsItem
{
        Q_OBJECT
        Q_INTERFACES(QGraphicsItem)

public:
    /**
     * @brief 构造函数
     * @param id 图层ID，用于排序或标识
     * @param folderPath 切片文件夹路径 (包含 info.json 和 thumbnail.jpg)
     */
    TunnelSectionItem(AbstractTileSource * source , QGraphicsItem * parent = nullptr, bool bPriority = false);
    ~TunnelSectionItem();

   
    QRectF originalRect() const;
    qreal laneBoundary() const;
    bool geometryReady() const { return !m_geometry.isNull() && m_geometry->isValid(); }
    bool geometryPending() const { return m_geometryLoading; }
    QSharedPointer<TileDatabaseGeometry> cachedGeometry() const { return m_geometry; }
    bool requestGeometry(int priority = 0) const;
    void suspendHighResolutionRequests();
    void cancelGeometryRequest();
    bool hasPreview() const;
    void requestRoadPreview(int priority);
    int laneAt(qreal y) const;
    void setLaneAlignment(const QSharedPointer<LaneAlignment>& model);
    bool hasLaneAlignment() const { return !m_laneAlignment.isNull() && m_laneAlignment->active(); }
    QPointF alignedLocal(const QPointF& point) const;
    QPointF originalLocal(const QPointF& point) const;
    QRectF sourceVisibleRect(const QRectF& display) const;
    QVector<LaneDrawingPiece> drawingPieces(const QRectF& display) const;
    void renderAlignedRegion(QPainter* painter,const QRectF& sceneRect,bool thumbnail) const;
    QRectF boundingRect() const override;
    void paint(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget) override;

    /**
     * @brief 核心更新函数：计算并加载当前视野内的切片
     * @param sceneRect 当前 View 在 Scene 中的可视区域 (带 buffer)
     * @param displayScale 每个原图像素对应的屏幕物理像素数
     * @param thresholdScale 原图加载门槛，0 表示始终加载
     */
    void updateVisibleTiles(const QRectF& sceneRect, double displayScale, double thresholdScale);
    // 实际可见区用于请求优先级；内存预算只压缩邻近预取，不降低可见区画质。
    void setLoadingContext(const QRectF& visibleSceneRect, const QPointF& movement, qint64 memoryBytes);
    int visibleTileCount(const QRectF& sceneRect);
    // 判断实际可见区域是否已全部由原始分辨率切片覆盖。
    bool isOriginalRegionReady(const QRectF& sceneRect);
    qint64 residentBytes() const;

    // 卸载所有高清切片，释放显存
    void unloadAll();

    // 获取当前已加载的切片数量 (用于调试监控)
    int getLoadedTileCount() const { return m_loadedTiles.size(); }
    int id() const { return m_id; }

 
    QString getImageName() const;
    QStringList cameraBrightnessKeys();

	// TODO 新增功能 20260310 为了让顶层导出引擎能直接去硬盘拿图，暴露出数据源和切片尺寸
	AbstractTileSource* getSource() const { return m_source; }
	int getTileSize() const { return m_tileSize; }

	

	// 场景外包围框
	QRectF m_senceRect;
	void  ensureThumbnailRequested();
	void releaseThumbnail();
    void updateThumbnailRegion(const QRectF& sceneRect, double scale, const QRectF& visibleSceneRect = QRectF());
signals:
    void sigGeometryReady();
    void sigPreviewReady();
	void sigTilesUpdated();
private slots:
    void onImageReady(QObject* consumer, const QString& path, QPixmap pix);
    void onThumbnailReady(QObject* consumer, const QString& path, QPixmap pix);
    void refillMissingTiles();

private:
    friend class hnTextureViewportWidget;
    bool m_bPriority;
    void requestMissingTiles(int startCol, int endCol, int startRow, int endRow, QSet<TileKey>& neededKeys);
    void standardPaintOriginal(QPainter* painter, const QStyleOptionGraphicsItem* option, QWidget* widget);
    void standardUpdateVisibleTiles(const QRectF& sceneRect, double currentScale, double thresholdMultiplier);
    void standardProcessGarbageCollection(int startCol, int endCol, int startRow, int endRow);
    void standardEnsureThumbnailRequested();
    void standardReleaseThumbnail();
    void standardUnloadAll();
    void standardUpdateThumbnailRegion(const QRectF& sceneRect, double scale, const QRectF& visibleSceneRect);
    QSharedPointer<LaneAlignment> m_laneAlignment;
    bool ensureGeometry() const;
    void onGeometryReady(quint64 ticket, const TileGeometryLoader::Result& result);
    void notifyPreviewReady();
    void traceVisibility(bool visible);
    QSharedPointer<RoadLoadTrace> m_browseTrace;
    bool m_traceFirstPreview = false;
    bool m_traceFullPreview = false;
    bool m_traceFirstHighTile = false;
    mutable bool m_geometryLoading = false;
    mutable int m_geometryPriority = 0;
    mutable quint64 m_geometryTicket = 0;
    mutable QString m_geometryStamp;
    mutable QString m_geometryError;
    mutable qint64 m_geometryRetryAt = 0;
    mutable QElapsedTimer m_geometryVersionClock;
    void paintOriginal(QPainter* painter,const QStyleOptionGraphicsItem* option,QWidget* widget);
    QString tilePath(const TileKey& key) const;
    void readCameraBands();
    void paintCameraBrightness(QPainter* painter, const QRectF& exposedRect);
    bool m_cameraRowsRead = false;
    QVector<QPair<QString, QRectF> > m_cameraBands;

    // --- 内部辅助函数 --- 
   // void loadThumbnail(); // 读取缩放图

    // 计算需要加载的行列范围 (返回 true 表示需要加载，false 表示完全不可见)
    bool calcVisibleRange(const QRectF& sceneRect, int& startCol, int& endCol, int& startRow, int& endRow);

    // 执行切片加载任务
    void requestMissingTiles(bool reprioritize);

    // 执行内存清理 (移除不可见的切片) 
	void processGarbageCollection(int startCol,int endCol, int startRow,int endRow);


 
private:
    // 单图元保留上限与原版一致；2048 切片约 16 MiB，不再按 1024 切片估算。
    const int MAX_LOADED_TILES = 200;
    const int MAX_CONCURRENT_REQUESTS = 50; // 图元排队窗口，实际运行由 Loader 全局限流。
    const int GC_KEEP_MARGIN = 1;
    QRectF m_visibleSceneRect;
    QPointF m_movement;
    qint64 m_memoryBytes = 2LL * 1024 * 1024 * 1024;
    int m_residentLimit = 200;
    int m_decodeDivisor = 1;
    QList<TileKey> m_targetTiles;
    QSet<TileKey> m_neededKeys;
    QSet<TileKey> m_visibleKeys;
    QHash<QString, qint64> m_failedUntil;
    QTimer m_refillTimer;
    QTimer m_thumbnailRetryTimer;
    QElapsedTimer m_retryClock;
    quint64 m_roadPreviewTicket;
    QString m_roadPreviewKey;
    int m_thumbnailBrightness = 0;
    qint64 m_thumbnailRetryAt = 0;

    mutable QSharedPointer<ThumbnailTilePreview> m_tilePreview;
    mutable QSharedPointer<TileDatabaseGeometry> m_geometry;
    AbstractTileSource* m_source; // 存储“合同”指针
    // --- 基础属性 ---
    int m_id;
    qreal m_width = 100;
    qreal m_height = 100;
    mutable int m_tileSize = 2048;
    // --- 资源管理 ---
    QPixmap m_thumbnail;                  // 低清缩略图 (始终常驻内存)
    QHash<TileKey, QPixmap> m_loadedTiles;// 高清切片缓存 (动态加载/卸载)
	  
    
    // 用于调试显示计算出的范围
    QRectF m_debugVisibleRect;
    // 🟢 新增：挂号账本
    // Key: 图片路径, Value: 切片坐标 (TileKey)
    // 作用：收到图片时，查这个表就知道它该放在哪
    QHash<QString, TileKey> m_pendingPaths;


	bool m_isThumbLoading = false;
	bool m_shouldKeepThumbnail = false;
};

#endif // TUNNELSECTIONITEM_H