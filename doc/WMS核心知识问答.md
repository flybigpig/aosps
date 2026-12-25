# WMS 核心知识问答（复习 / 面试向 · 细节增强版）

> 源码坐标：`frameworks_base_15/framework15`（Android 15 / API 35）；主类 `services/core/java/com/android/server/wm/WindowManagerService.java`（10255 行，下文简称 `WMS`）。
> 配套：字段明细与专题见 `WindowManagerService分析.md`，速查骨架见 `WMS核心知识总结.md`，36 级层表与 addWindow 五阶段见 `research_report_wms_window_control.md`。

## A. 架构与并发

### A1. WMS 与 ATMS 是什么关系？为什么共享一把锁？
两者是同包 `com.android.server.wm` 下的两个 Binder 服务，通过 `RootWindowContainer` 与共享锁双向耦合。`mGlobalLock` 由 `ActivityTaskManagerService.java:401` 创建，WMS 构造 `:1239` 经 `atm.getGlobalLock()` 取**同一实例**。Task/Activity 状态与窗口状态强一致，共用锁使跨服务调用成为同锁同步重入，避免中间态与死锁。

**细节**
- `mGlobalLock` 的静态类型是 `WindowManagerGlobalLock` 而非 `Object`：优先级注入器识别该类型，在 `synchronized` 块内自动套 `WindowManagerThreadPriorityBooster`（`WMS:1109/1117/1121`），防止持锁低优先级线程被抢占导致优先级反转。
- `mGlobalLockWithoutBoost`（ATMS:409）声明为 `Object`，是同一对象的编译期视图，供已处于 booster 作用域的路径（如 oom-adj 计算）使用，避免重复包装。
- **不要与 AMS 锁混淆**：AMS 的 `mGlobalLock = ActivityManagerService.this`（`AMS.java:688`，自身即锁）+ 独立 `mProcLock`（`:724`），与 ATMS/WMS 的 `WindowManagerGlobalLock` 是两套体系。方法后缀约定：`-LOSP`（任一锁）/ `-LSP`（双锁）/ `-Locked`（全局锁）/ `-LPr`（进程锁）。

### A2. WMS 的线程模型是什么？`initPolicy()` 为何不在 DisplayThread？
DisplayThread 负责 WMS 构造与布局遍历；UiThread 负责 `WindowManagerPolicy` 回调；Binder 线程承接 `Session` IPC；`mH:773` 处理超时/保护，`mAnimationHandler:780` 处理动画关键消息。

**细节**
- `main():1204` 用 `DisplayThread.getHandler().runWithScissors(() -> wms[0] = new WindowManagerService(...), 0)` `:1210`，语义为阻塞调用线程直到 DisplayThread 执行完构造；`initPolicy():1217` 同样用 `UiThread.getHandler().runWithScissors()` `:1218`，保证策略先初始化完成再继续。
- `initPolicy()` 内 `WindowManagerPolicyThread.set(Thread.currentThread(), Looper.myLooper())` `:1221` 绑定策略线程，随后 `mPolicy.init()` `:1222`；`PhoneWindowManager` 依赖 UiThread 的 Handler/Keyguard/SystemUI 基础设施。
- `mH` 与 `mAnimationHandler` 拆分的源码注释 `:775-779`：`mAnimationHandler`（AnimationThread）跑"直接影响动画"的消息（tick、layout、starting window），`mH`（DisplayThread）跑"重要但不那么关键"的消息（超时、动画失败保护、Boot 检测、`WAITING_FOR_DRAWN_TIMEOUT`）。

### A3. `displayReady()` 与 `systemReady()` 谁先？各自拦什么？
`displayReady():5507` 先，`systemReady():5532` 后。

