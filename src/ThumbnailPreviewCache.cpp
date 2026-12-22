#include "ThumbnailPreviewCache.h"
#include "AsyncImageLoader.h"
#include <QtConcurrent>
#include <QFutureWatcher>
#include <QCoreApplication>
#include <QThread>
#include <QImageReader>
#include <QBuffer>
#include <QDebug>
#include <climits>

ThumbnailPreviewCache::Result::Result() : overview(), tiles(), error(), decoded(0)
{
}
ThumbnailPreviewCache::Job::Job()
    : key(), database(), adjustments(), targetSize(), cells(), observers(), result(), cancelled(false),
      overview(false), active(false), state(0), priority(20), publishIndex(0), serial(0), generation(0)
{
}

ThumbnailPreviewCache::ThumbnailPreviewCache(AsyncImageLoader* loader)
    : m_loader(loader), m_overviews(), m_jobs(), m_tileJobs(), m_consumers(), m_visibleKeys(), m_visibleTiles(), m_completed(), m_failedUntil(),
      m_pool(), m_publishTimer(), m_clock(), m_activeOverviews(0), m_activeDetails(0), m_stopping(false),
      m_serial(0), m_generation(0), m_batches(0), m_decoded(0), m_overviewHits(0), m_tileHits(0)
{
    m_overviews.setMaxCost(300 * 1024);
    m_pool.setMaxThreadCount(4);
    m_clock.start();
    m_publishTimer.setSingleShot(true);
    connect(&m_publishTimer, &QTimer::timeout, this, &ThumbnailPreviewCache::publish);
    if (QCoreApplication::instance())
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &ThumbnailPreviewCache::shutdown);
}

ThumbnailPreviewCache::~ThumbnailPreviewCache()
{
    shutdown();
}

QSize ThumbnailPreviewCache::overviewSize(const ThumbnailTileDatabase& database) const
{
    const QSize source = database.totalSize();
    double scale = qMin(1.0, qMin(1024.0 / source.width(), 4096.0 / source.height()));
    // 极小的配置预算也必须能容纳一张概览，避免插入失败后反复重建。
    const double pixels = source.width() * scale * source.height() * scale;
    const double limit = qMax(1.0, m_overviews.maxCost() * 1024.0 / 8.0);
    if (pixels > limit) scale *= qSqrt(limit / pixels);
    return QSize(qMax(1, qFloor(source.width() * scale)), qMax(1, qFloor(source.height() * scale)));
}

QString ThumbnailPreviewCache::overviewKey(const ThumbnailTileDatabase& database, const QString& adjustments) const
{
    return database.cacheIdentity() + QStringLiteral("|overview|") + adjustments;
}

QString ThumbnailPreviewCache::tileKey(const ThumbnailTileDatabase& database, const QPoint& cell, const QString& adjustments) const
{
    return database.cacheIdentity() + QStringLiteral("|detail|%1|%2|").arg(cell.x()).arg(cell.y()) + adjustments;
}

QPixmap ThumbnailPreviewCache::overview(const ThumbnailTileDatabase& database, const QString& adjustments)
{
    Q_ASSERT(QThread::currentThread() == thread());
    QPixmap* pix = m_overviews.object(overviewKey(database, adjustments));
    if (!pix) return QPixmap();
    ++m_overviewHits;
    return *pix;
}

QPixmap ThumbnailPreviewCache::tile(const ThumbnailTileDatabase& database, const QPoint& cell,
    const QString& adjustments, const QObject* consumer)
{
    const QString key = tileKey(database, cell, adjustments);
    const auto visible = m_visibleTiles.constFind(consumer);
    if (visible != m_visibleTiles.constEnd())
    {
        const auto found = visible.value().constFind(key);
        if (found != visible.value().constEnd())
        {
            // 可见引用命中同样刷新普通 LRU，离开屏幕后仍能保留最近看过的细节。
            m_loader->peekPreviewTile(key);
            ++m_tileHits;
            return found.value();
        }
    }
    const QPixmap pix = m_loader->peekPreviewTile(key);
    if (!pix.isNull()) ++m_tileHits;
    return pix;
}

