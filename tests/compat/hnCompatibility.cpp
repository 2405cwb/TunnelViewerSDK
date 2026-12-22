#include <QtTest/QtTest>
#include "TiledGraphicsView.h"
#include "TunnelViewerController.h"
#include "tools/AbstractTool.h"
#include "tools/GridSelectionTool.h"
#include "IDefectStorage.h"
#include "WholeImageSourceFactory.h"

class hnMemoryStorage : public IDefectStorage
{
public:
    QList<DefectData> m_records;
    QList<DefectData> loadAll(const QString&) override
    {
        // 仅读取测试内存中的记录。
        return m_records;
    }
    bool saveAll(const QList<DefectData>& records, const QString&) override
    {
        // 捕获管理器实际输出，不连接任何业务库。
        m_records = records;
        return true;
    }
};

class hnCompatibility : public QObject
{
    Q_OBJECT
private slots:
    void numbering();
    void drawing();
    void sequenceAndGrid();
    void pack();
};

void hnCompatibility::numbering()
{
    // 同一存储值在不同数据来源下含义不同，检查实际管理器读、写和再次读取。
    TiledGraphicsView view(nullptr, TiledGraphicsView::PriorityDatabase);
    for (int nCode : {7, 8})
    {
        DefectManager* pLegacy = view.tunnelLocManager();
        ElementType legacy = Type_SPRINGING_LOC;
        ElementType modern = Type_CustomOverlay;
        if (nCode == 8)
        {
            pLegacy = view.architraveLineManager();
            legacy = Type_UserLine;
            modern = Type_Sleeper;
        }
        for (DefectManager* pManager : {pLegacy, view.defectManager()})
        {
            hnMemoryStorage* pStorage = new hnMemoryStorage;
            pManager->setStorageStrategy(pStorage);
            pManager->setConnectionUri(QStringLiteral("memory"));
            DefectData line;
            line.uuid = nCode;
            line.type = Shape_Line;
            line.shape.moveTo(1, 1);
            line.shape.lineTo(2, 2);
            line.attributes[AnnotationAttributeKey::LegacyElementType] = nCode;
            pStorage->m_records.append(line);
            ElementType expected = modern;
            if (pManager == pLegacy) expected = legacy;
            for (int i = 0; i < 2; i++)
            {
                QVERIFY(pManager->loadDefects());
                QCOMPARE(pManager->items().size(), 1);
                QCOMPARE(int(pManager->items().first()->m_elementType), int(expected));
                QVERIFY(pManager->saveDefects());
                QCOMPARE(pStorage->m_records.size(), 1);
                QCOMPARE(pStorage->m_records.first().attributes.value(AnnotationAttributeKey::LegacyElementType).toInt(), nCode);
            }
        }
    }
}

void hnCompatibility::drawing()
{
    // 矩形与待定轮廓分别走自己的完成手势，取消自由描线不得提交。
    QCOMPARE(int(Shape_Rectangle), 3);
    QCOMPARE(int(Shape_Draft), 6);
    TiledGraphicsView view;
    view.setSceneRect(0, 0, 1000, 1000);
    QList<int> results;
    connect(&view, &TiledGraphicsView::sigGeometryDrawn, this, [&results](DrawShape shape, QPainterPath) {
        results.append(int(shape));
    });
    view.startDrawingDefect(Shape_Rectangle);
    view.activeTool()->handleMousePress(QPointF(20, 20), Qt::LeftButton);
    view.activeTool()->handleMousePress(QPointF(50, 60), Qt::RightButton);
    view.startDrawingDefect(Shape_Draft);
    view.activeTool()->handleMousePress(QPointF(10, 10), Qt::LeftButton);
    view.activeTool()->handleMousePress(QPointF(10, 10), Qt::RightButton);
    view.setDrawingGeometry(Shape_Line, true);
    view.activeTool()->handleMousePress(QPointF(20, 20), Qt::LeftButton);
    QVERIFY(view.hasPendingDrawing());
    view.cancelCurrentDrawing();
    QVERIFY(!view.hasPendingDrawing());
    QCOMPARE(results, QList<int>() << 3 << 6);
}

void hnCompatibility::sequenceAndGrid()
{
    // 验证默认软件视口、普通图片序列、坐标网格及清空重用。
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QStringList paths;
    for (int i = 0; i < 2; i++)
    {
        QImage image(320, 240, QImage::Format_RGB32);
        image.fill(QColor(90, i * 100, 20));
        paths << QDir(dir.path()).filePath(QString::number(i) + QStringLiteral(".png"));
        QVERIFY(image.save(paths.last()));
    }
    TiledGraphicsView view;
    QCOMPARE(int(view.renderBackend()), int(TiledGraphicsView::RenderBackend_Raster));
    TunnelViewerController controller(&view);
    controller.setSourceFactory(new WholeImageSourceFactory);
    QVERIFY(controller.loadImages(paths));
    QCOMPARE(view.imageCount(), 2);
    PhysicalGridSpec grid;
    grid.imagePixelSize = QSize(320, 240);
    grid.physicalSizeMeters = QSizeF(3.2, 2.4);
    QVERIFY(GridSelectionTool::cellForPoint(grid, QPointF(50, 50)).isValid());
    view.clear();
    QCOMPARE(view.imageCount(), 0);
}

void hnCompatibility::pack()
{
    // 使用外部提供的只读样例验证 DLL、索引和虚拟序列，不提交影像文件。
    QString qstrIndex = QString::fromLocal8Bit(qgetenv("HN_TEST_PACK"));
    if (qstrIndex.isEmpty()) QSKIP("Set HN_TEST_PACK to an ImagePack index");
    TiledGraphicsView view;
    TunnelViewerController controller(&view);
    QVERIFY(controller.loadPackRoute(qstrIndex));
    QVERIFY(view.imageCount() > 0);
    QCOMPARE(view.imageCount(), controller.packFrameInfos().size());
}

QTEST_MAIN(hnCompatibility)
#include "hnCompatibility.moc"
