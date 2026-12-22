#include "items/DefectShapeItem.h"
#include <QtTest/QtTest>

class hnLabelItem : public DefectShapeItem
{
public:
    using DefectShapeItem::DefectShapeItem;
    using DefectShapeItem::paint;
};

class hnLabelCheck : public QObject
{
    Q_OBJECT
private:
    QImage renderLabel(hnLabelItem& item, double dLod, bool bScreen);
private slots:
    void screenDefaults();
    void explicitSettings();
    void exportAndOtherTypes();
};

QImage hnLabelCheck::renderLabel(hnLabelItem& item, double dLod, bool bScreen)
{
    // 同一绘图设备上模拟屏幕和离屏导出。DPR 2 时逻辑比例 0.0095 对应界面 1.9%。
    QWidget viewport;
    viewport.resize(420, 150);
    QImage image(viewport.size() * 2, QImage::Format_RGB32);
    image.setDevicePixelRatio(2.0);
    image.fill(Qt::black);
    QStyleOptionGraphicsItem option;
    QPainter painter(&image);
    painter.translate(120, 80);
    painter.scale(dLod, dLod);
    item.paint(&painter, &option, bScreen ? &viewport : nullptr);
    painter.end();
    return image;
}

void hnLabelCheck::screenDefaults()
{
    // 用相同图形的隐藏文字帧作为对照，避免误把线条或填充当成注释。
    for (DrawShape shape : {Shape_Point, Shape_Line, Shape_Polygon})
    {
        QPainterPath path;
        if (shape == Shape_Point) path.addEllipse(QPointF(), 30, 30);
        if (shape == Shape_Line)
        {
            path.moveTo(-1000, 0);
            path.lineTo(1000, 0);
        }
        if (shape == Shape_Polygon) path.addRect(-400, -200, 800, 400);
        hnLabelItem item(path, QStringLiteral(u"248 裂缝 3.27 m"), shape, 248);
        item.setPen(QPen(Qt::white));
        item.m_elementType = Type_Disease;
        hnLabelItem restored(path, QString(), shape, 0);
        restored.fromData(item.toData());
        restored.setPen(item.pen());
        // VS2015 下普通窄字面量可能被按本机代码页二次转换，核对还原后的中文。
        QCOMPARE(restored.getName(), QStringLiteral(u"248 \u88c2\u7f1d 3.27 m"));
        QCOMPARE(restored.labelMinLod(), qreal(0));
        for (double dLod : {0.004, 0.0095, 0.01, 0.051})
        {
            QImage actual = renderLabel(restored, dLod, true);
            item.setAttribute(AnnotationAttributeKey::ShowLabel, false);
            QVERIFY(actual != renderLabel(item, dLod, true));
            item.setAttribute(AnnotationAttributeKey::ShowLabel, true);
            item.setAttribute(AnnotationAttributeKey::LabelMinLod, 0.0);
            QCOMPARE(actual, renderLabel(item, dLod, true));
        }
        QVERIFY(!restored.getAttribute(AnnotationAttributeKey::LabelMinLod).isValid());
    }
}

void hnLabelCheck::explicitSettings()
{
    // 空路径不产生线条，黑底用于精确判断显隐；门槛等号仍显示。
    hnLabelItem item(QPainterPath(), QStringLiteral("248"), Shape_Line, 248);
    item.setPen(QPen(Qt::white));
    QImage blank = renderLabel(item, 0.0095, true);
    blank.fill(Qt::black);
    item.setAttribute(AnnotationAttributeKey::LabelMinLod, 0.01);
    QCOMPARE(renderLabel(item, 0.0095, true), blank);
    QVERIFY(renderLabel(item, 0.01, true) != blank);
    item.setAttribute(AnnotationAttributeKey::LabelMinLod, 0.0);
    QVERIFY(renderLabel(item, 0.0095, true) != blank);
    item.setAttribute(AnnotationAttributeKey::ShowLabel, false);
    QCOMPARE(renderLabel(item, 0.10, true), blank);
}

void hnLabelCheck::exportAndOtherTypes()
{
    // 导出和非病害保持原门槛；拱脚线仍服从单独的显隐策略。
    hnLabelItem item(QPainterPath(), QStringLiteral("248"), Shape_Line, 248);
    item.setPen(QPen(Qt::white));
    QImage blank = renderLabel(item, 0.0095, false);
    blank.fill(Qt::black);
    QCOMPARE(renderLabel(item, 0.0095, false), blank);
    QVERIFY(renderLabel(item, 0.01, false) != blank);
    for (ElementType type : {Type_Ring, Type_Sleeper, Type_UserLine, Type_CustomOverlay})
    {
        item.m_elementType = type;
        QCOMPARE(item.labelMinLod(), qreal(0.01));
        QCOMPARE(renderLabel(item, 0.0095, true), blank);
        QVERIFY(renderLabel(item, 0.01, true) != blank);
    }
    item.m_elementType = Type_SPRINGING_LOC;
    QCOMPARE(renderLabel(item, 0.10, true), blank);
    item.setAttribute(AnnotationAttributeKey::ShowLabel, true);
    item.setAttribute(AnnotationAttributeKey::LabelMinLod, 0.0);
    QVERIFY(renderLabel(item, 0.0095, true) != blank);
    item.m_elementType = Type_Disease;
    QVERIFY(renderLabel(item, 0.0095, false) != blank);
}

QTEST_MAIN(hnLabelCheck)
#include "hnLabelCheck.moc"