void ThumbnailPreviewCache::setVisibleRegion(QObject* consumer,
    const QSharedPointer<ThumbnailTileDatabase>& database, const QRectF& region, const QString& adjustments)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (!consumer || m_stopping) return;
    if (database.isNull() || !database->progressivePreview() || region.isEmpty())
    {
        releaseVisibleRegion(consumer);
        return;
    }
    int left, right, top, bottom;
    if (!database->geometry()->range(region, left, right, top, bottom))
    {
        releaseVisibleRegion(consumer);
        return;
    }
    observeConsumer(consumer);
    QSet<QString> wanted;
    for (int row = top; row <= bottom; ++row)
    {
        for (int col = left; col <= right; ++col)
            wanted.insert(tileKey(*database, QPoint(col, row), adjustments));
    }
    auto& pixels = m_visibleTiles[consumer];
    auto current = pixels.begin();
    while (current != pixels.end())
    {
        if (!wanted.contains(current.key())) current = pixels.erase(current);
        else ++current;
    }
    m_visibleKeys.insert(consumer, wanted);
    for (const QString& key : wanted)
    {
        if (pixels.contains(key)) continue;
        const QPixmap pix = m_loader->peekPreviewTile(key);
        if (!pix.isNull()) pixels.insert(key, pix);
    }
}

void ThumbnailPreviewCache::releaseVisibleRegion(QObject* consumer)
{
    m_visibleKeys.remove(consumer);
    m_visibleTiles.remove(consumer);
}

void ThumbnailPreviewCache::storeVisibleTile(const QString& key, const QPixmap& pix)
{
    // 发布每一块时立即保留，不等整批通知，以免同批后续插入挤掉已完成的可见块。
    for (auto visible = m_visibleKeys.constBegin(); visible != m_visibleKeys.constEnd(); ++visible)
    {
        if (visible.value().contains(key)) m_visibleTiles[visible.key()].insert(key, pix);
    }
}

qint64 ThumbnailPreviewCache::visibleBytes() const
{
    qint64 bytes = 0;
    QSet<QString> counted;
    for (const auto& pixels : m_visibleTiles)
    {
        for (auto it = pixels.constBegin(); it != pixels.constEnd(); ++it)
        {
            if (counted.contains(it.key())) continue;
            counted.insert(it.key());
            bytes += qint64(it.value().width()) * it.value().height() * qMax(1, it.value().depth() / 8);
        }
    }
    return bytes;
}

bool ThumbnailPreviewCache::blocked(const QString& key) const
{
    return m_stopping || m_failedUntil.value(key, 0) > m_clock.elapsed();
}

void ThumbnailPreviewCache::subscribe(const QSharedPointer<Job>& job, QObject* consumer, const Callback& callback, int priority)
{
    job->cancelled.store(false);
    Observer observer = { QPointer<QObject>(consumer), callback, priority };
    job->observers.insert(consumer, observer);
    job->priority = INT_MAX;
    for (const Observer& current : job->observers) job->priority = qMin(job->priority, current.priority);
    observeConsumer(consumer);
}

void ThumbnailPreviewCache::observeConsumer(QObject* consumer)
{
    if (!m_consumers.contains(consumer))
    {
        m_consumers.insert(consumer);
        connect(consumer, &QObject::destroyed, this, [this, consumer]()
        {
            releaseVisibleRegion(consumer);
            retain(consumer, QSet<QString>());
            m_consumers.remove(consumer);
        });
    }
}

QString ThumbnailPreviewCache::requestOverview(const QSharedPointer<ThumbnailTileDatabase>& database,
    const QString& adjustments, QObject* consumer, const Callback& callback, bool visible)
{
    auto failed = m_failedUntil.begin();
    while (failed != m_failedUntil.end())
    {
        if (failed.value() <= m_clock.elapsed()) failed=m_failedUntil.erase(failed);
        else ++failed;
    }
    const QString key = overviewKey(*database, adjustments);
    if (blocked(key) || m_overviews.contains(key)) return QString();
    QSharedPointer<Job> job = m_jobs.value(key);
    if (job.isNull())
    {
        if (m_jobs.size() >= (visible ? 64 : 32)) return QString();
        job.reset(new Job);
        job->key = key; job->database = database; job->adjustments = adjustments;
        job->targetSize = overviewSize(*database); job->overview = true;
        job->serial = ++m_serial; job->generation = m_generation;
        m_jobs.insert(key, job);
    }
    subscribe(job, consumer, callback, visible ? 0 : 10);
    return key;
}

