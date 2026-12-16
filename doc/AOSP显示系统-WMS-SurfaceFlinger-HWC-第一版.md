# AOSP 显示系统：WMS → SurfaceFlinger → HWC (12-13)

整套显示系统可以概括为：**WMS 负责把每个窗口组织成 SurfaceControl 树，并决定它的几何与层级；SurfaceFlinger 负责把各个 Surface 的缓冲区按层合成一帧；HWC 负责决定这一帧用硬件叠加还是 GPU 合成，并把它送到在屏上显示。** 三者通过 Binder 传递“控制面”的 Transaction，通过 BufferQueue、dmabuf 和 fence 传递“数据面”。

## 1. 全链路总览

```mermaid
flowchart TB
  subgraph APP["App 进程"]
    UI["UI Thread<br/>Choreographer.doFrame<br/>→ ViewRootImpl.performTraversals"] --> RT["RenderThread<br/>HWUI / Skia(Ganesh 或 Graphite)<br/>→ EGL swapBuffers"]
    RT --> BBQ["BLASTBufferQueue<br/>dequeueBuffer / queueBuffer"]
    UI -. "SurfaceControl.Transaction<br/>(位置/裁剪/Alpha/层级)" .-> IF
  end

  subgraph SS["system_server"]
    WC["WindowManagerCore<br/>WindowState / DisplayContent / Task"] --> SC["SurfaceControl.Transaction"]
    TR["WMShell Transitions"] --> SC
    SC --> IF["ISurfaceComposer<br/>setTransactionState (binder)"]
  end

  IF --> SF

  subgraph SFP["SurfaceFlinger 进程"]
    SF["SurfaceFlinger"] --> LT["Layer 树<br/>LayerFE / LayerBE"]
    LT --> CE["CompositionEngine<br/>Display / Output"]
    CE --> RE["RenderEngine<br/>(client 合成, GPU)"]
    CE --> DV["HWComposer / DisplayDevice"]
    VS["Scheduler / VSyncReactor<br/>RefreshRateSelector"] --> SF
  end

  BBQ -- "buffer + acquire fence" --> LT
  DV -- "validateDisplay / setClientTarget / presentDisplay" --> HWC["HWC HAL (composer AIDL/HIDL)"]
  HWC --> KMS["DRM/KMS → DPU → 面板"]
  HWC -- "retire / present fence" --> SF
  SF -- "release fence" --> BBQ
```

## 2. 三方的职责边界

| 组件                      | 所在进程                      | 负责                                              | 不负责       |
| ----------------------- | ------------------------- | ----------------------------------------------- | --------- |
| WMS (WindowManagerCore) | system_server             | 窗口新增/删除、Z 序、焦点、Insets、动画、SurfaceControl 生命周期与几何 | 像素合成      |
| SurfaceFlinger          | surfaceflinger            | Layer 树、BufferQueue 消费、合成方式选择、VSync 分发、刷新率      | 窗口业务规则    |
| HWC HAL                 | vendor (composer service) | 叠加平面分配、显示模式、电源、present fence                    | 层的 Z 序和策略 |

## 3. WMS 侧：从窗口到 SurfaceControl

