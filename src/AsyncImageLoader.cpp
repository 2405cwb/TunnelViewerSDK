#include "TileGeometryLoader.h"
#include "AsyncImageLoader.h"
#include "hnImageBrightnessAdjustment.h"
#include "ThumbnailPreviewCache.h"
#include <QRunnable>
#include <QCoreApplication>
#include <QThread>
#include <QFileInfo>
#include <QDateTime>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QVariant>
#include <QImageReader>
#include <QBuffer>
#include <QMutexLocker>
#include <QDebug>
#include <climits>

class TileDecodeJob : public QRunnable
{
public:
    TileDecodeJob(AsyncImageLoader* loader,
        const QSharedPointer<AsyncImageLoader::Request>& request)
        : m_loader(loader), m_request(request)
    {
    }
    void run() override
    {
        m_loader->decode(m_request);
    }
private:
    AsyncImageLoader* m_loader;
    QSharedPointer<AsyncImageLoader::Request> m_request;
};

#include "AsyncImageLoader.h"
#include "ThumbnailPreviewCache.h"
#include <QtConcurrent>
#include <QThread>
#include <QMetaObject>
#include <QApplication>
#include <QDebug>
#include <QDir>
#include <QImageReader>
#include <QBuffer>
#include <QTimer>
#include <QPointer>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QHash>
#include <QList>
#include <QFileInfo>
#include <QSharedPointer>

#include <opencv2/imgproc.hpp>

#include <stdexcept>
#include <climits>

namespace {
	const int kMaxSqlConnectionsPerThread = 32;


	bool isTileDatabasePath(const QString& path)
	{
		return QFileInfo(path).suffix().compare("db", Qt::CaseInsensitive) == 0;
	}

	QImage loadImageFromFile(const QString& path, const QSize& targetSize)
	{
		QImageReader reader(path);
		reader.setAutoTransform(true);
		if (targetSize.isValid()) {
			const QSize srcSize = reader.size();
			if (srcSize.isValid()) {
				reader.setScaledSize(srcSize.scaled(targetSize, Qt::KeepAspectRatio));
			}
		}
		return reader.read();
	}

	void applyImageAdjustments(QImage& img, int br, int contrast, int sharpen)
	{
		br = qBound(-100, br, 100);
		contrast = qBound(0, contrast, 200);
		sharpen = qBound(0, sharpen, 100);
		if (img.isNull() || (br == 0 && contrast == 100 && sharpen == 0)) return;
		if (img.format() != QImage::Format_RGB888) {
			img = img.convertToFormat(QImage::Format_RGB888);
		}
		const double contrastFactor = contrast / 100.0;
		for (int y = 0; y < img.height(); ++y) {
			uchar* row = img.scanLine(y);
			for (int x = 0; x < img.width() * 3; ++x) {
				row[x] = static_cast<uchar>(qBound(0,
					qRound((row[x] - 128) * contrastFactor + 128 + br), 255));
			}
		}
		if (sharpen == 0 || img.width() < 3 || img.height() < 3) return;
		cv::Mat source(img.height(), img.width(), CV_8UC3, img.bits(), img.bytesPerLine());
		cv::Mat blurred;
		cv::GaussianBlur(source, blurred, cv::Size(), 1.2, 1.2, cv::BORDER_REPLICATE);
		const double amount = sharpen * 3.0 / 100.0;
		cv::addWeighted(source, 1.0 + amount, blurred, -amount, 0.0, source);
	}

	QSqlDatabase databaseForCurrentThread(const QString& dbPath, const QString& prefix)
	{
		static thread_local QHash<QString, QString> connectionNames;
		static thread_local QList<QString> lruKeys;

		const QString cacheKey = QString("%1|%2").arg(prefix, dbPath);
		QString connName = connectionNames.value(cacheKey);
		if (connName.isEmpty()) {
			while (connectionNames.size() >= kMaxSqlConnectionsPerThread && !lruKeys.isEmpty()) {
				const QString oldKey = lruKeys.takeFirst();
				const QString oldConnName = connectionNames.take(oldKey);
				if (!oldConnName.isEmpty() && QSqlDatabase::contains(oldConnName)) {
					{
						QSqlDatabase oldDb = QSqlDatabase::database(oldConnName);
						oldDb.close();
					}
					QSqlDatabase::removeDatabase(oldConnName);
				}
			}

			connName = QString("%1_%2_%3")
				.arg(prefix)
				.arg((quintptr)QThread::currentThreadId())
				.arg(qHash(dbPath));
			connectionNames.insert(cacheKey, connName);
		}

		lruKeys.removeAll(cacheKey);
		lruKeys.append(cacheKey);

		QSqlDatabase db;
		if (QSqlDatabase::contains(connName)) {
			db = QSqlDatabase::database(connName);
		}
		else {
			db = QSqlDatabase::addDatabase("QSQLITE", connName);
			db.setDatabaseName(dbPath);
			db.setConnectOptions("QSQLITE_OPEN_READONLY;PRAGMA mmap_size=268435456;");
		}

		if (!db.isOpen()) {
			db.open();
		}
		return db;
	}
}