QSet<QString> ThumbnailPreviewCache::requestDetails(const QSharedPointer<ThumbnailTileDatabase>& database,
    const QList<QPoint>& cells, const QRectF& visibleRegion, const QString& adjustments,
    QObject* consumer, const Callback& callback)
{
    QSet<QString> wanted;
    QList<QPoint> missing;
    int subscribed = 0;
    for (const QSharedPointer<Job>& job : m_jobs)
        if (!job->overview && job->observers.contains(consumer)) ++subscribed;
    for (const QPoint& cell : cells)
    {
        const QString nativeKey = tileKey(*database, cell, adjustments);
        if (blocked(nativeKey) || !tile(*database, cell, adjustments, consumer).isNull()) continue;
        const QSharedPointer<Job> existing = m_jobs.value(m_tileJobs.value(nativeKey));
        if (!existing.isNull())
        {
            subscribe(existing, consumer, callback, database->tileRect(cell.x(), cell.y()).intersects(visibleRegion) ? 1 : 20);
            wanted.insert(existing->key);
        }
        else missing.append(cell);
    }
    while (!missing.isEmpty() && subscribed < 2 && m_jobs.size() < 64)
    {
        QSharedPointer<Job> job(new Job);
        job->database = database; job->adjustments = adjustments;
        job->serial = ++m_serial; job->generation = m_generation;
        job->key = database->cacheIdentity() + QStringLiteral("|batch|%1").arg(job->serial);
        bool visible = false;
        while (!missing.isEmpty() && job->cells.size() < (database->progressivePreview()?8:16))
        {
            const QPoint cell = missing.takeFirst();
            job->cells.append(cell);
            visible = visible || database->tileRect(cell.x(), cell.y()).intersects(visibleRegion);
            m_tileJobs.insert(tileKey(*database, cell, adjustments), job->key);
        }
        if (database->progressivePreview())
            job->trace = RoadLoadTrace::begin(database->path(), QStringLiteral(u"\u7f29\u7565\u5207\u7247\u6279\u6b21"),
                QStringLiteral(u"\u6279\u6b21=%1 \u5757\u6570=%2 \u53ef\u89c1=%3 \u9996\u5757=(%4,%5)")
                .arg(job->serial).arg(job->cells.size()).arg(visible).arg(job->cells.first().x()).arg(job->cells.first().y()));
        m_jobs.insert(job->key, job);
        subscribe(job, consumer, callback, visible ? 1 : 20);
        wanted.insert(job->key);
        ++subscribed;
    }
    return wanted;
}

void ThumbnailPreviewCache::retain(QObject* consumer, const QSet<QString>& keys)
{
    if (keys.isEmpty()) m_completed.remove(consumer);
    const QList<QSharedPointer<Job>> jobs = m_jobs.values();
    for (const QSharedPointer<Job>& job : jobs)
    {
        if (!keys.contains(job->key)) job->observers.remove(consumer);
        job->priority = INT_MAX;
        for (const Observer& observer : job->observers) job->priority = qMin(job->priority, observer.priority);
        if (job->observers.isEmpty() && job->state == 0)
        {
            if (job->trace) job->trace->record(QStringLiteral(u"\u6392\u961f\u7f29\u7565\u4efb\u52a1\u53d6\u6d88"));
            finish(job);
        }
        else if (job->observers.isEmpty() && !job->overview) job->cancelled.store(true);
    }
    schedule();
}

