#pragma once
#include "TileDatabaseGeometry.h"
#include <QSharedPointer>

#include <QSqlDatabase>
#include <QSqlQuery>
#include <QVariant>
#include <QUuid>
#include <QSize>
#include <QRectF>
#include <QPainter>
#include <QtMath>
#include <QPoint>

struct ThumbnailTileData
{
    int col;
    int row;
    QByteArray data;
};

// 只读访问新缩略瓦片格式；所有几何尺寸都来自原图，而非缩略图取整后的尺寸。
class ThumbnailTileDatabase
{
public:
    ThumbnailTileDatabase(const QString& path, const QSize& size, int tileSize,
        const QSharedPointer<TileDatabaseGeometry>& geometry=QSharedPointer<TileDatabaseGeometry>(), bool progressivePreview = false, const RoadLoadTrace* trace = nullptr);
    QSharedPointer<TileDatabaseGeometry> geometry() const {return m_geometry;}

    bool isValid() const;
    bool progressivePreview() const { return m_progressivePreview; }
    QString path() const { return m_path; }
    QString cacheIdentity() const;
    QList<ThumbnailTileData> readCells(const QList<QPoint>& cells, const RoadLoadTrace* trace = nullptr) const;
    QSize totalSize() const;
    int tileSize() const;
    QByteArray legacyData() const;
    QString requestPath(int col, int row) const;
    QRectF tileRect(int col, int row) const;
    QList<ThumbnailTileData> readRange(int firstCol, int lastCol, int firstRow, int lastRow) const;
    // sourceRect 与 targetRect 建立线性映射，支持导出和卷帘反向里程。
    void draw(QPainter* painter, const QRectF& sourceRect, const QRectF& targetRect,
        bool reverseX = false, bool reverseY = false) const;
private:
    bool validate(QSqlDatabase& db);
    QSharedPointer<TileDatabaseGeometry> m_geometry;
    QString m_path;
    QSize m_size;
    int m_tileSize;
    bool m_valid;
    bool m_progressivePreview;
    QString m_cacheIdentity;
};