// 单例入口，所有图层共享缓存和线程池。
AsyncImageLoader* AsyncImageLoader::instance()
{
	static AsyncImageLoader inst;
	return &inst;
}

// 初始化两套缓存：高清图一套，缩略图一套，避免互相挤掉。
AsyncImageLoader::AsyncImageLoader()
    : m_previewCache(), m_thumbnailBudget(500LL*1024*1024), m_nextSerial(0), m_imageActive(0), m_thumbnailActive(0),
      m_stopping(false), m_traceEnabled(qgetenv("HN_TILE_TRACE") == "1"),
      m_cacheHits(0), m_deduplicated(0), m_decoded(0), m_discarded(0),
      m_failed(0), m_readMs(0), m_decodeMs(0), m_publishMs(0)
{
    // 缓存按 KiB 计费，QPixmap 的共享引用不会在命中时复制整张图片。
    m_cache.setMaxCost(1000 * 1024);
    m_thumbnailCache.setMaxCost(500 * 1024);
    m_imageThreadPool.setMaxThreadCount(3);
    m_thumbThreadPool.setMaxThreadCount(2);
    m_processTimer.setSingleShot(true);
    connect(&m_processTimer, &QTimer::timeout, this, &AsyncImageLoader::processRequests);
    m_traceTimer.start();
    connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &AsyncImageLoader::shutdown);
}

AsyncImageLoader::~AsyncImageLoader()
{
    shutdown();
}

void AsyncImageLoader::waitForIdle()
{
    m_imageThreadPool.waitForDone();
    m_thumbThreadPool.waitForDone();
    if (!m_geometryLoader.isNull()) m_geometryLoader->waitForIdle();
    if (!m_previewCache.isNull()) m_previewCache->waitForIdle();
    hnRoadBrowseCache::instance()->waitForIdle();
}

void AsyncImageLoader::shutdown()
{
    if (m_stopping) return;
    if (!m_geometryLoader.isNull()) m_geometryLoader->shutdown();
    if (!m_previewCache.isNull()) m_previewCache->shutdown();
    hnRoadBrowseCache::instance()->shutdown();
    m_stopping = true;
    m_processTimer.stop();
    // 不强行中断 SQLite/JPEG；等待最多五个已运行任务释放各自资源。
    m_imageThreadPool.waitForDone();
    m_thumbThreadPool.waitForDone();
    m_requests.clear();
    m_completions.clear();
    m_cache.clear();
    m_thumbnailCache.clear();
}

void AsyncImageLoader::setCacheMemoryLimits(qint64 imageBytes, qint64 thumbnailBytes)
{
    QMutexLocker locker(&m_mutex);
    const qint64 imageKiB = qMax<qint64>(1024, (imageBytes + 1023) / 1024);
    const qint64 thumbKiB = qMax<qint64>(1024, (thumbnailBytes + 1023) / 1024);
    m_cache.setMaxCost(static_cast<int>(qMin<qint64>(INT_MAX, imageKiB)));
    m_thumbnailBudget = thumbKiB * 1024;
    m_thumbnailCache.setMaxCost(static_cast<int>(qMin<qint64>(INT_MAX, m_previewCache.isNull() ? thumbKiB : thumbKiB*2/5)));
    if (!m_previewCache.isNull()) m_previewCache->setMemoryLimit(m_thumbnailBudget*3/5);
}

void AsyncImageLoader::setThumbnailThreadCount(int count)
{
    m_thumbThreadPool.setMaxThreadCount(qBound(1, count, 8));
}

void AsyncImageLoader::clearCaches()
{
    if (!m_previewCache.isNull()) m_previewCache->clear();
    QMutexLocker locker(&m_mutex);
    m_cache.clear();
    m_thumbnailCache.clear();
}

qint64 AsyncImageLoader::imageCacheBytesApprox() const
{
    QMutexLocker locker(&m_mutex);
    return static_cast<qint64>(m_cache.totalCost()) * 1024LL;
}

qint64 AsyncImageLoader::thumbnailCacheBytesApprox() const
{
    QMutexLocker locker(&m_mutex);
    return static_cast<qint64>(m_thumbnailCache.totalCost()) * 1024LL + (m_previewCache.isNull() ? 0 : m_previewCache->residentBytes());
}

// 保存亮度偏移值，后续新加载的图会按这个值处理。
void AsyncImageLoader::setImageAdjustments(int brightness, int contrast, int sharpen)
{
    if (m_brightness==qBound(-100,brightness,100) && m_contrast==qBound(0,contrast,200)
        && m_sharpen==qBound(0,sharpen,100)) return;
	m_brightness = qBound(-100, brightness, 100);
	m_contrast = qBound(0, contrast, 200);
	m_sharpen = qBound(0, sharpen, 100);
    emit sigImageAdjustmentsChanged();
    emit sigBrightnessChanged(m_brightness);
}

// 只查缓存，不做磁盘读取；绘制函数里调用它不会拖慢界面。
QPixmap AsyncImageLoader::getSyncThumbnail(const QString& pathUri)
{
	const int br = m_brightness;
	const int contrast = m_contrast;
	const int sharpen = m_sharpen;
	QString key = QString("%1_thumb_b_%2_c_%3_s_%4").arg(pathUri).arg(br).arg(contrast).arg(sharpen);

	QMutexLocker locker(&m_mutex);
	if (m_thumbnailCache.contains(key)) {
		return *m_thumbnailCache.object(key);
	}

	return QPixmap(); // 没找到就返回空
}