void ThumbnailPreviewCache::schedule()
{
    if (m_stopping) return;
    while (true)
    {
        QSharedPointer<Job> next;
        for (const QSharedPointer<Job>& job : m_jobs)
        {
            if (job->state != 0 || job->observers.isEmpty()) continue;
            if (job->overview ? m_activeOverviews >= 2 : m_activeDetails >= 2) continue;
            if (next.isNull() || job->priority < next->priority || (job->priority == next->priority && job->serial < next->serial)) next = job;
        }
        if (next.isNull()) break;
        if (next->trace) next->trace->record(QStringLiteral(u"\u7f29\u7565\u4efb\u52a1\u6d3e\u53d1"), next->trace->nanoseconds(),
            QStringLiteral(u"\u4f18\u5148\u7ea7=%1 \u6d3b\u52a8\u7ec6\u8282\u4efb\u52a1=%2 \u603b\u4efb\u52a1=%3").arg(next->priority).arg(m_activeDetails).arg(m_jobs.size()));
        next->state = 1; next->active = true;
        if (next->overview) ++m_activeOverviews; else ++m_activeDetails;
        QFutureWatcher<Result>* watcher = new QFutureWatcher<Result>(this);
        connect(watcher, &QFutureWatcher<Result>::finished, this, [this, watcher, next]()
        {
            next->result = watcher->result(); watcher->deleteLater();
            if (next->trace) next->trace->record(QStringLiteral(u"\u7f29\u7565\u7ed3\u679c\u5230\u8fbe\u754c\u9762"), next->trace->nanoseconds() - next->workerDoneNs,
                QStringLiteral(u"\u89e3\u7801\u6210\u529f=%1 \u5df2\u53d6\u6d88=%2 \u9519\u8bef=%3").arg(next->result.decoded).arg(next->cancelled.load()).arg(next->result.error));
            ++m_batches; m_decoded += next->result.decoded;
            if (m_stopping || next->generation != m_generation || m_jobs.value(next->key) != next)
            {
                finish(next); schedule(); return;
            }
            next->state = 2;
            if (!next->result.error.isEmpty())
            {
                m_failedUntil.insert(next->key, m_clock.elapsed() + 2000);
                if (next->trace) next->trace->record(QStringLiteral(u"\u7f29\u7565\u56fe\u6279\u91cf\u52a0\u8f7d\u5931\u8d25"), -1, next->result.error);
            }
            if (!m_publishTimer.isActive()) m_publishTimer.start(0);
        });
        watcher->setFuture(QtConcurrent::run(&m_pool, [this,next]() { return decode(next); }));
    }
}

void ThumbnailPreviewCache::notify(const QSharedPointer<Job>& job)
{
    const QList<Observer> observers = job->observers.values();
    for (const Observer& observer : observers)
        if (!observer.consumer.isNull()) observer.callback();
}

void ThumbnailPreviewCache::publish()
{
    if (m_stopping) return;
    QElapsedTimer budget; budget.start();
    while (budget.elapsed() < 4)
    {
        QSharedPointer<Job> next;
        for (const QSharedPointer<Job>& job : m_jobs)
            if (job->state == 2 && (next.isNull() || job->priority < next->priority || (job->priority == next->priority && job->serial < next->serial))) next = job;
        if (next.isNull()) break;
        if (next->overview)
        {
            if (!next->result.overview.isNull())
            {
                const QPixmap pix = QPixmap::fromImage(next->result.overview);
                const qint64 cost = qint64(pix.width()) * pix.height() * qMax(1,pix.depth()/8);
                m_overviews.insert(next->key, new QPixmap(pix), int(qMin<qint64>(INT_MAX,qMax<qint64>(1,(cost+1023)/1024))));
            }
            finish(next); notify(next);
        }
        else
        {
            while (next->publishIndex < next->result.tiles.size() && budget.elapsed() < 4)
            {
                QElapsedTimer conversion;
                if (next->trace) conversion.start();
                const QPair<QPoint,QImage>& tile = next->result.tiles[next->publishIndex++];
                const QString key = tileKey(*next->database, tile.first, next->adjustments);
                const QPixmap pix = QPixmap::fromImage(tile.second);
                storeVisibleTile(key, pix);
                m_loader->storePreviewTile(key, pix);
                if (next->trace) next->publishNs += conversion.nsecsElapsed();
            }
            if (next->publishIndex == next->result.tiles.size())
            {
                if (next->trace)
                {
                    next->trace->record(QStringLiteral(u"\u7f29\u7565QPixmap\u8f6c\u6362\u4e0e\u7f13\u5b58"), next->publishNs,
                        QStringLiteral(u"\u53d1\u5e03\u5757\u6570=%1").arg(next->publishIndex));
                    next->trace->record(QStringLiteral(u"\u7f29\u7565\u6279\u6b21\u53d1\u5e03\u5b8c\u6210"), -1,
                        QStringLiteral(u"\u5df2\u53d6\u6d88=%1").arg(next->cancelled.load()));
                }
                // 已解码记录只在本次订阅中消费，避免小预算导致缓存淘汰后循环重读。
                for (const Observer& observer : next->observers)
                {
                    if (observer.consumer.isNull()) continue;
                    for (const QPair<QPoint,QImage>& tile : next->result.tiles)
                        m_completed[observer.consumer.data()].insert(tileKey(*next->database,tile.first,next->adjustments));
                }
                // 缺失或损坏的细节块延迟重试；概览仍然完整保留。
                for (const QPoint& cell : next->cells)
                {
                    const QString key = tileKey(*next->database,cell,next->adjustments);
                    bool decoded = false;
                    for (const QPair<QPoint,QImage>& tile : next->result.tiles) if (tile.first==cell) decoded=true;
                    if (!decoded && !next->cancelled.load()) m_failedUntil.insert(key,m_clock.elapsed()+2000);
                }
                finish(next);
            }
            notify(next);
        }
    }
    for (const QSharedPointer<Job>& job : m_jobs)
        if (job->state == 2 && !m_publishTimer.isActive()) m_publishTimer.start(0);
    schedule();
}

