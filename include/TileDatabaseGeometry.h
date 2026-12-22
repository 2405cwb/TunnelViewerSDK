#pragma once
#include "RoadLoadTrace.h"
#include "hnRoadBrowseCache.h"
#include <QDataStream>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QVariant>
#include <QBuffer>
#include <QImageReader>
#include <QSaveFile>
#include <QStandardPaths>
#include <QDir>
#include <QVector>
#include <QRectF>
#include <QFileInfo>
#include <QDateTime>
#include <QCryptographicHash>
#include <QUuid>
#include <QtMath>
#include <algorithm>
#include <QSharedPointer>
#include <QCache>
#include <QMutex>
#include <QMutexLocker>

// 只读网格元数据：真实列宽/行高累计定位；只读取代表图块的文件头，不解码整图。
class TileDatabaseGeometry
{
public:
    // 只缓存只读网格元数据；文件、尺寸或 WAL 变化即失效，不保留像素或数据库连接。
    static QSharedPointer<TileDatabaseGeometry> acquire(const QString& path, const QSize& size, int tileSize, bool lightweight = false, const RoadLoadTrace* trace = nullptr)
    {
        const QFileInfo file(path), wal(path + QStringLiteral("-wal"));
        if (path.isEmpty() || !file.exists())
            return QSharedPointer<TileDatabaseGeometry>(new TileDatabaseGeometry(path, size, tileSize, lightweight, trace));
        const QString key = QStringLiteral("%1|%2|%3|%4x%5|%6|%7|%8|light=%9")
            .arg(file.absoluteFilePath()).arg(file.size()).arg(file.lastModified().toMSecsSinceEpoch())
            .arg(size.width()).arg(size.height()).arg(tileSize).arg(wal.size()).arg(wal.lastModified().toMSecsSinceEpoch()).arg(lightweight);
        const QString versionKey = lightweight ? hnRoadBrowseCache::instance()->sourceStamp(path) : key;
        const QString cacheKey = lightweight ? path + versionKey + QStringLiteral("|%1x%2|%3").arg(size.width()).arg(size.height()).arg(tileSize) : key;
        static QMutex mutex;
        static QCache<QString, QSharedPointer<TileDatabaseGeometry> > cache(4 * 1024 * 1024);
        {
            QMutexLocker lock(&mutex);
            const auto found = cache.object(cacheKey);
            if (found)
            {
                if (trace) trace->record(QStringLiteral(u"\u7f51\u683c\u7f13\u5b58\u547d\u4e2d"));
                return *found;
            }
        }
        QSharedPointer<TileDatabaseGeometry> geometry(new TileDatabaseGeometry(path, size, tileSize, lightweight, trace));
        if (geometry->isValid())
        {
            const int cost = 256 + key.size() * 2 + (geometry->m_columns.size() + geometry->m_rows.size()) * int(sizeof(int));
            QMutexLocker lock(&mutex);
            cache.insert(cacheKey, new QSharedPointer<TileDatabaseGeometry>(geometry), cost);
        }
        return geometry;
    }
    TileDatabaseGeometry(const QString& path,const QSize& size,int tileSize,bool lightweight=false,const RoadLoadTrace* trace=nullptr)
        : m_size(size),m_tileSize(tileSize),m_valid(false),m_variable(false),m_hasSeparator(false),m_separator(0),m_maximumSpan(tileSize),m_restored(false)
    {
        if(size.isEmpty() || tileSize<=0)return;
        QString sourceVersion;
        if (lightweight && !path.isEmpty()) sourceVersion = hnRoadBrowseCache::instance()->sourceStamp(path);
        const QString strictCache = lightweight || path.isEmpty() ? QString() : strictCachePath(path);
        m_separator=((size.height()-1)/tileSize+1==24)?qreal(12)*tileSize:size.height()/2.0;
        if(path.isEmpty()){regular();return;}
        const QString connection=QUuid::createUuid().toString();
        {
            QSqlDatabase db=QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),connection);
            db.setDatabaseName(path);db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
            RoadLoadSpan openSpan(trace, QStringLiteral(u"\u6253\u5f00\u7f51\u683c\u6570\u636e\u5e93"));
            const bool opened = db.open();
            openSpan.finish(opened ? QStringLiteral(u"\u6210\u529f") : db.lastError().text());
            if(opened)
            {
                RoadLoadSpan schemaSpan(trace, QStringLiteral(u"\u8bfb\u53d6\u7f51\u683c\u8868\u7ed3\u6784"));
                const bool hasTiles = db.tables().contains(QStringLiteral("tiles"));
                schemaSpan.finish();
                if(hasTiles)
                {
                    // 公路优先恢复持久化网格；缓存无效时才读取代表切片的文件头。
                    QByteArray cached;
                    if (lightweight)
                        cached = hnRoadBrowseCache::instance()->read(path, QStringLiteral("geometry"), size, tileSize);
                    else if (!strictCache.isEmpty())
                    {
                        QFile file(strictCache);
                        if (file.open(QIODevice::ReadOnly) && file.size() <= 8 * 1024 * 1024) cached = file.readAll();
                    }
                    if (restore(cached))
                    {
                        if (trace) trace->record(QStringLiteral(u"\u7f51\u683c\u7f13\u5b58\u547d\u4e2d"));
                    }
                    else
                    {
                        load(db,lightweight,trace);
                        if (m_valid && !strictCache.isEmpty() && strictCache == strictCachePath(path))
                        {
                            QSaveFile file(strictCache);
                            if (file.open(QIODevice::WriteOnly))
                            {
                                const QByteArray bytes = serialize();
                                if (file.write(bytes) == bytes.size()) file.commit();
                            }
                        }
                    }
                }
                else regular();
            }
            else m_error=db.lastError().text();
            db.close();
        }
        QSqlDatabase::removeDatabase(connection);
        if(m_valid)
        {
            QByteArray signature;
            for(int x:m_columns)signature+=QByteArray::number(x)+',';
            signature+='|';for(int y:m_rows)signature+=QByteArray::number(y)+',';
            signature+='|';signature+=QByteArray::number(m_separator,'g',17);
            m_signature=QString::fromLatin1(QCryptographicHash::hash(signature,QCryptographicHash::Sha256).toHex());
            const QFileInfo file(path),wal(path+QStringLiteral("-wal"));
            signature+=QByteArray::number(file.size())+'|'+QByteArray::number(file.lastModified().toMSecsSinceEpoch());
            signature+='|'+QByteArray::number(wal.size())+'|'+QByteArray::number(wal.lastModified().toMSecsSinceEpoch());
            if (lightweight) signature = m_signature.toLatin1() + sourceVersion.toUtf8();
            m_identity=QString::fromLatin1(QCryptographicHash::hash(signature,QCryptographicHash::Sha256).toHex());
            if (lightweight && !m_restored)
                hnRoadBrowseCache::instance()->save(path, QStringLiteral("geometry"), m_size, m_tileSize, serialize(), sourceVersion);
        }
    }
    bool isValid() const {return m_valid;}
    bool isVariable() const {return m_variable;}
    bool hasSeparator() const {return m_hasSeparator;}
    qreal laneSeparator() const {return m_separator;}
    QString error() const {return m_error;}
    QString signature() const {return m_signature;}
    QString cacheSuffix() const {return m_identity.isEmpty()?QString():QStringLiteral("|geometry=%1").arg(m_identity);}
    QSize totalSize() const {return m_size;}
    int columns() const {return qMax(0,m_columns.size()-1);}
    int rows() const {return qMax(0,m_rows.size()-1);}
    int maximumSpan() const {return m_maximumSpan;}
    int columnStart(int col) const {return col>=0 && col<m_columns.size()?m_columns[col]:m_size.width();}
    int rowStart(int row) const {return row>=0 && row<m_rows.size()?m_rows[row]:m_size.height();}
    int columnAt(qreal x) const {return indexAt(m_columns,x);}
    int rowAt(qreal y) const {return indexAt(m_rows,y);}
    QRectF tileRect(int col,int row) const
    {
        if(col<0 || col>=columns() || row<0 || row>=rows())return QRectF();
        return QRectF(m_columns[col],m_rows[row],m_columns[col+1]-m_columns[col],m_rows[row+1]-m_rows[row]);
    }
    bool range(const QRectF& region,int& firstCol,int& lastCol,int& firstRow,int& lastRow) const
    {
        const QRectF clipped=region.intersected(QRectF(QPointF(),m_size));
        if(!m_valid || clipped.isEmpty())return false;
        firstCol=columnAt(clipped.left());lastCol=columnAt(clipped.right()-0.000001);
        firstRow=rowAt(clipped.top());lastRow=rowAt(clipped.bottom()-0.000001);return true;
    }
