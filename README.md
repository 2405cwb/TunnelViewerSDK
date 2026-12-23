# TunnelViewerSDK

TunnelViewerSDK 是一个基于 **Qt Graphics View** 的连续影像浏览与通用标注 SDK，主要用于隧道/道路等长距离连续影像场景。

当前工程已经将数据库切片、普通单图和 ImagePack 三类数据源统一到同一套显示链路中，并提供连续布局、异步加载、缩略图/高清切换、缓存预取、坐标转换、标注管理和网格选择等通用能力。

> 当前主要构建环境：**Windows x64 + Visual Studio 2015 / v140 + Qt 5.8.0**

### 2026-12-23 · 通用与隧道 SDK 合并

一个库、一套类型。在同一进程可同时创建通用视图与连续隧道视图，无须按公路或地铁编译 SDK。使用新头文件时请重建静态库及所有调用方，不能与旧版二进制混用。

```cpp
TiledGraphicsView images(parent);  // 保留默认软件视口、普通图片、ImagePack 和原有 LOD
TiledGraphicsView tunnel(parent, TiledGraphicsView::PriorityDatabase);
tunnel.setAsyncRoadNavigation(useDeferredNavigation); // 公路开启，地铁关闭
tunnel.setHighResolutionThreshold(userPercent);        // 0 表示始终加载原图
```

- 连续数据库视图默认启用 OpenGL、横向布局、按物理比例加载原图。两种模式共享纹理预算、相机及切片边界、车道对齐、缩略图缓存与可见请求调度。公路数据源可通过 `deferGeometryLoading`、`useLightweightValidation` 和 `createFromInfo` 选择延迟读取及校验方式。原有工厂无需实现新方法。
- `loadRoute(path, progress, catalog, preloadGeometry)` 允许复用目录和进度；`focusOnImage` 支持等待网格就绪后定位。切换工程前可用 `waitForImageIo()` 等待后台读取。普通视图仍支持切换渲染后端、虚拟序列、网格及标注图层。
- `setDrawingGeometry(Shape_Line, true)` 启用自由描线；`hasPendingDrawing()` 可检查未完成手势。原有矩形、斜矩形、三点矩形编号为 3、4、5；新增 `Shape_Draft=6` 仅表示待定轮廓，业务端应先确认点、线、面再保存。
- 连续隧道视图恢复待定轮廓提示：左键落点，右键结束后选择点、线或面，Ctrl+Z 撤点，Esc 取消。与合并前地铁静态库对照，空场景回放 59 步，13 次完成绘制的几何及各步待绘状态一致。仅恢复提示，不改普通视图、接口和存储格式；弹窗及保存分支只核对代码。
- 图元在内存中统一为自定义覆盖物 7、轨枕 8、拱脚线 9、用户线 10。隧道定位与用户线管理器使用 `TunnelViewerLegacy` 读写旧 7、8；其他管理器保留现代编号。自定义存储应在边界调用 `elementTypeFromPersistedValue` / `elementTypeToPersistedValue`，不要直接强转或批量重写旧库。无需迁移病害数据。
- VS 工程优先用宿主的 OpenCV（含 ProductMode.props 的隧道目录为 4.6，通用默认 3.2）。可用 `HnCvRoot`、`HnCvVersion` 指定路径和版本号（320 / 460），qmake 用 `HN_CV_ROOT`。ImagePack 功能需在应用目录部署对应的 ImagePack.dll。
- 回归：Qt 5.8 / VS2015 x64 下在 tests/labels、tests/compat 各运行 qmake、nmake 和生成的测试程序。兼容测试用环境变量 `SdkLocalCv` 指向 OpenCV 3.2 根目录；将 ImagePack.dll 放到测试 EXE 旁，`HN_TEST_PACK` 指向只读 .jph 样例。验证了两套编号读写、矩形/待定轮廓、取消描线、普通图片序列、网格、ImagePack 索引加载和小比例标注。公路、地铁合成四瓦片实测：1.9% 显示编号和中文；10.2% 首次上传四块，热缓存滚动和画线各 12 步均未重复上传整块原图。此结果不代表现场端到端延迟。另用无损瓦片在 100%、125%、150%、200% 四档 DPI 下核对 10 档门槛、原始像素、预览重试和状态栏显示，均通过。