**细节 — `displayReady()` 的 7 个动作（持 `mGlobalLock`）**
1. `mMaxUiWidth > 0` 时对 `Display.TYPE_INTERNAL` 调 `dc.setMaxUiWidth()` `:5509-5515`；
2. `applyForcedPropertiesForDefaultDisplay()` `:5517`；
3. `mAnimator.ready()` `:5518`；
4. `mDisplayReady = true` `:5518`；
5. `queryWideColorGamutSupport()` / `queryHdrSupport()` `:5519-5520`；
6. 通过 `PackageManager.hasSystemFeature(FEATURE_TOUCHSCREEN)` 探测 `mIsTouchDevice` / `mIsFakeTouchDevice` `:5521-5522`；
7. `mRoot.forAllDisplays(DisplayContent::reconfigureDisplayLocked)` `:5528`，让强制属性与上述能力进入 Configuration。
`mDisplayReady` 是 `addWindow:1545` 的门闩（未就绪抛 `IllegalStateException`）。`systemReady():5532` 置 `mSystemReady:697`、调 `mPolicy.systemReady():5534`，并通知快照控制器与 SettingsObserver。

### A4. 应用进程怎么跟 WMS 通信？`Session` 是什么？
每进程一个 `Session extends IWindowSession.Stub`（`Session.java:105`），注册在 `WMS.mSessions:624`。

**细节 — 客户端/服务端方法映射**

| 应用侧（`ViewRootImpl`） | `Session` | `WMS` |
|---|---|---|
| `addToDisplay` | `Session.addToDisplay:241` | `addWindow:1523` |
| `relayout` | `Session.relayout:283` | `relayoutWindow:2272` → `relayoutWindowInner:2313` |
| `remove` | `Session.remove:273` | `removeClientToken:2056` |
| `finishDrawing` | `Session.finishDrawing` | `finishDrawing` |
| `setInsetsWindow` | `Session.setInsetsWindow` | `setInsetsWindow:2174` |

反向通道是 `IWindow`：`resized`、`moved`、`dispatchGetNewSurface`、`focusGained/focusLost`（经 `IWindowFocusObserver`）。B 端窗口表 `mWindowMap:627` 的 key 是 `client.asBinder()`，即这里的 `IWindow`。

## B. 层级与 Z 序

### B1. Z 序的本质是什么？SurfaceFlinger 的 layer 是独立算的吗？
不是。**`WindowContainer.mChildren` 列表下标即 Z 序，队尾最上层**（`WindowContainer.java:180-182`）。`assignChildLayers()` 分两趟发号，SF 的 layer 只是下标的映射。

**细节 — 两趟发号代码**（`WindowContainer.java:2727-2748`）
```java
for (int j = 0; j < mChildren.size(); ++j) {
    final WindowContainer wc = mChildren.get(j);
    wc.assignChildLayers(t);
    if (!wc.needsZBoost()) wc.assignLayer(t, layer++);
}
for (int j = 0; j < mChildren.size(); ++j) {
    final WindowContainer wc = mChildren.get(j);
    if (wc.needsZBoost()) wc.assignLayer(t, layer++);
}
```
`onParentChanged():655-675` 在容器换父时创建/reparent SurfaceControl，末尾调 `mParent.assignChildLayers()`。`assignLayer():2663-2673` 在转场期 `mTransitionController.canAssignLayers(this) == false` 时直接 return，防动画期间 Z 序抖动。

### B2. 窗口 type 如何决定层高？36 级在哪？
`WindowManagerPolicy.getWindowLayerFromTypeLw()`（`services/core/java/com/android/server/policy/WindowManagerPolicy.java:519-625`）映射 36 级 layer，值越小越靠底；完整表见 `research_report_wms_window_control.md` 第 3 节。

**细节**
- 默认 DisplayArea 容器树由 `DisplayAreaPolicyBuilder.java:120-142` 生成（RootDisplayArea → WindowedMagnification → TaskDisplayArea / ImeContainers / above-IME Tokens 等）。
- 窗口并非直接挂在 DisplayArea 下，而是挂 `WindowToken`，Token 再挂到某个 `DisplayArea.Tokens`；子窗口（Panel/Dialog）直接挂父 `WindowState`。