// 异步加载缩略图；数据库读 thumbnail 表，普通图片直接按目标尺寸读。
void AsyncImageLoader::retainThumbnailRequests(QObject* consumer, const QSet<QString>& paths)
{
    if (!consumer) return;
    bool first = false;
    {
        QMutexLocker locker(&m_mutex);
        first = !m_thumbnailConsumers.contains(consumer);
        m_thumbnailConsumers.insert(consumer, paths);
    }
    if (first)
        connect(consumer, &QObject::destroyed, this, [this, consumer]()
        {
            QMutexLocker locker(&m_mutex);
            m_thumbnailConsumers.remove(consumer);
        });
}

void AsyncImageLoader::requestThumbnail(const QString& pathUri, const QSize& targetSize)
{
    requestThumbnail(pathUri, targetSize, nullptr, 0);
}

void AsyncImageLoader::requestThumbnail(const QString& pathUri, const QSize& targetSize /*= QSize()*/, QObject* consumer, int priority)
{
    Q_UNUSED(priority);
    const QPointer<QObject> subscriber(consumer);
    const bool subscribed = consumer != nullptr;

	// 获取主线程当前亮度设置
	const int br = m_brightness;
	const int contrast = m_contrast;
	const int sharpen = m_sharpen;

	// 生成带亮度的唯一 Key，比如 "C:/xxx.db_thumb_br_20"
	QString key = QString("%1_thumb_b_%2_c_%3_s_%4").arg(pathUri).arg(br).arg(contrast).arg(sharpen);

	// 1. 查缓存，极速返回
	{
		QMutexLocker locker(&m_mutex);
		if (m_thumbnailCache.contains(key)) {
			QPixmap result = *m_thumbnailCache.object(key);
			QTimer::singleShot(0, this, [this, pathUri, result, br, contrast, sharpen]() {
                if (br!=m_brightness || contrast!=m_contrast || sharpen!=m_sharpen) return;
				emit sigThumbnailLoaded(pathUri, result);
				});
			return;
		}
	}

	// 2. 丢入专属的缩略图后台线程池
	// 核心修正 2：必须捕获当前亮度 br
	QtConcurrent::run(&m_thumbThreadPool, [this, pathUri, targetSize, key, br, contrast, sharpen, subscriber, subscribed]() {
        if (subscribed)
        {
            QMutexLocker locker(&m_mutex);
            if (subscriber.isNull() || !m_thumbnailConsumers.value(subscriber.data()).contains(pathUri)) return;
        }
		QImage img;

		const QStringList thumbParts = pathUri.split("|");
        const bool tiledThumb = thumbParts.size() >= 4 && thumbParts[3] == QStringLiteral("thumbnail_s_16");
		if (tiledThumb || isTileDatabasePath(pathUri)) {
			QSqlDatabase db = databaseForCurrentThread(tiledThumb ? thumbParts[0] : pathUri, "ThumbConn");

			// 数据库切片源走 thumbnail 表，这是老项目最快的路径。
			if (db.isOpen()) {
				QSqlQuery query(db);
				if (tiledThumb)
                {
                    query.prepare(QStringLiteral("SELECT data FROM thumbnail_s_16 WHERE col=? AND row=?"));
                    query.addBindValue(thumbParts[1].toInt()); query.addBindValue(thumbParts[2].toInt());
                }
                else query.prepare(QStringLiteral("SELECT data FROM thumbnail LIMIT 1"));
                if (query.exec() && query.next()) {
					QByteArray thumbData = query.value(0).toByteArray();
					if (thumbData.size() > 0) {
						img = QImage::fromData(thumbData);
					}
				}
			}
		}
		else {
			// 整图源没有 thumbnail 表，直接从图片文件读一张缩略图。
			img = loadImageFromFile(pathUri, targetSize.isValid() ? targetSize : QSize(2048, 2048));
		}

		if (img.isNull() && !tiledThumb) {
			img = QImage(2048, 2048, QImage::Format_RGB888);
			img.fill(QColor(60, 60, 60)); // 灰底
		} 
		applyImageAdjustments(img, br, contrast, sharpen);

		// --- D. 移交主线程组装并缓存 ---
		// 这里需要将 img 捕获进去，因为 Lambda 结束后 img 就析构了
		QTimer::singleShot(0, this, [this, pathUri, key, img, subscriber, subscribed, br, contrast, sharpen]() {
            if (br!=m_brightness || contrast!=m_contrast || sharpen!=m_sharpen) return;
            if (subscribed)
            {
                QMutexLocker locker(&m_mutex);
                if (subscriber.isNull() || !m_thumbnailConsumers.value(subscriber.data()).contains(pathUri)) return;
            }
			QPixmap pix = QPixmap::fromImage(img);

			{
				QMutexLocker locker(&m_mutex);
				if (!pix.isNull() && !m_thumbnailCache.contains(key)) {
					// RGB888/ARGB32 显存 cost 计算，单位 KB
					int cost = qMax(1, (pix.width() * pix.height() * 4) / 1024);
					m_thumbnailCache.insert(key, new QPixmap(pix), cost);
				}
			}

			emit sigThumbnailLoaded(pathUri, pix);
			});
		});
}