### 2026-12-22 · 适窗浏览时显示病害注释

公路和地铁共用同一规则：屏幕上 `Type_Disease` 的点、线、面默认不再因缩小而隐藏文字。设备像素比为 2 时，界面 1.9% 对应 Qt 逻辑比例 0.0095，旧版低于 0.01 就只画形状。现在 `labelMinLod()` 对未配置的病害返回 0，其他图元仍返回 0.01。

- `ShowLabel=false` 仍隐藏文字。已有 `LabelMinLod` 优先，按逻辑比例判断，等于门槛时显示；0 表示不设最小比例。
- 离屏导出（`widget == nullptr`）默认门槛仍是 0.01，显式门槛仍生效。高清切换、纹理缓存和病害存储不变。
- 重新生成 SDK 并链接宿主程序，不需要迁移数据。要恢复旧版屏幕规则，在创建图元时调用 `item->setAttribute(AnnotationAttributeKey::LabelMinLod, 0.01);`。

**验证**：Qt 5.8.0 / v140 x64 下独立构建 Debug、Release，通过点线面、属性读写、显隐、边界值、非病害和离屏导出的绘制回归。另在 Raster 和 OpenGL 视口核对了 1.9% 文字。复测时先生成默认目录的 Release 库，在 Qt x64 开发环境进入 `tests/labels`，依次执行 `qmake hnLabelCheck.pro`、`nmake`、`release\hnLabelCheck.exe`。测试使用内存图形，不打开业务工程。

**2026-12-22 · [OpenGL 高清滚动与画线优化：接入、内存策略和验证结果](OPENGL_TEXTURE_CACHE.md)**。默认仍为 Raster，使用 OpenGL 数据库切片的项目更新后需重新链接静态库。

---

## 1. SDK 职责

TunnelViewerSDK 负责：

- 连续影像布局与浏览；
- 滚动、缩放、定位；
- 缩略图与高清图按需加载；
- 异步加载与缓存；
- 数据库切片、普通图片、ImagePack 的统一显示；
- 图片局部坐标与 Scene 全局坐标转换；
- 通用标注 Item / Manager；
- 网格点选、矩形选择、折线选择；
- 亮度、对比度、锐化等显示调节；
- 卷帘对比等通用视图能力。

TunnelViewerSDK **不负责具体业务语义**，例如：

- 工程真实里程与业务桩号换算；
- 公路病害类型、等级和扣分规则；
- 业务数据库增删改查；
- 路面材质、检测标准、报表；
- 项目特有弹窗和业务流程。

这些逻辑应由上层业务软件完成。

---

## 2. 工程结构

```text
TunnelViewerSDK/
├─ include/                    # 公共头文件
│  ├─ AbstractSourceFactory.h
│  ├─ AbstractTileSource.h
│  ├─ DefectManager.h
│  ├─ IDefectStorage.h
│  ├─ ImagePackReader.h
│  ├─ VirtualImageSequence.h
│  ├─ WholeImageSourceFactory.h
│  ├─ WholeImageTileSource.h
│  ├─ items/
│  └─ tools/
│
├─ src/                        # 主要实现
│  ├─ TiledGraphicsView.*
│  ├─ TunnelViewerController.*
│  ├─ TunnelSectionItem.*
│  ├─ AsyncImageLoader.*
│  ├─ ImagePackReader.cpp
│  ├─ VirtualImageSequence.cpp
│  └─ GridSelectionTool.cpp
│
├─ third_party/
│  └─ ImagePackSDK/            # ImagePack 公共头与示例
│
├─ docs/                       # 设计/调用说明
├─ SDK.pro                     # qmake 工程
├─ TunnelViewerSDK.sln         # Visual Studio 解决方案
├─ TunnelViewerSDK.vcxproj
├─ VALIDATION_CHECKLIST.md     # 回归检查清单
└─ README.md
```

---

## 3. 核心结构

```text
业务层
  │
  ▼
TunnelViewerController
  │
  ├─ 数据库切片
  │      ▼
  │  AbstractSourceFactory
  │      ▼
  │  AbstractTileSource
  │
  ├─ 普通图片
  │      ▼
  │  FileSequenceFrameSource
  │
  └─ ImagePack
         ▼
     PackSequenceFrameSource
         ▼
     ImagePackReader
         ▼
     ImagePack.dll

普通图片 / ImagePack
        │
        └──────────────┐
                       ▼
              ISequenceFrameSource
                       ▼
              loadSequenceSource()
                       ▼
              TiledGraphicsView
                       ▼
      缩略图 / 高清图 / 缓存 / 预加载 / 绘制
```