private:
    // 保存真实累计边界，避免假定所有高清切片都为相同尺寸。
    // 完整校验结果仅缓存到本机，源库及 WAL 的版本变化后重新校验。
    QString strictCachePath(const QString& path) const
    {
        const QFileInfo file(path), wal(path + QStringLiteral("-wal"));
        if (!file.exists()) return QString();
        const QString root = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
        if (root.isEmpty()) return QString();
        const QString directory = root + QStringLiteral("/hnSubwayImageCheck/tileGeometry-v1");
        if (!QDir(directory).exists() && !QDir().mkpath(directory)) return QString();
        const QString version = QStringLiteral("%1|%2|%3|%4x%5|%6|%7|%8")
            .arg(file.absoluteFilePath()).arg(file.size()).arg(file.lastModified().toMSecsSinceEpoch())
            .arg(m_size.width()).arg(m_size.height()).arg(m_tileSize)
            .arg(wal.size()).arg(wal.lastModified().toMSecsSinceEpoch());
        return QDir(directory).filePath(QString::fromLatin1(
            QCryptographicHash::hash(version.toUtf8(), QCryptographicHash::Sha1).toHex()) + QStringLiteral(".bin"));
    }
    QByteArray serialize() const
    {
        QByteArray bytes;
        QDataStream stream(&bytes,QIODevice::WriteOnly);stream.setVersion(QDataStream::Qt_5_6);
        stream << m_columns << m_rows << double(m_separator) << m_hasSeparator << m_variable << m_maximumSpan;
        return bytes;
    }
    bool restore(const QByteArray& bytes)
    {
        if (bytes.isEmpty() || bytes.size()>1024*1024) return false;
        QDataStream stream(bytes);stream.setVersion(QDataStream::Qt_5_6);
        QVector<int> columns,rows;
        for (int axis=0;axis<2;axis++)
        {
            quint32 count=0;stream >> count;
            if(count<2 || count>quint32(bytes.size()/4) || count>1000001)return false;
            QVector<int>& borders=axis==0?columns:rows;
            int extent=axis==0?m_size.width():m_size.height();
            for(quint32 i=0;i<count;i++)
            {
                qint32 border=0;stream >> border;
                if((i==0 && border!=0) || (i>0 && border<=borders.last()) || border>extent)return false;
                borders.append(border);
            }
            if(borders.last()!=extent)return false;
        }
        double separator=0;bool hasSeparator=false,variable=false;int maximum=0;
        stream >> separator >> hasSeparator >> variable >> maximum;
        if(stream.status()!=QDataStream::Ok || !stream.atEnd() || !qIsFinite(separator) || separator<=0 || separator>=m_size.height())return false;
        int actualMaximum=m_tileSize;
        for(int i=1;i<columns.size();i++)actualMaximum=qMax(actualMaximum,columns[i]-columns[i-1]);
        for(int i=1;i<rows.size();i++)actualMaximum=qMax(actualMaximum,rows[i]-rows[i-1]);
        if(maximum!=actualMaximum)return false;
        m_columns=columns;m_rows=rows;m_separator=separator;m_hasSeparator=hasSeparator;m_variable=variable;
        m_maximumSpan=maximum;m_valid=true;m_restored=true;
        return true;
    }
    int indexAt(const QVector<int>& borders,qreal point) const
    {
        if(borders.size()<2)return -1;
        const auto it=std::upper_bound(borders.constBegin(),borders.constEnd(),point);
        return qBound(0,int(it-borders.constBegin())-1,borders.size()-2);
    }
    void regular()
    {
        if((m_size.width()-1)/m_tileSize>1000000 || (m_size.height()-1)/m_tileSize>1000000)
        {m_error=QStringLiteral(u"\u56fe\u5757\u7f51\u683c\u5c3a\u5bf8\u8d85\u51fa\u652f\u6301\u8303\u56f4\u3002");return;}
        m_columns.append(0);m_rows.append(0);
        while(m_columns.last()<m_size.width())m_columns.append(int(qMin(qint64(m_size.width()),qint64(m_columns.last())+m_tileSize)));
        while(m_rows.last()<m_size.height())m_rows.append(int(qMin(qint64(m_size.height()),qint64(m_rows.last())+m_tileSize)));
        m_valid=true;
    }
    QSize headerSize(const QByteArray& bytes) const
    {
        QBuffer buffer;buffer.setData(bytes);buffer.open(QIODevice::ReadOnly);
        QImageReader reader(&buffer);return reader.size();
    }
    QSize cellSize(QSqlDatabase& db,int col,int row,const QByteArray& first) const
    {
        QSize size=headerSize(first);if(size.isValid() && !size.isEmpty())return size;
        QSqlQuery query(db);query.prepare(QStringLiteral("SELECT substr(data,1,65536) FROM tiles WHERE col=? AND row=?"));
        query.addBindValue(col);query.addBindValue(row);
        if(query.exec() && query.next())size=headerSize(query.value(0).toByteArray());return size;
    }
    bool loadAxis(QSqlDatabase& db,bool horizontal,int count,QVector<int>& borders)
    {
        QSqlQuery query(db);query.setForwardOnly(true);
        const QString sql=horizontal?QStringLiteral("SELECT col,row,substr(data,1,4096) FROM tiles WHERE row=0 ORDER BY col"):
            QStringLiteral("SELECT col,row,substr(data,1,4096) FROM tiles WHERE col=0 ORDER BY row");
        if(!query.exec(sql)){m_error=query.lastError().text();return false;}
        borders.append(0);int index=0;
        while(query.next())
        {
            const int col=query.value(0).toInt(),row=query.value(1).toInt();
            const QSize size=cellSize(db,col,row,query.value(2).toByteArray());
            const int span=horizontal?size.width():size.height();
            const int extent=horizontal?m_size.width():m_size.height();
            if((horizontal?col:row)!=index || !size.isValid() || span<=0 || qint64(borders.last())+span>extent)
            {m_error=QStringLiteral(u"\u56fe\u5757\u7d22\u5f15\u6216\u6587\u4ef6\u5934\u5c3a\u5bf8\u65e0\u6548\uff0c\u65e0\u6cd5\u786e\u5b9a\u771f\u5b9e\u62fc\u63a5\u4f4d\u7f6e\u3002");return false;}
            m_maximumSpan=qMax(m_maximumSpan,span);
            if(borders.last()!=qint64(index)*m_tileSize || span!=qMin(m_tileSize,extent-borders.last()))m_variable=true;
            borders.append(borders.last()+span);++index;
        }
        if(index!=count || borders.last()!=(horizontal?m_size.width():m_size.height()))
        {m_error=QStringLiteral(u"\u771f\u5b9e\u56fe\u5757\u5217\u5bbd/\u884c\u9ad8\u4e4b\u548c\u4e0einfo\u6574\u56fe\u5c3a\u5bf8\u4e0d\u4e00\u81f4\u3002");return false;}
        return true;
    }
    void load(QSqlDatabase& db,bool lightweight,const RoadLoadTrace* trace)
    {
        QSqlQuery query(db);
        // 公路打开时只扫描行列索引，避免访问每块高清 BLOB 所在的数据页。
        // 默认完整校验保持不变；真实列宽、行高和车道分界仍由下方代码读取。
        const QString validationSql = lightweight
            ? QStringLiteral("SELECT MIN(col),MAX(col),MIN(row),MAX(row),COUNT(*),SUM(CASE WHEN typeof(col)!='integer' OR typeof(row)!='integer' THEN 1 ELSE 0 END) FROM tiles")
            : QStringLiteral("SELECT MIN(col),MAX(col),MIN(row),MAX(row),COUNT(*),SUM(CASE WHEN typeof(col)!='integer' OR typeof(row)!='integer' OR length(data) IS NULL OR length(data)=0 THEN 1 ELSE 0 END) FROM tiles");
        RoadLoadSpan indexSpan(trace, QStringLiteral(u"\u7f51\u683c\u884c\u5217\u7edf\u8ba1"));
        if(!query.exec(validationSql) || !query.next())
        {m_error=query.lastError().text();return;}
        const int cols=query.value(1).toInt()+1,rows=query.value(3).toInt()+1;
        indexSpan.finish(QStringLiteral(u"\u5217=%1 \u884c=%2 \u5757\u6570=%3").arg(cols).arg(rows).arg(query.value(4).toLongLong()));
        if(query.value(0).toInt()!=0 || query.value(2).toInt()!=0 || cols<=0 || rows<=0 || cols>1000000 || rows>1000000 ||
            query.value(4).toLongLong()!=qint64(cols)*rows || query.value(5).toLongLong()!=0)
        {m_error=QStringLiteral(u"\u9ad8\u6e05\u56fe\u5757\u884c\u5217\u4e0d\u5b8c\u6574\u6216\u6709\u7a7a\u6570\u636e\u3002");return;}
        query.finish();
        RoadLoadSpan duplicateSpan(trace, QStringLiteral(u"\u7f51\u683c\u91cd\u590d\u7d22\u5f15\u68c0\u67e5"));
        if(!query.exec(QStringLiteral("SELECT 1 FROM tiles GROUP BY col,row HAVING COUNT(*)!=1 LIMIT 1")) || query.next())
        {m_error=QStringLiteral(u"\u9ad8\u6e05\u56fe\u5757\u884c\u5217\u7d22\u5f15\u91cd\u590d\u6216\u65e0\u6cd5\u6821\u9a8c\u3002");return;}
        query.finish();
        duplicateSpan.finish();
        {
            RoadLoadSpan columnSpan(trace, QStringLiteral(u"\u8bfb\u53d6\u5217\u5bbd\u6587\u4ef6\u5934"));
            if(!loadAxis(db,true,cols,m_columns))return;
        }
        {
            RoadLoadSpan rowSpan(trace, QStringLiteral(u"\u8bfb\u53d6\u884c\u9ad8\u6587\u4ef6\u5934"));
            if(!loadAxis(db,false,rows,m_rows))return;
        }
        RoadLoadSpan separatorSpan(trace, QStringLiteral(u"\u8bfb\u53d6\u8f66\u9053\u5206\u754c"));
        if(db.tables().contains(QStringLiteral("setting")))
        {
            bool converted=false;
            if(!query.exec(QStringLiteral("SELECT value FROM setting WHERE key='y'")) || !query.next())
            {m_error=QStringLiteral(u"setting\u8868\u7f3a\u5c11\u6709\u6548\u7684\u8f66\u9053\u5206\u754cy\u3002");return;}
            const qreal separator=query.value(0).toString().toDouble(&converted);
            if(!converted || !qIsFinite(separator) || separator<=0 || separator>=m_size.height())
            {m_error=QStringLiteral(u"setting.y\u5fc5\u987b\u5728\u539f\u56fe\u9ad8\u5ea6\u8303\u56f4\u5185\u3002");return;}
            m_separator=separator;m_hasSeparator=true;
        }
        m_valid=true;
    }
    QSize m_size;int m_tileSize;bool m_valid,m_variable,m_hasSeparator;qreal m_separator;int m_maximumSpan;
    bool m_restored;
    QVector<int> m_columns,m_rows;QString m_error,m_signature,m_identity;
};
