#pragma once

#include <QColor>
#include <QDir>
#include <QRectF>
#include <QSettings>
#include <QSqlQuery>
#include <QVariantMap>
#include <QVector>

namespace RoadCameraBrightness
{
using Bands = QVector<QPair<QString, QRectF>>;

inline QString settingsPath(const QString& projectPath)
{
    return QDir(projectPath).filePath(QStringLiteral("camera-brightness.ini"));
}

inline QVariantMap load(const QString& projectPath)
{
    QVariantMap levels;
    QSettings settings(settingsPath(projectPath), QSettings::IniFormat);
    settings.beginGroup(QStringLiteral("CameraBrightness"));
    for (const QString& key : settings.childKeys())
    {
        const int value = qBound(-100, settings.value(key).toInt(), 100);
        if (value != 0)
            levels.insert(key, value);
    }
    return levels;
}

inline Bands readBands(const QSqlDatabase& database, const QSize& imageSize)
{
    Bands bands;
    QSqlQuery query(database);
    if (!query.exec(QStringLiteral("SELECT lane,camera_id,start_y,end_y FROM camera_rows "
        "WHERE lane IN (0,1) ORDER BY start_y")))
        return bands;

    while (query.next())
    {
        bool cameraOk = false, beginOk = false, endOk = false;
        const int camera = query.value(1).toInt(&cameraOk);
        const int begin = query.value(2).toInt(&beginOk);
        const int end = query.value(3).toInt(&endOk);
        if (cameraOk && camera >= 0 && beginOk && endOk && begin >= 0 && end >= begin && end < imageSize.height())
        {
            const QString key = QStringLiteral("%1_%2").arg(query.value(0).toInt()).arg(camera);
            bands.append(qMakePair(key, QRectF(0, begin, imageSize.width(), end - begin + 1)));
        }
    }
    return bands;
}

inline QColor overlayColor(int value)
{
    QColor color(value > 0 ? Qt::white : Qt::black);
    color.setAlpha(qRound(qAbs(qBound(-100, value, 100)) * 1.5));
    return color;
}
}