普通图片与 ImagePack 只在数据读取入口不同。

进入 `ISequenceFrameSource` 之后，两种模式共用相同的：

- 连续布局；
- 缩略图浏览；
- 高清图按需加载；
- 缓存和预取；
- 滚动缩放；
- 镜像；
- 亮度、对比度、锐化；
- 绘制逻辑。

---

## 4. 主要类

| 类 | 作用 |
| --- | --- |
| `TunnelViewerController` | 对外控制入口，负责加载数据库、普通图片或 ImagePack。 |
| `TiledGraphicsView` | 连续影像 Scene/View 核心，负责布局、滚动、缩放、缓存调度和坐标转换。 |
| `TunnelSectionItem` | 数据库切片/单段影像显示 Item。 |
| `AsyncImageLoader` | 图片、缩略图和切片异步加载。 |
| `VirtualImageSequence` | 普通单图与 ImagePack 共用的虚拟连续序列层。 |
| `ImagePackReader` | 运行时动态加载 `ImagePack.dll` 并读取 Pack。 |
| `AbstractSourceFactory` | 数据源工厂抽象。 |
| `AbstractTileSource` | 数据库/切片数据源抽象。 |
| `WholeImageSourceFactory` | 普通整图数据源工厂。 |
| `DefectManager` | SDK 通用标注管理。 |
| `GridSelectionTool` | 点、矩形、折线网格选择。 |

---

## 5. 支持的数据源

### 5.1 数据库切片

通过：

```cpp
controller->setSourceFactory(factory);
controller->loadRoute(rootPath);
```

加载。

当前控制器会扫描工厂提供的文件过滤规则，并读取数据库中的尺寸、原图名以及可选真实里程信息。

---

### 5.2 普通图片列表

业务层已经确定图片顺序时，建议直接传入图片列表：

```cpp
controller->loadImages(imagePaths);
```

普通图片通过 `FileSequenceFrameSource` 读取，然后进入统一虚拟序列显示链路。

---

### 5.3 ImagePack

当前 TunnelViewerSDK 使用正式 ImagePack SDK 接口读取 Pack。

正式文件命名：

```text
img_<tag>.jph
img_<tag>_0001.jpd
img_<tag>_0002.jpd
...
```

示例：

```text
img_20260827134520.jph
img_20260827134520_0001.jpd
img_20260827134520_0002.jpd
```

加载方式：

```cpp
PackRouteOptions options;
options.orientation = LayoutOrientation::Vertical;
options.scrollSpeed = 50;

if (!controller->loadPackRoute("D:/data/pack", options)) {
    // 处理加载失败
}
```

也可以直接传 `.jph`：

```cpp
controller->loadPackRoute(
    "D:/data/pack/img_20260827134520.jph",
    options);
```

如果传入目录，则该目录中应只有一个符合规则的 `img_*.jph`。

如果存在多个 Pack，SDK 会返回失败，不会自动猜测应该打开哪一个。

---

## 6. ImagePack 运行方式

TunnelViewerSDK 本身是静态库。

`ImagePackReader` **不直接链接 `ImagePack.lib`**，而是通过 `QLibrary` 在运行时加载：

```text
ImagePack.dll
```

因此业务软件不需要额外链接 `ImagePack.lib`，但最终 EXE 运行目录必须能够找到正确架构的：

```text
ImagePack.dll
```

当前代码使用 ImagePack C API，例如：

```text
ImagePack_Create
ImagePack_OpenReader
ImagePack_GetImageCount
ImagePack_GetImageList
ImagePack_GetJpegSize
ImagePack_ReadJpeg
ImagePack_Close
ImagePack_Destroy
```

TunnelViewerSDK 只负责读取，不重复实现 ImagePack Writer 和二进制格式。

---

## 7. 构建环境

当前 Visual Studio 工程配置为：

```text
Visual Studio 2015
PlatformToolset = v140
Windows SDK = 8.1
Platform = x64
Qt = 5.8.0
```

Qt 模块：

```text
Core
Gui
Widgets
Concurrent
Sql
```