void ThumbnailPreviewCache::finish(const QSharedPointer<Job>& job)
{
    if (m_jobs.value(job->key) == job)
    {
        m_jobs.remove(job->key);
        for (const QPoint& cell : job->cells)
        {
            const QString key = tileKey(*job->database,cell,job->adjustments);
            if (m_tileJobs.value(key) == job->key) m_tileJobs.remove(key);
        }
    }
    if (job->active)
    {
        if (job->overview) --m_activeOverviews; else --m_activeDetails;
        job->active = false;
    }
}

void ThumbnailPreviewCache::setMemoryLimit(qint64 bytes)
{
    m_overviews.setMaxCost(int(qMin<qint64>(INT_MAX,qMax<qint64>(1,bytes/1024))));
}

qint64 ThumbnailPreviewCache::residentBytes() const
{
    return qint64(m_overviews.totalCost()) * 1024 + visibleBytes();
}

QString ThumbnailPreviewCache::statistics() const
{
    int queued=0;
    for (const QSharedPointer<Job>& job : m_jobs) if (job->state==0) ++queued;
    return QStringLiteral("overviewKiB=%1 batches=%2 decoded=%3 overviewHits=%4 detailHits=%5 activeOverview=%6 activeDetail=%7 queued=%8 visibleKiB=%9 visibleConsumers=%10")
        .arg(m_overviews.totalCost()).arg(m_batches).arg(m_decoded).arg(m_overviewHits).arg(m_tileHits)
        .arg(m_activeOverviews).arg(m_activeDetails).arg(queued).arg((visibleBytes()+1023)/1024).arg(m_visibleKeys.size());
}

void ThumbnailPreviewCache::clear()
{
    ++m_generation; m_publishTimer.stop(); m_overviews.clear(); m_tileJobs.clear(); m_failedUntil.clear();
    const QList<QSharedPointer<Job>> jobs=m_jobs.values();
    for (const QSharedPointer<Job>& job : jobs)
    {
        job->cancelled.store(true);
        if (job->state!=1) finish(job);
    }
    m_jobs.clear(); m_completed.clear(); m_visibleKeys.clear(); m_visibleTiles.clear();
}

void ThumbnailPreviewCache::shutdown()
{
    if (m_stopping) return;
    m_stopping = true;
    clear();
    m_pool.waitForDone();
}

quint64 ThumbnailPreviewCache::generation() const
{
    return m_generation;
}

QSet<QString> ThumbnailPreviewCache::takeCompleted(QObject* consumer)
{
    return m_completed.take(consumer);
}

