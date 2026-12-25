# WMS 核心知识总结

> 源码坐标：`frameworks_base_15/framework15`（Android 15 / API 35），主类 `services/core/java/com/android/server/wm/WindowManagerService.java`（10255 行）。
> 定位：本文是**速查与复盘骨架**；字段级明细见 `WindowManagerService分析.md`，窗口控制机制与 36 级层表见 `research_report_wms_window_control.md`，与 ATMS 共享锁见 `research_report_atms_wms_core.md`，下游合成见 `research_report_display_pipeline_wms_sf_hwc.md`。

## 一、结论先行

WMS 是 Android 窗口系统的**唯一状态事实源**，同时承担三个角色：**窗口布局与 Surface 生产者**、**层级/Z 序仲裁者**、**输入焦点协调者**。其全部能力由四条机制咬合而成：

1. **一把锁**：`mGlobalLock`（`WMS:633`）与 ATMS 共用，保证 Task/Activity 与 Window 状态原子一致。
2. **一棵树**：`RootWindowContainer`（`WMS:707`）统领 `DisplayContent → DisplayArea → Task → ActivityRecord → WindowState`，`mChildren` 列表下标即 Z 序。
3. **一次计算**：`WindowLayout.computeFrames()` 无状态地由 `attrs + InsetsState + bounds` 算出窗口 frame。
4. **一批事务**：`prepareSurfaces()` 递归收集变更，`SurfaceControl.Transaction` 批量提交给 SurfaceFlinger。

## 二、架构概览

| 维度 | 事实 |
|---|---|
| 启动入口 | `WMS.main()` `:1189` / `:1204`；构造在 **DisplayThread** `runWithScissors`（`:1210`）；`initPolicy()` `:1217` 在 **UiThread** 调 `mPolicy.init()` `:1222` 并绑定 `WindowManagerPolicyThread` |
| 线程模型 | DisplayThread（构造、窗口遍历、`performSurfacePlacement`）；UiThread（策略回调）；Binder 线程（`Session` IPC）；`mH:773` 异步超时/保护；`mAnimationHandler:780` 动画关键消息 |
| 共享锁 | `WindowManagerGlobalLock` 由 `ActivityTaskManagerService.java:401` 创建，WMS `:1239` 取同一实例；`boostPriorityForLockedSection():1117` 防优先级反转 |
| 客户端边界 | 每进程一个 `Session extends IWindowSession.Stub`（`Session.java:105`）；`ViewRootImpl` 发 `addToDisplay / relayout / remove`，WMS 经 `IWindow` 回调 `resized / moved / dispatchGetNewSurface` |
| 上游就绪 | `displayReady():5507`（置 `mDisplayReady:5518`，拦 `addWindow:1545`）先于 `systemReady():5532`（置 `mSystemReady:697`） |
| 下游出口 | `SurfaceControl.Transaction` → SurfaceFlinger `commitTransactions` → HWC present |

## 三、分层拆解

### 3.1 四组核心属性（详见 `WindowManagerService分析.md` 第 2 节）
| 组 | 代表字段 | 职责 |
|---|---|---|
| 锁与门闩 | `mGlobalLock:633`、`sThreadPriorityBooster:1109`、`mDisplayReady:691`、`mSystemReady:697`、`mH:773` | 并发与生命周期门控 |
| 窗口索引 | `mRoot:707`、`mSessions:624`、`mWindowMap:627`、`mInputToWindowMap:630`、`mFocusedInputTarget:800` | 树权威 + Binder/InputToken 双索引 |
| 策略与依赖 | `mPolicy:601`、`mConstants:478`、`mAtmService:1056`、`mInputManager:1053`、`mDisplayManager:1055`、`mAnrController:789` | 系统 UI 决策与外部服务桥接 |
| 布局/动画引擎 | `mWindowPlacerLocked:527`、`mTransaction:1115`、`mSyncEngine:709`、`mAnimator:1078`、`mSurfaceAnimationRunner:1079` | 布局遍历、Surface 提交、动画与 BLAST 同步 |

### 3.2 层级与 Z 序
- 树：`RootWindowContainer → DisplayContent → RootDisplayArea/TaskDisplayArea → Task/TaskFragment → ActivityRecord(WindowToken 子类) → WindowState`，默认 DisplayArea 结构见 `DisplayAreaPolicyBuilder.java:120-142`。
- **Z 序真相**：`WindowContainer.mChildren` 按 Z 序排列，**队尾最上层**；`assignChildLayers()`（`WindowContainer.java:2727-2748`）分两趟发号，第二趟给 `needsZBoost()` 提层。
- 类型优先级：`WindowManagerPolicy.getWindowLayerFromTypeLw()`（`WindowManagerPolicy.java:519-625`）的 **36 级**映射；同 Token 内按 `mBaseLayer` 插入（`WindowToken.java:298-326`），子窗口按 `mSubLayer`（`WindowState.java:730-745`）。
- 动态分叉：`TYPE_SYSTEM_ALERT/OVERLAY/ERROR` 按有无 `INTERNAL_SYSTEM_WINDOW` 权限落不同层（如 `TYPE_SYSTEM_ERROR` 9 → 27）。

