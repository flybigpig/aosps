# Scheduler.cpp

本附录对应 `frameworks/native/services/surfaceflinger/Scheduler/Scheduler.cpp`（Android 15 口径）。Scheduler 是 SurfaceFlinger 的**时间与****刷新率****中枢**：向上把 VSync 事件分发给 App 与 SF 自己，向下驱动 VsyncController/VsyncReactor 与 HWC，中间根据 Layer 内容和系统状态决定屏幕刷新率与各 Layer 的帧率 Divider。

1. ## C.1 核心方法地图

| 分组         | 方法                                                         | 职责                                                         |
| :----------- | :----------------------------------------------------------- | :----------------------------------------------------------- |
| 帧驱动       | `run()`、`onFrameSignal(compositor, vsyncId, expectedVsyncTime)` | 消息循环；一次 VSync 信号驱动的 beginFrame → commit → composite → endFrame 全流程 |
| 事件线程     | `createEventThread`、`initVsync`、`setDuration`              | 创建 app / appSf 两个 EventThread，注入 VSyncSchedule 与 workDuration |
| 显示注册     | `registerDisplay` / `unregisterDisplay` / `setPacesetterDisplay`、`promotePacesetterDisplayLocked`、`applyNewVsyncSchedule` | 维护 `mDisplays` 与 pacesetter（主显示），切换统一 VSync 时基 |
| VSync 控制   | `enableHardwareVsync` / `disableHardwareVsync`、`addResyncSample`、`addPresentFence`、`resync`、`onHardwareVsyncRequest` | 软/硬 VSync 切换、模型校准、present fence 反馈               |
| 刷新率决策   | `recordLayerHistory`、`chooseRefreshRateForContent`、`applyPolicy`、`chooseDisplayModes`、`makeGlobalSignals` | LayerHistory → content requirements → 候选刷新率排序 → 请求 HWC 切模式 |
| 帧率分发     | `updateFrameRateOverridesLocked`、`onFrameRateOverridesChanged`、`updateAttachedChoreographers`、`getVsyncPeriod`、`isVsyncValid` / `throttleVsync` | 按 UID 的帧率覆盖、Choreographer 帧率投票、VSync 节流        |
| 模式切换反馈 | `onDisplayModeChanged`、`emitModeChangeIfNeeded`、`setRenderRate`、`onNewVsyncPeriodChangeTimeline`、`onCompositionPresented`、`updatePhaseConfiguration`、`setVsyncConfig` | 新模式生效通知、render rate 同步、切周期时间线确认           |
| 电源与定时器 | `startTimers`、`setDisplayPowerMode`、`touchTimerCallback` / `idleTimerCallback` / `displayPowerTimerCallback`、`kernelIdleTimerCallback`、`onTouchHint` | 触摸/空闲/亮屏定时器驱动刷新率策略；亮灭屏清理 LayerHistory  |

1. ## C.2 帧驱动：run 与 onFrameSignal

