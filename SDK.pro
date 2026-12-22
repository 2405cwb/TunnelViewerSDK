win32:CONFIG += win64
QT       += widgets concurrent sql
win32:equals(QT_VERSION, 5.8.0):QT += gui-private core-private
HEADERS += src/hnTextureViewportWidget.h
SOURCES += src/hnTextureViewportWidget.cpp
TARGET    = TunnelViewerSDK
TEMPLATE  = lib
CONFIG   += staticlib  # 🟢 声明为静态库，方便同事直接集成

# 🟢 2. C++ 标准配置
CONFIG += c++11 console
# 如果用的是较新的 Qt6，可能需要 c++17
# CONFIG += c++17
 
 
# 定义头文件搜索路径，方便内部引用
isEmpty(HN_CV_ROOT) {
    HN_CV_ROOT = $$PWD/../3rd/opencv3.2.0
    exists($$PWD/../ProductMode.props): HN_CV_ROOT = $$PWD/../3rd/opencv4.6
}
isEmpty(HN_CV_VERSION) {
    HN_CV_VERSION = 320
    exists($$HN_CV_ROOT/lib/opencv_world460.lib): HN_CV_VERSION = 460
}
HEADERS += src/hnRoadViewportWidget.h
INCLUDEPATH += $$PWD/include \
               $$PWD/include/items \
               $$PWD/include/tools \
               $$PWD/src \
               $$HN_CV_ROOT/include \
               $$PWD/third_party/ImagePackSDK/include

win32-msvc*:CONFIG(debug, debug|release) {
    LIBS += -L$$HN_CV_ROOT/lib -lopencv_world$${HN_CV_VERSION}d
    exists($$PWD/third_party/ImagePackSDK/bin/x64/Debug/ImagePack.dll): QMAKE_POST_LINK += $$quote(cmd /c copy /Y $$shell_path($$PWD/third_party/ImagePackSDK/bin/x64/Debug/ImagePack.dll) $$shell_path($$OUT_PWD/ImagePack.dll))
}

win32-msvc*:CONFIG(release, debug|release) {
    LIBS += -L$$HN_CV_ROOT/lib -lopencv_world$${HN_CV_VERSION}
    exists($$PWD/third_party/ImagePackSDK/bin/x64/Release/ImagePack.dll): QMAKE_POST_LINK += $$quote(cmd /c copy /Y $$shell_path($$PWD/third_party/ImagePackSDK/bin/x64/Release/ImagePack.dll) $$shell_path($$OUT_PWD/ImagePack.dll))
}

# 公开给同事的接口头文件
HEADERS += \
    include/TunnelGlobal.h \
    include/ImageDisplayAdjustments.h \
    include/ImageCacheManager.h \
    include/ImageCoordinateMapper.h \
    include/ImageLayoutManager.h \
    include/ImageSource.h \
    include/AbstractSourceFactory.h \
    include/AbstractTileSource.h \
    include/IDefectStorage.h \
    include/DefectManager.h \
    include/ImagePackReader.h \
    third_party/ImagePackSDK/include/ImagePackApi.h \
    include/WholeImageTileSource.h \
    include/WholeImageSourceFactory.h \
	include/VirtualImageSequence.h \
    include/tools/AbstractTool.h \
    include/tools/GridSelectionTool.h \
    src/TiledGraphicsView.h \
    src/TunnelViewerController.h \
    src/TunnelSectionItem.h \
	include/items/DefectShapeItem.h \
	src/AsyncImageLoader.h \
    include/ThumbnailTileDatabase.h \
    src/ThumbnailTilePreview.h \
    src/ImageAcquisitionOverlay.h \
    src/ThumbnailPreviewCache.h

# 内部实现文件
SOURCES += \
    src/TiledGraphicsView.cpp \
    src/TunnelViewerController.cpp \
    src/TunnelSectionItem.cpp \
    src/AsyncImageLoader.cpp \
    src/ThumbnailTileDatabase.cpp \
    src/ThumbnailTilePreview.cpp \
    src/ImageAcquisitionOverlay.cpp \
    src/ThumbnailPreviewCache.cpp \
    src/ImagePackReader.cpp \
    src/GridSelectionTool.cpp \
	src/VirtualImageSequence.cpp \
	include/items/DefectShapeItem.cpp
	
win32-msvc* {
    
    # 强制 UTF-8，解决乱码
    QMAKE_CXXFLAGS += /utf-8
}

HEADERS += include/LaneAlignment.h

HEADERS += include/TileDatabaseGeometry.h

SOURCES += src/hnImageBrightnessAdjustment.cpp
HEADERS += src/hnImageBrightnessAdjustment.h
SOURCES += src/hnRoadBrowseCache.cpp
SOURCES += src/RoadLoadTrace.cpp
SOURCES += src/TileGeometryLoader.cpp
HEADERS += src/TileGeometryLoader.h
HEADERS += include/hnRoadBrowseCache.h
HEADERS += include/RoadCameraBrightness.h
HEADERS += include/RoadLoadTrace.h