### B3. `mBaseLayer` 与 `mSubLayer` 分别管什么？
同 Token 内按 `mBaseLayer` 排序，子窗口按 `mSubLayer` 排序。

**细节**
- `WindowToken.mWindowComparator`（`WindowToken.java:298-302`）：新窗口 `mBaseLayer >=` 已有窗口即排在其后 → 同类型后加者盖在上面；插入点在 `WindowToken.addWindow:304-326`。
- 子窗口用 `WindowState.sWindowSubLayerComparator`（`WindowState.java:730-745`、`1173`），`mBaseLayer = mPolicy.getWindowLayerLw(parentWindow)`、`mSubLayer = mPolicy.getSubWindowLayerFromTypeLw(a.type)`（见 `research_report_wms_window_control.md:140-146`）。

### B4. 为什么同一窗口类型在不同签名下层级不同？
`TYPE_SYSTEM_ALERT` / `TYPE_SYSTEM_OVERLAY` / `TYPE_SYSTEM_ERROR` 按是否具备 `INTERNAL_SYSTEM_WINDOW` 权限动态落到不同层（如 `TYPE_SYSTEM_ERROR` 9 → 27）。

**细节 — 权限校验源头**
`mPolicy.checkAddPermission()`（`WMS:1532`）实现在 `PhoneWindowManager.java:3105-3160`：先校验 type 落在三大区间之一否则 `ADD_INVALID_TYPE`；非系统窗口直接放行；`TYPE_TOAST` 记 `OP_TOAST_WINDOW`；`TYPE_ACCESSIBILITY_OVERLAY`、`TYPE_INPUT_METHOD`、`TYPE_WALLPAPER`、`TYPE_PRESENTATION`、`TYPE_VOICE_INTERACTION`、`TYPE_QS_DIALOG`、`TYPE_NAVIGATION_BAR_PANEL` 交 WMS 自行校验；其余系统窗口要求 `INTERNAL_SYSTEM_WINDOW`；alert 类型记 `OP_SYSTEM_ALERT_WINDOW`，SYSTEM_UID 直接放行。

## C. 窗口生命周期

### C1. `addWindow` 的完整流程与关键校验？
`addWindow:1523-1948`（约 426 行）全程持 `mGlobalLock`，权限校验在锁外。

**细节 — 五阶段与典型错误码**

| 阶段 | 行号 | 关键动作 / 错误码 |
|---|---|---|
| A 锁外权限 | 1528-1536 | `mPolicy.checkAddPermission` → `ADD_INVALID_TYPE` / `ADD_PERMISSION_DENIED` |
| B 基础环境 | 1544-1606 | `mDisplayReady`（`:1545` 未就绪抛异常）；session 死亡 `ADD_APP_EXITING`；`getDisplayContentOrCreate:2009` **优先用 token 所在 display**；无访问权 `ADD_INVALID_DISPLAY`；判重 `ADD_DUPLICATE_ADD`；子窗父缺失 `ADD_BAD_SUBWINDOW_TOKEN`；`TYPE_PRIVATE_PRESENTATION` 非私有 display `ADD_PERMISSION_DENIED` |
| C Token 解析 | 1608-1737 | `unprivilegedAppCanCreateTokenWith:1950` 禁止应用/IME/壁纸/无障碍覆盖层无 Token 创建 → `ADD_BAD_APP_TOKEN`；应用窗口要求 `token.asActivityRecord()` → `ADD_NOT_APP_TOKEN`；`:1727-1737` 系统窗口误传 ActivityRecord 会**丢弃 token** 改用 `client.asBinder()` |
| D 创建注册 | 1739-1822 | `new WindowState:1739` → `DisplayPolicy.adjustWindowParamsLw:1743` → `validateAddingWindowLw:1749` → `mWindowMap.put:1822` → `openInputChannel:1757` |
| E 挂载副作用 | 1834-1948 | `token.addWindow:1834`、`displayPolicy.addWindowLw`、IME/壁纸处理、`win.canReceiveKeys()` 时 `updateFocusedWindowLocked:1883-1889`；**显式不做布局**（`:1899-1906`，必须等 relayout 才显示），仅 `assignChildLayers()` + `updateInputWindowsLw` + `fillInsetsState` 回填 |