// 异步加载高清图；老切片请求和整图请求都从这里进。
void AsyncImageLoader::requestImage(const QString& pathUri, bool useSharedCache /*= true*/)
{
	const QString safePathUri = QString::fromLocal8Bit(pathUri.toLocal8Bit().constData());

	// 或者更简单的强行拷贝：
	// const QString safePathUri = pathUri;
	// Qt QString 具有自动写时复制，显式拷贝能降低 Bug 风险。

	// 工业级最稳妥写法：
	const QString threadLocalUri = pathUri;

	threadLocalUri.toUpper(); // 触发无意义的写操作，强制其在内存中生成独立副本
	threadLocalUri.toLower(); // 还原

	// 获取当前亮度设置，切片和整图都走同一套亮度逻辑。
	const int br = m_brightness;
	const int contrast = m_contrast;
	const int sharpen = m_sharpen;

	// 生成带亮度的唯一 Key
	QString key = QString("%1_b_%2_c_%3_s_%4").arg(pathUri).arg(br).arg(contrast).arg(sharpen);

	{
		QMutexLocker locker(&m_mutex);
		if (useSharedCache && m_cache.contains(key)) {
			QPixmap result = *m_cache.object(key);

			QTimer::singleShot(0, this, [this, pathUri, result, br, contrast, sharpen]() {
                if (br!=m_brightness || contrast!=m_contrast || sharpen!=m_sharpen) return;
				emit sigImageLoaded(pathUri, result);
				});
			return;
		}
	}

	QtConcurrent::run(&m_imageThreadPool, [this, threadLocalUri, br, contrast, sharpen, key, useSharedCache]() {
		QImage img;

		// A. 数据库切片仍由 AsyncImageLoader 处理；普通整图直接从文件读取。
		// 当前 Pack 不再走 AsyncImageLoader，它与单图虚拟序列统一由 ISequenceFrameSource 解码。
		QStringList parts = threadLocalUri.split("|");
		if (parts.size() >= 3) {
			// 这是从 TunnelSectionItem 传来的数据库切片请求。
			QString dbPath = parts[0];
			int col = parts[1].toInt();
			int row = parts[2].toInt();

			QSqlDatabase db = databaseForCurrentThread(dbPath, "ThreadConn");
			if (db.isOpen()) {
				QSqlQuery query(db);
				query.prepare("SELECT data FROM tiles WHERE col = ? AND row = ?");
				query.addBindValue(col);
				query.addBindValue(row);

				if (query.exec() && query.next()) {
					const QByteArray imgData = query.value(0).toByteArray();
					QBuffer buffer;
                        buffer.setData(imgData); buffer.open(QIODevice::ReadOnly);
                        QImageReader reader(&buffer);
                        const int divisor = parts.value(3).startsWith(QStringLiteral("lod=")) ? qBound(1,parts[3].mid(4).toInt(),4) : 1;
                        const QSize size=reader.size();
                        if (divisor>1 && size.isValid()) reader.setScaledSize(QSize((size.width()+divisor-1)/divisor,(size.height()+divisor-1)/divisor));
                        img=reader.read();
				}
			}
		}
		else {
			img = loadImageFromFile(threadLocalUri, QSize());
		}

		// B. 数据损坏或空图的防闪退兜底处理
		if (img.isNull()) {
			img = QImage(1024, 1024, QImage::Format_RGB888);
			img.fill(Qt::gray);
		}

		// C. 格式标准化，为亮度调节算法做准备
		if ((br != 0 || contrast != 100 || sharpen != 0) && img.format() != QImage::Format_RGB888) {
			img = img.convertToFormat(QImage::Format_RGB888);
		}

		// D. 亮度调节计算，CPU 密集型操作。
		applyImageAdjustments(img, br, contrast, sharpen);

		// E. 移交主线程组装为 QPixmap，并通知渲染更新
		QObject* safeLoader = AsyncImageLoader::instance();
		QTimer::singleShot(0, safeLoader, [=]() {
            if (br != m_brightness || contrast != m_contrast || sharpen != m_sharpen) return;
			if (!img.isNull()) {
				QPixmap pix = QPixmap::fromImage(img);

				{
					QMutexLocker locker(&AsyncImageLoader::instance()->m_mutex);
					if (useSharedCache && !AsyncImageLoader::instance()->m_cache.contains(key)) {
						int cost = (int)(pix.width() * pix.height() * 4 / 1024);
						AsyncImageLoader::instance()->m_cache.insert(key, new QPixmap(pix), cost);
					}
				}

				// 务必使用原始请求字符串返回，
				// 以便接收端能在 Pending 字典中成功核销
				emit AsyncImageLoader::instance()->sigImageLoaded(threadLocalUri, pix);
			}
			});
		});
}

