#pragma once

#include "../include/ThumbnailTileDatabase.h"
#include <QCache>
#include <QObject>
#include <QPointer>
#include <QSharedPointer>
#include <QThreadPool>
#include <QTimer>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QPoint>
#include <atomic>
#include <functional>

class AsyncImageLoader;

// 共享概览缓存与批量细节队列。接口仅由界面线程调用；工作线程只生成 QImage。
class ThumbnailPreviewCache : public QObject
{
public:
    typedef std::function<void()> Callback;
    explicit ThumbnailPreviewCache(AsyncImageLoader* loader);
    ~ThumbnailPreviewCache() override;
    QSize overviewSize(const ThumbnailTileDatabase& database) const;
    QString overviewKey(const ThumbnailTileDatabase& database, const QString& adjustments) const;
    QString tileKey(const ThumbnailTileDatabase& database, const QPoint& cell, const QString& adjustments) const;
    QPixmap overview(const ThumbnailTileDatabase& database, const QString& adjustments);
    QPixmap tile(const ThumbnailTileDatabase& database, const QPoint& cell, const QString& adjustments,
        const QObject* consumer = nullptr);
    // 仅公路渐进预览登记屏幕内切片；保留共享像素引用，避免预读淘汰后画回空块。
    void setVisibleRegion(QObject* consumer, const QSharedPointer<ThumbnailTileDatabase>& database,
        const QRectF& region, const QString& adjustments);
    void releaseVisibleRegion(QObject* consumer);
    QString requestOverview(const QSharedPointer<ThumbnailTileDatabase>& database, const QString& adjustments,
        QObject* consumer, const Callback& callback, bool visible);
    QSet<QString> requestDetails(const QSharedPointer<ThumbnailTileDatabase>& database, const QList<QPoint>& cells,
        const QRectF& visibleRegion, const QString& adjustments, QObject* consumer, const Callback& callback);
    void retain(QObject* consumer, const QSet<QString>& keys);
    void setMemoryLimit(qint64 bytes);
    qint64 residentBytes() const;
    QString statistics() const;
    quint64 generation() const;
    QSet<QString> takeCompleted(QObject* consumer);
    void clear();
    void waitForIdle() { m_pool.waitForDone(); }
    void shutdown();
private:
    struct Observer
    {
        QPointer<QObject> consumer;
        Callback callback;
        int priority;
    };
    struct Result
    {
        QImage overview;
        QList<QPair<QPoint, QImage>> tiles;
        QString error;
        int decoded;
        Result();
    };
    struct Job
    {
        QString key;
        QSharedPointer<RoadLoadTrace> trace;
        qint64 workerDoneNs = 0;
        qint64 publishNs = 0;
        QSharedPointer<ThumbnailTileDatabase> database;
        QString adjustments;
        QSize targetSize;
        QList<QPoint> cells;
        QHash<QObject*, Observer> observers;
        Result result;
        std::atomic_bool cancelled;
        bool overview;
        bool active;
        int state;
        int priority;
        int publishIndex;
        quint64 serial;
        quint64 generation;
        Job();
    };
    void subscribe(const QSharedPointer<Job>& job, QObject* consumer, const Callback& callback, int priority);
    void observeConsumer(QObject* consumer);
    void storeVisibleTile(const QString& key, const QPixmap& pix);
    qint64 visibleBytes() const;
    Result decode(const QSharedPointer<Job>& job) const;
    void schedule();
    void publish();
    void finish(const QSharedPointer<Job>& job);
    void notify(const QSharedPointer<Job>& job);
    bool blocked(const QString& key) const;
    AsyncImageLoader* m_loader;
    QCache<QString, QPixmap> m_overviews;
    QHash<QString, QSharedPointer<Job>> m_jobs;
    QHash<QString, QString> m_tileJobs;
    QSet<QObject*> m_consumers;
    QHash<const QObject*, QSet<QString>> m_visibleKeys;
    QHash<const QObject*, QHash<QString, QPixmap>> m_visibleTiles;
    QHash<QObject*, QSet<QString>> m_completed;
    QHash<QString, qint64> m_failedUntil;
    QThreadPool m_pool;
    QTimer m_publishTimer;
    QElapsedTimer m_clock;
    int m_activeOverviews;
    int m_activeDetails;
    bool m_stopping;
    quint64 m_serial;
    quint64 m_generation;
    quint64 m_batches;
    quint64 m_decoded;
    quint64 m_overviewHits;
    quint64 m_tileHits;
};
