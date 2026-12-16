# AOSP 14 显示系统：WMS、SurfaceFlinger 与 HWC

整条显示链路可以概括为一句话：WMS 把每个窗口组织成 SurfaceControl 树，决定它的几何与层级；SurfaceFlinger 把各 Surface 的缓冲区按层合成一帧；HWC 决定这一帧用硬件叠加还是 GPU 合成，并把它送到在屏上显示。控制面走 Binder 的 Transaction，数据面走 BufferQueue、dmabuf 和 sync\_file fence。

本文以 AOSP 14（Android U，API 34）的 `android14-release` 分支为准。

# 整体链路

链路上只有两条主线：App 生产像素，经 BLASTBufferQueue 交给 SF；WMS 管理控制信息，经 Transaction 交给 SF。SF 是两者唯一的汇合点，所以排查显示问题通常从 SF 的层列表开始。

## 几个容易混的口径

- android14\-release 的 `services/core/java/com/android/server/wm/` 下没有 `WindowManagerCore` 这个类，核心仍是 `WindowManagerService`、`WindowOrganizerController`、`WindowState`、`DisplayContent`、`Task`。社区文章里常说的 WMCore，指的是 system\_server 侧的窗口核心逻辑，不是 AOSP 14 里的类名。

- SF 里的 `Layer` 通过 `getCompositionEngineLayerFE()` 向 CompositionEngine 暴露只读的 `LayerFE`，合成阶段读的是 `LayerFECompositionState`。

- 多 Surface 同步在 Android 14 上已经使用公开 API `android.window.SurfaceSyncGroup`（API 34 新增），它替代了 Android 13 的 `SurfaceSyncer`；WMS 侧由 `SurfaceSyncGroupController` 与 `IWindowManager.addToSurfaceSyncGroup` 托管跨进程同步组。

- HWC 的标准接口是 AIDL 版 `android.hardware.graphics.composer3`。AIDL HWC 自 Android 13 引入，HIDL composer@2\.1–2\.4 已废弃，14 继续沿用 AIDL 方案。

- Android 14 上没有 `Surface.setFrameRate` 的 category 参数，那是 API 35 才加的；14 只有帧率值与 `FRAME_RATE_COMPATIBILITY_*` 兼容性参数。

# 职责边界

|组件|进程|关键类与路径（AOSP 14）|负责|
|---|---|---|---|
|WMS|system\_server|`services/core/java/com/android/server/wm/WindowManagerService.java`、`WindowState`、`DisplayContent`、`WindowOrganizerController`、`BLASTSyncEngine`、`SurfaceSyncGroupController`|窗口生命周期、Z 序、Insets、焦点、几何计算、动画，以及 SurfaceControl 的创建与提交|
|WMShell|system\_server|`libs/WM/Shell/.../TransitionController`、`DefaultTransitionHandler`|App 转场动画，逐帧提交 Transaction|
|SurfaceFlinger|surfaceflinger|`frameworks/native/services/surfaceflinger/SurfaceFlinger.cpp`、`Layer.cpp`、`CompositionEngine/`、`Scheduler/`|消费 buffer、Layer 树合成、选择合成方式、VSync 分发、刷新率决策|
|HWC HAL|vendor|`hardware/interfaces/graphics/composer/aidl/android/hardware/graphics/composer3/`|叠加平面分配、显示模式、电源状态、present fence|
|gralloc|vendor|`hardware/interfaces/graphics/allocator`、`mapper`（AIDL）|GraphicBuffer 分配与映射、dmabuf 导出|

# WMS 侧：从窗口到 SurfaceControl

## 窗口与 Surface 的创建

`addWindow` 进来以后，`WindowState` 通过 `SurfaceSession` 请求 `Client::createSurface`，SF 建好 `Layer`（内含 BufferQueue 接口）并返回 `SurfaceControl`（持有 layer handle）。WMS 保留 SurfaceControl 做 Transaction 操作，把 `Surface` 交给 App 作为 buffer 生产端。所以 SF 中的一个窗口 Layer 是“BufferQueue \+ SurfaceControl 元数据”的组合，谁持有 SurfaceControl 谁就能改外观，谁持有 Surface 谁就能产像素。

## 布局与提交

