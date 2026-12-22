#include "../include/RoadLoadTrace.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QGlobalStatic>
#include <QMutex>
#include <QMutexLocker>
#include <QStandardPaths>
#include <QStringList>
#include <QThread>
#include <QWaitCondition>
#include <atomic>

namespace
{
// 调用线程只向内存队列追加；独立线程批量写盘，避免诊断输出阻塞浏览。
class RoadTraceWriter : public QThread
{
public:
    RoadTraceWriter() : m_path(), m_mutex(), m_wake(), m_lines(), m_stopping(false), m_dropped(0), m_accepting(true)
    {
        QString directory = QCoreApplication::applicationDirPath() + QStringLiteral("/logs");
        if (!QDir().mkpath(directory))
        {
            directory = QStandardPaths::writableLocation(QStandardPaths::TempLocation) + QStringLiteral("/hnRoadLoadLogs");
            QDir().mkpath(directory);
        }
        // 新日志创建前为本次运行腾出一个名额，仅清理本诊断器的历史文件。
        trimHistory(directory);
        m_path = directory + QStringLiteral("/RoadLoadTiming_%1_%2.log")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss_zzz")))
            .arg(QCoreApplication::applicationPid());
        start(QThread::LowPriority);
    }
    ~RoadTraceWriter()
    {
        {
            QMutexLocker lock(&m_mutex);
            m_stopping = true;
            m_wake.wakeOne();
        }
        wait();
    }
    bool accepting() const { return m_accepting.load(); }
    void append(const QString& line)
    {
        if (!m_accepting.load()) return;
        QMutexLocker lock(&m_mutex);
        if (m_stopping) return;
        if (m_lines.size() >= 512) { ++m_dropped; return; }
        m_lines.append(line.left(2048));
        // 每批最多等 500ms；正常浏览不需要每条日志唤醒写盘线程。
        if (m_lines.size() >= 64) m_wake.wakeOne();
    }
protected:
    void run() override
    {
        QFile file(m_path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        {
            m_accepting.store(false);
            return;
        }
        const qint64 maximumBytes = 5LL * 1024 * 1024;
        const int maximumRecords = 10000;
        file.write("\xEF\xBB\xBF");
        file.write(QStringLiteral("公路加载计时：单位ms；单次最多10000条或5MiB，达到上限停止记录。\r\n"
            "历史最多保留5份、合计25MiB；设置HN_ROAD_LOAD_TRACE=0后重启关闭。\r\n").toUtf8());
        int written = 0;
        for (;;)
        {
            QStringList lines;
            quint64 dropped = 0;
            bool stopping = false;
            {
                QMutexLocker lock(&m_mutex);
                if (!m_stopping && m_lines.size() < 64) m_wake.wait(&m_mutex, 500);
                lines.swap(m_lines);
                dropped = m_dropped;
                m_dropped = 0;
                stopping = m_stopping;
            }
            if (dropped) lines.append(QStringLiteral(u"\u961f\u5217\u6ee1\uff0c\u4e22\u5f03%1\u6761\u8bca\u65ad\u8bb0\u5f55").arg(dropped));
            for (const QString& line : lines)
            {
                QByteArray bytes = (line.left(2048) + QStringLiteral("\r\n")).toUtf8();
                // 预留结束说明空间，任何一批数据都不能越过文件上限。
                if (written >= maximumRecords || file.size() + bytes.size() + 512 > maximumBytes)
                {
                    file.write(QStringLiteral(u"[\u516c\u8def\u52a0\u8f7d\u8ba1\u65f6] \u5df2\u8fbe\u523010000\u6761\u62165MiB\u4e0a\u9650\uff0c\u672c\u6b21\u8fd0\u884c\u505c\u6b62\u8bb0\u5f55\u3002\r\n").toUtf8());
                    stopping = true;
                    m_accepting.store(false);
                    QMutexLocker lock(&m_mutex);
                    m_stopping = true;
                    m_lines.clear();
                    break;
                }
                if (file.write(bytes) != bytes.size())
                {
                    m_accepting.store(false);
                    stopping = true;
                    break;
                }
                written++;
            }
            file.flush();
            if (stopping) break;
        }
        m_accepting.store(false);
    }
private:
    void trimHistory(const QString& directory)
    {
        QFileInfoList files = QDir(directory).entryInfoList(QStringList() << QStringLiteral("RoadLoadTiming_*.log"), QDir::Files | QDir::NoSymLinks, QDir::Time);
        qint64 bytes = 0;
        for (const QFileInfo& file : files) bytes += file.size();
        int remaining = files.size();
        for (int i = files.size() - 1; i >= 0 && (remaining > 4 || bytes > 20LL * 1024 * 1024); i--)
        {
            // 删除失败（如其他进程正在占用）时保留文件，不影响正常浏览。
            if (QFile::remove(files[i].absoluteFilePath()))
            {
                bytes -= files[i].size();
                remaining--;
            }
        }
    }
    QString m_path;
    QMutex m_mutex;
    QWaitCondition m_wake;
    QStringList m_lines;
    bool m_stopping;
    quint64 m_dropped;
    std::atomic<bool> m_accepting;
};

Q_GLOBAL_STATIC(RoadTraceWriter, roadTraceWriter)
}

RoadLoadTrace::RoadLoadTrace(const QString& path, const QString& kind, quint64 id)
    : m_path(path), m_kind(kind), m_id(id)
{
    m_clock.start();
}

QSharedPointer<RoadLoadTrace> RoadLoadTrace::begin(const QString& path, const QString& kind, const QString& detail)
{
    static const bool enabled = qgetenv("HN_ROAD_LOAD_TRACE") != "0";
    if (!enabled || roadTraceWriter.isDestroyed()) return QSharedPointer<RoadLoadTrace>();
    if (!roadTraceWriter()->accepting()) return QSharedPointer<RoadLoadTrace>();
    static std::atomic<quint64> serial(0);
    QSharedPointer<RoadLoadTrace> trace(new RoadLoadTrace(path, kind, ++serial));
    // 写盘线程只在首次公路请求时启动，普通地铁浏览不会创建日志目录或线程。
    roadTraceWriter();
    trace->record(QStringLiteral(u"\u5f00\u59cb"), -1, detail);
    return trace;
}

void RoadLoadTrace::record(const QString& stage, qint64 durationNs, const QString& detail) const
{
    if (roadTraceWriter.isDestroyed() || !roadTraceWriter()->accepting()) return;
    const qint64 sinceNs = nanoseconds();
    QString clean = detail;
    clean.replace(QLatin1Char('\r'), QLatin1Char(' '));
    clean.replace(QLatin1Char('\n'), QLatin1Char(' '));
    const QString duration = durationNs < 0 ? QStringLiteral("-") : QString::number(durationNs / 1000000.0, 'f', 3);
    const QString line = QStringLiteral(u"%1 [\u516c\u8def\u52a0\u8f7d\u8ba1\u65f6] id=%2 \u7c7b\u578b=%3 \u7ebf\u7a0b=%4 \u7d2f\u8ba1ms=%5 \u9636\u6bb5=%6 \u8017\u65f6ms=%7 \u8be6\u60c5=%8 \u5e93=%9")
        .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss.zzz"))).arg(m_id).arg(m_kind)
        .arg(qulonglong(reinterpret_cast<quintptr>(QThread::currentThreadId())), 0, 16)
        .arg(sinceNs / 1000000.0, 0, 'f', 3).arg(stage).arg(duration).arg(clean).arg(m_path);
    if (!roadTraceWriter.isDestroyed()) roadTraceWriter()->append(line);
}