ThumbnailPreviewCache* AsyncImageLoader::previewCache()
{
    if (m_previewCache.isNull())
    {
        m_previewCache.reset(new ThumbnailPreviewCache(this));
        m_previewCache->setMemoryLimit(m_thumbnailBudget*3/5);
        m_thumbnailCache.setMaxCost(int(qMax<qint64>(1,m_thumbnailBudget*2/5/1024)));
    }
    return m_previewCache.data();
}

QPixmap AsyncImageLoader::peekPreviewTile(const QString& key) const
{
    QMutexLocker locker(&m_mutex);
    QPixmap* pix = m_thumbnailCache.object(key);
    return pix ? *pix : QPixmap();
}

void AsyncImageLoader::storePreviewTile(const QString& key, const QPixmap& pix)
{
    if (pix.isNull()) return;
    QMutexLocker locker(&m_mutex);
    const qint64 bytes = qint64(pix.width())*pix.height()*qMax(1,pix.depth()/8);
    m_thumbnailCache.insert(key,new QPixmap(pix),int(qMin<qint64>(INT_MAX,qMax<qint64>(1,(bytes+1023)/1024))));
}

void AsyncImageLoader::adjustThumbnailImage(QImage& image, const QString& adjustments) const
{
    const QStringList values = adjustments.split(':');
    applyImageAdjustments(image,values.value(0).toInt(),values.value(1,QStringLiteral("100")).toInt(),values.value(2).toInt());
}

QString AsyncImageLoader::sourceStamp(const QString& path) const
{
    return hnRoadBrowseCache::instance()->sourceStamp(path);
}

QString AsyncImageLoader::requestKey(const QString& path, bool thumbnail, int brightness) const
{
    const QString filePath = path.section('|', 0, 0);
    return QStringLiteral("db:%1|%2|%3:%4:%5|%6")
        .arg(path).arg(thumbnail ? 1 : 0).arg(brightness).arg(m_contrast).arg(m_sharpen).arg(sourceStamp(filePath));
}

QPixmap AsyncImageLoader::cachedDatabaseThumbnail(const QString& pathUri)
{
    Q_ASSERT(QThread::currentThread() == thread());
    const QString key = requestKey(pathUri, true, m_brightness);
    QMutexLocker cacheLock(&m_mutex);
    QPixmap* pix = m_thumbnailCache.object(key);
    return pix ? *pix : QPixmap();
}

void AsyncImageLoader::requestDatabaseThumbnail(const QString& pathUri, const QSize& targetSize,
    QObject* consumer, int priority)
{
    // 数据库缩略图沿用存储的原尺寸，不在本轮更改缩略图画质。
    Q_UNUSED(targetSize);
    enqueue(pathUri, true, consumer, priority);
}

void AsyncImageLoader::requestImage(const QString& pathUri, QObject* consumer, int priority)
{
    enqueue(pathUri, false, consumer, priority);
}

void AsyncImageLoader::scheduleTimer()
{
    if (m_stopping) return;
    bool ready = false;
    for (const QSharedPointer<Request>& request : m_requests)
        if (request->state == 2) { ready=true; break; }
    if (!m_processTimer.isActive() || (ready && m_processTimer.interval()!=0))
        m_processTimer.start(ready ? 0 : 8);
}

void AsyncImageLoader::enqueue(const QString& path, bool thumbnail,
    QObject* consumer, int priority)
{
    Q_ASSERT(QThread::currentThread() == thread());
    if (m_stopping || path.isEmpty()) return;
    // 高清与缩略图使用同一亮度快照，缓存键同时包含显示参数。
    const int br = m_brightness;
    // 滚动时只更新现有订阅的优先级，避免为每个 pending 反复查询文件属性。
    if (consumer)
    {
        for (const QSharedPointer<Request>& existing : m_requests)
        {
            if (existing->path != path || existing->thumbnail != thumbnail || existing->brightness != br || existing->contrast != m_contrast || existing->sharpen != m_sharpen) continue;
            for (const QPointer<QObject>& subscribed : existing->consumers)
            {
                if (subscribed != consumer) continue;
                existing->priorities.insert(consumer, priority);
                updatePriority(existing);
                ++m_deduplicated;
                scheduleTimer();
                return;
            }
        }
    }
    const QString key = requestKey(path, thumbnail, br);
    QSharedPointer<Request> request = m_requests.value(key);
    if (request.isNull())
    {
        request.reset(new Request);
        request->path = path;
        request->sourcePath = path.section('|', 0, 0);
        request->stamp = sourceStamp(request->sourcePath);
        request->key = key;
        request->serial = ++m_nextSerial;
        request->brightness = br;
        request->contrast = m_contrast;
        request->sharpen = m_sharpen;
        request->thumbnail = thumbnail;
        request->priority = priority;
        if (consumer && consumer->property("hnRoadLoadTrace").toBool())
            request->trace = RoadLoadTrace::begin(request->sourcePath, thumbnail ? QStringLiteral(u"\u6574\u56fe\u7f29\u7565") : QStringLiteral(u"\u9ad8\u6e05\u5207\u7247"),
                QStringLiteral(u"\u4f18\u5148\u7ea7=%1 \u56fe\u7247=%2 \u4eae\u5ea6=%3").arg(priority).arg(path).arg(br));
        QMutexLocker cacheLock(&m_mutex);
        QCache<QString, QPixmap>& cache = thumbnail ? m_thumbnailCache : m_cache;
        QPixmap* cached = cache.object(key);
        if (cached)
        {
            request->cachedPixmap = *cached;
            if (request->trace) request->trace->record(QStringLiteral(u"\u56fe\u7247\u5185\u5b58\u7f13\u5b58\u547d\u4e2d"));
            request->state = 2;
            ++m_cacheHits;
        }
        m_requests.insert(key, request);
    }
    else
    {
        ++m_deduplicated;
    }
    if (!consumer)
    {
        request->legacy = true;
    }
    else
    {
        bool subscribed = false;
        for (const QPointer<QObject>& existing : request->consumers)
        {
            if (existing == consumer) subscribed = true;
        }
        if (!subscribed) request->consumers.append(QPointer<QObject>(consumer));
        request->priorities.insert(consumer, priority);
        // 同一路径参数变化时撤销旧订阅，避免旧结果核销新请求的 pending。
        for (const QSharedPointer<Request>& old : m_requests)
        {
            if (old == request || old->path != path || old->thumbnail != thumbnail) continue;
            for (int i = old->consumers.size() - 1; i >= 0; --i)
            {
                if (old->consumers[i] == consumer) old->consumers.removeAt(i);
            }
            old->priorities.remove(consumer);
            updatePriority(old);
        }
    }
    updatePriority(request);
    scheduleTimer();
}