App 侧的入口是 `ViewRootImpl.performTraversals`，它调用 `relayoutWindow`，经 `IWindowSession.relayout` 拿到 `WindowRelayoutResult`（含 SurfaceControl、frame、crop、Insets），再回到 `WindowManagerService.relayoutWindow`。WindowState 算完尺寸后把变更写进一个 `SurfaceControl.Transaction`，由 `WindowOrganizerController` 经 `ISurfaceComposer.setTransactionState` 提交给 SF。同一个 Transaction 原子生效，同一帧内的 resize 和位置变化不会分两次上屏。

## BLAST 与多 Surface 同步

- `BLASTBufferQueue` 在 Android 11 引入，Android 12 起 App 窗口与 SurfaceView 默认走它。它把 Transaction 和 buffer 绑成一次提交，queue 一次即提交一次，不再依赖 WM 与 SF 分两次配合。

- `BLASTSyncEngine` 在 WMS 内部维护 `SyncGroup`，用于“等某一帧画完再切窗口”的场景，例如 `syncInputWindows`、窗口移除、转场。参与方要显式上报 ready，全部到齐才放行。Android 14 的 Shell Transitions 也复用它：`BLASTSyncEngine.onSurfacePlacement → SyncGroup.tryFinish → finishNow → onTransactionReady`。

- `SurfaceSyncGroup` 是 Android 14 新增的公开 API，用于替代 Android 13 的 `SurfaceSyncer`。ViewRootImpl 与 SurfaceView 通过它把主窗口和 SurfaceView 放进同一个同步组，主表面与 SurfaceView 都绘制完成后才上报 WMS，避免 starting window 过早移除造成黑屏；它也支持把跨进程的 surface 纳入同一同步组。

## 转场

Android 14 上 `AppTransition` 的职责已由 WMShell 的 `Transitions` 接管。`TransitionController`（WMCore 侧）与 SystemUI 侧的 Shell 配合，持有一份 `SurfaceControl.Transaction`，每个 vsync 由 `SurfaceAnimationRunner` 提交一次；动画参与者的就绪判定复用 `BLASTSyncEngine`。

# SurfaceFlinger 侧：Layer、CompositionEngine 与合成

## Layer 与前端接口

每个 Surface 对应一个 Layer。Layer 保存 Parent/Child 关系、Z 序、Alpha、Matrix、Crop 和 buffer 状态；`BufferLayer`、`ContainerLayer`、`ColorLayer` 分别对应带 buffer 的层、纯容器（如 SurfaceView 的 container）和纯色层。合成阶段通过 `Layer::getCompositionEngineLayerFE()` 取到只读的 `LayerFE`，写状态与读状态的路径由此分开。

## CompositionEngine

组织结构是 `CompositionEngine → Display → Output`。`HWComposer` 负责 HWC 通讯并持有 `DisplayDevice`，`RenderEngine` 负责 GPU client 合成。每帧依次执行 `Output::prepareFrame`、`HWComposer::validateDisplay` 拿到每个层的 composition type、生成 client target、最后 `HWComposer::presentDisplay` 取回 present/retire fence。

## 三种合成方式

|方式|执行者|常见触发条件|
|---|---|---|
|DEVICE（overlay）|HWC / DPU|层数不超过 overlay 数量，无圆角、模糊、阴影等需要混合的效果，缩放与旋转在硬件支持范围内，格式受支持|
|CLIENT（GPU）|RenderEngine|overlay 不足、层带圆角或模糊、Alpha 混合复杂、部分旋转场景、虚拟显示（录屏、截图）|
|混合|两者|例如视频层走 DEVICE，其余 UI 由 GPU 合成到 client target，再一起 present|

HWC 的判定方式是：SF 把完整层列表交给它，它把每个层标记为 overlay 或 GLES 合成，SF 处理所有 GLES 合成并把输出 buffer 交给 HWC，剩下的由 HWC 完成。这也是为什么 overlay 数量、层格式和缩放比会直接影响功耗和帧率。

## Fence 与 buffer 流转

App 先 `dequeueBuffer` 拿到一块空闲 buffer，GPU 渲染完成后 `queueBuffer(buf, acquireFence)`；SF latch 时等 acquireFence 生效才开始可见；HWC present 后返回 presentFence，SF 再回传 releaseFence，生产者收到后才能复用这块 buffer。全链路靠 `sync_file` fd 传递，CPU 不阻塞等待。

