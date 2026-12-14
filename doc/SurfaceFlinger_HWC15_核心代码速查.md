# SurfaceFlinger / HWC · Android 15 核心代码速查卡

> 工作目录 `D:\framework\aosps` · API 35 (VANILLA_ICE_CREAM) · GKI 6.15 · 生成 2026-12-13
> 所有代码与行号均来自本仓库真实源码；代码为原文，注释为中文逐段解析。
> 配套美化版：`doc/SurfaceFlinger_HWC15_核心代码学习.html`

---

## 0. 结论前置

Android 15 的 SurfaceFlinger 与早期 AOSP 10 架构**不同**，学习前必须先纠正三个认知：

| 早期（AOSP 10） | Android 15（本快照） |
|---|---|
| `onMessageReceived` + INVALIDATE/REFRESH 状态机 | `Scheduler` 驱动，回调 `commit()/composite()` |
| `mCurrentState/mDrawingState` 双缓冲放 Layer | `FrontEnd/RequestedLayerState` + `LayerSnapshot` 快照 |
| HIDL 为主，`HWC2` 直连 | `ComposerHal` 抽象，`AidlComposerHal` 主 / `HidlComposerHal` 兜底 |

**一帧主线（背下来）：**

```
硬件 VSync → onComposerHalVsync → Scheduler 重同步 → scheduleFrame
   → commit（锁存快照/选刷新率）→ composite（组 CompositionRefreshArgs）
   → CompositionEngine.present（prepare→present）→ HWC2.present（送屏拿 fence）
   → 等 HWC → endFrame → 下个 VSync
```

---

## 1. 分层架构

```mermaid
graph TD
    A[App / WMS · Surface · Transaction] -->|binder| B[SurfaceFlinger 主线程]
    B --> B1[FrontEnd/<br/>TransactionHandler · LayerSnapshotBuilder · LayerLifecycleManager]
    B --> B2[commit :2645<br/>锁存快照 + 选刷新率]
    B --> B3[composite :2788<br/>构建 CompositionRefreshArgs]
    S[Scheduler<br/>VSyncReactor · FrameTargeter · MessageQueue] -->|onFrameSignal| B2
    B3 --> CE[CompositionEngine<br/>prepare → present :130]
    CE -->|CLIENT 层| RE[RenderEngine · GPU]
    CE -->|DEVICE 层| HWC[HWC2::Display/Layer]
    RE -->|setClientTarget| HWC
    HWC --> HAL[ComposerHal → Aidl/HidlComposerHal]
    HAL --> HW[厂商 Composer HAL → DRM → 屏幕]
    BQ[BufferQueue · producer/consumer] -->|latch| B
```

**目录职责速查**

| 目录 | 职责 |
|---|---|
| `FrontEnd/` | 请求态图层、事务、快照（RequestedLayerState / LayerSnapshot(Builder) / TransactionHandler / LayerLifecycleManager） |
| `Scheduler/` | VSync 建模与帧调度（EventThread / VSyncReactor / FrameTargeter / MessageQueue / VSyncModulator） |
| `CompositionEngine/` | 合成决策与输出（Output / OutputLayer / prepare / present / planner） |
| `DisplayHardware/` | HWC 对接（HWComposer / HWC2 / ComposerHal / Aidl+HidlComposerHal） |
| `libs/renderengine/` | GPU 合成后端（Skia GL / Ganesh / Graphite Vulkan） |
| `libs/gui/` | BufferQueue / Choreographer / DisplayEventReceiver |
| `hardware/interfaces/graphics/composer/` | Composer HAL 接口定义（aidl / HIDL 2.1~2.4） |

---

## 2. 启动链路

### 2.1 进程入口 `main_surfaceflinger.cpp:80`