### 3.3 三条主链路
| 链路 | 入口 | 关键节点 |
|---|---|---|
| **添加窗口** | `addWindow:1523` | `mPolicy.checkAddPermission:1532` → `DisplayPolicy.adjustWindowParamsLw:1743` / `validateAddingWindowLw:1749` → 建 `WindowState:1739` → `mWindowMap.put:1822` → `openInputChannel:1757` → `token.addWindow` → `requestTraversal:6412` |
| **重布局（窗口真正出现）** | `relayoutWindow:2272/2301` | 应用新 `LayoutParams` → 首次可见时申请 Surface（`getSurface`）→ `updateFocusedWindowLocked:2607` → `performSurfacePlacement(true)` 穿透 `deferLayout` `:2558` |
| **移除窗口** | `removeClientToken:2056` | `mWindowMap.remove:2079` → `tryStartExitingAnimation:2753-2800`（WMCore 动画 / 自身动画 / Shell 转场 / 旧 AppTransition）→ `disposeInputChannel()`（`WindowState.java:2650`）→ 销毁 Surface |

> 关键反常识：**InputChannel 在 `addWindow` 阶段创建**（`WMS:1757` → `WindowState.openInputChannel:2627`），不是首次 relayout；`mInputToWindowMap` 同步建立（`:2635`）。

### 3.4 布局与 Surface 提交
`requestTraversal:6412` → `WindowSurfacePlacer.performSurfacePlacement:114` → `mService.mRoot.performSurfacePlacement():177` → `DisplayContent.prepareSurfaces:5575` → `getPendingTransaction().apply()` → SF。
`performSurfacePlacementLoop()` 有 **6 轮重入上限**（`WindowSurfacePlacer.java:182`），`mLayoutRepeatCount >= LAYOUT_REPEAT_THRESHOLD`（`:203`，WMS:400 值为 4）打 "Layouts looping"。

### 3.5 焦点、输入与 ANR
`updateFocusedWindowLocked:6421` 委托 `mRoot:6423` → `reportFocusChanged():5625` 用 `mInputToWindowMap` 经 `getInputTargetFromToken:5601` 反查 → 更新 `mFocusedInputTarget:800` → 无障碍 `:5638` / `mAnrController.onFocusChanged:5644` / `notifyFocusChanged():5646`。`InputMonitor.populateInputWindowHandle`（`InputMonitor.java:256`）写入的 `dispatchingTimeoutMillis` 即 InputDispatcher 的 ANR 超时来源；`WindowState.canReceiveKeysReason():2920` 是焦点排查第一入口。

## 四、Cheatsheet

| 需求 | 入口 |
|---|---|
| 加窗/重布局/删窗 | `WMS.java:1523` / `:2301` / `:2056` |
| 布局遍历 | `WindowSurfacePlacer.java:114` / `:182` |
| 焦点重算 | `WMS.java:6421` |
| 输入通道建立/销毁 | `WindowState.java:2627` / `:2650` |
| ANR 归因 | `AnrController.java:99/179/240` |
| 通道断开 | `InputManagerCallback.java:83`（`WINDOW DIED`） |
| 绘制完成等待 | `WMS.checkDrawnWindowsLocked:6360` |
| 窗口 resize 通知 | `RootWindowContainer.handleResizingWindows:997` |
| 关键常量 | `MAX_ANIMATION_DURATION:407`(10s)、`WINDOW_FREEZE_TIMEOUT:410`(2s)、`LAYOUT_REPEAT_THRESHOLD:400`(4) |

## 五、调试与验证

- `dumpsys window windows`：查 `WindowState`、`mBaseLayer/mSubLayer`、drawState；`Windows waiting to resize:`（`WMS:6973`）长期非空提示旋转/配置卡顿；`Clients waiting for these windows to be drawn:`（`:6990`）提示绘制等待。
- `dumpsys window --trace` / `WM_DEBUG_SCREEN_ON`、`WM_DEBUG_FOCUS_LIGHT` ProtoLog：追踪等待绘制与焦点变化。
- `dumpsys input`：与 `InputWindowHandle.token` 交叉比对，定位 `mInputToWindowMap` 偏差。
- Perfetto：`system_server` 的 `android.display` / `android.anim` track，观察 `performSurfacePlacement` 耗时与 "Layouts looping"；`dumpsys activity processes` 看 `waitingOnGlobalLock` ANR 埋点。

## 六、踩坑清单

1. **`mTransaction:1115` 不是布局事务**：常规层级/几何变更走 `DisplayContent.getPendingTransaction()`（`DisplayContent.java:4041-4043`），`mTransaction` 服务于 overlay、StrictModeFlash、旋转动画 dismiss。
2. **两张窗口表不可混用**：`mWindowMap` key 为 `IWindow.asBinder()`，`mInputToWindowMap` key 为 `InputChannel.getToken()`；无输入通道窗口只存在于前者。
3. **`mPolicy.prepareAddWindowLw` 在 AOSP15 已不存在**：策略校验下移到 `DisplayPolicy.adjustWindowParamsLw` / `validateAddingWindowLw`。
4. **`ITYPE_*` 已彻底移除**：Android 15 改用 `WindowInsets.Type.*` + `InsetsSource.createId()`。
5. **`mGlobalLockWithoutBoost` 不是第二把锁**：同一对象的 `Object` 类型视图，用于绕过 priority booster 重复包装。
6. **窗口 frame 无状态**：异常优先怀疑 `InsetsState` / bounds 输入，而非布局算法；窗口不显示先看 `shouldRelayout` 三条件与 `mActivityRecord.isClientVisible()`。
7. **窗口"移不掉"**：多半卡在 `tryStartExitingAnimation`（`:2753-2800`），四种动画路径全不满足才销毁 Surface。
