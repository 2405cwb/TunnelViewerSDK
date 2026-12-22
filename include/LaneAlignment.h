#pragma once
#include <QVector>
#include <QPointF>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QtMath>
#include <algorithm>

// 工程级连续横向映射；原图不变，只有待调整车道使用它。
class LaneAlignment
{
public:
    LaneAlignment() : referenceLane(0), origin(0), revision(0) {}
    int referenceLane;
    qreal origin;
    int revision;
    QString fingerprint;
    QJsonArray records;
    QVector<QPointF> anchors;
    bool active() const { return !anchors.isEmpty(); }
    bool rebuild(QString* error=nullptr)
    {
        QVector<QPointF> next;
        next.append(QPointF(origin,origin));
        for (const QJsonValue& value : records)
        {
            const QJsonObject p=value.toObject();
            const qreal x=p.value("movingGlobalX").toDouble();
            const qreal y=p.value("referenceGlobalX").toDouble();
            if (x<=origin || y<=origin) return fail(error,QStringLiteral(u"\u5bf9\u5e94\u70b9\u5fc5\u987b\u4f4d\u4e8e\u5de5\u7a0b\u56fa\u5b9a\u8d77\u70b9\u4e4b\u540e\u3002"));
            if (!qIsFinite(x) || !qIsFinite(y)) return fail(error,QStringLiteral(u"\u63a7\u5236\u70b9\u5750\u6807\u65e0\u6548\u3002"));
            next.append(QPointF(x,y));
        }
        std::sort(next.begin(),next.end(),[](const QPointF& a,const QPointF& b){return a.x()<b.x();});
        for (int i=1;i<next.size();++i)
        {
            const qreal dx=next[i].x()-next[i-1].x(),dy=next[i].y()-next[i-1].y();
            if (dx<1 || dy<1) return fail(error,QStringLiteral(u"\u5bf9\u5e94\u70b9\u91cd\u590d\u3001\u4f4d\u4e8e\u56fa\u5b9a\u8d77\u70b9\u4e4b\u524d\uff0c\u6216\u987a\u5e8f\u4ea4\u53c9\u3002\u8bf7\u91cd\u65b0\u9009\u70b9\u3002"));
            const qreal scale=dy/dx;
            if (scale<0.5 || scale>2.0) return fail(error,QStringLiteral(u"\u533a\u95f4\u62c9\u4f38\u6bd4\u4f8b\u8d85\u51fa0.5\u81f32\u500d\uff0c\u8bf7\u68c0\u67e5\u5bf9\u5e94\u7279\u5f81\u548c\u70b9\u95f4\u8ddd\u3002"));
        }
        anchors=records.isEmpty() ? QVector<QPointF>() : next;
        return true;
    }
    qreal map(qreal x,bool inverse=false) const
    {
        if (!active()) return x;
        if (x<=origin) return x;
        for (int i=1;i<anchors.size();++i)
        {
            const qreal a=inverse ? anchors[i-1].y() : anchors[i-1].x();
            const qreal b=inverse ? anchors[i].y() : anchors[i].x();
            if (x<=b)
            {
                const qreal c=inverse ? anchors[i-1].x() : anchors[i-1].y();
                const qreal d=inverse ? anchors[i].x() : anchors[i].y();
                return c+(x-a)*(d-c)/(b-a);
            }
        }
        return x+(inverse ? anchors.last().x()-anchors.last().y() : anchors.last().y()-anchors.last().x());
    }
    QVector<qreal> cuts(qreal left,qreal right,bool inverse=false) const
    {
        QVector<qreal> result;result.append(left);
        for (const QPointF& p : anchors)
        {
            const qreal x=inverse ? p.y() : p.x();
            if (x>left && x<right) result.append(x);
        }
        result.append(right);return result;
    }
    qreal maxScale() const
    {
        qreal scale=1;
        for (int i=1;i<anchors.size();++i) scale=qMax(scale,(anchors[i].y()-anchors[i-1].y())/(anchors[i].x()-anchors[i-1].x()));
        return scale;
    }
    QJsonObject json() const
    {
        QJsonObject o;o.insert("format",1);o.insert("referenceLane",referenceLane);o.insert("origin",origin);o.insert("points",records);return o;
    }
    bool restore(const QJsonObject& o,QString* error=nullptr)
    {
        if (o.value("format").toInt()!=1) return fail(error,QStringLiteral(u"\u5bf9\u9f50\u65b9\u6848\u7248\u672c\u4e0d\u652f\u6301\u3002"));
        referenceLane=o.value("referenceLane").toInt();origin=o.value("origin").toDouble();records=o.value("points").toArray();
        if (referenceLane!=0 && referenceLane!=1) return fail(error,QStringLiteral(u"\u53c2\u8003\u8f66\u9053\u65e0\u6548\u3002"));
        return rebuild(error);
    }
private:
    bool fail(QString* error,const QString& text) const {if(error)*error=text;return false;}
};
