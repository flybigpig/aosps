# WMS 核心知识问答 · 带源码注释版

> 源码坐标：`frameworks_base_15/framework15`（Android 15 / API 35）与 `platform_frameworks_native`（平铺单仓，无 `frameworks/native/` 前缀）。
> 说明：代码块为 **AOSP 原生源码与原始英文注释（逐字摘录，含原文拼写）**；代码块后的「解读」为中文补充。`WMS` = `services/core/java/com/android/server/wm/WindowManagerService.java`。
> 配套：问答精要与细节表见 `WMS核心知识问答.md`，字段专题见 `WindowManagerService分析.md`。

## A. 架构与并发

### A1. WMS 与 ATMS 为何共享一把锁？

`ActivityTaskManagerService.java:398-409`
```java
    /* Global service lock used by the package the owns this service. */
    final WindowManagerGlobalLock mGlobalLock = new WindowManagerGlobalLock();
    /**
     * It is the same instance as {@link #mGlobalLock}, just declared as a type that the
     * locked-region-code-injection does't recognize it. It is used to skip wrapping priority
     * booster for places that are already in the scope of another booster (e.g. computing oom-adj).
     *
     * @see WindowManagerThreadPriorityBooster
     */
    final Object mGlobalLockWithoutBoost = mGlobalLock;
```

`WindowManagerService.java:1237-1239`
```java
        installLock(this, INDEX_WINDOW);
        mGlobalLock = atm.getGlobalLock();
        mAtmService = atm;
```

**解读**：原生注释直接点明 `mGlobalLockWithoutBoost` 是同一实例、仅为绕过 `locked-region-code-injection` 的编译期视图（用于已处在 booster 作用域的 oom-adj 计算），不存在第二把锁。WMS 侧用 `atm.getGlobalLock()` 取锁，保证与 ATMS 的临界区同一。

### A2. 线程模型与 `initPolicy()`

`WindowManagerService.java:1208-1224`
```java
        final WindowManagerService[] wms = new WindowManagerService[1];
        DisplayThread.getHandler().runWithScissors(() ->
                wms[0] = new WindowManagerService(context, im, showBootMsgs, policy, atm,
                        displayWindowSettingsProvider, transactionFactory,
                        surfaceControlFactory), 0);
        return wms[0];
    }

    private void initPolicy() {
        UiThread.getHandler().runWithScissors(new Runnable() {
            @Override
            public void run() {
                WindowManagerPolicyThread.set(Thread.currentThread(), Looper.myLooper());
                mPolicy.init(mContext, WindowManagerService.this);
            }
        }, 0);
```

`WindowManagerService.java:775-780`
```java
    /**
     * Handler for things to run that have direct impact on an animation, i.e. animation tick,
     * layout, starting window creation, whereas {@link H} runs things that are still important, but
     * not as critical.
     */
    final Handler mAnimationHandler = new Handler(AnimationThread.getHandler().getLooper());
```

**解读**：`runWithScissors` 同步阻塞调用线程直至目标线程执行完毕；策略绑定在 UiThread，而 `mAnimationHandler` 与 `mH` 的分工由原生注释给出。

### A3. `displayReady()` 与 `systemReady()`

`WindowManagerService.java:5507-5531`
```java
    public void displayReady() {
        synchronized (mGlobalLock) {
            if (mMaxUiWidth > 0) {
                mRoot.forAllDisplays(dc -> {
                    if (dc.mDisplay.getType() == Display.TYPE_INTERNAL) {
                        dc.setMaxUiWidth(mMaxUiWidth);
                    }
                });
            }
            applyForcedPropertiesForDefaultDisplay();
            mAnimator.ready();
            mDisplayReady = true;
            mHasWideColorGamutSupport = queryWideColorGamutSupport();
            mHasHdrSupport = queryHdrSupport();
            mIsTouchDevice = mContext.getPackageManager().hasSystemFeature(
                    PackageManager.FEATURE_TOUCHSCREEN);
            mIsFakeTouchDevice = mContext.getPackageManager().hasSystemFeature(
                    PackageManager.FEATURE_FAKETOUCH);
            // Reconfigure all displays to make sure that the forced properties and
            // DisplayWindowSettings are applied. In addition, wide-color/hdr/isTouchDevice also
            // affect the Configuration.
            mRoot.forAllDisplays(DisplayContent::reconfigureDisplayLocked);
        }
    }
```

**解读**：`mDisplayReady = true` 在能力探测之前，但整段在 `mGlobalLock` 内，故客户端不会看到半初始化状态；末尾注释说明为何要重配所有 display。

## B. 层级与 Z 序

### B1. Z 序的本质与 `assignChildLayers()`

`WindowContainer.java:180-182`
```java
    // List of children for this window container. List is in z-order as the children appear on
    // screen with the top-most window container at the tail of the list.
    protected final WindowList<E> mChildren = new WindowList<E>();
```