Toast 特例（`:1770-1788`）：同 UID 只允许一个 Toast（`canAddToastWindowForUid`，否则 `ADD_DUPLICATE_ADD`），按 `hideTimeoutMilliseconds` 发 `WINDOW_HIDE_TIMEOUT` —— **隐藏而非移除**，因为应用未准备好处理窗口被移除。

### C2. InputChannel 什么时候创建？
**在 `addWindow` 阶段当场创建，不是首次 relayout**。

**细节 — `WindowState.openInputChannel():2627-2636`**
```java
mInputChannel = mWmService.mInputManager.createInputChannel(name); // :2632
mInputChannelToken = mInputChannel.getToken();                     // :2633
mInputWindowHandle.setToken(mInputChannelToken);                   // :2634
mWmService.mInputToWindowMap.put(mInputChannelToken, this);        // :2635
mInputChannel.copyTo(outInputChannel);                             // :2636
```
触发条件 `WMS:1754-1758`：`outInputChannel != null && (attrs.inputFeatures & INPUT_FEATURE_NO_INPUT_CHANNEL) == 0`。对称清理在 `disposeInputChannel():2650-2657`：`removeInputChannel` → `mKeyInterceptionInfoForToken.remove` → `mInputToWindowMap.remove` → `mInputChannelToken = null` → `mInputWindowHandle.setToken(null)`。

### C3. 为什么 `relayoutWindow` 是窗口"真正出现"的时刻？
`relayoutWindow:2272` 是壳，主体 `relayoutWindowInner:2313`：应用参数、首次可见时申请 Surface、更新焦点、强制布局并回填 frame/Insets。

**细节**
- 防乱序：按 `seq` 检查 `:2332-2336`，`win.cancelAndRedraw()` 回 `RELAYOUT_RES_CANCEL_AND_REDRAW`。
- 两条不可变规则：type 添加后不可改（`:2366-2368`）、Insets 提供方与 ID 不可改（`:2370-2406`）。
- **`shouldRelayout` 三条件（`:2513-2515`）**：`viewVisibility == VISIBLE` 且（无 ActivityRecord / 是 starting window / `mActivityRecord.isClientVisible()`）。不满足时若有 Surface 且未退场，走 `tryStartExitingAnimation`（`:2520-2538`）。
- 满足条件时 `createSurfaceControl`（`:2802-2827`）→ `mWindowPlacerLocked.performSurfacePlacement(true /* force */)` `:2558` **穿透 deferLayout**，因为客户端正在等 out 值；最后 `fillClientWindowFramesAndConfiguration:2662` 与 `getInsetsSourceControls:2742-2751` 回填。

### C4. 窗口为什么"移不掉"？
移除入口 `win.removeIfPossible()`（`WMS:2060`），并不立即销毁，先看可见性与动画状态。

**细节**
- `tryStartExitingAnimation`（`:2753-2800`）依次尝试 WMCore 动画、自身动画、Shell 转场、旧 AppTransition；全不满足才 `win.destroySurface(false, stopped)`。
- 真正移除 `removeImmediately()`（`WindowState.java:2334-2387`）**先销毁 Surface 再调 `super.removeImmediately()`**，因为 `WindowStateAnimator` 是"虚拟子节点"，必须先于父节点移除，否则 BLAST 同步引擎追踪错乱；末尾 `mSession.onWindowRemoved(this)` + `postWindowRemoveCleanupLocked(this)`（`:2380-2382` 处 `disposeInputChannel()`）。
- 辅助队列：`mDestroySurface:658`（待销毁）、`mForceRemoves:664`（内存不足强删）、`mResizingWindows:640`（延后通知 resize，`RootWindowContainer.handleResizingWindows:997` 在 `mAppFreezing`/`mWaitingForConfig` 时跳过保留）。

