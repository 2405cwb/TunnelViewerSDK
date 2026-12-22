#pragma once
#include "../include/ThumbnailTileDatabase.h"
#include <QObject>
#include <QPointer>
#include <QHash>
#include <QSet>
#include <QMap>
#include <QThreadPool>
#include <QElapsedTimer>
#include <functional>

// 界面线程管理请求；工作线程只构建不可变元数据，不访问图层或数据源对象。
class TileGeometryLoader : public QObject
{
public:
    struct Result
    {
        QSharedPointer<TileDatabaseGeometry> geometry;
        QSharedPointer<ThumbnailTileDatabase> thumbnails;
        QString stamp;
        QString error;
        int tileSize = 0;
    };
    typedef std::function<void(const Result&)> Callback;
    explicit TileGeometryLoader(QObject* parent = nullptr);
    ~TileGeometryLoader();
    QString sourceStamp(const QString& path) const;
    bool request(const QString& path, const QSize& size, int tileSize,
        QObject* owner, const Callback& callback, int priority);
    void cancel(QObject* owner);
    QString statistics() const;
    void waitForIdle() { m_pool.waitForDone(); }
    void shutdown();
private:
    struct Observer { QPointer<QObject> owner; Callback callback; int priority; };
    struct Job
    {
        QString key, path, stamp;
        QSharedPointer<RoadLoadTrace> trace;
        QSize size;
        int tileSize = 0;
        quint64 serial = 0;
        bool active = false;
        qint64 workerDoneNs = 0;
        QHash<QObject*, Observer> observers;
    };
    Result build(const QSharedPointer<Job>& job) const;
    void schedule();
    QThreadPool m_pool;
    QHash<QString, QSharedPointer<Job>> m_jobs;
    QHash<QString, Result> m_ready;
    QList<QString> m_readyOrder;
    QSet<QObject*> m_owners;
    quint64 m_serial = 0;
    quint64 m_completed = 0;
    bool m_running = false;
    bool m_stopping = false;
};