```cpp
// Scheduler.cpp（android15-release）
void Scheduler::run() {
    while (true) {
        waitMessage();       // 阻塞等待 EventThread / 定时器消息
    }
}

void Scheduler::onFrameSignal(ICompositor& compositor, VsyncId vsyncId,
                              TimePoint expectedVsyncTime) {
    const FrameTargeter::BeginFrameArgs beginFrameArgs = {
            .frameBeginTime = SchedulerClock::now(),
            .vsyncId = vsyncId,
            .expectedVsyncTime = expectedVsyncTime,
            .sfWorkDuration = mVsyncModulator->getVsyncConfig().sfWorkDuration,
            .hwcMinWorkDuration = mVsyncConfiguration->getCurrentConfigs().hwcMinWorkDuration,
            .debugPresentTimeDelay = debugPresentDelay};

    // 1. pacesetter 先 beginFrame，算出本帧真正期望的 present 时间
    pacesetterPtr->targeterPtr->beginFrame(beginFrameArgs, *pacesetterPtr->schedulePtr);
    {
        FrameTargets targets;
        targets.try_emplace(pacesetterPtr->displayId, &pacesetterPtr->targeterPtr->target());
        expectedVsyncTime = pacesetterPtr->targeterPtr->target().expectedPresentTime();

        // 2. 其它显示作为 follower：用自己的 vsyncDeadlineAfter 对齐 pacesetter 的时间
        for (const auto& [id, display] : mDisplays) {
            if (id == pacesetterPtr->displayId) continue;
            auto followerBeginFrameArgs = beginFrameArgs;
            followerBeginFrameArgs.expectedVsyncTime =
                    display.schedulePtr->vsyncDeadlineAfter(expectedVsyncTime);
            display.targeterPtr->beginFrame(followerBeginFrameArgs, *display.schedulePtr);
            targets.try_emplace(id, &display.targeterPtr->target());
        }
        // 3. commit：让 SF 处理事务/合成准备；没提交成功则回报 onCommitNotComposited
        if (!compositor.commit(pacesetterPtr->displayId, targets)) {
            ...
            mSchedulerCallback.onCommitNotComposited();
            return;
        }
    }
    // 4. composite：真正合成（内部进入 CompositionEngine::present → HWC）
    const auto resultsPerDisplay = compositor.composite(pacesetterPtr->displayId, targeters);
    ...
    compositor.sample();
    // 5. endFrame：把结果回报给 FrameTargeter，更新统计
    for (const auto& [id, targeter] : targeters) {
        const auto resultOpt = resultsPerDisplay.get(id);
        LOG_ALWAYS_FATAL_IF(!resultOpt);
        targeter->endFrame(*resultOpt);
    }
}
```

要点：`onFrameSignal` 由 `EventThread` 在实际 VSync 触发后回调（Scheduler 实现 `EventThread::VsyncCallback`）。一帧被拆成 `commit`（处理事务与状态）和 `composite`（合成上屏）两段，`compositor` 即 SF 实现的 `ICompositor`。

1. ## C.3 Pacesetter 与 VSyncSchedule

多个显示（主屏、外接屏）共用同一套时间基准，由 **pacesetter**（通常是主显示）提供：

```cpp
void Scheduler::registerDisplay(PhysicalDisplayId displayId, RefreshRateSelectorPtr selectorPtr,
                                PhysicalDisplayId activeDisplayId) {
    // 每个 display 一个 VsyncSchedule；硬件 VSync 开关通过回调上传给 SF
    auto schedulePtr = std::make_shared<VsyncSchedule>(
            selectorPtr->getActiveMode().modePtr, mFeatures,
            [this](PhysicalDisplayId id, bool enable) { onHardwareVsyncRequest(id, enable); });
    registerDisplayInternal(displayId, std::move(selectorPtr), std::move(schedulePtr),
                            activeDisplayId);
}

std::shared_ptr<VsyncSchedule> Scheduler::promotePacesetterDisplayLocked(
        PhysicalDisplayId pacesetterId, PromotionParams params) {
    mPacesetterDisplayId = pacesetterId;
    ...
    // 给 pacesetter 的 RefreshRateSelector 挂空闲回调（platform / kernel / vrr）
    pacesetter.selectorPtr->setIdleTimerCallbacks({...});
    pacesetter.selectorPtr->startIdleTimer();
    ...
    constexpr bool kForce = true;
    newVsyncSchedulePtr->onDisplayModeChanged(pacesetter.selectorPtr->getActiveMode().modePtr, kForce);
    return newVsyncSchedulePtr;
}

void Scheduler::applyNewVsyncSchedule(std::shared_ptr<VsyncSchedule> vsyncSchedule) {
    onNewVsyncSchedule(vsyncSchedule->getDispatch());      // 通知 SF 主线程
    if (hasEventThreads()) {
        eventThreadFor(Cycle::Render).onNewVsyncSchedule(vsyncSchedule);        // app
        eventThreadFor(Cycle::LastComposite).onNewVsyncSchedule(vsyncSchedule); // appSf
    }
}
```