`WindowContainer.java:2727-2748`
```java
    void assignChildLayers(Transaction t) {
        int layer = 0;

        // We use two passes as a way to promote children which
        // need Z-boosting to the end of the list.
        for (int j = 0; j < mChildren.size(); ++j) {
            final WindowContainer wc = mChildren.get(j);
            wc.assignChildLayers(t);
            if (!wc.needsZBoost()) {
                wc.assignLayer(t, layer++);
            }
        }
        for (int j = 0; j < mChildren.size(); ++j) {
            final WindowContainer wc = mChildren.get(j);
            if (wc.needsZBoost()) {
                wc.assignLayer(t, layer++);
            }
        }
        if (mOverlayHost != null) {
            mOverlayHost.setLayer(t, layer++);
        }
    }
```

**解读**：两处原生注释即结论——列表即 Z 序、队尾最上；两趟发号用于把 `needsZBoost()` 子容器提到最上面。

### B3. 同 Token 内排序规则

`WindowToken.java:296-301`
```java
     * z-order.
     */
    protected boolean isFirstChildWindowGreaterThanSecond(WindowState newWindow,
            WindowState existingWindow) {
        // New window is considered greater if it has a higher or equal base layer.
        return newWindow.mBaseLayer >= existingWindow.mBaseLayer;
    }
```

**解读**：`>=` 决定了同类型后加窗口排在已有窗口之后（更靠上）。

### B4. 权限校验入口

`WindowManagerService.java:1523-1545`
```java
    public int addWindow(Session session, IWindow client, LayoutParams attrs, int viewVisibility,
            int displayId, int requestUserId, @InsetsType int requestedVisibleTypes,
            InputChannel outInputChannel, InsetsState outInsetsState,
            InsetsSourceControl.Array outActiveControls, Rect outAttachedFrame,
            float[] outSizeCompatScale) {
        outActiveControls.set(null, false /* copyControls */);
        int[] appOp = new int[1];
        final boolean isRoundedCornerOverlay = (attrs.privateFlags
                & PRIVATE_FLAG_IS_ROUNDED_CORNERS_OVERLAY) != 0;
        int res = mPolicy.checkAddPermission(attrs.type, isRoundedCornerOverlay, attrs.packageName,
                appOp);
        if (res != ADD_OKAY) {
            return res;
        }
        WindowState parentWindow = null;
        final int callingUid = Binder.getCallingUid();
        final int callingPid = Binder.getCallingPid();
        final long origId = Binder.clearCallingIdentity();
        final int type = attrs.type;

        synchronized (mGlobalLock) {
            if (!mDisplayReady) {
                throw new IllegalStateException("Display has not been initialialized");
```

**解读**：权限校验在 `mGlobalLock` 之外完成；`Binder.clearCallingIdentity()` 后进入全局锁，未就绪直接抛 `IllegalStateException`（原文拼写 `initialialized`）。

## C. 窗口生命周期

### C2. InputChannel 建立时机与 token 注释

`WindowState.java:638-643`
```java
     * The token will be assigned to {@link InputWindowHandle#token} if this window can receive
     * input event. Note that the token of associated input window handle can be cleared if this
     * window becomes unable to receive input, but this field will remain until the input channel
     * is actually disposed.
     */
    IBinder mInputChannelToken;
```

`WindowState.java:2627-2636`
```java
    void openInputChannel(@NonNull InputChannel outInputChannel) {
        if (mInputChannel != null) {
            throw new IllegalStateException("Window already has an input channel.");
        }
        String name = getName();
        mInputChannel = mWmService.mInputManager.createInputChannel(name);
        mInputChannelToken = mInputChannel.getToken();
        mInputWindowHandle.setToken(mInputChannelToken);
        mWmService.mInputToWindowMap.put(mInputChannelToken, this);
        mInputChannel.copyTo(outInputChannel);
    }
```

**解读**：原生注释解释了 `mInputChannelToken` 与 `InputWindowHandle.token` 的生命周期差异；调用点在 `addWindow:1757`，不是首次 relayout。

### C3. `shouldRelayout` 与强制布局

`WindowManagerService.java:2511-2515`
```java
            // We should only relayout if the view is visible, it is a starting window, or the
            // associated appToken is not hidden.
            final boolean shouldRelayout = viewVisibility == View.VISIBLE &&
                    (win.mActivityRecord == null || win.mAttrs.type == TYPE_APPLICATION_STARTING
                            || win.mActivityRecord.isClientVisible());
```

`WindowManagerService.java:2556-2559`
```java
            // We may be deferring layout passes at the moment, but since the client is interested
            // in the new out values right now we need to force a layout.
            mWindowPlacerLocked.performSurfacePlacement(true /* force */);
```

