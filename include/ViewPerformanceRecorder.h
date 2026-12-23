#pragma once

#include <QObject>
#include <QMap>
#include <QTimer>
#include <QElapsedTimer>
#include <QDateTime>
#include <QDir>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QFuture>
#include <QtConcurrent/QtConcurrentRun>
#include <QUuid>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QScopedPointer>
#include <QRegularExpression>

// 后台清理仅匹配本模块生成的日志，文件锁保护仍在使用的报告。
class ViewPerformanceLogRetention
{
public:
    enum { MaxFiles = 50, MaxBytes = 20 * 1024 * 1024, MaxAgeDays = 7 };

    void prune(const QString& directory, const QDateTime& now = QDateTime::currentDateTimeUtc()) const
    {
        QDir dir(directory);
        QLockFile cleanupLock(dir.filePath(QStringLiteral(".retention.lock")));
        if (!cleanupLock.tryLock(0)) return;
        const QRegularExpression pattern(QStringLiteral(
            "^view-[0-9]{8}-[0-9]{6}-[0-9]{3}-[A-Za-z0-9_-]+-[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\.json$"));
        const QFileInfoList candidates = dir.entryInfoList(QStringList() << QStringLiteral("view-*.json"),
            QDir::Files | QDir::NoSymLinks, QDir::Time | QDir::Reversed);
        QFileInfoList reports;
        qint64 totalBytes = 0;
        for (const QFileInfo& file : candidates)
        {
            if (!pattern.match(file.fileName()).hasMatch()) continue;
            reports.append(file);
            totalBytes += file.size();
        }
        int count = reports.size();
        const QDateTime oldestAllowed = now.addDays(-MaxAgeDays);
        for (const QFileInfo& file : reports)
        {
            if (count <= MaxFiles && totalBytes <= MaxBytes && file.lastModified().toUTC() >= oldestAllowed)
                continue;
            QLockFile reportLock(file.absoluteFilePath() + QStringLiteral(".lock"));
            reportLock.setStaleLockTime(0);
            if (!reportLock.tryLock(0)) continue;
            if (QFile::remove(file.absoluteFilePath()))
            {
                --count;
                totalBytes -= file.size();
            }
            else qWarning().noquote() << "[VIEW_PERFORMANCE] Cleanup failed:" << file.absoluteFilePath();
        }
    }
};