```cpp
int main(int, char**) {
    signal(SIGPIPE, SIG_IGN);
    hardware::configureRpcThreadpool(1, false);
    startGraphicsAllocatorService();

    // Binder 线程池限制为 4，并提升为 SCHED_FIFO（实时优先级）
    ProcessState::self()->setThreadPoolMaxThreadCount(4);
    if (SurfaceFlinger::setSchedAttr(true) != NO_ERROR) { /* warn */ }

    sp<ProcessState> ps(ProcessState::self());
    ps->startThreadPool();                                    // line 120：启动 binder 线程池

    // 实例化 + 初始化（必须在客户端能连接之前完成）
    sp<SurfaceFlinger> flinger = surfaceflinger::createSurfaceFlinger(); // 130
    flinger->setMinSchedulerPolicy(SCHED_FIFO, newPriority);              // 135
    setpriority(PRIO_PROCESS, 0, PRIORITY_URGENT_DISPLAY);
    flinger->init();                                          // 144：装配所有依赖

    // 同时注册两个服务：老 ISurfaceComposer + 新 AIDL 接口
    sp<IServiceManager> sm(defaultServiceManager());
    sm->addService(String16(SurfaceFlinger::getServiceName()), flinger, false, ...); // 148
    sp<SurfaceComposerAIDL> composerAIDL = sp<SurfaceComposerAIDL>::make(flinger);    // 152
    sm->addService(String16("SurfaceFlingerAIDL"), composerAIDL, false, ...);         // 156

    startDisplayService();                                    // 159：依赖 SF 已注册
    flinger->run();                                           // 166：进入主循环
    return 0;
}
```
> **注释**：15 上同时暴露老 Binder 接口与 `SurfaceFlingerAIDL`。`init()` 只做装配；真正干活在 Scheduler 回调里。

### 2.2 主循环 `SurfaceFlinger.cpp:585`

```cpp
void SurfaceFlinger::run() {
    mScheduler->run();   // 主循环完全托管给 Scheduler，不再是自己的 while(true)
}
```

### 2.3 Scheduler 主循环 `Scheduler.cpp:198`

```cpp
void Scheduler::run() {
    while (true) {
        waitMessage();   // 阻塞等消息；VSync/事务唤醒后走 onFrameSignal
    }
}
```
> **注释**：找「帧循环体」要去 `Scheduler.cpp` / `MessageQueue.cpp`，`SurfaceFlinger.cpp` 里已经没有循环。

### 2.4 HWC 回调入口 `SurfaceFlinger.cpp:2263`

```cpp
// SurfaceFlinger 继承 HWC2::ComposerCallback（头文件 :212/:675）
void SurfaceFlinger::onComposerHalVsync(hal::HWDisplayId hwcDisplayId,
        int64_t timestamp, std::optional<hal::VsyncPeriodNanos> vsyncPeriod) {
    Mutex::Autolock lock(mStateLock);
    if (const auto displayIdOpt = getHwComposer().onVsync(hwcDisplayId, timestamp)) {
        // 把硬件 VSync 样本喂给 Scheduler 重同步；返回 true 表示周期已刷新
        if (mScheduler->addResyncSample(*displayIdOpt, timestamp, vsyncPeriod)) {
            mScheduler->modulateVsync(displayIdOpt,
                    &VsyncModulator::onRefreshRateChangeCompleted); // 刷新率切换完成
        }
    }
}
```
> **注释**：硬件 VSync 从这里进入 SF。另有 `onComposerHalHotplugEvent`(:2292) 处理热插拔，`onComposerHalRefresh` 处理 HWC 主动请求刷新。

---

## 3. VSync → 调度

### 3.1 调度请求 `SurfaceFlinger.cpp:2241`

```cpp
void SurfaceFlinger::scheduleCommit(FrameHint hint, Duration workDurationSlack) {
    if (hint == FrameHint::kActive) mScheduler->resetIdleTimer();  // 有活动，重置 idle 计时
    mPowerAdvisor->notifyDisplayUpdateImminentAndCpuReset();       // 通知功耗模块
    mScheduler->scheduleFrame(workDurationSlack);                  // 请求下一帧
}

void SurfaceFlinger::scheduleComposite(FrameHint hint) {
    mMustComposite = true;      // 打「必须合成」标记
    scheduleCommit(hint);
}

void SurfaceFlinger::scheduleRepaint() {
    mGeometryDirty = true;      // 几何变化，需重建 layer stack
    scheduleComposite(FrameHint::kActive);
}
```
> **注释**：三个标记位要分清——`mMustComposite`（要不要合成）、`mGeometryDirty`（几何变化）、`eTransactionFlushNeeded`（事务 flush）。它们直接决定 commit 返回值。

### 3.2 调度闭环 `Scheduler.cpp:204 → 286`