`WindowManagerService.java:1899-1902`
```java
            // Don't do layout here, the window must call
            // relayout to be displayed, so we'll do it there.
```

**解读**：三处注释串起完整因果——`addWindow` 刻意不布局；`relayout` 满足三条件后强制跑一次布局并穿透 deferLayout，这是窗口"真正出现"的时刻。

### C4. `removeImmediately()` 的销毁顺序

`WindowState.java:2342-2347`
```java
        // Destroy surface before super call. The general pattern is that the children need
        // to be removed before the parent (so that the sync-engine tracking works). Since
        // WindowStateAnimator is a "virtual" child, we have to do it manually here.
        mWinAnimator.destroySurfaceLocked(getSyncTransaction());
```

**解读**：注释明确 BLAST 同步引擎要求子先于父移除，`WindowStateAnimator` 是虚拟子节点故手工提前销毁。

## D. 布局、Surface 与显示链路

### D2. 6 轮重入上限与阈值

`WindowSurfacePlacer.java:175-192`
```java
        try {
            mService.mRoot.performSurfacePlacement();

            mInLayout = false;

            if (mService.mRoot.isLayoutNeeded()) {
                if (++mLayoutRepeatCount < 6) {
                    requestTraversal();
                } else {
                    Slog.e(TAG, "Performed 6 layouts in a row. Skipping");
                    mLayoutRepeatCount = 0;
                }
            } else {
                mLayoutRepeatCount = 0;
            }
```

`WindowManagerService.java:400`
```java
    static final int LAYOUT_REPEAT_THRESHOLD = 4;
```

**解读**：6 是硬停阈值，4 是 `debugLayoutRepeats()` 打 `Layouts looping` 的预警阈值。

### D3. 布局事务的延迟提交

`DisplayContent.java:4041-4045`
```java
        // We accumlate the layer changes in-to "getPendingTransaction()" but we defer
        // the application of this transaction until the animation pass triggers
        // prepareSurfaces. This allows us to synchronize Z-ordering changes with
        // the hiding and showing of surfaces.
        scheduleAnimation();
```

**解读**：原文注释直接区分了布局事务（`getPendingTransaction()`，延迟到 `prepareSurfaces`）与 WMS 自发起的 `mTransaction`。

### D4. SF 帧入口与 fence

`platform_frameworks_native/services/surfaceflinger/Scheduler/MessageQueue.cpp:32-38`
```cpp
void MessageQueue::Handler::dispatchFrame(VsyncId vsyncId, TimePoint expectedVsyncTime) {
    if (!mFramePending.exchange(true)) {
        mVsyncId = vsyncId;
        mExpectedVsyncTime = expectedVsyncTime;
        mQueue.mLooper->sendMessage(sp<MessageHandler>::fromExisting(this), Message());
    }
}
```

`platform_frameworks_native/services/surfaceflinger/SurfaceFlinger.cpp:2645-2647`
```cpp
bool SurfaceFlinger::commit(PhysicalDisplayId pacesetterId,
                            const scheduler::FrameTargets& frameTargets) {
    const scheduler::FrameTarget& pacesetterFrameTarget = *frameTargets.get(pacesetterId)->get();
```

`platform_frameworks_native/services/surfaceflinger/DisplayHardware/HWComposer.cpp:627-630`
```cpp
status_t HWComposer::presentAndGetReleaseFences(
        HalDisplayId displayId,
        std::optional<std::chrono::steady_clock::time_point> earliestPresentTime) {
    SFTRACE_CALL();
```

**解读**：帧入口 `dispatchFrame` 用 `mFramePending.exchange(true)` 原子去重；`commit` 之后 `commitTransactions():3398` → `composite():2788` → `presentAndGetReleaseFences:627`（`presentFence` 确认上屏、`releaseFence` 表示旧 buffer 可回收）。

## E. 焦点、输入与 ANR

### E1 / E2. `InputTarget` 契约与 `mFocusedInputTarget`

`InputTarget.java:28-48`
```java
interface InputTarget {
    /* Get the WindowState associated with the target. */
    WindowState getWindowState();

    /* Display id of the target. */
    int getDisplayId();

    /* Client IWindow for the target. */
    IBinder getWindowToken();

    /* Owning pid of the target. */
    int getPid();
    int getUid();

    /**
     * Indicates whether a target should receive focus from server side
     * tap outside focus detection. For example, this is false in the case of
     * EmbeddedWindows in a client view hierarchy, where the client will do internal
     * tap detection and invoke grantEmbeddedWindowFocus itself
     */
    boolean receiveFocusFromTapOutside();
```