## D. 布局、Surface 与显示链路

### D1. 窗口 frame 怎么算？为什么说它是"无状态"的？
`WindowLayout.computeFrames()` 仅由 `attrs + InsetsState + DisplayCutout/bounds` 唯一决定 frame，无记忆上次位置的逻辑。

**细节**
- `WindowLayout` 位于 `core/java/android/view/`，**不在 wm 包**；`WMS` 侧入口 `relayoutWindowInner` 以 `attrs = win.mAttrs.forRotation(displayFrames.mRotation)` 传入，结果经 `fillClientWindowFramesAndConfiguration:2662` 回传客户端。
- Insets 状态源：`InsetsStateController.updateAboveInsetsState`；`mRequestedVisibleTypes`（`WMS:1747` 设置）决定窗口请求哪些 Insets 可见类型。布局异常优先核对这三者，而非怀疑 `computeFrames` 本身。

### D2. `performSurfacePlacement` 的触发链与防震荡机制？
`requestTraversal:6412` → `WindowSurfacePlacer.performSurfacePlacement:114` → `mService.mRoot.performSurfacePlacement():177` → `DisplayContent.prepareSurfaces:5575` → `getPendingTransaction().apply()` → SF。

**细节 — 6 轮硬上限**（`WindowSurfacePlacer.java:175-203`）
```java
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
另有 `debugLayoutRepeats():202-207`：当 `mLayoutRepeatCount >= LAYOUT_REPEAT_THRESHOLD`（WMS:400 定义为 4）打 `Layouts looping: ...`，是比 6 轮硬停更早的抖动预警。末尾若 `mWindowsChanged && !mWindowChangeListeners.isEmpty()` 发 `H.REPORT_WINDOWS_CHANGE`。

### D3. `mTransaction` 与 `DisplayContent.getPendingTransaction()` 有何区别？
二者工厂同源（`mTransactionFactory:1113`），但生命周期与提交节奏不同。

**细节**
- `DisplayContent.java:4041-4043` 注释：层级变更累积到 `getPendingTransaction()`，延迟到动画 pass 触发 `prepareSurfaces()` 才 apply，以便与 surface 显隐同步 Z 序；`scheduleAnimation()` 紧随其后。典型 apply 点 `:2108`、`:3364`、`:5463`。
- `WMS.mTransaction:1115`（`:1299` 初始化）专用于 WMS 自发起的系统级覆盖层/动画，各调用点显式 `apply()`：模拟 display overlay `:4161-4162`、StrictModeFlash `:4199-4200`、旋转动画 dismiss `:6572-6575`、`:6648-6649`、IME metadata `:8493`。
- 另 `DisplayContent.destroyLeakedSurfaces():4053` 用 `mWmService.mTransactionFactory.get()` 新建临时事务，并把窗口加入 `mWmService.mForceRemoves`。

### D4. WMS 的 Surface 变更如何到屏幕？
经 `SurfaceControl.Transaction` → SF → HWC。

**细节 — 完整锚点链**
1. JNI 零拷贝：`android_view_SurfaceControl.cpp:541`（`reinterpret_cast`）；
2. 帧入口**不在 SF**：`Scheduler/MessageQueue.cpp:33 dispatchFrame` → `Scheduler/Scheduler.cpp:204 onFrameSignal` → `ICompositor::commit()`（`ICompositor.h:43`）→ `SurfaceFlinger.cpp:2645 commit()`；
3. 事务队列在 SF 端 `TransactionHandler`，客户端 `apply()` 经 Binder `setTransactionState`（`SurfaceComposerClient.cpp:1285`）一次性推入；
4. `SurfaceFlinger.cpp:2461 updateLayerSnapshots` → `:3398 commitTransactions` → `:2788 composite`；`Output.cpp:1149 prepareFrame`；
5. DEVICE/CLIENT 两步决策：SF 预判 `anyLayersRequireClientComposition()`（`Display.cpp:253`）+ HWC 终裁 `getDeviceCompositionChanges()`（`HWComposer.cpp:579`）；
6. `HWComposer.cpp:627 presentAndGetReleaseFences`（`:652 present` / `:656 releaseFences`）。**`presentFence` = 上屏确认，`releaseFence` = 旧 buffer 可回收**，排障不可混用。

### D5. Insets 机制在 Android 15 有什么变化？
`ITYPE_*` 已彻底移除，改用 `WindowInsets.Type.*` + `InsetsSource.createId()`。

**细节**
- `InsetsState.java` 全文件检索无 `ITYPE_*` 匹配；`InsetsSource.java:71` 定义 `ID_IME`。
- WMS 与 SystemUI/IME 的契约：`fillInsetsState(outInsetsState, true)`（addWindow 末）/ `getInsetsSourceControls(win, outActiveControls)` 回填；`mRequestedVisibleTypes` 与 `InsetsStateController.updateAboveInsetsState` 交互；`WMS.mDisplayImePolicyCache:652` 为 `volatile`，可无锁读取 displayId → `DisplayImePolicy`。

## E. 焦点、输入与 ANR

### E1. `updateFocusedWindowLocked` 与 `reportFocusChanged` 是什么关系？
前者是 WMS 侧计算焦点，后者是 IMS 确认焦点后的异步回调。

**细节 — `reportFocusChanged:5625-5652` 完整副作用链**
```
InputManagerCallback.notifyFocusChanged:243 → mH 投递 mService::reportFocusChanged
  → getInputTargetFromToken(old/new):5629-5630 → :5601 (mInputToWindowMap → mEmbeddedWindowController)
  → mFocusedInputTarget = newTarget :5635
  → mAccessibilityController.onFocusChanged(last, new) :5638
  → ProtoLog WM_DEBUG_FOCUS_LIGHT :5639
  → mAnrController.onFocusChanged(newFocusedWindow) :5644  (仅 mInputChannelToken == newToken)
  → newFocusedWindow.reportFocusChangedSerialized(true) :5645 → IWindowFocusObserver.focusGained
  → notifyFocusChanged() :5646 → :5363 → WindowChangeListener.focusChanged()
  → lastFocusedWindow.reportFocusChangedSerialized(false) :5651