要点：新增/移除显示、切换到 active display 时，都会 `demotePacesetterDisplay` 清空策略并 `promotePacesetterDisplayLocked` 重选 pacesetter，再 `applyNewVsyncSchedule` 把新的 `VsyncSchedule` 推给两条 EventThread。

1. ## C.4 VSync 模型：resync、present fence 与硬件 VSync 开关

```cpp
bool Scheduler::addResyncSample(PhysicalDisplayId id, nsecs_t timestamp,
                                std::optional<nsecs_t> hwcVsyncPeriodIn) {
    auto schedule = getVsyncSchedule(id);
    ...
    // 交给 VsyncSchedule（内部 VsyncController）用真实 VSync 时间戳校准软件模型
    return schedule->addResyncSample(TimePoint::fromNs(timestamp), hwcVsyncPeriod);
}

void Scheduler::addPresentFence(PhysicalDisplayId id, std::shared_ptr<FenceTime> fence) {
    ...
    const bool needMoreSignals = schedule->getController().addPresentFence(std::move(fence));
    if (needMoreSignals) {
        schedule->enableHardwareVsync();       // 模型还不够准：继续要硬件 VSync
    } else {
        constexpr bool kDisallow = false;
        schedule->disableHardwareVsync(kDisallow); // 模型已收敛：可关硬件 VSync 省电
    }
}

void Scheduler::onHardwareVsyncRequest(PhysicalDisplayId id, bool enabled) {
    // 投递到主线程串行化读写，再通过 SF 回调 HWC setVsyncEnabled
    schedule([=, this]() FTL_FAKE_GUARD(mDisplayLock) FTL_FAKE_GUARD(kMainThreadContext) {
        ...
        display.schedulePtr->setPendingHardwareVsyncState(enabled);
        if (display.powerMode != hal::PowerMode::OFF) {
            mSchedulerCallback.requestHardwareVsync(id, enabled);
        }
    });
}
```

要点：`resync()` 用 750ms 节流避免频繁切换硬件 VSync；`addResyncSample` 校准 VsyncController 模型，`addPresentFence` 判断模型是否收敛从而决定是否关闭硬件 VSync。

1. ## C.5 刷新率决策主链路：LayerHistory → applyPolicy → chooseDisplayModes