void AsyncImageLoader::updatePriority(const QSharedPointer<Request>& request)
{
    int priority = request->legacy ? 0 : INT_MAX;
    for (const QPointer<QObject>& consumer : request->consumers)
    {
        if (!consumer.isNull()) priority = qMin(priority, request->priorities.value(consumer.data(), 20));
    }
    request->priority = priority;
}

bool AsyncImageLoader::hasConsumers(const QSharedPointer<Request>& request) const
{
    if (request->legacy) return true;
    for (const QPointer<QObject>& consumer : request->consumers)
    {
        if (!consumer.isNull()) return true;
    }
    return false;
}

void AsyncImageLoader::retainRequests(QObject* consumer, const QSet<QString>& paths,
    bool thumbnail)
{
    Q_ASSERT(QThread::currentThread() == thread());
    auto it = m_requests.begin();
    while (it != m_requests.end())
    {
        const QSharedPointer<Request> request = it.value();
        if (request->thumbnail == thumbnail && !paths.contains(request->path))
        {
            for (int i = request->consumers.size() - 1; i >= 0; --i)
            {
                if (request->consumers[i].isNull() || request->consumers[i] == consumer)
                {
                    request->priorities.remove(request->consumers[i].data());
                    request->consumers.removeAt(i);
                }
            }
            updatePriority(request);
        }
        // 正在执行的任务保留身份，返回时可以重新订阅，避免重复解码。
        if (!hasConsumers(request) && request->state != 1)
        {
            if (request->occupiesSlot)
            {
                if (request->thumbnail) --m_thumbnailActive;
                else --m_imageActive;
            }
            it = m_requests.erase(it);
            ++m_discarded;
        }
        else ++it;
    }
}

void AsyncImageLoader::retainImageRequests(QObject* consumer, const QSet<QString>& paths)
{
    retainRequests(consumer, paths, false);
}

void AsyncImageLoader::retainDatabaseThumbnails(QObject* consumer, const QSet<QString>& paths)
{
    retainRequests(consumer, paths, true);
}

void AsyncImageLoader::cancelRequests(QObject* consumer)
{
    retainImageRequests(consumer, QSet<QString>());
    retainDatabaseThumbnails(consumer, QSet<QString>());
}