```cpp
void Scheduler::onFrameSignal(ICompositor& compositor, VsyncId vsyncId,
                              TimePoint expectedVsyncTime) {
    // ① 构造本帧参数
    const FrameTargeter::BeginFrameArgs beginFrameArgs = {
        .frameBeginTime = SchedulerClock::now(),
        .vsyncId = vsyncId,
        .expectedVsyncTime = expectedVsyncTime,
        .sfWorkDuration = mVsyncModulator->getVsyncConfig().sfWorkDuration,
        .hwcMinWorkDuration = mVsyncConfiguration->getCurrentConfigs().hwcMinWorkDuration,
        .debugPresentTimeDelay = debugPresentDelay};

    // ② pacesetter（节奏主导屏）beginFrame
    pacesetterPtr->targeterPtr->beginFrame(beginFrameArgs, *pacesetterPtr->schedulePtr);

    // ③ 其它 display 作为 follower，按各自 vsync deadline 对齐
    for (const auto& [id, display] : mDisplays) {
        if (id == pacesetterPtr->displayId) continue;
        auto followerArgs = beginFrameArgs;
        followerArgs.expectedVsyncTime =
                display.schedulePtr->vsyncDeadlineAfter(expectedVsyncTime);
        display.targeterPtr->beginFrame(followerArgs, *display.schedulePtr);
        targets.try_emplace(id, &display.targeterPtr->target());
    }

    // ④ 调 SF::commit；返回 false 则跳过合成（省电）
    if (!compositor.commit(pacesetterPtr->displayId, targets)) {
        mSchedulerCallback.onCommitNotComposited();
        return;
    }

    // ⑤ commit 通过 → 调 SF::composite
    const auto resultsPerDisplay = compositor.composite(pacesetterPtr->displayId, targeters);
    compositor.sample();
    for (const auto& [id, targeter] : targeters) {
        targeter->endFrame(*resultsPerDisplay.get(id));   // ⑥ 结束帧，释放 buffer
    }
}
```
> **注释**：这是整个 SF 的"发动机"。`compositor` 就是 SurfaceFlinger（它实现了 `ICompositor`）。commit 返回 false 时只回调 `onCommitNotComposited()`，不做合成——没内容变化就不耗电。

---

## 4. commit()：锁存状态 `SurfaceFlinger.cpp:2645`

```cpp
bool SurfaceFlinger::commit(PhysicalDisplayId pacesetterId,
                            const scheduler::FrameTargets& frameTargets) {
    const scheduler::FrameTarget& pacesetterFrameTarget = *frameTargets.get(pacesetterId)->get();
    const VsyncId vsyncId = pacesetterFrameTarget.vsyncId();

    // ① 掉帧统计
    if (pacesetterFrameTarget.didMissFrame()) {
        mTimeStats->incrementMissedFrames();                          // 2652
    }

    // ② 模式切换未完成时，等下一帧
    if (std::any_of(frameTargets.begin(), frameTargets.end(), [this](const auto& pair) {
            const auto [displayId, target] = pair;
            return target->isFramePending() && mDisplayModeController.isModeSetPending(displayId);
        })) {
        mScheduler->scheduleFrame();
        return false;                                                  // 2664
    }

    // ③ HWC 背压 / GPU 合成掉帧 → 重新调度
    if (pacesetterFrameTarget.wouldBackpressureHwc()) {
        if (mBackpressureGpuComposition || pacesetterFrameTarget.didMissHwcFrame()) {
            mScheduler->getVsyncSchedule()->getTracker().onFrameMissed(
                    pacesetterFrameTarget.expectedPresentTime());
            scheduleCommit(FrameHint::kNone, slack);
            return false;                                              // 2687
        }
    }

    // ④ 【核心】是否必须合成 + 锁存图层快照
    bool mustComposite = mMustComposite.exchange(false);               // 2724
    {
        mFrameTimeline->setSfWakeUp(ftl::to_underlying(vsyncId),
                pacesetterFrameTarget.frameBeginTime().ns(), ...);
        const bool flushTransactions = clearTransactionFlags(eTransactionFlushNeeded);
        bool transactionsAreEmpty = false;
        // 把 FrontEnd 的请求态 latch 成本帧稳定的 LayerSnapshot
        mustComposite |= updateLayerSnapshots(vsyncId,
                pacesetterFrameTarget.frameBeginTime().ns(),
                flushTransactions, transactionsAreEmpty);              // 2733
        if (transactionFlushNeeded()) setTransactionFlags(eTransactionFlushNeeded);

        // 事务回调必须在 latch 之后（要包含本帧被 latch 的 layer）
        if (transactionsAreEmpty)
            mTransactionCallbackInvoker.sendCallbacks(false);          // 2752
        else
            mTransactionCallbackInvoker.sendCallbacks(true);           // 2755 onCommitOnly
    }

    // ⑤ 按内容选刷新率 + 发起显示模式切换
    mScheduler->chooseRefreshRateForContent(
            &mLayerHierarchyBuilder.getHierarchy(), updateAttachedChoreographer); // 2768
    initiateDisplayModeChanges();                                      // 2771

    updateCursorAsync();
    mLastCommittedVsyncId = vsyncId;
    return mustComposite && CC_LIKELY(mBootStage != BootStage::BOOTLOADER); // 2785
}
```
> **注释**：commit 不画任何东西。它的职责是"把本帧该锁存的状态锁好 + 判断有没有东西要合成"。返回值决定 Scheduler 是否继续 composite。调试"为什么不 synth"先看 `mMustComposite` 和 `updateLayerSnapshots` 返回值。