- **窗口建模**：`WindowState` 表示一个窗口，`DisplayContent` 是该屏的窗口树根，`Task`、`ActivityRecord` 组织 Activity。`WindowState` 持有 `SurfaceControl`；真正的缓冲区生产者接口 `Surface(SurfaceControl)` 交给 App 的 `ViewRootImpl`。
- **Surface 创建**：App 添加窗口时执行 addWindow → `WindowState` 通过 `SurfaceSession` 向 SF 请求创建 Layer；SF 在 `Layer` 中建好 `BufferQueue`/`BLASTBufferQueue` 后，把 `SurfaceControl`（含 handle）返回给 WMS，WMS 再把 `Surface` 发给 App。这样 **WMS 持有 SurfaceControl，用于调整外观；App 只持有 Surface，用于生产像素**。<RichMediaReference>["<https://source.android.google.cn/docs/core/graphics/surfaceflinger-windowmanager?hl=zh-cn>"]</RichMediaReference>
- **布局**：`relayoutWindow()` 里完成测量后，WMS 计算出 frame、crop、insets、缩放、Alpha、Z 序，把这些值写进一个 `SurfaceControl.Transaction`，再通过 `ISurfaceComposer.setTransactionState` 提交给 SF。**Transaction 是原子的**，同一帧内的 resize 和位置变化会一起生效。
- **BLAST 机制**：Android 11 引入的 `BLASTBufferQueue` 把 Transaction 与 buffer 绑定为一次提交；Android 12 起，App 窗口默认走 BLAST。WMS 需要用 `BLASTSyncEngine` 等待某个 window 的最后一帧就绪时，会请求 App 通过 `syncInputWindows` 返回 ready，以完成窗口切换或转场同步。
- **转场**：Android 12+ 的 WMShell `Transitions` 接管了 App 启动、关闭、分屏的动画，并在动画每一帧提交 Transaction。
- **版本演进**：Android 14、Android 15 把 WMS 的核心逻辑继续拆入 `WindowManagerCore` 等类，`WindowManagerService` 逐渐只承担外壳职责；具体版本以你手上分支的源码为准。

## 4. SurfaceFlinger 侧

**4.1 Layer 树**  
每个 Surface 对应一个 `Layer`。`Layer` 保存几何、Z 序、Alpha、Matrix、crop、buffer，父节点负责裁剪（如 SurfaceView 的 container）。Android 14 左右，Layer 内部拆出了前端和后端：前端 `LayerFE` 向 CompositionEngine 暴露只读的合成状态，后端 `LayerBE` 管理生命周期与 buffer 状态。

**4.2 CompositionEngine**  
`CompositionEngine → Display → Output`，`Display` 持有 `DisplaySurface` 和客户端合成目标 buffer。每帧它向 HWC `validateDisplay()`，拿到每个层是 `DEVICE(overlay)` 还是 `CLIENT(GPU)` 的结论，再把 CLIENT 的层用 `RenderEngine` 画进 client target，最后交给 HWC present。

**4.3 GPU 合成与硬件叠加**  
HWC 会从 SF 收到完整层列表，并回答“每个层由硬件 overlay 还是 GLES 合成”；SF 处理所有 GPU 合成，把输出 buffer 交给 HWC，其余由 HWC 完成。<RichMediaReference>["<https://source.android.google.cn/docs/core/graphics/arch-sf-hwc?hl=zh-cn>"]</RichMediaReference>

| 合成方式            | 执行者          | 触发条件（典型）                                      |
| --------------- | ------------ | --------------------------------------------- |
| DEVICE（overlay） | HWC/DPU      | 层数未超过 overlay 数量、无需要混合的特殊效果、格式与缩放受硬件支持        |
| CLIENT（GPU）     | RenderEngine | overlay 不足、层带圆角或模糊、Alpha 混合角度复杂、旋转、受保护内容与截图路径 |
| 混合              | 两者           | 最顶层 UI 交给 GPU 合成到 client target，再和视频层一起给 HWC  |

HWC 实现至少要支持 4 个 overlay、逐像素和逐平面 Alpha、受保护视频路径以及 YUV、RGBA 格式等。<RichMediaReference>["<https://source.android.google.cn/docs/core/graphics/implement-hwc?hl=zh-cn>"]</RichMediaReference>

**4.4 缓冲区与 fence**  
生产者通过 `queueBuffer(buf, acquire_fence)` 交出 buffer；SF 在 latch 时再等 acquire fence 开始显现；HWC present 后返回 present fence，SF 再把 release fence 回传给生产者，后者才能复用这块 buffer。**全链路异步靠 sync_file fd 串起来，CPU 几乎不阻塞。**

**4.5 Scheduler 与 VSync**