void AsyncImageLoader::decode(const QSharedPointer<Request>& request)
{
    const RoadLoadTrace* trace = request->trace.data();
    if (trace) trace->record(QStringLiteral(u"\u56fe\u7247\u5de5\u4f5c\u7ebf\u7a0b\u5f00\u59cb"), trace->nanoseconds(), QStringLiteral(u"\u5305\u542b\u6392\u961f\u548c\u7ebf\u7a0b\u8c03\u5ea6\u7b49\u5f85"));
    RoadLoadSpan workerSpan(trace, QStringLiteral(u"\u56fe\u7247\u540e\u53f0\u5904\u7406\u603b\u8ba1"));
    Completion completion;
    completion.key = request->key;
    completion.serial = request->serial;
    QByteArray data;
    QElapsedTimer timer;
    timer.start();
    const QStringList parts = request->path.split('|');
    if (request->thumbnail || parts.size() >= 3)
    {
        // 每个运行任务独占连接，并在同一工作线程关闭/移除，重开同路径 DB 不留旧句柄。
        const QString connectionName = QStringLiteral("HN_Tile_%1_%2")
            .arg(reinterpret_cast<quintptr>(this)).arg(request->serial);
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
            db.setDatabaseName(request->sourcePath);
            db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
            RoadLoadSpan openSpan(trace, QStringLiteral(u"\u6253\u5f00\u56fe\u7247\u6570\u636e\u5e93"));
            const bool opened = db.open();
            openSpan.finish(opened ? QStringLiteral(u"\u6210\u529f") : db.lastError().text());
            if (opened)
            {
                RoadLoadSpan querySpan(trace, QStringLiteral(u"\u56fe\u7247SQL\u8bfb\u53d6"));
                QSqlQuery query(db);
                query.setForwardOnly(true);
                if (request->thumbnail)
                {
                    if (parts.size() >= 4 && parts[3] == QStringLiteral("thumbnail_s_16"))
                    {
                        query.prepare(QStringLiteral("SELECT data FROM thumbnail_s_16 WHERE col=? AND row=?"));
                        query.addBindValue(parts[1].toInt()); query.addBindValue(parts[2].toInt());
                    }
                    else query.prepare(QStringLiteral("SELECT data FROM thumbnail LIMIT 1"));
                }
                else
                {
                    query.prepare(QStringLiteral("SELECT data FROM tiles WHERE col = ? AND row = ?"));
                    query.addBindValue(parts[1].toInt());
                    query.addBindValue(parts[2].toInt());
                }
                if (query.exec() && query.next()) data = query.value(0).toByteArray();
                else completion.error = query.lastError().text();
                query.finish();
                querySpan.finish(QStringLiteral(u"\u538b\u7f29\u5b57\u8282=%1 \u9519\u8bef=%2").arg(data.size()).arg(completion.error));
            }
            else completion.error = db.lastError().text();
        }
        QSqlDatabase::removeDatabase(connectionName);
        completion.readMs = timer.elapsed();
        timer.restart();
        QBuffer buffer(&data);
        buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer);
        const int divisor = !request->thumbnail && parts.value(3).startsWith(QStringLiteral("lod="))
            ? qBound(1, parts[3].mid(4).toInt(), 4) : 1;
        const QSize size = reader.size();
        if (divisor > 1 && size.isValid())
            reader.setScaledSize(QSize((size.width()+divisor-1)/divisor, (size.height()+divisor-1)/divisor));
        {
            RoadLoadSpan decodeSpan(trace, QStringLiteral(u"\u56fe\u7247\u89e3\u7801"));
            completion.image = reader.read();
            decodeSpan.finish(QStringLiteral(u"\u5bbd=%1 \u9ad8=%2 \u6210\u529f=%3").arg(completion.image.width()).arg(completion.image.height()).arg(!completion.image.isNull()));
        }
    }
    else
    {
        completion.image = QImage(request->path);
    }
    if (completion.image.isNull())
    {
        if (completion.error.isEmpty()) completion.error = QStringLiteral(u"\u56fe\u7247\u4e3a\u7a7a\u6216\u89e3\u7801\u5931\u8d25");
    }
    else
    {
        RoadLoadSpan adjustSpan(trace, QStringLiteral(u"\u56fe\u7247\u4eae\u5ea6\u5904\u7406"));
        // 原有隧道亮度算法保持不变，显式设置对比度或锐化时使用通用变换。
        if (request->contrast == 100 && request->sharpen == 0)
            hnImageBrightnessAdjustment(request->brightness).apply(completion.image);
        else
            applyImageAdjustments(completion.image, request->brightness, request->contrast, request->sharpen);
    }
    // 零亮度时保留解码格式；非零亮度统一在后台处理。
    completion.decodeMs = timer.elapsed();
    if (trace)
    {
        workerSpan.finish(completion.error);
        request->workerDoneNs = trace->nanoseconds();
    }
    QMutexLocker locker(&m_completionMutex);
    m_completions.append(completion);
}