### 4.1 updateLayerSnapshots（FrontEnd 的意义）

- `FrontEnd/RequestedLayerState.cpp`：App 通过事务提交的"请求态"。
- `FrontEnd/LayerSnapshot.cpp`：本帧真正用于合成的"不可变快照"。
- `FrontEnd/LayerSnapshotBuilder.cpp`（约 :701 有刷新率 vote）：按层级遍历 → 计算 geometry / z-order / 可见区 → 生成快照填进 `CompositionRefreshArgs.layers`。

> 好处：合成阶段拿到稳定快照，不受并发事务影响；便于"一层多 display"复用。

### 4.2 事务与生命周期（另一条线）

- `SurfaceFlinger.cpp:3398 commitTransactions()` → `:4101 commitTransactionsLocked()`
- `:2628 mLayerLifecycleManager.commitChanges()`：管理 Layer 创建/销毁
- `FrontEnd/TransactionHandler.cpp`：处理事务

---

## 5. composite()：组装 refreshArgs `SurfaceFlinger.cpp:2788`

```cpp
CompositeResultsPerDisplay SurfaceFlinger::composite(
        PhysicalDisplayId pacesetterId, const scheduler::FrameTargeters& frameTargeters) {
    compositionengine::CompositionRefreshArgs refreshArgs;            // 2796
    refreshArgs.powerCallback = this;

    // ① 收集 outputs：物理显示 + 虚拟显示
    for (const auto& [id, targeter] : frameTargeters) {
        if (const auto display = getCompositionDisplayLocked(id))
            refreshArgs.outputs.push_back(display);                    // 2806
        refreshArgs.frameTargets.try_emplace(id, &targeter->target());
    }
    for (const auto& [_, display] : displays) {
        if (display->isVirtual()) refreshArgs.outputs.push_back(display->getCompositionDisplay());
    }

    // ② 填充各类 flag
    refreshArgs.updatingOutputGeometryThisFrame = mVisibleRegionsDirty;             // 2836
    refreshArgs.updatingGeometryThisFrame =
            mGeometryDirty.exchange(false) || mVisibleRegionsDirty || ...;           // 2837
    refreshArgs.devOptForceClientComposition = mDebugDisableHWC;                    // 2846 强制GPU
    refreshArgs.frameInterval =
            mScheduler->getNextFrameInterval(pacesetterId, pacesetterTarget.expectedPresentTime()); // 2854

    // ③ 把快照搬进 refreshArgs.layers
    constexpr bool kCursorOnly = false;
    const auto layers = moveSnapshotsToCompositionArgs(refreshArgs, kCursorOnly);    // 2867

    // ④ 各 layer 合成前回调 + 绑定 release fence future
    refreshArgs.refreshStartTime = systemTime(SYSTEM_TIME_MONOTONIC);
    for (auto& [layer, layerFE] : layers)
        layer->onPreComposition(refreshArgs.refreshStartTime);                       // 2893
    for (auto& [layer, layerFE] : layers)
        attachReleaseFenceFutureToLayer(layer, layerFE, ...);                        // 2897
    ...
}
```
> **注释**：composite 很聚焦——把快照和显示输出打包成 `CompositionRefreshArgs`，交给 CompositionEngine。