## Scheduler 与 VSync

- `VSyncReactor` 把 HWC 的硬件 VSync 回调转成可编程的 `VSyncDispatch`，按 `vsync_event_phase_offset_ns` 与 `vsync_sf_event_phase_offset_ns` 分出 `VSYNC-app` 和 `VSYNC-sf`，让 App 绘制与 SF 合成错开约半个周期。

- `RefreshRateSelector` 综合焦点窗口的 `Surface.setFrameRate` 请求、触摸状态和电源状态选显示模式，`FrameRateOverrideMappings` 处理单 App 的帧率覆盖。14 的 `setFrameRate` 只有帧率与 `FRAME_RATE_COMPATIBILITY_*` 参数，没有 category 参数。

- `FrameTimeline` 记录每帧的 startTime、presentTime 和 deadline，是 Perfetto 里做 jank 归因的入口。

- Android 12 引入的 prerotation 在 14 仍然有效：旋转时由 SF 提前按目标方向合成，减少黑帧。

# HWC HAL：composer3（AIDL）

Android 14 的标准接口仍是 `android.hardware.graphics.composer3`，定义在 `IComposer.aidl` 与 `IComposerClient.aidl`。相比 HIDL，它移除了 Fast Message Queue，改成强类型 Parcelable 的 `DisplayCommand[]`，通过 `executeCommands` 下发，响应是 `CommandResultPayload[]`；颜色改用 float 表示，`getClientTargetSupport` 被移除。

一次典型的调用序列是：

1. `createLayer / destroyLayer` 增减层。

2. 逐层设置 `setLayerBuffer`、`setLayerDisplayFrame`、`setLayerSourceCrop`、`setLayerBlendMode`、`setLayerAlpha`、`setLayerZOrder`。

3. `validateDisplay`，HWC 返回每层的合成方式。

4. 需要 GPU 合成时先 `setClientTarget`。

5. `acceptDisplayChanges` 之后 `presentDisplay`。

6. `getDisplayFence` 与 `getReleaseFences` 取回 fence。

如果 vendor 仍实现 HIDL composer@2\.x，只能走 SF 内的兼容包装；新实现应直接对接 composer3 AIDL。

# 一帧的完整时序

关键点在于 App 的绘制和 SF 的合成不在同一个 VSync 周期，中间隔一个 `VSYNC-sf` 偏移。这也是为什么一次点击到上屏通常跨 2 到 3 个 VSync，以及为什么单纯优化 App 的帧耗时并不能让某些操作的跟手性变好。

# AOSP 14 与相邻版本的差异

先看 14 相对 13 的变化，再看 15 相对 14 的变化。

## Android 14 相对 Android 13

|方面|Android 13|AOSP 14|
|---|---|---|
|多 Surface 同步|ViewRootImpl 侧使用 `SurfaceSyncer`|改为 `SurfaceSyncGroup`（API 34 公开），WMS 侧新增 `SurfaceSyncGroupController`|
|转场|仍可见 `AppTransition` 逻辑，Shell Transitions 仍在收尾|`AppTransition` 逻辑由 WMShell Transitions 接管，参与者就绪判定复用 `BLASTSyncEngine`|
|HWC 接口|AIDL composer3 引入，HIDL 废弃|沿用 composer3 AIDL，无变化|
|帧率接口|`Surface.setFrameRate` \+ 兼容性参数|参数不变，尚无 category 参数|
|Page size|4KB 页|仍未支持 16KB 页大小|

## Android 15 相对 Android 14（供对照）

|方面|AOSP 14|AOSP 15|
|---|---|---|
|帧率接口|只有帧率与兼容性参数|`setFrameRate` 增加 category 参数（HIGH / NORMAL）|
|页大小|4KB 页|支持 16KB 页大小，gralloc 与 dmabuf 需 16KB 对齐|
|VNDK|仍在使用|VNDK 废弃|
|截图与 HDR|无本地色调映射|15 QPR1 为截图引入本地色调映射算法|
|其余链路|BLASTBufferQueue、SurfaceSyncGroup、composer3、Shell Transitions|一致，未发生体系变化|

# 排障与高频考点

## 常用命令