void AsyncImageLoader::processRequests()
{
    QList<Completion> completions;
    {
        QMutexLocker locker(&m_completionMutex);
        completions.swap(m_completions);
    }
    for (const Completion& completion : completions)
    {
        QSharedPointer<Request> request = m_requests.value(completion.key);
        if (request.isNull() || request->serial != completion.serial) continue;
        if (request->trace) request->trace->record(QStringLiteral(u"\u56fe\u7247\u7ed3\u679c\u5230\u8fbe\u754c\u9762"), request->trace->nanoseconds() - request->workerDoneNs, completion.error);
        request->image = completion.image;
        request->error = completion.error;
        request->state = 2;
        ++m_decoded;
        m_readMs += completion.readMs;
        m_decodeMs += completion.decodeMs;
    }

    // 每轮最多两张，且一次转换后检查四毫秒预算；已完成图片仍占运行槽，形成背压。
    QElapsedTimer publishTimer;
    publishTimer.start();
    for (int published = 0; published < 2; ++published)
    {
        QSharedPointer<Request> next;
        for (const QSharedPointer<Request>& request : m_requests)
        {
            if (request->state != 2) continue;
            if (next.isNull() || request->priority < next->priority
                || (request->priority == next->priority && request->serial < next->serial)) next = request;
        }
        if (next.isNull()) break;
        m_requests.remove(next->key);
        if (next->occupiesSlot)
        {
            if (next->thumbnail) --m_thumbnailActive;
            else --m_imageActive;
        }
        if (!hasConsumers(next))
        {
            ++m_discarded;
            continue;
        }
        const bool current = next->stamp == sourceStamp(next->sourcePath)
            && next->brightness == m_brightness && next->contrast == m_contrast && next->sharpen == m_sharpen;
        RoadLoadSpan publishSpan(next->trace.data(), QStringLiteral(u"\u56fe\u7247\u53d1\u5e03\u4e0e\u56de\u8c03"));
        QPixmap pix;
        if (current)
        {
            pix = next->cachedPixmap;
            if (pix.isNull() && !next->image.isNull())
            {
                RoadLoadSpan conversion(next->trace.data(), QStringLiteral(u"\u56fe\u7247QPixmap\u8f6c\u6362"));
                pix = QPixmap::fromImage(next->image);
            }
        }
        if (!pix.isNull() && next->cachedPixmap.isNull())
        {
            const qint64 bytes = qint64(pix.width()) * pix.height() * qMax(1, pix.depth() / 8);
            const int cost = int(qMin<qint64>(INT_MAX, qMax<qint64>(1, (bytes + 1023) / 1024)));
            QMutexLocker cacheLock(&m_mutex);
            QCache<QString, QPixmap>& cache = next->thumbnail ? m_thumbnailCache : m_cache;
            cache.insert(next->key, new QPixmap(pix), cost);
        }
        if (pix.isNull())
        {
            ++m_failed;
            if (m_traceEnabled) RoadLoadTrace::begin(next->path, QStringLiteral("[HN_TILE][LOAD_FAILED]"), next->error);
        }
        // 失败也必须核销订阅端的 pending；失败占位图绝不进入成功缓存。
        for (const QPointer<QObject>& consumer : next->consumers)
        {
            if (consumer.isNull()) continue;
            if (next->thumbnail) emit sigThumbnailReady(consumer.data(), next->path, pix);
            else emit sigImageReady(consumer.data(), next->path, pix);
        }
        // 保留旧广播信号供宿主/旧客户端观察；SDK 图元使用上面的定向信号核销。
        if (next->thumbnail) emit sigThumbnailLoaded(next->path, pix);
        else emit sigImageLoaded(next->path, pix);
        publishSpan.finish(QStringLiteral(u"\u6210\u529f=%1 \u7248\u672c\u6709\u6548=%2").arg(!pix.isNull()).arg(current));
        if (next->trace) next->trace->record(QStringLiteral(u"\u56fe\u7247\u8bf7\u6c42\u5b8c\u6210"));
        if (publishTimer.elapsed() >= 4) break;
    }
    m_publishMs += publishTimer.elapsed();

    // 按最新可见性排序，所有图元共享三个高清槽和两个缩略图槽。
    while (true)
    {
        QSharedPointer<Request> next;
        for (const QSharedPointer<Request>& request : m_requests)
        {
            if (request->state != 0 || !hasConsumers(request)) continue;
            if (request->thumbnail ? m_thumbnailActive >= 2 : m_imageActive >= 3) continue;
            if (next.isNull() || request->priority < next->priority
                || (request->priority == next->priority && request->serial < next->serial)) next = request;
        }
        if (next.isNull()) break;
        next->state = 1;
        next->occupiesSlot = true;
        if (next->thumbnail)
        {
            ++m_thumbnailActive;
            m_thumbThreadPool.start(new TileDecodeJob(this, next));
        }
        else
        {
            ++m_imageActive;
            m_imageThreadPool.start(new TileDecodeJob(this, next));
        }
    }
    // 清理已经析构订阅者留下的排队项。
    retainRequests(nullptr, QSet<QString>(), false);
    traceStatistics();
    if (!m_requests.isEmpty()) scheduleTimer();
}

QString AsyncImageLoader::performanceStats() const
{
    int queued = 0;
    int ready = 0;
    QMutexLocker cacheLock(&m_mutex);
    for (const QSharedPointer<Request>& request : m_requests)
    {
        if (request->state == 0) ++queued;
        if (request->state == 2) ++ready;
    }
    return QStringLiteral("queued=%1 activeHigh=%2 activeThumb=%3 ready=%4 highKiB=%5 thumbKiB=%6 hits=%7 dedup=%8 decoded=%9 discarded=%10 failed=%11 readMs=%12 decodeMs=%13 publishMs=%14")
        .arg(queued).arg(m_imageActive).arg(m_thumbnailActive).arg(ready)
        .arg(m_cache.totalCost()).arg(m_thumbnailCache.totalCost()).arg(m_cacheHits)
        .arg(m_deduplicated).arg(m_decoded).arg(m_discarded).arg(m_failed)
        .arg(m_readMs).arg(m_decodeMs).arg(m_publishMs)
        + (m_previewCache.isNull() ? QString() : QStringLiteral(" | ")+m_previewCache->statistics())
        + (m_geometryLoader.isNull() ? QString() : QStringLiteral(" | ")+m_geometryLoader->statistics());
}

void AsyncImageLoader::traceStatistics()
{
    if (m_traceEnabled && m_traceTimer.elapsed() >= 1000)
    {
        RoadLoadTrace::begin(QString(), QStringLiteral("[HN_TILE][LOAD]"), performanceStats());
        m_traceTimer.restart();
    }
}


TileGeometryLoader* AsyncImageLoader::geometryLoader()
{
    if(m_geometryLoader.isNull())m_geometryLoader.reset(new TileGeometryLoader());
    return m_geometryLoader.data();
}
