#include "../include/hnRoadBrowseCache.h"
#include "../include/ThumbnailTileDatabase.h"
#include "hnImageBrightnessAdjustment.h"
#include <QBuffer>
#include <QCoreApplication>
#include <QDateTime>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QImageReader>
#include <QMutexLocker>
#include <QSqlError>
#include <QThread>
#include <QtConcurrent>
#include <climits>

hnRoadBrowseCache::Job::Job() : brightness(0), serial(0), active(false), cancelled(false)
{
}

hnRoadBrowseCache* hnRoadBrowseCache::instance()
{
    // 生命周期延续到进程结束，由 SDK 退出流程显式关闭线程池。
    static hnRoadBrowseCache* cache = new hnRoadBrowseCache;
    return cache;
}

hnRoadBrowseCache::hnRoadBrowseCache() : QObject(), m_previews(300 * 1024), m_jobs(), m_owners(),
    m_readPool(), m_writePool(), m_stampMutex(), m_stamps(), m_writing(), m_pendingWrites(),
    m_serial(0), m_active(0), m_stopping(false)
{
    m_readPool.setMaxThreadCount(2);
    m_writePool.setMaxThreadCount(1);
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &hnRoadBrowseCache::shutdown);
}

hnRoadBrowseCache::~hnRoadBrowseCache()
{
    shutdown();
}

QString hnRoadBrowseCache::physicalStamp(const QString& path) const
{
    QFileInfo file(path), wal(path + QStringLiteral("-wal"));
    return QStringLiteral("%1|%2|%3|%4|%5").arg(file.exists()).arg(file.size())
        .arg(file.lastModified().toMSecsSinceEpoch()).arg(qMax(qint64(0), wal.size()))
        .arg(wal.size() > 0 ? wal.lastModified().toMSecsSinceEpoch() : 0);
}

QString hnRoadBrowseCache::sourceStamp(const QString& path) const
{
    // 只把本软件写入派生缓存导致的变化视为同一版本，外部文件变化仍会失效。
    QMutexLocker lock(&m_stampMutex);
    if (m_writing.contains(path)) return m_writing.value(path);
    QString stamp = physicalStamp(path);
    auto found = m_stamps.constFind(path);
    if (found != m_stamps.constEnd() && found.value().first == stamp) return found.value().second;
    return stamp;
}