```bash
adb shell dumpsys SurfaceFlinger            # 层列表、各层 composition type、刷新率、latch 与 present 记录
adb shell dumpsys SurfaceFlinger --list     # 只看 layer 名称
adb shell dumpsys SurfaceFlinger --latency <layer>   # VSync 到上屏的延迟
adb shell dumpsys window displays           # 窗口层级、frame、Insets
adb shell dumpsys gfxinfo <pkg> framestats  # App 侧每帧各阶段耗时
adb shell dumpsys display                   # DisplayDevice、HWC 能力和显示模式
```

Perfetto 抓取时至少勾选 `gfx`、`view`、`wm`、`am`、`sched`、`freq`、`idle`、`binder_driver`、`hal`，然后看 FrameTimeline 里 deadline 是被哪一段拖过的。

## 典型问题的归因路径

- **掉帧**：FrameTimeline 中 startTime 到 presentTime 超过 deadline。先看 App 的 doFrame 耗时，再看 SF 的合成耗时，最后看 HWC 的 present 延迟，三段分别对应三方。

- **overlay 失效**：dumpsys 里某个层变成 CLIENT。常见原因是圆角、模糊、阴影、层缩放比、Alpha 混合、overlay 数量不足、格式或旋转不受硬件支持。

- **黑屏或白屏**：先确认 Layer 存在且 frame count 在增长，说明 buffer 已 latch；再查 HWC 的 present fence 是否超时。

- **花屏**：gralloc 格式或 stride 不匹配、acquire fence 没被正确等待、dmabuf 被提前复写。

- **转屏黑帧**：prerotation 是否启用，WMS 转场的 Transaction 与 SF 的旋转是否同步。

- **SurfaceView 位置或黑边异常**：14 的结构是 `mSurfaceControl`（container，管位置、裁剪、相对 Z）下挂 `mBlastSurfaceControl`（内容层，承载 buffer）和 `mBackgroundControl`（纯色背景 child）；背景层只在子层级小于 0 且内容层为 OPAQUE 时显示。

- **Surface 同步卡住导致 ANR 或无焦点窗口超时**：查 `SurfaceSyncGroup` 是否迟迟未完成，常见原因是 SurfaceView 没收到 redraw 回调或 buffer 未返回。

如果需要继续往下钻，可以按 `BLASTBufferQueue` 与 `SurfaceSyncGroup` 的 sync 路径、`validateDisplay` 到 `presentDisplay` 的 HWC 调用栈、或 `VSyncReactor` 的相位配置三条线分别展开到源码调用链。

# 附录：核心方法与源码注释

下面按调用顺序给出每一环的核心方法、代码节选与逐行注释，均以 android14\-release 分支为准。代码为简化节选，省略了错误处理、兼容分支与厂商扩展；个别方法名标注“以分支源码为准”，是因为 14 到 15 之间这里做过重命名。

## 方法级调用链总图

## App 侧：Choreographer 到 relayoutWindow

```java
// frameworks/base/core/java/android/view/Choreographer.java（节选）
private void doFrame(long frameTimeNanos) {
    ...
    try {
        Trace.traceBegin(Trace.TRACE_TAG_VIEW, "Choreographer#doFrame");
        // 1. 输入回调最先执行，保证触摸响应不被动画和绘制拖慢
        doCallbacks(Choreographer.CALLBACK_INPUT, frameTimeNanos);
        // 2. 动画回调：属性动画、View 动画、转场动画在这里推进
        doCallbacks(Choreographer.CALLBACK_ANIMATION, frameTimeNanos);
        doCallbacks(Choreographer.CALLBACK_INSETS_ANIMATION, frameTimeNanos);
        // 3. 遍历回调：ViewRootImpl$TraversalRunnable → performTraversals
        doCallbacks(Choreographer.CALLBACK_TRAVERSAL, frameTimeNanos);
        // 4. 提交回调：把这一帧的耗时交给 FrameInfo 做 jank 统计
        doCallbacks(Choreographer.CALLBACK_COMMIT, frameTimeNanos);
    } finally {
        Trace.traceEnd(Trace.TRACE_TAG_VIEW);
        ...
    }
}
```

