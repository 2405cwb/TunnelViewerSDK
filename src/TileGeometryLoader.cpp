#include "TileGeometryLoader.h"
#include <QFutureWatcher>
#include <QtConcurrent>
#include <QFileInfo>
#include <QDateTime>
#include <QSqlError>
#include <climits>

TileGeometryLoader::TileGeometryLoader(QObject* parent) : QObject(parent)
{
    // 顺序读取元数据，避免多个库的随机读取同时抢占机械盘。
    m_pool.setMaxThreadCount(1);
}
TileGeometryLoader::~TileGeometryLoader() { shutdown(); }
QString TileGeometryLoader::sourceStamp(const QString& path) const
{
    // 派生缓存写回不改变源版本，避免自身写入反复触发网格重建。
    return hnRoadBrowseCache::instance()->sourceStamp(path);
}
bool TileGeometryLoader::request(const QString& path, const QSize& size, int tileSize,
    QObject* owner, const Callback& callback, int priority)
{
    if (m_stopping || !owner) return false;
    const QString stamp = sourceStamp(path);
    const QString key = QStringLiteral("%1|%2|%3x%4|%5").arg(QFileInfo(path).absoluteFilePath()).arg(stamp)
        .arg(size.width()).arg(size.height()).arg(tileSize);
    if (m_ready.contains(key))
    {
        const auto trace = RoadLoadTrace::begin(path, QStringLiteral(u"\u7f51\u683c"), QStringLiteral(u"\u547d\u4e2d\u52a0\u8f7d\u5668\u7f13\u5b58 \u4f18\u5148\u7ea7=%1").arg(priority));
        if (trace) trace->record(QStringLiteral(u"\u7f51\u683c\u7f13\u5b58\u76f4\u63a5\u8fd4\u56de"));
        callback(m_ready.value(key)); return true;
    }
    auto job = m_jobs.value(key);
    if (job.isNull())
    {
        if (m_jobs.size() >= 64) return false;
        job.reset(new Job); job->key=key; job->path=path; job->size=size;
        job->tileSize=tileSize; job->stamp=stamp; job->serial=++m_serial;
        job->trace = RoadLoadTrace::begin(path, QStringLiteral(u"\u7f51\u683c"), QStringLiteral(u"\u4f18\u5148\u7ea7=%1 \u5c3a\u5bf8=%2x%3").arg(priority).arg(size.width()).arg(size.height()));
        m_jobs.insert(key,job);
    }
    Observer observer;observer.owner=owner;observer.callback=callback;observer.priority=priority;
    job->observers.insert(owner,observer);
    if (!m_owners.contains(owner))
    {
        m_owners.insert(owner);
        connect(owner,&QObject::destroyed,this,[this,owner]() { cancel(owner);m_owners.remove(owner); });
    }
    schedule();
    return true;
}
void TileGeometryLoader::cancel(QObject* owner)
{
    const auto jobs=m_jobs.values();
    for (const auto& job:jobs)
    {
        job->observers.remove(owner);
        if (!job->active && job->observers.isEmpty())
        {
            if (job->trace) job->trace->record(QStringLiteral(u"\u6392\u961f\u7f51\u683c\u4efb\u52a1\u53d6\u6d88"));
            m_jobs.remove(job->key);
        }
    }
}
TileGeometryLoader::Result TileGeometryLoader::build(const QSharedPointer<Job>& job) const
{
    Result result;result.stamp=job->stamp;result.tileSize=job->tileSize;
    const RoadLoadTrace* trace = job->trace.data();
    if (trace) trace->record(QStringLiteral(u"\u7f51\u683c\u5de5\u4f5c\u7ebf\u7a0b\u5f00\u59cb"), trace->nanoseconds(), QStringLiteral(u"\u5305\u542b\u6392\u961f\u548c\u7ebf\u7a0b\u8c03\u5ea6\u7b49\u5f85"));
    RoadLoadSpan workSpan(trace, QStringLiteral(u"\u7f51\u683c\u540e\u53f0\u5904\u7406\u603b\u8ba1"));
    // 在后台复核版本对应的基础信息，防止打开期间文件被替换。
    {
        const QString connection=QUuid::createUuid().toString();
        {
            QSqlDatabase db=QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),connection);
            db.setDatabaseName(job->path);db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
            RoadLoadSpan openSpan(trace, QStringLiteral(u"\u6253\u5f00\u57fa\u7840\u4fe1\u606f\u6570\u636e\u5e93"));
            const bool opened = db.open();
            openSpan.finish(opened ? QStringLiteral(u"\u6210\u529f") : db.lastError().text());
            if (opened)
            {
                RoadLoadSpan infoSpan(trace, QStringLiteral(u"\u8bfb\u53d6info\u57fa\u7840\u4fe1\u606f"));
                QSqlQuery query(db);QMap<QString,QString> info;
                if(query.exec(QStringLiteral("SELECT key,value FROM info")))
                    while(query.next())info.insert(query.value(0).toString(),query.value(1).toString());
                result.tileSize=info.value(QStringLiteral("tileSize")).toInt();
                const QSize actual(info.value(QStringLiteral("width")).toInt(),info.value(QStringLiteral("height")).toInt());
                const QString expected=QFileInfo(job->path).completeBaseName();
                const QString original=QFileInfo(info.value(QStringLiteral("originalName"))).completeBaseName();
                if(actual!=job->size || (!original.isEmpty() && original!=expected))
                    result.error=QStringLiteral(u"\u56fe\u7247\u540d\u79f0\u3001\u5c3a\u5bf8\u4e0e\u6210\u679c\u8bb0\u5f55\u4e0d\u4e00\u81f4\u3002");
                query.finish();
            }
            else result.error=db.lastError().text();
            db.close();
        }
        QSqlDatabase::removeDatabase(connection);
    }
    if(result.error.isEmpty() && result.tileSize<=0)result.error=QStringLiteral(u"\u56fe\u7247\u5e93\u5207\u7247\u5c3a\u5bf8\u65e0\u6548\u3002");
    if(!result.error.isEmpty())
    {
        workSpan.finish(result.error);
        if (trace) job->workerDoneNs = trace->nanoseconds();
        return result;
    }
    {
        RoadLoadSpan gridSpan(trace, QStringLiteral(u"\u83b7\u53d6\u5b8c\u6574\u7f51\u683c\u5143\u6570\u636e"));
        result.geometry=TileDatabaseGeometry::acquire(job->path,job->size,result.tileSize,true,trace);
    }
    if(!result.geometry->isValid())result.error=result.geometry->error().isEmpty() ? QStringLiteral(u"\u65e0\u6cd5\u89e3\u6790\u56fe\u7247\u7f51\u683c\u3002") : result.geometry->error();
    else
    {
        RoadLoadSpan thumbSpan(trace, QStringLiteral(u"\u51c6\u5907\u7f29\u7565\u56fe\u6570\u636e\u5e93\u7ed3\u6784"));
        result.thumbnails.reset(new ThumbnailTileDatabase(job->path,job->size,result.tileSize,result.geometry,true,trace));
        thumbSpan.finish(QStringLiteral(u"\u5207\u7247\u7f29\u7565\u56fe\u53ef\u7528=%1").arg(result.thumbnails->isValid()));
    }
    if(sourceStamp(job->path)!=job->stamp)
    {
        result.error=QStringLiteral(u"\u56fe\u7247\u5e93\u5728\u8bfb\u53d6\u671f\u95f4\u53d1\u751f\u53d8\u5316\uff0c\u8bf7\u91cd\u8bd5\u3002");
        result.geometry.clear();result.thumbnails.clear();
    }
    workSpan.finish(result.error);
    if (trace) job->workerDoneNs = trace->nanoseconds();
    return result;
}
void TileGeometryLoader::schedule()
{
    if(m_stopping || m_running)return;
    QSharedPointer<Job> next;int best=INT_MAX;
    for(const auto& job:m_jobs)
    {
        int priority=INT_MAX;
        for(const Observer& observer:job->observers)if(!observer.owner.isNull())priority=qMin(priority,observer.priority);
        if(!job->active && priority<INT_MAX && (next.isNull() || priority<best || (priority==best && job->serial<next->serial)))
        { next=job;best=priority; }
    }
    if(next.isNull())return;
    if (next->trace) next->trace->record(QStringLiteral(u"\u7f51\u683c\u4efb\u52a1\u6d3e\u53d1"), next->trace->nanoseconds(), QStringLiteral(u"\u5f53\u524d\u4f18\u5148\u7ea7=%1 \u6392\u961f\u4efb\u52a1=%2").arg(best).arg(m_jobs.size()));
    next->active=true;m_running=true;
    QFutureWatcher<Result>* watcher=new QFutureWatcher<Result>(this);
    connect(watcher,&QFutureWatcher<Result>::finished,this,[this,watcher,next]()
    {
        const Result result=watcher->result();watcher->deleteLater();m_running=false;
        if (next->trace) next->trace->record(QStringLiteral(u"\u7f51\u683c\u7ed3\u679c\u5230\u8fbe\u754c\u9762"), next->trace->nanoseconds() - next->workerDoneNs, QStringLiteral(u"\u6709\u6548\u8ba2\u9605=%1 \u9519\u8bef=%2").arg(next->observers.size()).arg(result.error));
        RoadLoadSpan publishSpan(next->trace.data(), QStringLiteral(u"\u7f51\u683c\u53d1\u5e03\u4e0e\u56de\u8c03"));
        m_jobs.remove(next->key);++m_completed;
        if(m_stopping)return;
        if(result.error.isEmpty() && result.geometry && result.geometry->isValid())
        {
            while(m_readyOrder.size()>=512)m_ready.remove(m_readyOrder.takeFirst());
            m_ready.insert(next->key,result);m_readyOrder.append(next->key);
        }
        const auto observers=next->observers.values();
        for(const Observer& observer:observers)if(!observer.owner.isNull())observer.callback(result);
        publishSpan.finish();
        schedule();
    });
    watcher->setFuture(QtConcurrent::run(&m_pool,[this,next]() { return build(next); }));
}
QString TileGeometryLoader::statistics() const
{
    return QStringLiteral("geometryQueued=%1 geometryCached=%2 geometryDone=%3").arg(m_jobs.size()).arg(m_ready.size()).arg(m_completed);
}
void TileGeometryLoader::shutdown()
{
    if(m_stopping)return;
    m_stopping=true;m_jobs.clear();m_pool.waitForDone();m_ready.clear();m_readyOrder.clear();
}