---

## 6. CompositionEngine::present `CompositionEngine.cpp:130`

```cpp
void CompositionEngine::present(CompositionRefreshArgs& args) {
    SFTRACE_CALL();
    preComposition(args);                                              // 134

    {
        // latchedLayers 仅用于 prepare 阶段跨 output 追踪
        LayerFESet latchedLayers;
        for (const auto& output : args.outputs)
            output->prepare(args, latchedLayers);                      // 143 → 决定每层 HWC/GPU 类型
    }

    // 把除最后一个 display 外的 present offload 到后台线程，使多屏并行
    offloadOutputs(args.outputs);                                      // 150

    ui::DisplayVector<ftl::Future<std::monostate>> presentFutures;
    for (const auto& output : args.outputs)
        presentFutures.push_back(output->present(args));               // 154 → 真正提交给 HWC

    {
        SFTRACE_NAME("Waiting on HWC");
        for (auto& future : presentFutures)
            future.get();                                              // 162 等 HWC（阻塞点）
    }
    postComposition(args);                                             // 165
}
```
> **注释**：`offloadOutputs` 把多屏 present 并行化（line 125 `output->offloadPresentNextFrame()`），但主线程仍 `future.get()` 等待。"Waiting on HWC" 这段耗时直接体现在掉帧 trace 上。
> **合成决策**：在 `Output::prepare()` / `OutputLayer.cpp` 逐层比较 device 能力、透明区、damage region，确定 `Composition` 类型（CLIENT / DEVICE / SOLID_COLOR / CURSOR / DISPLAY_DECORATION）。

---

## 7. HWC 对接

### 7.1 HWC2::Display::present `HWC2.cpp:421`

```cpp
// 15 上返回值已是 hal::Error（AIDL 风格），不再是老的 HWC2::Error
Error HWC2::Display::present(sp<Fence>* outPresentFence) {
    int32_t presentFenceFd = -1;
    auto intError = mComposer.presentDisplay(mId, &presentFenceFd);    // 424 → ComposerHal
    auto error = static_cast<Error>(intError);
    if (error != Error::NONE) return error;
    *outPresentFence = sp<Fence>::make(presentFenceFd);                // 430 → present fence
    return Error::NONE;
}
```

### 7.2 HWC2::Display::setClientTarget `HWC2.cpp:474`

```cpp
Error HWC2::Display::setClientTarget(uint32_t slot, const sp<GraphicBuffer>& target,
        const sp<Fence>& acquireFence, Dataspace dataspace, float hdrSdrRatio) {
    int32_t fenceFd = acquireFence->dup();
    auto intError = mComposer.setClientTarget(mId, slot, target, fenceFd, dataspace,
            std::vector<Hwc2::IComposerClient::Rect>(), hdrSdrRatio);   // 480
    return static_cast<Error>(intError);
}
```
> **注释**：CLIENT 合成的层由 RenderEngine 画到 client target buffer，再经此接口交给 HWC 与 DEVICE 层一起合成。

### 7.3 HWC2::Display::createLayer `HWC2.cpp:139`

```cpp
base::expected<std::shared_ptr<HWC2::Layer>, hal::Error> Display::createLayer() {
    HWLayerId layerId = 0;
    auto intError = mComposer.createLayer(mId, &layerId);
    auto error = static_cast<Error>(intError);
    if (error != Error::NONE) return base::unexpected(error);          // 144 → C++ expected 风格

    auto layer = std::make_shared<impl::Layer>(mComposer, mCapabilities, *this, layerId);
    mLayers.emplace(layerId, layer);                                   // 148
    return layer;
}
```
> **注释**：15 用 `base::expected<>` 表达"成功或错误"，比老版"输出参数 + 返回 Error"更安全。写 patch 别套老签名。

### 7.4 一次 present 的完整调用序列（概念）