```cpp
void Scheduler::recordLayerHistory(int32_t id, const LayerProps& layerProps, nsecs_t presentTime,
                                   nsecs_t now, LayerHistory::LayerUpdateType updateType) {
    if (pacesetterSelectorPtr()->canSwitch()) {
        mLayerHistory.record(id, layerProps, presentTime, now, updateType); // 记录每层帧率需求
    }
}

void Scheduler::chooseRefreshRateForContent(
        const surfaceflinger::frontend::LayerHierarchy* hierarchy,
        bool updateAttachedChoreographer) {
    const auto selectorPtr = pacesetterSelectorPtr();
    if (!selectorPtr->canSwitch()) return;
    SFTRACE_CALL();

    // 1. 汇总 LayerHistory 得到内容需求（各层帧率/可见性/面积）
    LayerHistory::Summary summary = mLayerHistory.summarize(*selectorPtr, systemTime());
    // 2. 写入 Policy 并触发重选：applyPolicy 内部会 chooseDisplayModes + requestDisplayModes
    applyPolicy(&Policy::contentRequirements, std::move(summary));

    // 3. 模式确定后，按新刷新率重算挂在每个 Layer 上的 Choreographer 帧率
    if (updateAttachedChoreographer) {
        ...
        updateAttachedChoreographers(*hierarchy, modeOpt->fps);
    }
}
template <typename S, typename T>
auto Scheduler::applyPolicy(S Policy::*statePtr, T&& newState) -> GlobalSignals {
    SFTRACE_CALL();
    std::vector<display::DisplayModeRequest> modeRequests;
    GlobalSignals consideredSignals;
    bool refreshRateChanged = false;
    bool frameRateOverridesChanged;
    {
        std::scoped_lock lock(mPolicyLock);
        auto& currentState = mPolicy.*statePtr;
        if (currentState == newState) return {};          // 状态没变，直接返回
        currentState = std::forward<T>(newState);

        DisplayModeChoiceMap modeChoices = chooseDisplayModes(); // 对每个 display 排序候选模式
        // pacesetter 的选择决定全局：modeOpt + consideredSignals
        ...
        if (!flag) frameRateOverridesChanged =
                updateFrameRateOverridesLocked(consideredSignals, modeOpt->fps);
        if (mPolicy.modeOpt != modeOpt) {
            mPolicy.modeOpt = modeOpt; refreshRateChanged = true;
        } else if (consideredSignals.shouldEmitEvent()) {
            emitModeChangeIfNeeded();
        }
    }
    if (refreshRateChanged) {
        mSchedulerCallback.requestDisplayModes(std::move(modeRequests)); // → HWC setActiveMode
    }
    ...
    if (frameRateOverridesChanged) onFrameRateOverridesChanged();
    return consideredSignals;
}
auto Scheduler::chooseDisplayModes() const -> DisplayModeChoiceMap {
    const auto globalSignals = makeGlobalSignals();   // {touch, idle, powerOnImminent}
    // pacesetter：按 contentRequirements + globalSignals 得到排序后的刷新率列表
    const Fps pacesetterFps = [&]() {
        auto rankedFrameRates = pacesetterSelectorPtrLocked()->getRankedFrameRates(
                mPolicy.contentRequirements, globalSignals);
        const Fps fps = rankedFrameRates.ranking.front().frameRateMode.fps;
        modeChoices.try_emplace(*mPacesetterDisplayId, DisplayModeChoice::from(std::move(rankedFrameRates)));
        return fps;
    }();
    // follower：带上 pacesetterFps 约束，尽量与主屏同步
    for (const auto& [id, display] : mDisplays) {
        if (id == *mPacesetterDisplayId || display.powerMode != hal::PowerMode::ON) continue;
        auto rankedFrameRates = display.selectorPtr->getRankedFrameRates(
                mPolicy.contentRequirements, globalSignals, pacesetterFps);
        modeChoices.try_emplace(id, DisplayModeChoice::from(std::move(rankedFrameRates)));
    }
    return modeChoices;
}
```

要点：`Policy` 的字段（`touch`、`idleTimer`、`displayPowerMode`、`displayPowerTimer`、`contentRequirements`）都是 `applyPolicy(&Policy::xxx, newState)` 的输入，统一走同一套重选流程；真正发起切换是 `mSchedulerCallback.requestDisplayModes`。

1. ## C.6 帧率覆盖与 Choreographer 帧率投票

```cpp
int Scheduler::updateAttachedChoreographersInternal(
        const surfaceflinger::frontend::LayerHierarchy& layerHierarchy, Fps displayRefreshRate,
        int parentDivisor) {
    int divisor = 0;
    if (layerHierarchy.getLayer()) {
        const auto frameRate = Fps::fromValue(layerHierarchy.getLayer()->frameRate);
        if (frameRate.isValid()) {
            if (compat == ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE ||
                compat == ANATIVEWINDOW_FRAME_RATE_EXACT) {
                // 要求精确匹配：只能取显示刷新率的整数约数
                divisor = RefreshRateSelector::getFrameRateDivisor(displayRefreshRate, frameRate);
            } else if (compat == ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT) {
                // 默认：取最接近的约数
                divisor = static_cast<int>(std::round(displayRefreshRate.getValue() / frameRate.getValue()));
            }
        }
    }
    // 子 Layer 先算，多子节点取 gcd；本层没投票就用子节点，再没有就用父节点
    int childrenDivisor = 0;
    for (const auto& [child, _] : layerHierarchy.mChildren) {
        const int childDivisor = updateAttachedChoreographersInternal(*child, displayRefreshRate, divisor);
        if (childDivisor > 0) childrenDivisor = childrenDivisor > 0 ? std::gcd(childrenDivisor, childDivisor) : childDivisor;
    }
    divisor = (divisor == 0) ? childrenDivisor : divisor;
    divisor = (divisor == 0) ? parentDivisor : divisor;
    if (layerHierarchy.getLayer()) {
        Fps fps = divisor > 1 ? displayRefreshRate / (unsigned int)divisor : Fps();
        updateAttachedChoreographersFrameRate(*layerHierarchy.getLayer(), fps);
    }
    return divisor;
}
```