// 仅在界面线程收集计数；限量保留慢事件，后台原子替换报告。
class ViewPerformanceRecorder : public QObject
{
public:
    ViewPerformanceRecorder(const QString& directory, const QString& view,
        const QString& context, QObject* parent = nullptr) : QObject(parent),
        m_view(view), m_context(context), m_started(QDateTime::currentDateTimeUtc())
    {
        QDir dir(directory);
        if (!dir.mkpath(QStringLiteral(".")))
            qWarning().noquote() << "[VIEW_PERFORMANCE] Cannot create" << directory;
        m_path = dir.filePath(QStringLiteral("view-%1-%2-%3.json")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss-zzz")),
                view, QUuid::createUuid().toString().remove('{').remove('}')));
        m_activeLock.reset(new QLockFile(m_path + QStringLiteral(".lock")));
        m_activeLock->setStaleLockTime(0);
        if (!m_activeLock->tryLock(0))
            qWarning().noquote() << "[VIEW_PERFORMANCE] Cannot protect active report:" << m_path;
        m_write = QtConcurrent::run([directory]() { ViewPerformanceLogRetention().prune(directory); });
        m_clock.start();
        m_pulseClock.start();
        QTimer* pulse = new QTimer(this);
        pulse->setTimerType(Qt::PreciseTimer);
        pulse->setInterval(100);
        connect(pulse, &QTimer::timeout, this, [this]()
        {
            record(QStringLiteral("gui_timer_lateness"),
                qMax<qint64>(0, m_pulseClock.restart() - 100));
        });
        pulse->start();
        QTimer* save = new QTimer(this);
        save->setInterval(10000);
        connect(save, &QTimer::timeout, this, [this]() { flush(); });
        save->start();
        qInfo().noquote() << "[VIEW_PERFORMANCE]" << m_path;
    }

    ~ViewPerformanceRecorder()
    {
        m_write.waitForFinished();
        flush();
        m_write.waitForFinished();
    }

    QString path() const { return m_path; }

    void record(const QString& stage, double ms, const QString& detail = QString())
    {
        if (ms < 0.0) return;
        Stage& value = m_stages[stage];
        ++value.count;
        value.sum += ms;
        value.maximum = qMax(value.maximum, ms);
        if (ms >= 20.0)
        {
            QJsonObject event;
            event.insert(QStringLiteral("at_ms"), double(m_clock.elapsed()));
            event.insert(QStringLiteral("stage"), stage);
            event.insert(QStringLiteral("duration_ms"), ms);
            event.insert(QStringLiteral("detail"), detail);
            m_slowEvents.append(event);
            if (m_slowEvents.size() > 80) m_slowEvents.removeAt(0);
        }
    }

    void sample(double fps, double paintMs, qint64 hdMs, int pending, qint64 waitingMs)
    {
        QJsonObject point;
        point.insert(QStringLiteral("at_ms"), double(m_clock.elapsed()));
        point.insert(QStringLiteral("fps"), fps);
        point.insert(QStringLiteral("paint_ms"), paintMs);
        point.insert(QStringLiteral("last_hd_ready_ms"), double(hdMs));
        point.insert(QStringLiteral("visible_pending"), pending);
        point.insert(QStringLiteral("visible_wait_ms"), double(waitingMs));
        m_samples.append(point);
        if (m_samples.size() > 120) m_samples.removeAt(0);
    }

    void flush()
    {
        if (m_write.isRunning()) return;
        QJsonObject root;
        root.insert(QStringLiteral("schema"), 1);
        root.insert(QStringLiteral("view"), m_view);
        root.insert(QStringLiteral("context"), m_context);
        root.insert(QStringLiteral("started_utc"), m_started.toString(Qt::ISODate));
        root.insert(QStringLiteral("updated_utc"), QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
        root.insert(QStringLiteral("elapsed_ms"), double(m_clock.elapsed()));
        root.insert(QStringLiteral("notes"), QStringLiteral(
            "Stages may overlap; do not sum nested or parallel durations. File read time measures QFile calls, not physical disk IO. Unavailable read stages are omitted. Timer lateness includes event-loop and OS scheduling delays. Slow events and samples are bounded tails."));
        QJsonObject stages;
        for (auto it = m_stages.constBegin(); it != m_stages.constEnd(); ++it)
        {
            QJsonObject value;
            value.insert(QStringLiteral("count"), double(it.value().count));
            value.insert(QStringLiteral("average_ms"), it.value().sum / it.value().count);
            value.insert(QStringLiteral("maximum_ms"), it.value().maximum);
            value.insert(QStringLiteral("total_ms"), it.value().sum);
            stages.insert(it.key(), value);
        }
        root.insert(QStringLiteral("stages"), stages);
        root.insert(QStringLiteral("slow_events"), m_slowEvents);
        root.insert(QStringLiteral("samples"), m_samples);
        const QByteArray bytes = QJsonDocument(root).toJson(QJsonDocument::Indented);
        const QString path = m_path;
        m_write = QtConcurrent::run([path, bytes]()
        {
            QSaveFile file(path);
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
                qWarning().noquote() << "[VIEW_PERFORMANCE] Save failed:" << path << file.errorString();
            ViewPerformanceLogRetention().prune(QFileInfo(path).absolutePath());
        });
    }

private:
    struct Stage { quint64 count = 0; double sum = 0.0; double maximum = 0.0; };
    QString m_view;
    QString m_context;
    QDateTime m_started;
    QString m_path;
    QScopedPointer<QLockFile> m_activeLock;
    QElapsedTimer m_clock;
    QElapsedTimer m_pulseClock;
    QMap<QString, Stage> m_stages;
    QJsonArray m_slowEvents;
    QJsonArray m_samples;
    QFuture<void> m_write;
};

// 自动覆盖提前返回的路径；不改变原有操作时序。
class ViewPerformanceScope
{
public:
    ViewPerformanceScope(ViewPerformanceRecorder* recorder, const QString& stage,
        const QString& detail = QString()) : m_recorder(recorder), m_stage(stage), m_detail(detail)
    { if (m_recorder) m_clock.start(); }
    ~ViewPerformanceScope()
    { if (m_recorder) m_recorder->record(m_stage, m_clock.nsecsElapsed() / 1000000.0, m_detail); }
private:
    Q_DISABLE_COPY(ViewPerformanceScope)
    ViewPerformanceRecorder* m_recorder;
    QString m_stage;
    QString m_detail;
    QElapsedTimer m_clock;
};