| 阶段 | 调用 | 作用 |
|---|---|---|
| 开始帧 | `beginFrame()` | 通知 HWC 新帧开始 |
| 层配置 | `setLayers() / setLayerBuffer() / setLayerCompositionType()` | 告诉 HWC 每层 buffer 与合成方式 |
| 决策 | `validate() / getChangedCompositionTypes()` | HWC 反馈哪些层它愿意接，哪些回退 GPU |
| 提交 | `setClientTarget() + present()` | 提交 GPU 结果并 present，拿 present fence |
| 收尾 | `getReleaseFences()` | 拿到可复用的 buffer 释放栅栏 |

### 7.5 presentAndGetReleaseFences `HWComposer.cpp:627`

```cpp
status_t HWComposer::presentAndGetReleaseFences(
        HalDisplayId displayId,
        std::optional<std::chrono::steady_clock::time_point> earliestPresentTime) {
    SFTRACE_CALL();
    RETURN_IF_INVALID_DISPLAY(displayId, BAD_INDEX);
    auto& displayData = mDisplayData[displayId];
    auto& hwcDisplay = displayData.hwcDisplay;

    if (displayData.validateWasSkipped) {
        // validate 被跳过时，显式 flush 所有 pending 命令
        auto error = static_cast<hal::Error>(mComposer->executeCommands(hwcDisplay->getId()));
        RETURN_IF_HWC_ERROR_FOR("executeCommands", error, displayId, UNKNOWN_ERROR);
        RETURN_IF_HWC_ERROR_FOR("present", displayData.presentError, displayId, UNKNOWN_ERROR);
        return NO_ERROR;
    }

    if (earliestPresentTime) {
        SFTRACE_NAME("wait for earliest present time");
        std::this_thread::sleep_until(*earliestPresentTime);            // 647 等到最早 present 时刻
    }

    auto error = hwcDisplay->present(&displayData.lastPresentFence);    // 650 → HWC2::present
    RETURN_IF_HWC_ERROR_FOR("present", error, displayId, UNKNOWN_ERROR);

    std::unordered_map<HWC2::Layer*, sp<Fence>> releaseFences;
    error = hwcDisplay->getReleaseFences(&releaseFences);               // 654 → 取 release fence
    RETURN_IF_HWC_ERROR_FOR("getReleaseFences", error, displayId, UNKNOWN_ERROR);
    displayData.releaseFences = std::move(releaseFences);
    return NO_ERROR;
}
```
> **注释**：这是 HWComposer 层对上提供的"present + 拿 release fence"统一入口。注意三种 fence：acquire（等生产完成）、release（通知可复用）、present（已上屏）。line 650 拿的 present fence 存在 `lastPresentFence`。

---

## 8. BufferQueue（帧缓冲的生产/消费）

| 类 | 文件 | 职责 |
|---|---|---|
| `BufferQueueCore` | `libs/gui/BufferQueueCore.cpp` | 核心状态机：slot 数组、生产者/消费者标志、max buffer count |
| `BufferQueueProducer` | `libs/gui/BufferQueueProducer.cpp` | `dequeueBuffer → queueBuffer`（App 生产） |
| `BufferQueueConsumer` | `libs/gui/BufferQueueConsumer.cpp` | `acquireBuffer → releaseBuffer`（SF 消费） |
| `BLASTBufferQueue` | `libs/gui/BLASTBufferQueue.cpp` | Android 12+ 引入，buffer 生命周期与事务解耦 |

> **latch 时机**：commit 阶段 `updateLayerSnapshots` → layer latch 逻辑把待消费 buffer 变成当前帧 buffer；合成完 `attachReleaseFenceFutureToLayer`（composite :2897）关联 release fence，postComposition 阶段释放给生产者，形成闭环。

---

## 9. 核心代码位置速查表