C++ 标准：

```text
C++11
```

---

## 8. OpenCV 依赖

| 默认配置 | 头文件与库的根目录 | Release / Debug |
| --- | --- | --- |
| 通用 | `../3rd/opencv3.2.0` | `opencv_world320.lib` / `opencv_world320d.lib` |
| 隧道宿主（上级目录有 ProductMode.props） | `../3rd/opencv4.6` | `opencv_world460.lib` / `opencv_world460d.lib` |

目录下应有 include 和 lib。请确保宿主、静态库和部署的 DLL 使用同一 OpenCV 版本。自定义路径时，MSBuild 传入 `/p:HnCvRoot=...` 和 `/p:HnCvVersion=320` 或 `460`；qmake 传入 `HN_CV_ROOT=...` 和 `HN_CV_VERSION=320` 或 `460`。无需在两个项目中维护不同的源码。

---

## 9. ImagePackSDK 本地依赖

Git 仓库当前主要保留：

```text
third_party/ImagePackSDK/include/ImagePackApi.h
third_party/ImagePackSDK/ImagePackSdkExample.cpp
third_party/ImagePackSDK/README.md
```

构建时若存在以下对应配置的文件，工程会从该路径复制运行库：

```text
third_party/ImagePackSDK/bin/x64/Debug/ImagePack.dll
third_party/ImagePackSDK/bin/x64/Release/ImagePack.dll
```

使用 ImagePack 时，需将 DLL 部署到程序目录；单图和普通数据库项目不要求部署。

建议目录：

```text
third_party/ImagePackSDK/
├─ include/
│  └─ ImagePackApi.h
├─ bin/
│  └─ x64/
│     ├─ Debug/
│     │  └─ ImagePack.dll
│     └─ Release/
│        └─ ImagePack.dll
└─ ImagePackSdkExample.cpp
```

---

## 10. Visual Studio 构建

打开：

```text
TunnelViewerSDK.sln
```

选择：

```text
Debug | x64
```

或：

```text
Release | x64
```

工程类型：

```text
StaticLibrary
```

最终输出：

```text
TunnelViewerSDK.lib
```

并通过 Post Build 将对应的：

```text
ImagePack.dll
```

复制到输出目录。

---

## 11. qmake 构建

qmake 工程入口：

```text
SDK.pro
```

主要配置：

```text
TEMPLATE = lib
CONFIG += staticlib
CONFIG += c++11
QT += widgets concurrent sql
```

修改源文件或头文件后，需要同步维护：

```text
SDK.pro
TunnelViewerSDK.vcxproj
TunnelViewerSDK.vcxproj.filters
```

---

## 12. 最小接入示例

### 创建 View 与 Controller

```cpp
auto* view = new TiledGraphicsView(parent);
auto* controller = new TunnelViewerController(view, parent);
```

### 普通图片

```cpp
controller->setSourceFactory(
    new WholeImageSourceFactory(
        LayoutOrientation::VerticalReverse,
        50,
        0,
        false,
        false));

controller->loadImages(imagePaths);
```

### ImagePack

```cpp
PackRouteOptions options;
options.orientation = LayoutOrientation::Vertical;
options.scrollSpeed = 50;

controller->loadPackRoute(packPath, options);
```

---

## 13. 可见图片

如果业务层只需要当前视口真正相交的图片名：

```cpp
QStringList names =
    controller->visibleImageFileNames();
```

普通图片/数据库模式通常返回原始图片名称。

ImagePack 本身不保存原文件名，因此 Pack 模式使用稳定的 `sourceIndex` 标识。

---

## 14. 坐标模型

SDK 中需要区分：

| 坐标 | 含义 |
| --- | --- |
| Viewport | 鼠标相对于 `TiledGraphicsView::viewport()` 的坐标。 |
| Scene | 整条连续路线的全局图形坐标。 |
| Image Local | 单张原始图片内部的像素坐标。 |

单图坐标转 Scene：

```cpp
QPointF scenePoint =
    view->mapToGlobalScene(imageName, localX, localY);
```

Scene 反查图片坐标：

```cpp
QString imageName;
int localX = 0;
int localY = 0;

bool ok = view->GlobalSceneToMap(
    scenePoint,
    imageName,
    localX,
    localY);
```