要点：`updateAttachedChoreographersFrameRate` 把算出的 `fps` 写给挂在 Layer 上的所有 `EventThreadConnection`，Choreographer 下一帧的 VSync 周期即按这个值节流。按 UID 的帧率覆盖则由 `updateFrameRateOverridesLocked` 计算并写入 `mFrameRateOverrideMappings`，变化时通过 `onFrameRateOverridesChanged` 推给 Render EventThread。

1. ## C.7 模式切换反馈与呈现确认

```cpp
bool Scheduler::onDisplayModeChanged(PhysicalDisplayId displayId, const FrameRateMode& mode,
                                     bool clearContentRequirements) {
    const bool isPacesetter =
            FTL_FAKE_GUARD(kMainThreadContext, (std::scoped_lock(mDisplayLock), displayId == mPacesetterDisplayId));
    if (isPacesetter) {
        std::lock_guard<std::mutex> lock(mPolicyLock);
        mPolicy.emittedModeOpt = mode;
        if (clearContentRequirements) {
            mPolicy.contentRequirements.clear();   // 新模式生效后重新评估内容需求
        }
    }
    if (hasEventThreads()) {
        eventThreadFor(Cycle::Render).onModeChanged(mode); // 通知 App 侧 VSync 周期变化
    }
    return isPacesetter;
}

void Scheduler::setRenderRate(PhysicalDisplayId id, Fps renderFrameRate, bool applyImmediately) {
    ...
    LOG_ALWAYS_FATAL_IF(renderFrameRate != mode.fps, ...); // 必须与当前 active mode 一致
    display.schedulePtr->getTracker().setRenderRate(renderFrameRate, applyImmediately);
}

void Scheduler::onNewVsyncPeriodChangeTimeline(const hal::VsyncPeriodChangeTimeline& timeline) {
    std::lock_guard<std::mutex> lock(mVsyncTimelineLock);
    mLastVsyncPeriodChangeTimeline = std::make_optional(timeline);
    const auto maxAppliedTime = systemTime() + MAX_VSYNC_APPLIED_TIME.count();
    if (timeline.newVsyncAppliedTimeNanos > maxAppliedTime) {
        mLastVsyncPeriodChangeTimeline->newVsyncAppliedTimeNanos = maxAppliedTime;
    }
}

bool Scheduler::onCompositionPresented(nsecs_t presentTime) {
    std::lock_guard<std::mutex> lock(mVsyncTimelineLock);
    if (mLastVsyncPeriodChangeTimeline && mLastVsyncPeriodChangeTimeline->refreshRequired) {
        if (presentTime < mLastVsyncPeriodChangeTimeline->refreshTimeNanos) {
            return true;   // 还没到 refreshTime，需要再合成一次
        }
        mLastVsyncPeriodChangeTimeline->refreshRequired = false;
    }
    return false;
}
```

要点：HWC 切换刷新率是异步的——Scheduler 先 `requestDisplayModes` 提请求，HWC 在合适的时机生效后通过 `onDisplayModeChanged` 回调，期间 `onCompositionPresented` 根据 `VsyncPeriodChangeTimeline` 判断是否需要额外合成一次。