| 环节 | 方法 / 类 | 文件 : 行号 |
|---|---|---|
| 进程入口 | `main()` | `main_surfaceflinger.cpp:80` |
| 初始化 | `SurfaceFlinger::init()` | `SurfaceFlinger.cpp:897` |
| 主循环 | `SurfaceFlinger::run()` | `SurfaceFlinger.cpp:585` |
| Scheduler 循环 | `Scheduler::run()` / `onFrameSignal()` | `Scheduler.cpp:198 / 204` |
| VSync 入口 | `onComposerHalVsync()` | `SurfaceFlinger.cpp:2263` |
| 热插拔 | `onComposerHalHotplugEvent()` | `SurfaceFlinger.cpp:2292` |
| 调度请求 | `scheduleCommit()` / `scheduleComposite()` | `SurfaceFlinger.cpp:2241 / 2249` |
| 调度闭环 | `commit()` / `composite()` 调用点 | `Scheduler.cpp:241 / 275` |
| 锁存 | `SurfaceFlinger::commit()` | `SurfaceFlinger.cpp:2645` |
| 快照更新 | `updateLayerSnapshots()` | `SurfaceFlinger.cpp:2733` |
| 事务 | `commitTransactions(Locked)()` | `SurfaceFlinger.cpp:3398 / 4101` |
| 合成 | `SurfaceFlinger::composite()` | `SurfaceFlinger.cpp:2788` |
| 合成引擎 | `CompositionEngine::present()` | `CompositionEngine.cpp:130` |
| 合成决策 | `Output::prepare()` / `OutputLayer.cpp` | `CompositionEngine/src/` |
| HWC present | `HWC2::Display::present()` | `HWC2.cpp:421` |
| client target | `HWC2::Display::setClientTarget()` | `HWC2.cpp:474` |
| 建层 | `HWC2::Display::createLayer()` | `HWC2.cpp:139` |
| present+release | `HWComposer::presentAndGetReleaseFences()` | `HWComposer.cpp:627` |

---

## 10. 调试验证

| 命令 | 看什么 |
|---|---|
| `dumpsys SurfaceFlinger` | display 状态、layer 树、HWC 能力、composition type、buffer/fence |
| `dumpsys SurfaceFlinger --latency <layer>` | 某层帧时间线（三个时间戳） |
| `dumpsys SurfaceFlinger --frametimeline` | 最近帧 expected/present 时间 |
| `setprop debug.sf.disable_hwc_composition 1` | 强制 GPU 合成（对应 `mDebugDisableHWC`） |
| Perfetto `android_surface_flinger` | commit/composite/present 各段耗时 |

**Perfetto slice → 源码映射**

```
commit                                  → SurfaceFlinger::commit()        (SFTRACE :2650)
composite                               → SurfaceFlinger::composite()     (:2794)
Waiting on HWC                          → CompositionEngine::present()    (CE.cpp:158)
onComposerHalVsync                      → onComposerHalVsync()            (:2279)
LayerLifecycleManager:commitChanges     → (:2627)
```

**掉帧归因四段**：① `didMissFrame()`(:2652)；② `wouldBackpressureHwc()`(:2677)；③ `Waiting on HWC`(CE.cpp:158)；④ App 侧 Choreographer / BufferQueue。四段一比即可定位到 App / SF / HWC 哪一方。

---

## 11. 踩坑清单

1. **别套老架构笔记**：`onMessageReceived` / `handleMessageRefresh` 在本快照已不存在。
2. **SF 不跑自己的循环**：`run()` 只有一行 `mScheduler->run()`。
3. **commit ≠ 合成**：事务为空、无图层变化时返回 false，Scheduler 跳过 composite。
4. **HWC 返回值类型变了**：`hal::Error`（AIDL），`createLayer()` 用 `base::expected<>`。
5. **三种 fence 别混**：acquire / release / present 用途不同；present fence 当 release 用会导致 buffer 复用错乱。
6. **AIDL/HIDL 双后端**：联调厂商 HAL 前先确认走哪条 ComposerHal 后端。
7. **行号会漂移**：源码演进后（哪怕同为 15 的不同 r 版本），定位靠"类名 + 方法名 + 文件"，行号只作跳转锚点。

---

## 12. 继续深入

- **刷新率 / VRR**：`VSyncModulator / VsyncConfiguration / RefreshRateSelector / FrameRateOverrideMappings`（Scheduler/）
- **事务与生命周期**：`FrontEnd/TransactionHandler.cpp` + `LayerLifecycleManager.cpp`
- **合成决策细节**：`CompositionEngine/src/Output.cpp`、`OutputLayer.cpp`、`planner/`
- **HAL 实现**：`hardware/interfaces/graphics/composer/aidl/` + 厂商实现（本快照只含接口）
- **内核显示链路**：`kernel_common/drivers/gpu/drm/`（DRM/KMS）