```
两 token 均查不到时打 `Unknown focus tokens, dropping reportFocusChanged` `:5632` 并返回。WMS 侧 `DisplayContent.updateFocusedWindow():3894-3919` 还会先检查 `mTransitionController.shouldKeepFocus()` `:3885` 防转场期焦点跳变，算出新焦点后重算 IME target 并 `InputMonitor.setInputFocusLw`（`WMS:1909`）。

### E2. `mFocusedInputTarget` 与 `DisplayContent.mCurrentFocus` 区别？
`mCurrentFocus` 每屏 `WindowState`；`mFocusedInputTarget` 全局 `InputTarget`，仅用于 tap-outside-focus。

**细节**
- `mFocusedInputTarget:800` 全类仅 3 处：定义、唯一赋值 `:5635`、唯一读取 `:9048`。
- `InputTarget.java:30` 两个实现：`WindowState`（`:6050` `receiveFocusFromTapOutside() = canReceiveKeys(true)`；`handleTapOutsideFocusOutsideSelf()` **空实现** `:6055`）；`EmbeddedWindowController.EmbeddedWindow`（`:343` `= mIsFocusable`；失焦 `grantEmbeddedWindowFocus(..., false)` `:367`）。
- 读取链：`InputManagerCallback.onPointerDownOutsideFocus:239` → `H.ON_POINTER_DOWN_OUTSIDE_FOCUS` → `WMS:5941`；或 `WMSInternal.requestWindowFocus:7964` → `:7967`。`onPointerDownOutsideFocusLocked:9022` 在 `mFocusedInputTarget != t && mFocusedInputTarget != null` 时通知旧目标失焦，再在 `mTaskSupervisor.mUserLeaving = true` 区间调新目标 `handleTapOutsideFocusInsideSelf()`（触发 `Activity#onUserLeaveHint`）。
- 不一致场景：EmbeddedWindow 聚焦时 `mCurrentFocus` 仍是宿主；IMS 回调经 `mH` 异步滞后。详见 `WindowManagerService分析.md` 第 14 节。