1. ## C.8 VSync 配置与定时器、电源

```cpp
void Scheduler::updatePhaseConfiguration(PhysicalDisplayId displayId, Fps refreshRate) {
    ... // 仅 pacesetter 生效
    mRefreshRateStats->setRefreshRate(refreshRate);
    mVsyncConfiguration->setRefreshRateFps(refreshRate);   // 重算 vsync offsets / phase
    setVsyncConfig(mVsyncModulator->setVsyncConfigSet(mVsyncConfiguration->getCurrentConfigs()),
                   refreshRate.getPeriod());
}

void Scheduler::setVsyncConfig(const VsyncConfig& config, Period vsyncPeriod) {
    setDuration(Cycle::Render, config.appWorkDuration, config.sfWorkDuration);
    setDuration(Cycle::LastComposite, vsyncPeriod, config.sfWorkDuration);
    setDuration(config.sfWorkDuration);   // SF 自己的 workDuration
}

void Scheduler::touchTimerCallback(TimerState state) {
    const TouchState touch = state == TimerState::Reset ? TouchState::Active : TouchState::Inactive;
    if (applyPolicy(&Policy::touch, touch).touch) {
        mLayerHistory.clear();   // 触摸唤醒性能模式，清历史重新探测 FPS
    }
}

void Scheduler::kernelIdleTimerCallback(TimerState state) {
    const Fps refreshRate = pacesetterSelectorPtr()->getActiveMode().modePtr->getPeakFps();
    constexpr Fps FPS_THRESHOLD_FOR_KERNEL_TIMER = 65_Hz;
    if (state == TimerState::Reset && refreshRate > FPS_THRESHOLD_FOR_KERNEL_TIMER) {
        resyncAllToHardwareVsync(true /* allowToEnable */);
    } else if (state == TimerState::Expired && refreshRate <= FPS_THRESHOLD_FOR_KERNEL_TIMER) {
        for (const auto& [_, display] : mDisplays) {
            display.schedulePtr->disableHardwareVsync(false /* disallow */);
        }
    }
    mSchedulerCallback.kernelTimerChanged(state == TimerState::Expired);
}

void Scheduler::setDisplayPowerMode(PhysicalDisplayId id, hal::PowerMode powerMode) {
    ...
    if (isPacesetter) {
        mPolicy.displayPowerMode = powerMode;
    }
    display.powerMode = powerMode;
    display.schedulePtr->getController().setDisplayPowerMode(powerMode);
    if (!isPacesetter) return;
    if (mDisplayPowerTimer) mDisplayPowerTimer->reset();
    mLayerHistory.clear();   // 亮灭屏会 boost 刷新率，清历史重新检测
}
```

1. ## C.9 与其他组件的边界

- **向上**：EventThread（`createEventThread`）把 VSync 分发给 App Choreographer 与 SF；`isVsyncValid` / `throttleVsync` 决定某个 UID 这次 VSync 是否放行（帧率覆盖/节流）。
- **向 SF**：`mSchedulerCallback`（SF 实现）承接 `requestDisplayModes`、`requestHardwareVsync`、`onCommitNotComposited` 等回调；`onFrameSignal` 通过 `ICompositor` 驱动 SF 的 commit/composite。
- **向下**：每个 Display 持有 `RefreshRateSelector`（候选模式与打分）和 `VsyncSchedule`（`VsyncController`/`VsyncReactor`/`VsyncTracker`）；HWC 侧对应 `setActiveMode`、`setVsyncEnabled`、`onVsyncPeriodTimingChanged`。
- **排查**：`dumpsys SurfaceFlinger` 可看 Scheduler 的 Features、RefreshRate 与 LayerHistory；systrace 里关注 `chooseRefreshRateForContent`、`onFrameSignal`、`applyPolicy` 等 SFTRACE 段。