```java
// frameworks/base/core/java/android/view/ViewRootImpl.java（节选）
private int relayoutWindow(WindowManager.LayoutParams params, int viewVisibility,
        boolean insetsPending) throws RemoteException {
    ...
    // 1. 把请求尺寸、可见性、Insets 需求交给 WMS；WMS 布局完成后把结果写入 mRelayoutResult
    int relayoutResult = mWindowSession.relayout(mWindow, params, viewVisibility, mRelayoutResult);
    // 2. 新窗口第一次 relayout 时，WMS 已创建好 Layer 并回传 SurfaceControl
    if (mRelayoutResult.surfaceControl != null) {
        mSurfaceControl = mRelayoutResult.surfaceControl;
    }
    // 3. 把回传的 frame 写回 View，下一轮 measure/layout 用新尺寸
    mWinFrame.set(mRelayoutResult.frame);
    // 4. 窗口可见时，draw 会把内容画进 RenderThread 持有的 Surface
    return relayoutResult;
}
```

## WMS 侧：Transaction 的生成与提交

WMS 处理变更分两条路：App 的 `addWindow`、`relayoutWindow` 直接命中 `WindowManagerService` 的同名方法；WMS 自己发起的变更（转场、分屏、层级调整）则走 `WindowOrganizerController`，两者最终都把 `SurfaceControl.Transaction` 交给 SF。

```java
// frameworks/base/services/core/java/com/android/server/wm/WindowOrganizerController.java（节选）
public int applySyncTransaction(WindowContainerTransaction t,
        ISyncTransactionReadyListener readyListener) {
    // 1. 向 BLASTSyncEngine 申请一个同步组，拿到 syncId
    final int syncId = mBLASTSyncEngine.startSyncSet(this, readyListener);
    // 2. 把事务里的变更应用到各 WindowContainer：窗口加入同步组，
    //    几何变化 defer 到同步组 ready 时再一起提交
    applyTransaction(t, syncId, null /*transition*/, false /*ignoreVisibility*/);
    // 3. 同步组所有成员都绘制完成后，回调 onTransactionReady，
    //    合并后的 Transaction 在这里一次性提交给 SurfaceFlinger
    return syncId;
}
```

```java
// frameworks/base/services/core/java/com/android/server/wm/RootWindowContainer.java（节选）
void performSurfacePlacementNoTrace() {
    ...
    // 1. 打开全局事务区间：这期间所有窗口的 Transaction 累积到同一个全局事务
    mWmService.openSurfaceTransaction();
    try {
        // 2. 递归布局所有窗口，把 frame、crop、alpha 写进各自的 Transaction
        applySurfaceChangesTransaction();
    } finally {
        // 3. 关闭并提交全局事务：调用 ISurfaceComposer.setTransactionState
        mWmService.closeSurfaceTransaction("performLayoutAndPlaceSurfaces");
    }
    // 4. 每次布局后检查同步组：成员全部 ready 则 finishNow → onTransactionReady
    mWmService.mSyncEngine.onSurfacePlacement();
}
```

## SurfaceFlinger 侧：handleMessageRefresh 一帧主循环

```cpp
// frameworks/native/services/surfaceflinger/SurfaceFlinger.cpp（节选）
void SurfaceFlinger::handleMessageRefresh() {
    ATRACE_CALL();
    mRefreshPending = false;

    // 1. 前序工作：处理到期的 Transaction，通知 Layer 进入合成准备
    preComposition();

    // 2. 按 Z 序与可见性重建每个 Display 的 Layer 栈
    rebuildLayerStacks();

    // 3. 计算这帧的 working set：哪些 Layer 真正参与合成
    calculateWorkingSet();

    // 4. 逐个 Display 合成：validate → GPU client 合成 → present
    for (const auto& [token, display] : mDisplays) {
        // 进入 CompositionEngine，函数名以分支源码为准
        composeDisplay(*display);
    }

    // 5. 后序工作：收集 release fence、触发 Transaction 完成回调、更新统计
    postComposition();
}
```

## CompositionEngine：validate → client 合成 → present

