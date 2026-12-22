#pragma once

#include <functional>
#include <QSharedPointer>
#include <QPointer>
#include <QSet>
#include <QHash>
#include <QCache>
#include <QMutex>
#include <QObject>
#include <QPixmap>
#include <QThreadPool>

#include <QTimer>
#include <QElapsedTimer>
#include "../include/RoadLoadTrace.h"

class TileDecodeJob;

// 所有请求/缓存/订阅只在界面线程操作；工作线程只读文件并解码 QImage。
class ThumbnailPreviewCache;
class TileGeometryLoader;



class AsyncImageLoader : public QObject
{
    Q_OBJECT
public:
    ThumbnailPreviewCache* previewCache();
    QPixmap peekPreviewTile(const QString& key) const;
    void storePreviewTile(const QString& key, const QPixmap& pix);
    void adjustThumbnailImage(QImage& image, const QString& adjustments) const;
    ~AsyncImageLoader() override;

    QString thumbnailAdjustmentsKey() const { return QStringLiteral("%1:%2:%3").arg(m_brightness).arg(m_contrast).arg(m_sharpen); }
    /* 全局共用一个 Loader 避免每个图层重复开线程池 */ static AsyncImageLoader* instance();
    // Display-only adjustments used by the legacy database-tile pipeline.
    void setImageAdjustments(int brightness, int contrast, int sharpen);
    // 兼容 SDK0831 的旧接口：只修改亮度，不会把已设置的对比度/锐化重置掉。
    void setBrightness(int value) { setImageAdjustments(value,m_contrast,m_sharpen); }
    int brightness() const { return m_brightness; }
    /* 只查缩略图缓存 不碰磁盘 所以绘制时调用也不卡 */ QPixmap getSyncThumbnail(const QString& pathUri);
    /* 异步加载缩略图 pathUri 可以是 db 也可以是图片路径 */ void requestThumbnail(const QString& pathUri, const QSize& targetSize = QSize());
    void requestThumbnail(const QString& pathUri, const QSize& targetSize, QObject* consumer, int priority);
    /* 异步加载高清图 支持 db|col|row 和普通图片路径 */ void retainThumbnailRequests(QObject* consumer, const QSet<QString>& paths);
    void requestImage(const QString& path, bool useSharedCache = true);

    /* 第二阶段：统一按内存上限配置旧数据库瓦片/缩略图缓存。 */
    void setCacheMemoryLimits(qint64 imageBytes, qint64 thumbnailBytes);
    void setThumbnailThreadCount(int count);
    void clearCaches();
    qint64 imageCacheBytesApprox() const;
    qint64 thumbnailCacheBytesApprox() const;

    // 由图层订阅的数据库请求与普通文件请求共享缓存和线程池。
    TileGeometryLoader* geometryLoader();
    QPixmap cachedDatabaseThumbnail(const QString& pathUri);
    void requestDatabaseThumbnail(const QString& pathUri, const QSize& targetSize, QObject* consumer, int priority);
    void requestImage(const QString& pathUri, QObject* consumer, int priority);
    void retainImageRequests(QObject* consumer, const QSet<QString>& paths);
    void retainDatabaseThumbnails(QObject* consumer, const QSet<QString>& paths);
    void cancelRequests(QObject* consumer);
    void waitForIdle();
    QString performanceStats() const;

signals:
    void sigBrightnessChanged(int value);
    void sigThumbnailReady(QObject* consumer, const QString& path, QPixmap pix);
    void sigImageReady(QObject* consumer, const QString& path, QPixmap pix);
    void sigImageAdjustmentsChanged();
    /* 缩略图加载完成 path 原样带回 方便图层核对 */ void sigThumbnailLoaded(const QString& path, QPixmap pix);
    /* 高清图加载完成 path 原样带回 pending 表要靠它核销 */ void sigImageLoaded(const QString& path, QPixmap pix);

private:
    /* 单例构造函数 外部不要自己 new */ AsyncImageLoader();

private:
    QCache<QString, QPixmap> m_cache;
    mutable QMutex m_mutex;
    int m_brightness = 0;
    int m_contrast = 100;
    int m_sharpen = 0;
    QCache<QString, QPixmap> m_thumbnailCache;
    QHash<QObject*, QSet<QString>> m_thumbnailConsumers;
    QThreadPool m_thumbThreadPool;
    QThreadPool m_imageThreadPool;
    QSharedPointer<ThumbnailPreviewCache> m_previewCache;
    qint64 m_thumbnailBudget;
private slots:
    void processRequests();
    void shutdown();

private:
    friend class TileDecodeJob;
    struct Request
    {
        QString path;
        QSharedPointer<RoadLoadTrace> trace;
        qint64 workerDoneNs = 0;
        QString sourcePath;
        QString stamp;
        QString key;
        quint64 serial = 0;
        int brightness = 0;
        int contrast = 100;
        int sharpen = 0;
        int priority = 0;
        int state = 0; // 0=排队，1=解码，2=等待界面处理
        bool thumbnail = false;
        bool legacy = false;
        bool occupiesSlot = false;
        QList<QPointer<QObject>> consumers;
        QHash<QObject*, int> priorities;
        QImage image;
        QPixmap cachedPixmap;
        QString error;
    };
    struct Completion
    {
        QString key;
        quint64 serial = 0;
        QImage image;
        QString error;
        qint64 readMs = 0;
        qint64 decodeMs = 0;
    };


    QString sourceStamp(const QString& path) const;
    QString requestKey(const QString& path, bool thumbnail, int brightness) const;
    void enqueue(const QString& path, bool thumbnail, QObject* consumer, int priority);
    void retainRequests(QObject* consumer, const QSet<QString>& paths, bool thumbnail);
    bool hasConsumers(const QSharedPointer<Request>& request) const;
    void updatePriority(const QSharedPointer<Request>& request);
    void decode(const QSharedPointer<Request>& request);
    void scheduleTimer();
    void traceStatistics();

    QHash<QString, QSharedPointer<Request>> m_requests;
    QMutex m_completionMutex;
    QList<Completion> m_completions;
    QTimer m_processTimer;
    QElapsedTimer m_traceTimer;
    quint64 m_nextSerial;
    int m_imageActive;
    int m_thumbnailActive;
    bool m_stopping;
    bool m_traceEnabled;
    quint64 m_cacheHits;
    quint64 m_deduplicated;
    quint64 m_decoded;
    quint64 m_discarded;
    quint64 m_failed;
    qint64 m_readMs;
    qint64 m_decodeMs;
    qint64 m_publishMs;
    QSharedPointer<TileGeometryLoader> m_geometryLoader;
};