ThumbnailPreviewCache::Result ThumbnailPreviewCache::decode(const QSharedPointer<Job>& next) const
{
    Result result;
    const RoadLoadTrace* trace = next->trace.data();
    if (trace) trace->record(QStringLiteral(u"\u7f29\u7565\u5de5\u4f5c\u7ebf\u7a0b\u5f00\u59cb"), trace->nanoseconds(), QStringLiteral(u"\u5305\u542b\u6392\u961f\u548c\u7ebf\u7a0b\u8c03\u5ea6\u7b49\u5f85"));
    RoadLoadSpan workerSpan(trace, QStringLiteral(u"\u7f29\u7565\u540e\u53f0\u5904\u7406\u603b\u8ba1"));
    if(next->cancelled.load())
    {
        if (trace) { trace->record(QStringLiteral(u"\u7f29\u7565\u4efb\u52a1\u5f00\u59cb\u524d\u53d6\u6d88")); next->workerDoneNs = trace->nanoseconds(); }
        return result;
    }
    const QSize size = next->database->totalSize();
    const QList<ThumbnailTileData> data = next->overview
        ? next->database->readRange(0,next->database->geometry()->columns()-1,0,next->database->geometry()->rows()-1)
        : next->database->readCells(next->cells, trace);
    if (next->overview && data.size() != qint64(next->database->geometry()->columns()) * next->database->geometry()->rows())
    {
        result.error = QStringLiteral(u"\u6982\u89c8\u56fe\u5757\u6570\u91cf\u4e0d\u5b8c\u6574\uff1a") + next->key; return result;
    }
    qint64 decodeNs = 0, adjustNs = 0, pixels = 0, compressedBytes = 0;
    QElapsedTimer step;
    QImage canvas;
    if (next->overview)
    {
        canvas = QImage(next->targetSize, QImage::Format_RGB32);
        if (canvas.isNull()) { result.error = QStringLiteral(u"\u6982\u89c8\u5185\u5b58\u5206\u914d\u5931\u8d25"); return result; }
        canvas.fill(QColor(50,50,50));
    }
    QPainter painter;
    if (next->overview)
    {
        painter.begin(&canvas);
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
        painter.scale(canvas.width()/qreal(size.width()), canvas.height()/qreal(size.height()));
    }
    for (const ThumbnailTileData& tile : data)
    {
        if (next->cancelled.load()) break;
        QImage image;
        if (trace) step.start();
        if (next->overview)
        {
            QBuffer buffer;
            buffer.setData(tile.data);
            buffer.open(QIODevice::ReadOnly);
            QImageReader reader(&buffer);
            const QRectF rect = next->database->tileRect(tile.col,tile.row);
            const QSize desired(qMax(1,qCeil(rect.width()*canvas.width()/size.width())),
                qMax(1,qCeil(rect.height()*canvas.height()/size.height())));
            const QSize native = reader.size();
            if (native.isValid() && native.width()>desired.width() && native.height()>desired.height())
                // 保留极窄图块，避免缩放取整为零后使整个概览解码失败。
                reader.setScaledSize(native.scaled(desired,Qt::KeepAspectRatio).expandedTo(QSize(1, 1)));
            image = reader.read();
        }
        else image = QImage::fromData(tile.data);
        if (trace) { decodeNs += step.nsecsElapsed(); compressedBytes += tile.data.size(); }
        if (image.isNull())
        {
            result.error = QStringLiteral(u"\u56fe\u5757\u89e3\u7801\u5931\u8d25\uff1a%1 (%2,%3)").arg(next->key).arg(tile.col).arg(tile.row);
            if (next->overview) break;
            continue;
        }
        ++result.decoded;
        if (trace) pixels += qint64(image.width()) * image.height();
        if (next->overview) painter.drawImage(next->database->tileRect(tile.col,tile.row), image, image.rect());
        else
        {
            if (trace) step.restart();
            m_loader->adjustThumbnailImage(image, next->adjustments);
            if (trace) adjustNs += step.nsecsElapsed();
            result.tiles.append(qMakePair(QPoint(tile.col,tile.row), image));
        }
    }
    if (next->overview)
    {
        painter.end();
        if (result.error.isEmpty() && !next->cancelled.load())
        {
            m_loader->adjustThumbnailImage(canvas, next->adjustments);
            result.overview = canvas;
        }
    }
    if (trace)
    {
        trace->record(QStringLiteral(u"\u7f29\u7565\u56fe\u7247\u89e3\u7801"), decodeNs,
            QStringLiteral(u"\u6210\u529f=%1 \u8bfb\u53d6\u5757\u6570=%2 \u50cf\u7d20=%3 \u538b\u7f29\u5b57\u8282=%4").arg(result.decoded).arg(data.size()).arg(pixels).arg(compressedBytes));
        trace->record(QStringLiteral(u"\u7f29\u7565\u4eae\u5ea6\u5904\u7406"), adjustNs, QStringLiteral(u"\u4eae\u5ea6=%1").arg(next->adjustments));
        workerSpan.finish(QStringLiteral(u"\u5df2\u53d6\u6d88=%1 \u9519\u8bef=%2").arg(next->cancelled.load()).arg(result.error));
        next->workerDoneNs = trace->nanoseconds();
    }
    return result;

}
