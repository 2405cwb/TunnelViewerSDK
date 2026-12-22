#pragma once
#include <QElapsedTimer>
#include <QSharedPointer>
#include <QString>

// 临时公路浏览诊断：默认开启，设置环境变量 HN_ROAD_LOAD_TRACE=0 可关闭。
// 各调用点显式传入上下文；地铁路径不创建上下文，不输出日志。
class RoadLoadTrace
{
public:
    static QSharedPointer<RoadLoadTrace> begin(const QString& path, const QString& kind, const QString& detail = QString());
    qint64 nanoseconds() const { return m_clock.nsecsElapsed(); }
    void record(const QString& stage, qint64 durationNs = -1, const QString& detail = QString()) const;
private:
    RoadLoadTrace(const QString& path, const QString& kind, quint64 id);
    QString m_path;
    QString m_kind;
    quint64 m_id;
    QElapsedTimer m_clock;
};

// 自动覆盖提前返回；finish() 可以补充数量、字节数、缓存命中和失败信息。
class RoadLoadSpan
{
public:
    RoadLoadSpan(const RoadLoadTrace* trace, const QString& stage) : m_trace(trace), m_stage(stage)
    {
        if (m_trace) m_clock.start();
    }
    ~RoadLoadSpan() { finish(); }
    void finish(const QString& detail = QString())
    {
        if (!m_trace) return;
        const qint64 ns = m_clock.nsecsElapsed();
        m_trace->record(m_stage, ns, detail);
        m_trace = nullptr;
    }
private:
    Q_DISABLE_COPY(RoadLoadSpan)
    const RoadLoadTrace* m_trace;
    QString m_stage;
    QElapsedTimer m_clock;
};