### E3. ANR 的超时与归因跟 WMS 有什么关系？
`InputMonitor` 提供超时，`AnrController` 按 input token 归因到 `InputTarget`。

**细节**
- `InputMonitor.populateInputWindowHandle()`（`InputMonitor.java:256`）写入 `dispatchingTimeoutMillis`，是 InputDispatcher 判定 ANR 的超时来源。
- `AnrController.java:99`（焦点窗口归责，取 `display.getInputMonitor().mInputFocus`）、`:179`、`:240` 均调 `WMS.getInputTargetFromToken:5601`。
- `WMS.reportFocusChanged:5644` 在焦点变化时调 `mAnrController.onFocusChanged(newFocusedWindow)`；焦点排查最快手段是 `WindowState.canReceiveKeysReason():2920`；`WMS:8481` 的 `mKeyInterceptionInfoForToken.get(inputToken)` 与 `mInputToWindowMap` 共享 token 生命周期，参与按键拦截归因。

### E4. `WINDOW DIED` 日志意味着什么？
`InputManagerCallback.notifyInputChannelBroken():83` 表示 IMS 侧通道先断，WMS 据此移除窗口。

**细节**
```java
synchronized (mService.mGlobalLock) {
    WindowState windowState = mService.mInputToWindowMap.get(token); // :83
    if (windowState != null) {
        Slog.i(TAG_WM, "WINDOW DIED " + windowState);               // :85
        windowState.removeIfPossible();                             // :87
    }
}
```
token 来自 `InputWindowHandle.token`（= `WindowState.mInputChannelToken`），所以只有已成功 `openInputChannel` 的窗口才会触发该路径；无输入通道的窗口不会打此日志。

## F. 动画、调试与版本差异

### F1. WMS 的动画与同步体系由哪些组件构成？
`WindowAnimator`、BLAST、SurfaceAnimationRunner、StartingSurface、TaskSnapshot 与超时保护。

**细节**
| 组件 | 字段/位置 | 职责 |
|---|---|---|
| `WindowAnimator` | `WMS:1078` | 窗口动画统一调度 |
| `SurfaceAnimationRunner` | `WMS:1079`（`:1417` 创建） | 基于 `SurfaceControl.Transaction` 运行动画 |
| `BLASTSyncEngine` | `WMS.mSyncEngine:709` | BLAST 原子提交（切换/可见性同步） |
| `SurfaceSyncGroupController` | `WMS:805` | 跨进程 Surface 同步组 |
| `StartingSurfaceController` | `WMS:505` | 启动窗口 |
| `TaskSnapshotController` / `SnapshotController` | `WMS:764 / 765` | 任务快照 |
| `AppTransitionController` / `AppTransition` | wm 包 | App 转场状态机 |

超时与失败保护：`MAX_ANIMATION_DURATION:407`(10s)、`WINDOW_FREEZE_TIMEOUT_DURATION:410`(2s，消息 11)、`SYNC_INPUT_TRANSACTIONS_TIMEOUT_MS:419`(5s)、`H.ANIMATION_FAILSAFE = 60`（`:5688`，处理 `:5923`）、`ANIMATION_COMPLETED_TIMEOUT_MS:476`(5s)。