```cpp
// frameworks/native/services/surfaceflinger/CompositionEngine/src/Output.cpp（节选）
void Output::prepareFrame() {
    // 1. 询问 HWC 这一帧每层怎么合成（DEVICE 还是 CLIENT）
    chooseCompositionStrategy();          // 内部调用 HWComposer::validateDisplay
    // 2. 把 HWC 的结论写回每层 OutputLayer 的 composition state
    ...
}

void Output::present(const compositionengine::CompositionRefreshArgs& args) {
    // 3. 存在 CLIENT 层时，用 RenderEngine 画进 client target
    if (mState.usesClientComposition) {
        renderClientComposition(args);    // → RenderEngine::drawLayers
    }
    // 4. 把 client target 与所有 DEVICE 层一起提交给 HWC，取回 present fence
    presentDisplay();                     // → DisplayDevice / HWComposer
}
```

## HWC：composer3 AIDL 一帧下发的命令

```cpp
// 示意：对应 hardware/interfaces/graphics/composer/aidl/android/hardware/graphics/composer3
// 1) 逐层下发属性（DisplayCommand 的强类型 Parcelable 子类）
executeCommands({ setLayerBuffer(layerId, slot, buffer, acquireFence),
                  setLayerDisplayFrame(layerId, displayFrame),
                  setLayerSourceCrop(layerId, sourceCrop),
                  setLayerZOrder(layerId, z) });

// 2) 校验：HWC 在响应里给出每层最终合成方式（DEVICE / CLIENT）
executeCommands({ validateDisplay() });

// 3) 存在 CLIENT 层时，把 RenderEngine 的合成结果作为 client target 传入
executeCommands({ setClientTarget(clientTarget, acquireFence) });

// 4) 接受 HWC 的修改并 present
executeCommands({ acceptDisplayChanges(), presentDisplay() });

// 5) 取 present fence（等上屏）与 release fence（回传给生产者）
//    具体接口名见 IComposerClient.aidl：getDisplayFence / getReleaseFences
```

## 同步：BLASTSyncEngine 与 SurfaceSyncGroup

```java
// frameworks/base/services/core/java/com/android/server/wm/BLASTSyncEngine.java（节选）
public int startSyncSet(TransactionReadyListener listener) {
    // 新建一个同步组，返回 syncId；后续参与方都用这个 id 加入
    final int id = mNextSyncId++;
    mActiveSyncs.add(new SyncGroup(id, listener));
    return id;
}

void onSurfacePlacement() {
    // 每次 performSurfacePlacement 后检查：组内成员全部 ready 才 finish
    for (SyncGroup group : mActiveSyncs) {
        group.tryFinish();          // 未完成则等待下一轮
        // 完成时走 finishNow → listener.onTransactionReady(id, mergedTransaction)
    }
}
```

```java
// frameworks/base/core/java/android/window/SurfaceSyncGroup.java（节选，API 34 新增）
public void addTransaction(SurfaceControl sc, SurfaceControl.Transaction t) {
    // 把 Transaction 先暂存，等整个组就绪后与主事务合并后一次性 apply
    mPendingTransactions.add(t);
}

public void markReady() {
    // 本端完成后通知 WMS；WMS 侧 SurfaceSyncGroupController 负责判断整组是否完成
}
```

## VSync 与刷新率：VSyncReactor 与 RefreshRateSelector

```cpp
// frameworks/native/services/surfaceflinger/Scheduler/VSyncReactor.cpp（节选/示意）
// HWC 的硬件 VSync 回调进来后，VSyncReactor 交给 VSyncDispatch 按相位偏移派发：
//   VSYNC-app = hardware vsync + vsync_event_phase_offset_ns
//   VSYNC-sf  = hardware vsync + vsync_sf_event_phase_offset_ns
// 刷新率切换时，先由 RefreshRateSelector 选出 DisplayMode，
// 再经 VSyncReactor 把新周期应用到下一次派发。
```

## 调试点与关键 Trace

- App 侧：`Choreographer#doFrame`、`traversal`、`relayoutWindow`、`draw`，在 Perfetto 的 `view` 与 `gfx` 类别下查看。

- WMS 侧：`performSurfacePlacement`、`relayoutWindow`，在 `wm` 类别下查看。

- SF 侧：`SurfaceFlinger::handleMessageRefresh`、`latchBuffer`、`composite`，在 `gfx` 类别下查看；`dumpsys SurfaceFlinger --timestats` 可看逐层合成统计。

- HWC 侧：Perfetto 的 `hal` 类别可以看 composer3 的 `validateDisplay` 与 `presentDisplay` 耗时。

> （注：部分内容由豆包工作 AI 生成）