QByteArray hnRoadBrowseCache::read(const QString& path, const QString& kind, const QSize& size, int tileSize) const
{
    // 旧图片库没有专用表时直接返回缺失；只查询当前图片，不扫描整个工程。
    QByteArray bytes;
    QString connection = QUuid::createUuid().toString();
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(path);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=100"));
        if (db.open())
        {
            QSqlQuery query(db);
            query.prepare(QStringLiteral("SELECT c.data FROM hn_road_viewer_cache c JOIN hn_road_viewer_state s ON s.id=1 AND c.revision=s.revision WHERE c.kind=? AND c.version=1 AND c.width=? AND c.height=? AND (?=0 OR c.tile_size=?) AND length(c.data)<=33554432"));
            query.addBindValue(kind); query.addBindValue(size.width()); query.addBindValue(size.height());
            query.addBindValue(tileSize); query.addBindValue(tileSize);
            if (query.exec() && query.next()) bytes = query.value(0).toByteArray();
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
    return bytes;
}

void hnRoadBrowseCache::save(const QString& path, const QString& kind, const QSize& size, int tileSize,
    const QByteArray& bytes, const QString& expectedStamp)
{
    // 编码结果只提交一次，所有库共用一个写线程，不阻塞界面或预览解码线程。
    if (bytes.isEmpty()) return;
    QString pending = path + QLatin1Char('|') + kind;
    {
        QMutexLocker lock(&m_stampMutex);
        if (m_stopping || m_pendingWrites.contains(pending)) return;
        m_pendingWrites.insert(pending);
    }
    QtConcurrent::run(&m_writePool, [this, path, kind, size, tileSize, bytes, expectedStamp, pending]()
    {
        write(path, kind, size, tileSize, bytes, expectedStamp);
        QMutexLocker lock(&m_stampMutex);
        m_pendingWrites.remove(pending);
    });
}

void hnRoadBrowseCache::savePreview(const QString& path,const QSize& size,int tileSize,const QImage& image,const QString& expectedStamp)
{
    // PNG 压缩也放到写线程，完整预览可先显示，不必等待磁盘缓存编码完成。
    QString pending=path+QStringLiteral("|preview");
    {
        QMutexLocker lock(&m_stampMutex);
        if(m_stopping || m_pendingWrites.contains(pending))return;
        m_pendingWrites.insert(pending);
    }
    QtConcurrent::run(&m_writePool,[this,path,size,tileSize,image,expectedStamp,pending]()
    {
        QByteArray bytes;QBuffer buffer(&bytes);buffer.open(QIODevice::WriteOnly);
        if(image.save(&buffer,"PNG"))write(path,QStringLiteral("preview"),size,tileSize,bytes,expectedStamp);
        QMutexLocker lock(&m_stampMutex);m_pendingWrites.remove(pending);
    });
}

void hnRoadBrowseCache::write(const QString& path, const QString& kind, const QSize& size, int tileSize,
    const QByteArray& bytes, const QString& expectedStamp)
{
    // 短事务只写缓存表；源表触发器维护修订号，修改原图或参数后旧缓存自动失效。
    auto trace=RoadLoadTrace::begin(path,QStringLiteral(u"\u7f13\u5b58\u5199\u56de"),kind);
    QString connection = QUuid::createUuid().toString();
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(path);
        db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=100"));
        if (QFileInfo::exists(path) && db.open())
        {
            QSqlQuery query(db);
            bool locked = false;
            for (int attempt = 0; attempt < 3 && !locked; attempt++)
            {
                locked = query.exec(QStringLiteral("BEGIN IMMEDIATE"));
                if (!locked) QThread::msleep(50);
            }
            if (locked)
            {
                bool valid = sourceStamp(path) == expectedStamp;
                if(trace)trace->record(QStringLiteral(u"\u5199\u56de\u6e90\u7248\u672c\u68c0\u67e5"),-1,QString::number(valid));
                if (valid)
                {
                    QMutexLocker lock(&m_stampMutex);
                    m_writing.insert(path, expectedStamp);
                    if(trace)trace->record(QStringLiteral(u"\u5df2\u767b\u8bb0\u81ea\u8eab\u5199\u56de"));
                }
                valid = valid && query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS hn_road_viewer_state(id INTEGER PRIMARY KEY CHECK(id=1),revision INTEGER NOT NULL)"));
                valid = valid && query.exec(QStringLiteral("INSERT OR IGNORE INTO hn_road_viewer_state VALUES(1,0)"));
                valid = valid && query.exec(QStringLiteral("CREATE TABLE IF NOT EXISTS hn_road_viewer_cache(kind TEXT PRIMARY KEY,version INTEGER NOT NULL,width INTEGER NOT NULL,height INTEGER NOT NULL,tile_size INTEGER NOT NULL,revision INTEGER NOT NULL,data BLOB NOT NULL)"));
                if(trace)trace->record(QStringLiteral(u"\u7f13\u5b58\u8868\u521b\u5efa\u5b8c\u6210"),-1,query.lastError().text());
                QStringList tables = db.tables();
                if(trace)trace->record(QStringLiteral(u"\u6e90\u8868\u679a\u4e3e\u5b8c\u6210"));
                QStringList watchedTables;watchedTables << QStringLiteral("tiles") << QStringLiteral("thumbnail_s_16") << QStringLiteral("thumbnail") << QStringLiteral("info") << QStringLiteral("setting");
                QStringList events;events << QStringLiteral("INSERT") << QStringLiteral("UPDATE") << QStringLiteral("DELETE");
                for (const QString& table : watchedTables)
                {
                    if (!tables.contains(table)) continue;
                    for (const QString& event : events)
                    {
                        if (!valid) break;
                        valid = query.exec(QStringLiteral("CREATE TRIGGER IF NOT EXISTS hn_road_viewer_%1_%2 AFTER %2 ON [%1] BEGIN UPDATE hn_road_viewer_state SET revision=revision+1 WHERE id=1; END").arg(table, event));
                    }
                }
                if (valid)
                {
                    query.prepare(QStringLiteral("INSERT OR REPLACE INTO hn_road_viewer_cache SELECT ?,1,?,?,?,revision,? FROM hn_road_viewer_state WHERE id=1"));
                    query.addBindValue(kind); query.addBindValue(size.width()); query.addBindValue(size.height());
                    query.addBindValue(tileSize); query.addBindValue(bytes);
                    valid = query.exec();
                }
                if(trace && !valid)trace->record(QStringLiteral(u"\u7f13\u5b58\u5199\u56de\u5931\u8d25"),-1,query.lastError().text());
                query.finish();
                // DELETE 日志模式下，正在读缩略切片的连接可能短暂阻挡提交。
                // 仅写线程有限重试提交，保留当前结果，不在界面等待锁。
                bool committed=false;
                QString commitError;
                for(int attempt=0;valid && attempt<4;attempt++)
                {
                    committed=query.exec(QStringLiteral("COMMIT"));
                    if(committed)break;
                    commitError=query.lastError().text();
                    QString code=query.lastError().nativeErrorCode();
                    query.finish();
                    if(code!=QStringLiteral("5") && code!=QStringLiteral("6"))break;
                    QThread::msleep(50);
                }
                if(!committed)query.exec(QStringLiteral("ROLLBACK"));
                if(trace)trace->record(QStringLiteral(u"\u7f13\u5b58\u5199\u56de\u4e8b\u52a1\u5b8c\u6210"),-1,committed?QStringLiteral(u"\u6210\u529f"):commitError);
                query.finish();
                db.close();
                QMutexLocker lock(&m_stampMutex);
                if (m_writing.contains(path))
                {
                    m_stamps.insert(path, qMakePair(physicalStamp(path), expectedStamp));
                    m_writing.remove(path);
                }
            }
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
}

QString hnRoadBrowseCache::key(const QString& path, const QSize& size, int brightness) const
{
    return path + QLatin1Char('|') + sourceStamp(path) + QStringLiteral("|%1x%2|%3").arg(size.width()).arg(size.height()).arg(brightness);
}

QPixmap hnRoadBrowseCache::preview(const QString& path, const QSize& size, int brightness)
{
    QPixmap* pix = m_previews.object(key(path, size, brightness));
    if (pix) return *pix;
    return QPixmap();
}

void hnRoadBrowseCache::request(const QString& path, const QSize& size, int brightness, QObject* owner,
    const Callback& callback, int priority)
{
    if (m_stopping || !owner) return;
    if(path.isEmpty() || size.isEmpty()){callback(QPixmap());return;}
    QPixmap pix = preview(path, size, brightness);
    if (!pix.isNull()) { callback(pix); return; }
    QString cacheKey = key(path, size, brightness);
    auto job = m_jobs.value(cacheKey);
    if (job.isNull())
    {
        if (m_jobs.size() >= 64) return;
        job.reset(new Job);
        job->path = path; job->key = cacheKey; job->size = size; job->brightness = brightness;
        job->stamp = sourceStamp(path); job->serial = ++m_serial;
        m_jobs.insert(cacheKey, job);
    }
    Observer observer; observer.owner = owner; observer.callback = callback; observer.priority = priority;
    job->observers.insert(owner, observer);
    if (!m_owners.contains(owner))
    {
        m_owners.insert(owner);
        connect(owner, &QObject::destroyed, this, [this, owner]() { cancel(owner); m_owners.remove(owner); });
    }
    schedule();
}

void hnRoadBrowseCache::cancel(QObject* owner)
{
    for (const auto& job : m_jobs.values())
    {
        job->observers.remove(owner);
        if (job->observers.isEmpty())
        {
            job->cancelled.store(true);
            m_jobs.remove(job->key);
        }
    }
}

void hnRoadBrowseCache::schedule()
{
    while (!m_stopping && m_active < 2)
    {
        QSharedPointer<Job> next;
        int best = INT_MAX;
        for (const auto& job : m_jobs)
        {
            int priority = INT_MAX;
            for (const Observer& observer : job->observers)
                if (!observer.owner.isNull()) priority = qMin(priority, observer.priority);
            if (!job->active && priority < INT_MAX && (next.isNull() || priority < best || (priority == best && job->serial > next->serial)))
            { next = job; best = priority; }
        }
        if (next.isNull()) return;
        next->active = true; m_active++;
        QFutureWatcher<QImage>* watcher = new QFutureWatcher<QImage>(this);
        connect(watcher, &QFutureWatcher<QImage>::finished, this, [this, watcher, next]()
        {
            QImage image = watcher->result(); watcher->deleteLater(); m_active--;
            if (m_jobs.value(next->key) == next) m_jobs.remove(next->key);
            if (!m_stopping && !next->cancelled.load() && sourceStamp(next->path) == next->stamp)
            {
                QPixmap pix = QPixmap::fromImage(image);
                if (!pix.isNull()) m_previews.insert(next->key, new QPixmap(pix), int((qint64(pix.width()) * pix.height() * 4 + 1023) / 1024));
                for (const Observer& observer : next->observers.values())
                    if (!observer.owner.isNull()) observer.callback(pix);
            }
            schedule();
        });
        watcher->setFuture(QtConcurrent::run(&m_readPool, [this, next]() { return load(next); }));
    }
}

QImage hnRoadBrowseCache::load(const QSharedPointer<Job>& job)
{
    // 缓存、已有整图、切片拼图依次回退；完整图像准备好后只发布一次。
    auto trace = RoadLoadTrace::begin(job->path, QStringLiteral(u"\u5b8c\u6574\u9884\u89c8"));
    RoadLoadSpan total(trace.data(), QStringLiteral(u"\u5b8c\u6574\u9884\u89c8\u540e\u53f0\u51c6\u5907"));
    QByteArray saved = read(job->path, QStringLiteral("preview"), job->size, 0);
    QImage canvas;
    if(!saved.isEmpty())
    {
        QBuffer buffer(&saved);buffer.open(QIODevice::ReadOnly);QImageReader reader(&buffer);
        QSize stored=reader.size();
        // 持久化预览只接受有界尺寸，损坏缓存按缺失处理，禁止解码异常大图。
        if(stored.isValid() && stored.width()<=1024 && stored.height()<=4096)canvas=reader.read();
    }
    bool needsSave = canvas.isNull();
    double scale = qMin(1.0, qMin(1024.0 / job->size.width(), 4096.0 / job->size.height()));
    QSize target(qMax(1, qFloor(job->size.width() * scale)), qMax(1, qFloor(job->size.height() * scale)));
    int tileSize = 0;
    if (needsSave && !job->cancelled.load())
    {
        QString connection = QUuid::createUuid().toString();
        QByteArray whole;
        bool validInfo=false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(job->path); db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
            if (db.open())
            {
                QSqlQuery query(db);
                QMap<QString, QString> info;
                if (query.exec(QStringLiteral("SELECT key,value FROM info")))
                    while (query.next()) info.insert(query.value(0).toString(), query.value(1).toString());
                validInfo=QSize(info.value(QStringLiteral("width")).toInt(), info.value(QStringLiteral("height")).toInt()) == job->size;
                tileSize = info.value(QStringLiteral("tileSize")).toInt();
                if (query.exec(QStringLiteral("SELECT data FROM thumbnail LIMIT 1")) && query.next()) whole = query.value(0).toByteArray();
            }
            db.close();
        }
        QSqlDatabase::removeDatabase(connection);
        if(!validInfo)return QImage();
        if (!whole.isEmpty())
        {
            QBuffer buffer(&whole); buffer.open(QIODevice::ReadOnly);
            QImageReader reader(&buffer);
            QSize native = reader.size();
            if (native.isValid()) reader.setScaledSize(native.scaled(target, Qt::KeepAspectRatio).expandedTo(QSize(1, 1)));
            canvas = reader.read();
            if (trace) trace->record(QStringLiteral(u"\u4f7f\u7528\u5df2\u6709\u6574\u56fe\u7f29\u7565\u56fe"));
        }
        if (canvas.isNull() && tileSize > 0 && !job->cancelled.load())
        {
            auto geometry = TileDatabaseGeometry::acquire(job->path, job->size, tileSize, true, trace.data());
            if (!geometry->isValid()) return QImage();
            ThumbnailTileDatabase database(job->path, job->size, tileSize, geometry, true, trace.data());
            if (!database.isValid()) return QImage();
            auto cells = database.readRange(0, geometry->columns() - 1, 0, geometry->rows() - 1);
            if (cells.size() != qint64(geometry->columns()) * geometry->rows()) return QImage();
            canvas = QImage(target, QImage::Format_RGB32);
            if (canvas.isNull()) return QImage();
            canvas.fill(Qt::black);
            QPainter painter(&canvas); painter.setRenderHint(QPainter::SmoothPixmapTransform);
            painter.scale(canvas.width() / qreal(job->size.width()), canvas.height() / qreal(job->size.height()));
            QSet<quint64> seen;
            for (const auto& cell : cells)
            {
                quint64 index=(quint64(quint32(cell.col))<<32)|quint32(cell.row);
                QRectF rect = geometry->tileRect(cell.col, cell.row);
                if (job->cancelled.load() || seen.contains(index) || rect.isEmpty()) return QImage();
                seen.insert(index);
                QBuffer buffer; buffer.setData(cell.data); buffer.open(QIODevice::ReadOnly);
                QImageReader reader(&buffer);
                QSize native = reader.size();
                QSize wanted(qMax(1, qCeil(rect.width() * scale)), qMax(1, qCeil(rect.height() * scale)));
                // Qt 5.8 等比缩放极窄图块可能产生零边长，导致整张预览被放弃。
                if (native.isValid() && native.width() > wanted.width() && native.height() > wanted.height())
                    reader.setScaledSize(native.scaled(wanted, Qt::KeepAspectRatio).expandedTo(QSize(1, 1)));
                QImage image = reader.read();
                if (image.isNull()) return QImage();
                painter.drawImage(rect, image, image.rect());
            }
            painter.end();
            if (trace) trace->record(QStringLiteral(u"\u7f29\u7565\u5207\u7247\u5b8c\u6574\u62fc\u63a5"), -1, QStringLiteral(u"\u5757\u6570=%1").arg(cells.size()));
        }
    }
    if (job->cancelled.load() || sourceStamp(job->path) != job->stamp) return QImage();
    if (needsSave && !canvas.isNull())
    {
        savePreview(job->path,job->size,tileSize,canvas,job->stamp);
    }
    if (trace) trace->record(needsSave ? QStringLiteral(u"\u5b8c\u6574\u9884\u89c8\u9996\u6b21\u751f\u6210") : QStringLiteral(u"\u5b8c\u6574\u9884\u89c8\u6570\u636e\u5e93\u7f13\u5b58\u547d\u4e2d"));
    hnImageBrightnessAdjustment(job->brightness).apply(canvas);
    return canvas;
}

void hnRoadBrowseCache::waitForIdle()
{
    m_readPool.waitForDone();
    m_writePool.waitForDone();
}

void hnRoadBrowseCache::shutdown()
{
    {
        QMutexLocker lock(&m_stampMutex);
        if (m_stopping) return;
        m_stopping = true;
    }
    for (const auto& job : m_jobs) job->cancelled.store(true);
    m_readPool.waitForDone(); m_writePool.waitForDone();
    m_jobs.clear(); m_previews.clear();
}