### F2. 窗口不显示 / 位置不对 / 层级错了 / Insets 没生效，分别查哪里？

**细节 — 定位表**
| 现象 | 第一现场 | 关键判据 |
|---|---|---|
| 不显示 | `shouldRelayout:2513-2515`、`isGoneForLayout`、`getSurface` | 最常见 `mActivityRecord.isClientVisible() == false` |
| 位置不对 | `WindowLayout.computeFrames`（`core/java/android/view/`） | 核对 `attrs` + `InsetsState` + bounds，frame 无状态 |
| 层级错了 | `assignChildLayers()`、`mBaseLayer`、`needsZBoost()`、36 级映射 | 同时核对 `INTERNAL_SYSTEM_WINDOW` 权限 |
| Insets 没生效 | `InsetsStateController.updateAboveInsetsState`、`mRequestedVisibleTypes` | `WMS:1747` 设置请求类型；`InsetsSource.ID_IME` |
| 移不掉 | `tryStartExitingAnimation:2753-2800` | 四条动画路径是否兜住 |
| 布局抖动 | `WindowSurfacePlacer.java:182/203` | `Layouts looping` / `Performed 6 layouts in a row. Skipping` |

### F3. 常用调试入口有哪些？

**细节 — 具体命令与信号**
- `dumpsys window windows`：`WindowState` 树、`mBaseLayer/mSubLayer`、drawState；`Windows waiting to resize:`（`WMS:6973`）长期非空 → `RootWindowContainer.handleResizingWindows:997` 因 `mAppFreezing`/`mWaitingForConfig` 持续跳过；`Clients waiting for these windows to be drawn:`（`:6990`）→ `checkDrawnWindowsLocked:6360` 等待 `hasDrawn()`，超时由 `H.WAITING_FOR_DRAWN_TIMEOUT` 兜底。
- `dumpsys window --trace` / ProtoLog：`WM_DEBUG_SCREEN_ON`（等待绘制 `ProtoLog.i "Waiting for drawn"` `:6367`）、`WM_DEBUG_FOCUS` / `WM_DEBUG_FOCUS_LIGHT`（`:5639`、`:9046`）。
- `dumpsys input`：`InputWindowHandle.token` 与 `mInputToWindowMap` 交叉比对；`dispatchingTimeoutMillis` 对照 ANR。
- Perfetto：`system_server` 的 `android.display` / `android.anim` track 看 `performSurfacePlacement` 耗时；`dumpsys activity processes` 看 `waitingOnGlobalLock` / `waitingOnAMSLock` ANR 埋点。
- `dumpsys window -a` 或 `cmd window`：`WindowManagerShellCommand`（`WMS:1226 onShellCommand`）。

### F4. Android 15 WMS 有哪些容易踩的版本差异？

**细节 — 对照表**
| 旧资料常见说法 | AOSP 15 实际 | 锚点 |
|---|---|---|
| `mPolicy.prepareAddWindowLw` 校验 | 下移到 `DisplayPolicy.adjustWindowParamsLw` / `validateAddingWindowLw` | `WMS:1743/1749` |
| `ITYPE_STATUS_BARS` 等常量 | 已彻底移除，改 `WindowInsets.Type.*` + `InsetsSource.createId()` | `InsetsState.java` / `InsetsSource.java:71` |
| 首次 relayout 才建 InputChannel | `addWindow` 阶段即建 | `WMS:1757` / `WindowState.java:2627` |
| `mTransaction` 管布局 | 布局走 `getPendingTransaction()`；`mTransaction` 仅覆盖层/动画 | `DisplayContent.java:4041` / `WMS:1115` |
| WMS 自己创建 `mGlobalLock` | ATMS 创建，WMS 取同一实例 | `ATMS:401` / `WMS:1239` |
| AMS 与 WMS 共用 AMS 锁 | AMS 独立双锁体系，与 ATMS/WMS 锁不同 | `AMS.java:688/724` |