- 软件 VSync 由 `VSyncReactor` 从 HWC 的硬件 VSync 回调派生，通过相位偏移分出 `VSYNC-app` 和 `VSYNC-sf`，让 App 的绘制与 SF 的合成错开半个周期。
- `RefreshRateSelector`（Android 12+）根据当前焦点窗口的 `setFrameRate` 请求、触摸状态、电源状态选显示模式；`Surface.setFrameRate` 在 Android 11+ 可用。
- `FrameTimeline` 给出每帧的 `startTime`、`presentTime`、`deadline`，是 Perfetto 中 jank 归因的主要依据。
- Android 12 引入 **prerotation**：在旋转时由 SF 提前旋转 buffer，减少黑帧。<RichMediaReference>["<https://source.android.google.cn/docs/core/graphics/surfaceflinger-windowmanager?hl=zh-cn>"]</RichMediaReference>

## 5. 一帧的完整时序

```mermaid
sequenceDiagram
  participant App as App(UI/RenderThread)
  participant WMS as WMS
  participant SF as SurfaceFlinger
  participant HWC as HWC HAL
  participant DPU as DPU/面板

  HWC-->>SF: VSync 回调
  SF-->>App: VSYNC-app (经 Choreographer)
  App->>App: doFrame → traversal → draw
  App->>SF: queueBuffer(buf, acquireFence) [BLAST]
  App->>WMS: relayout / syncInputWindows(如需)
  WMS->>SF: setTransactionState(Transaction)
  SF-->>App: VSYNC-sf
  SF->>SF: handleMessageRefresh: latch buffer, 等 acquireFence
  SF->>HWC: validateDisplay(layers)
  HWC-->>SF: per-layer composition type
  SF->>SF: RenderEngine 合成 CLIENT 层 → client target
  SF->>HWC: setClientTarget + presentDisplay
  HWC->>DPU: flip / atomic commit (drmModeAtomicCommit)
  DPU-->>HWC: present fence 触发
  HWC-->>SF: present fence / retire fence
  SF-->>App: release fence (同时提交 Transaction 回调)
```

关键点：App 的绘制与 SF 的合成不在同一 VSync 周期，中间隔一个 `VSYNC-sf` 偏移；因此从点击到上屏通常跨 2~3 个 VSync。

## 6. 面试与排查高频点

- **掉帧归因**：Perfetto 的 `gfx view wm am sched freq idle binder_driver hal` 类别，查看 FrameTimeline 的 deadline 是被 App（doFrame 耗时超时）、SF（合成耗时）还是 HWC（present 延迟）拖过的。
- **合成方式异常**：`dumpsys SurfaceFlinger` 中查看每个层 `composition type`；游戏或视频层变成 CLIENT 常因为缩放比、圆角、格式或 overlay 数不足，此时应调低 `debug.sf.max_ui_layers` 或减少层级。
- **常见命令**：
  - `adb shell dumpsys SurfaceFlinger --list` / `dumpsys SurfaceFlinger`（层列表、当前合成方式、刷新率）
  - `adb shell dumpsys window displays`（窗口层级与 frame）
  - `adb shell dumpsys gfxinfo <pkg> framestats`（App 侧每帧阶段时间）
  - `adb shell dumpsys SurfaceFlinger --latency <layer>`（VSync 到上屏延迟）
  - `adb shell dumpsys display`（DisplayDevice、HWC 能力与模式）
- **常见故障**：
  - 黑屏、白屏：先确认 Layer 是否存在、buffer 是否已 latch（`dumpsys SurfaceFlinger` 有 frame count），再确认 HWC 的 present fence 是否完成。
  - 花屏：检查 gralloc 格式或 stride、acquire fence 是否被消费、是否跨进程复用 dmabuf。
  - 转屏黑帧：确认 prerotation 是否开启，以及 WMS 转场是否与 SF 的旋转 Transaction 同步。

如果你希望把某个环节（比如 BLASTBufferQueue 的 sync 机制、HWC validate 流程或 VSync 相位配置）展开到源码级别，或者整理成一个飞书文档，可以再告诉我。