业务标注与里程换算建议始终基于稳定的图片 key 和 SDK 坐标 API，不要直接根据当前 Scene 排列位置自行推算。

---

## 15. 缓存与性能

SDK 使用受控滑动窗口，不会主动将整个长距离工程全部高清加载进内存。

主要策略包括：

- 缩略图预加载；
- 当前视口附近高清加载；
- 快速滚动时缩小高清加载窗口；
- 离开调度区域后释放高清资源；
- 虚拟序列 Preview / Full Cache 分离；
- 根据滚动方向动态调整 Prefetch；
- 数据库图片使用有序布局索引减少全量扫描。

遇到大工程内存或滚动性能问题时，应优先检查：

```text
预加载窗口
缓存预算
滚动速度
图片尺寸
磁盘 IO
标注数量
```

而不是简单提高全局缓存上限。

---

## 16. 网格选择

`GridSelectionTool` 只负责几何选格，不处理业务病害逻辑。

支持：

```text
Point
Rectangle
Polyline
```

典型调用：

```cpp
GridCell cell =
    GridSelectionTool::cellForPoint(spec, point);

QVector<GridCell> rectCells =
    GridSelectionTool::selectByRect(
        spec,
        rect,
        GridSelectionTool::FullyContained);

QVector<GridCell> lineCells =
    GridSelectionTool::selectByPolyline(
        spec,
        points);
```

业务层负责将这些网格映射到自己的病害、数据库和扣分逻辑。

---

## 17. 标注边界

SDK 中的：

```text
AnnotationData
DefectData
DefectManager
DefectShapeItem
```

属于通用标注能力。

业务唯一键可以作为不透明字符串或 `attributes` 数据传入 SDK，但 SDK 不应解析具体业务表名、病害类型或业务主键含义。

---

## 18. 常见问题

### ImagePack 加载失败

检查：

1. 是否存在 `ImagePack.dll`；
2. DLL 是否为 x64；
3. `.jph` 文件名是否符合 `img_<tag>.jph`；
4. 对应 `.jpd` 是否齐全；
5. 传目录时是否存在多个 `img_*.jph`；
6. DLL API 版本是否与当前 `ImagePackApi.h` 匹配。

### Visual Studio 编译找不到 OpenCV

按第 8 节核对当前项目实际选择的版本和 include、lib 路径。

### 编译完成但运行提示找不到 ImagePack.dll

将正确配置的：

```text
ImagePack.dll
```

复制到最终业务 EXE 目录。

### 图片能显示但业务标注位置错误

优先检查：

```text
图片 key
mapToGlobalScene()
GlobalSceneToMap()
布局方向
水平/垂直镜像
业务里程换算
```

不要直接把缓存是否命中作为第一判断依据。

---

## 19. 回归验证

统一 SDK 替换到业务软件后，建议至少检查：

- Debug / Release x64 编译；
- 数据库路线加载；
- 普通整图加载；
- ImagePack 加载；
- 滚动与缩放；
- 缩略图与高清切换；
- 坐标转换；
- 镜像；
- 亮度/对比度/锐化；
- 网格选择；
- 标注加载与保存；
- 卷帘对比；
- 清空工程后重新加载；
- 历史数据兼容。

详细项目回归项见：

```text
VALIDATION_CHECKLIST.md
```

---

## 20. 开发约束

后续维护建议遵守：

1. SDK 核心保持业务无关，不引入具体项目数据库和病害规则。
2. 新数据源优先实现统一数据源接口，不在 `TiledGraphicsView` 中硬编码新文件格式。
3. ImagePack 格式由 ImagePackSDK 负责，TunnelViewerSDK 不重复实现 Writer。
4. 保持旧公开枚举和持久化结构兼容，避免破坏历史数据。
5. 坐标相关修改必须同时验证正序、反序、水平、垂直以及镜像情况。
6. 缓存优化必须有明确失效和释放时机。
7. 新功能完成后同步更新 qmake / Visual Studio 工程文件和 README。

---

## 21. 文档

当前建议长期保留：

```text
README.md
VALIDATION_CHECKLIST.md
docs/TunnelViewerSDK_优化报告与调用指南_收束版.docx
third_party/ImagePackSDK/README.md
```

阶段性合并记录、静态检查日志和临时验证报告不建议长期保留在仓库根目录，相关历史可通过 Git Commit 追溯。