`WindowManagerService.java:9022-9055`
```java
    private void onPointerDownOutsideFocusLocked(InputTarget t) {
        if (t == null || !t.receiveFocusFromTapOutside()) {
            // If the window that received the input event cannot receive keys, don't move the
            // display it's on to the top since that window won't be able to get focus anyway.
            return;
        }
        if (mRecentsAnimationController != null
            && mRecentsAnimationController.getTargetAppMainWindow() == t) {
            // If there is an active recents animation and touched window is the target, then ignore
            // the touch. The target already handles touches using its own input monitor and we
            // don't want to trigger any lifecycle changes from focusing another window.
            // TODO(b/186770026): We should remove this once we support multiple resumed activities
            //                    while in overview
            return;
        }
        final WindowState w = t.getWindowState();
        if (w != null) {
            final Task task = w.getTask();
            if (task != null && w.mTransitionController.isTransientHide(task)) {
                // Don't disturb transient animation by accident touch.
                return;
            }
        }

        ProtoLog.i(WM_DEBUG_FOCUS_LIGHT, "onPointerDownOutsideFocusLocked called on %s",
                t);
        if (mFocusedInputTarget != t && mFocusedInputTarget != null) {
            mFocusedInputTarget.handleTapOutsideFocusOutsideSelf();
        }
        // Trigger Activity#onUserLeaveHint() if the order change of task pauses any activities.
        mAtmService.mTaskSupervisor.mUserLeaving = true;
        t.handleTapOutsideFocusInsideSelf();
        mAtmService.mTaskSupervisor.mUserLeaving = false;
    }
```

**解读**：`InputTarget` 注释解释为何某些 EmbeddedWindow 不接受服务端 tap-outside；`mFocusedInputTarget` 全类唯一读取即 `:9048`，配合 `mUserLeaving` 作用域触发 `Activity#onUserLeaveHint()`。

### E4. `WINDOW DIED`

`InputManagerCallback.java:72-89`
```java
    /**
     * Notifies the window manager about a broken input channel.
     *
     * Called by the InputManager.
     */
    @Override
    public void notifyInputChannelBroken(IBinder token) {
        if (token == null) {
            return;
        }

        synchronized (mService.mGlobalLock) {
            WindowState windowState = mService.mInputToWindowMap.get(token);
            if (windowState != null) {
                Slog.i(TAG_WM, "WINDOW DIED " + windowState);
                windowState.removeIfPossible();
            }
        }
    }
```

**解读**：原生注释确认调用方是 InputManager，按 `mInputToWindowMap` 反查；通道断开即移除窗口。

## F. 调试与绘制等待

### F3. `checkDrawnWindowsLocked()`

`WindowManagerService.java:6360-6393`
```java
    void checkDrawnWindowsLocked() {
        if (mWaitingForDrawnCallbacks.isEmpty()) {
            return;
        }
        for (int i = mWaitingForDrawnCallbacks.size() - 1; i >= 0; i--) {
            final WindowContainer<?> container = mWaitingForDrawnCallbacks.keyAt(i);
            for (int j = container.mWaitingForDrawn.size() - 1; j >= 0; j--) {
                final WindowState win = (WindowState) container.mWaitingForDrawn.get(j);
                ProtoLog.i(WM_DEBUG_SCREEN_ON,
                        "Waiting for drawn %s: removed=%b visible=%b mHasSurface=%b drawState=%d",
                        win, win.mRemoved, win.isVisible(), win.mHasSurface,
                        win.mWinAnimator.mDrawState);
                if (win.mRemoved || !win.mHasSurface || !win.isVisibleByPolicy()) {
                    // Window has been removed or hidden; no draw will now happen, so stop waiting.
                    ProtoLog.w(WM_DEBUG_SCREEN_ON, "Aborted waiting for drawn: %s", win);
                    container.mWaitingForDrawn.remove(win);
                    if (Trace.isTagEnabled(TRACE_TAG_WINDOW_MANAGER)) {
                        traceEndWaitingForWindowDrawn(win);
                    }
                } else if (win.hasDrawn()) {
                    // Window is now drawn (and shown).
                    ProtoLog.d(WM_DEBUG_SCREEN_ON, "Window drawn win=%s", win);
                    container.mWaitingForDrawn.remove(win);
                    if (Trace.isTagEnabled(TRACE_TAG_WINDOW_MANAGER)) {
                        traceEndWaitingForWindowDrawn(win);
                    }
                }
            }
            if (container.mWaitingForDrawn.isEmpty()) {
                ProtoLog.d(WM_DEBUG_SCREEN_ON, "All windows drawn!");
                mH.removeMessages(H.WAITING_FOR_DRAWN_TIMEOUT, container);
                mWaitingForDrawnCallbacks.removeAt(i).sendToTarget();
            }
        }
    }
```

**解读**：注释给出中止等待与完成等待两种分支；清空后撤销 `H.WAITING_FOR_DRAWN_TIMEOUT` 并派发原 Message。
