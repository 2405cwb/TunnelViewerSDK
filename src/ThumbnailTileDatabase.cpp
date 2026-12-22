#include "../include/ThumbnailTileDatabase.h"
#include <QFileInfo>
#include <QDateTime>

ThumbnailTileDatabase::ThumbnailTileDatabase(const QString& path, const QSize& size, int tileSize,
    const QSharedPointer<TileDatabaseGeometry>& geometry, bool progressivePreview, const RoadLoadTrace* trace)
    : m_geometry(geometry.isNull()?TileDatabaseGeometry::acquire(path,size,tileSize):geometry), m_path(path), m_size(size), m_tileSize(tileSize), m_valid(false), m_progressivePreview(progressivePreview), m_cacheIdentity()
{
    const QFileInfo file(path),wal(path+QStringLiteral("-wal"));
    m_cacheIdentity = QStringLiteral("%1|%2|%3|%4x%5|%6").arg(file.absoluteFilePath()).arg(file.size())
        .arg(file.lastModified().toMSecsSinceEpoch()).arg(size.width()).arg(size.height()).arg(tileSize)
        + QStringLiteral("|wal=%1:%2").arg(wal.size()).arg(wal.lastModified().toMSecsSinceEpoch());

    if (progressivePreview) m_cacheIdentity = path + hnRoadBrowseCache::instance()->sourceStamp(path) + QStringLiteral("|%1x%2|%3").arg(size.width()).arg(size.height()).arg(tileSize);
    const QString connection = QUuid::createUuid().toString();
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(m_path);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        RoadLoadSpan openSpan(trace, QStringLiteral(u"\u6253\u5f00\u7f29\u7565\u56fe\u7ed3\u6784\u6570\u636e\u5e93"));
        const bool opened = !m_path.isEmpty() && m_size.width() > 0 && m_size.height() > 0 && m_tileSize > 0 && db.open();
        openSpan.finish(opened ? QStringLiteral(u"\u6210\u529f") : db.lastError().text());
        if (opened)
        {
            RoadLoadSpan schemaSpan(trace, QStringLiteral(u"\u9a8c\u8bc1\u7f29\u7565\u56fe\u8868\u7ed3\u6784"));
            m_valid = validate(db);
            schemaSpan.finish(QStringLiteral(u"\u5207\u7247\u7f29\u7565\u56fe\u53ef\u7528=%1").arg(m_valid));
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
}

bool ThumbnailTileDatabase::isValid() const
{
    return m_valid;
}

QSize ThumbnailTileDatabase::totalSize() const
{
    return m_size;
}

int ThumbnailTileDatabase::tileSize() const
{
    return m_tileSize;
}

QByteArray ThumbnailTileDatabase::legacyData() const
{
    QByteArray result;
    const QString connection = QUuid::createUuid().toString();
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(m_path);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (!m_path.isEmpty() && db.open())
        {
            QSqlQuery query(db);
            if (query.exec(QStringLiteral("SELECT data FROM thumbnail LIMIT 1")) && query.next()) result = query.value(0).toByteArray();
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
    return result;
}

QString ThumbnailTileDatabase::requestPath(int col, int row) const
{
    return QStringLiteral("%1|%2|%3|thumbnail_s_16").arg(m_path).arg(col).arg(row);
}

QRectF ThumbnailTileDatabase::tileRect(int col, int row) const
{
    return m_geometry->tileRect(col,row);
}

QList<ThumbnailTileData> ThumbnailTileDatabase::readRange(int firstCol, int lastCol, int firstRow, int lastRow) const
{
    QList<ThumbnailTileData> result;
    if (!m_valid) return result;
    const QString connection = QUuid::createUuid().toString();
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(m_path);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (db.open())
        {
            QSqlQuery query(db);
            query.setForwardOnly(true);
            query.prepare(QStringLiteral("SELECT col,row,data FROM thumbnail_s_16 WHERE col BETWEEN ? AND ? AND row BETWEEN ? AND ?"));
            query.addBindValue(firstCol); query.addBindValue(lastCol);
            query.addBindValue(firstRow); query.addBindValue(lastRow);
            if (query.exec())
            {
                while (query.next())
                {
                    ThumbnailTileData tile = { query.value(0).toInt(), query.value(1).toInt(), query.value(2).toByteArray() };
                    result.append(tile);
                }
            }
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
    return result;
}

void ThumbnailTileDatabase::draw(QPainter* painter, const QRectF& sourceRect, const QRectF& targetRect,
    bool reverseX, bool reverseY) const
{
    if (!m_valid || sourceRect.isEmpty() || targetRect.isEmpty()) return;
    const QRectF clipped = sourceRect.intersected(QRectF(QPointF(), m_size));
    if (clipped.isEmpty()) return;
    int firstCol,lastCol,firstRow,lastRow;
    if(!m_geometry->range(clipped,firstCol,lastCol,firstRow,lastRow))return;
    const QList<ThumbnailTileData> tiles=readRange(firstCol,lastCol,firstRow,lastRow);
    painter->save();
    painter->setClipRect(targetRect, Qt::IntersectClip);
    painter->translate(reverseX ? targetRect.right() : targetRect.left(), reverseY ? targetRect.bottom() : targetRect.top());
    painter->scale((reverseX ? -1 : 1) * targetRect.width() / sourceRect.width(),
        (reverseY ? -1 : 1) * targetRect.height() / sourceRect.height());
    painter->translate(-sourceRect.left(), -sourceRect.top());
    for (const ThumbnailTileData& tile : tiles)
    {
        const QImage image = QImage::fromData(tile.data);
        if (!image.isNull()) painter->drawImage(tileRect(tile.col, tile.row), image, image.rect());
    }
    painter->restore();
}

bool ThumbnailTileDatabase::validate(QSqlDatabase& db)
{
    if(!m_geometry->isValid())return false;
    // 公路按视口读取时仅验证表结构，切片内容由实际批次读取和解码检查。
    if(m_progressivePreview)
    {
        QSqlQuery schema(db);
        return schema.exec(QStringLiteral("SELECT col,row,data FROM thumbnail_s_16 LIMIT 0"));
    }
    const int cols=m_geometry->columns(),rows=m_geometry->rows();
    QSqlQuery query(db);
    query.prepare(QStringLiteral("SELECT COUNT(*),SUM(CASE WHEN col>=0 AND col<? AND row>=0 AND row<? "
        "AND typeof(col)='integer' AND typeof(row)='integer' AND length(data)>0 THEN 1 ELSE 0 END) FROM thumbnail_s_16"));
    query.addBindValue(cols); query.addBindValue(rows);
    const qint64 expected = qint64(cols) * rows;
    if (!query.exec() || !query.next() || query.value(0).toLongLong() != expected || query.value(1).toLongLong() != expected) return false;
    // 检查重复索引及与高清图块的一一对应，不读取高清 BLOB。
    if (!query.exec(QStringLiteral("SELECT COUNT(*) FROM tiles")) || !query.next() || query.value(0).toLongLong() != expected) return false;
    if (!query.exec(QStringLiteral("SELECT 1 FROM thumbnail_s_16 GROUP BY col,row HAVING COUNT(*)<>1 LIMIT 1")) || query.next()) return false;
    if (!query.exec(QStringLiteral("SELECT col,row FROM thumbnail_s_16 EXCEPT SELECT col,row FROM tiles LIMIT 1")) || query.next()) return false;
    if (!query.exec(QStringLiteral("SELECT col,row FROM tiles EXCEPT SELECT col,row FROM thumbnail_s_16 LIMIT 1")) || query.next()) return false;
    return true;
}

QString ThumbnailTileDatabase::cacheIdentity() const
{
    return m_cacheIdentity;
}

QList<ThumbnailTileData> ThumbnailTileDatabase::readCells(const QList<QPoint>& cells, const RoadLoadTrace* trace) const
{
    QList<ThumbnailTileData> result;
    if (!m_valid || cells.isEmpty() || cells.size() > 64) return result;
    const QString connection = QUuid::createUuid().toString();
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(m_path);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        RoadLoadSpan openSpan(trace, QStringLiteral(u"\u6253\u5f00\u7f29\u7565\u5207\u7247\u6570\u636e\u5e93"));
        const bool opened = db.open();
        openSpan.finish(opened ? QStringLiteral(u"\u6210\u529f") : db.lastError().text());
        if (opened)
        {
            RoadLoadSpan querySpan(trace, QStringLiteral(u"\u7f29\u7565\u5207\u7247SQL\u8bfb\u53d6"));
            QStringList predicates;
            for (int index=0; index<cells.size(); ++index) predicates.append(QStringLiteral("(col=? AND row=?)"));
            QSqlQuery query(db);
            query.setForwardOnly(true);
            query.prepare(QStringLiteral("SELECT col,row,data FROM thumbnail_s_16 WHERE ") + predicates.join(QStringLiteral(" OR ")));
            for (const QPoint& cell : cells) { query.addBindValue(cell.x()); query.addBindValue(cell.y()); }
            const bool executed = query.exec();
            if (executed)
            {
                while (query.next())
                {
                    ThumbnailTileData tile = {query.value(0).toInt(),query.value(1).toInt(),query.value(2).toByteArray()};
                    result.append(tile);
                }
            }
            qint64 bytes = 0;
            for (const ThumbnailTileData& tile : result) bytes += tile.data.size();
            querySpan.finish(QStringLiteral(u"\u8bf7\u6c42=%1 \u8fd4\u56de=%2 \u538b\u7f29\u5b57\u8282=%3 \u6267\u884c\u6210\u529f=%4 \u9519\u8bef=%5")
                .arg(cells.size()).arg(result.size()).arg(bytes).arg(executed).arg(query.lastError().text()));
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
    return result;
}
