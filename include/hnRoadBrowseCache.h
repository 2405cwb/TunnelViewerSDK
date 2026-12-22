#pragma once
#include <QObject>
#include <QCache>
#include <QSet>
#include <QHash>
#include <QMutex>
#include <QPointer>
#include <QPixmap>
#include <QSharedPointer>
#include <QThreadPool>
#include <atomic>
#include <functional>

// 公路浏览派生数据：界面只访问内存，数据库读取、拼图和单队列写回均在后台执行。
class hnRoadBrowseCache : public QObject
{
public:
    typedef std::function<void(const QPixmap&)> Callback;
    static hnRoadBrowseCache* instance();
    hnRoadBrowseCache();
    ~hnRoadBrowseCache();
    QString sourceStamp(const QString& path) const;
    QByteArray read(const QString& path, const QString& kind, const QSize& size, int tileSize) const;
    void save(const QString& path, const QString& kind, const QSize& size, int tileSize,
        const QByteArray& bytes, const QString& expectedStamp);
    QPixmap preview(const QString& path, const QSize& size, int brightness);
    void request(const QString& path, const QSize& size, int brightness, QObject* owner,
        const Callback& callback, int priority);
    void cancel(QObject* owner);
    void waitForIdle();
    void shutdown();
private:
    struct Observer
    {
        QPointer<QObject> owner;
        Callback callback;
        int priority;
    };
    struct Job
    {
        QString path, key, stamp;
        QSize size;
        int brightness;
        quint64 serial;
        bool active;
        std::atomic_bool cancelled;
        QHash<QObject*, Observer> observers;
        Job();
    };
    QString physicalStamp(const QString& path) const;
    QString key(const QString& path, const QSize& size, int brightness) const;
    QImage load(const QSharedPointer<Job>& job);
    void savePreview(const QString& path,const QSize& size,int tileSize,const QImage& image,const QString& expectedStamp);
    void write(const QString& path, const QString& kind, const QSize& size, int tileSize,
        const QByteArray& bytes, const QString& expectedStamp);
    void schedule();
    QCache<QString, QPixmap> m_previews;
    QHash<QString, QSharedPointer<Job>> m_jobs;
    QSet<QObject*> m_owners;
    QThreadPool m_readPool;
    QThreadPool m_writePool;
    mutable QMutex m_stampMutex;
    QHash<QString, QPair<QString, QString>> m_stamps;
    QHash<QString, QString> m_writing;
    QSet<QString> m_pendingWrites;
    quint64 m_serial;
    int m_active;
    bool m_stopping;
};
