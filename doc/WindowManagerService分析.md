# WindowManagerService 结构分析

> 源码：`frameworks_base_15/framework15/services/core/java/com/android/server/wm/`
> 主类：`WindowManagerService.java`（约 1 万行，wm 包共 237 个文件）
> 报告日期：2026-12-13 · 全部行号经源码核实

## 1. 类的定位与启动

WMS 是 Android 窗口系统的中枢，运行在 **system_server** 进程中，负责：窗口的添加/删除/布局、焦点管理、输入事件与窗口的关联、屏幕旋转、动画、Task/Activity 的容器组织、以及系统 UI（状态栏/导航栏/Ime）的窗口协调。

### 1.1 入口（静态工厂）

`WindowManagerService.java:1189`

```java
public static WindowManagerService main(Context context, InputManagerService im,
        boolean showBootMsgs, WindowManagerPolicy policy, ActivityTaskManagerService atm)
```

- 创建后通过 `WindowManagerGlobal.setWindowManagerServiceForSystemProcess(wms)` 挂到系统进程单例。
- 构造放在 **DisplayThread** 上执行（`runWithScissors`），保证与主线程串行（WindowManagerService.java:1210）。
- 策略初始化在 **UiThread** 上完成（`initPolicy()`，WindowManagerService.java:1217），把 `WindowManagerPolicyThread` 绑定到 UiThread——这是 WMS 一个重要的线程模型约定：**窗口策略回调都跑在 UiThread**。

### 1.2 线程模型

| 线程 | 职责 |
|---|---|
| DisplayThread | WMS 构造、窗口遍历、`performSurfacePlacement` 同步执行（runWithScissors 等待） |
| UiThread | WindowManagerPolicy 回调（initPolicy、systemReady） |
| 调用方线程（Binder） | Session.add/relayout/remove 等 IPC 请求入口 |
| `mH`（WMS.H，继承 Handler） | 异步消息：超时、动画失败保护、Boot 检测、焦点重算等 |

**核心不变式**：所有窗口状态操作都在 `synchronized (mGlobalLock)` 内，全局锁由 `ActivityTaskManagerService.getGlobalLock()` 提供（WindowManagerService.java:1239）——WMS 与 ATMS 共用一把锁，避免窗口与 Activity 状态不一致。

## 2. 核心属性（字段）与成员架构

> 行号均取自本地 `frameworks_base_15/framework15/services/core/java/com/android/server/wm/WindowManagerService.java`（10255 行）。
> 这里的"属性"指 WMS 服务端对象的**核心成员变量**；应用侧 `WindowManager.LayoutParams` 的属性见第 11 节。

### 2.1 并发、锁与生命周期门闩

| 字段 | 行号 | 类型 | 作用与负责的功能 |
|---|---|---|---|
| `mGlobalLock` | 633 | `WindowManagerGlobalLock` | **全局唯一锁**。由 ATMS `:401` 创建，WMS 构造 `:1239` 经 `atm.getGlobalLock()` 取同一实例。所有窗口树状态变更（`addWindow`/`relayoutWindow`/`remove`/`performSurfacePlacement`）均在此锁内；`synchronized` 时优先级注入器自动 boost，防优先级反转 |
| `sThreadPriorityBooster` | 1109 | `WindowManagerThreadPriorityBooster` | 配合 `boostPriorityForLockedSection()` `:1117` / `resetPriorityAfterLockedSection()` `:1121` 使用，持锁期间抬升线程优先级 |
| `mDisplayReady` | 691 | `boolean` | display 就绪门闩，`displayReady()` `:5507` 置位；`addWindow` `:1545` 未就绪直接拒绝 |
| `mSystemReady` | 697 | `boolean` | 系统就绪门闩，`systemReady()` `:5532` 置位，触发策略与快照控制器就绪 |
| `mDisplayEnabled` / `mSystemBooted` / `mDisplayFrozen` | 693 / 694 / 735 | `boolean` | 显示使能、开机完成、屏幕冻结状态（旋转动画期间冻结） |
| `mSafeMode` | 692 | `boolean` | 安全模式，透传给 `mPolicy.setSafeMode` `:5503` |
| `mH` | 773 | `H`（Handler） | DisplayThread 异步消息：动画失败保护、超时、Boot 检测、焦点重算 |
| `mAnimationHandler` | 780 | `Handler` | AnimationThread，处理直接影响动画的消息（动画 tick、layout、starting window），优先级高于 `mH` |
| `mScreenFrozenLock` | 762 | `PowerManager.WakeLock` | 屏幕冻结期间持锁，为息屏锁屏旋转动画争取时间 |
| `mLastANRState` | 703 | `String` | 最近一次 ANR 时的窗口树 dump，供 `dumpsys` 输出 |

### 2.2 窗口登记与索引（最核心的"属性"）

| 字段 | 行号 | 类型 | 作用与负责的功能 |
|---|---|---|---|
| `mRoot` | 707 | `RootWindowContainer` | **窗口层级树根**，挂载全部 `DisplayContent`；焦点、配置、遍历、Surface 放置均从这里下发 |
| `mSessions` | 624 | `ArraySet<Session>` | 全部活跃客户端会话，每个 app 进程一个 `IWindowSession.Stub` |
| `mWindowMap` | 627 | `HashMap<IBinder, WindowState>` | key = `IWindow.asBinder()`，全局窗口表；`addWindow` `:1569` 判重、`relayoutWindow` 查表 |
| `mInputToWindowMap` | 630 | `HashMap<IBinder, WindowState>` | key = `InputWindowHandle` token，输入窗口反查，由 `InputMonitor` 更新 |
| `mFocusedInputTarget` | 800 | `InputTarget` | 当前输入焦点目标；`updateFocusedWindowLocked` `:6421` 后由 `reportFocusChanged` 刷新并通知 ANR/无障碍 |
| `mResizingWindows` | 640 | `ArrayList<WindowState>` | 正在 resize 的窗口，事务关闭后再通知客户端，避免尺寸与 surface 时序错位 |
| `mFrameChangingWindows` | 646 | `ArrayList<WindowState>` | 帧变化中的窗口，处理后清理 `mFrameChanging` 状态 |
| `mDestroySurface` | 658 | `ArrayList<WindowState>` | 待销毁 Surface 的窗口，批量延后释放 |
| `mForceRemoves` | 664 | `ArrayList<WindowState>` | 内存不足时强制移除的窗口 |
| `mWaitingForDrawnCallbacks` | 670 | `ArrayMap<WindowContainer<?>, Message>` | 等待指定容器窗口全部绘制完成后的回调（如启动窗口/转场同步） |
| `mHidingNonSystemOverlayWindows` | 673 | `ArrayList<WindowState>` | 触发非系统浮层隐藏的窗口列表 |
| `mOrientationMapping` | 680 | `SparseIntArray` | 方向映射表（`config_reverseDefaultRotation` 等场景） |
| `mKeyInterceptionInfoForToken` | 502 | `Map<IBinder, KeyInterceptionInfo>` | 按键拦截决策信息（按 token 索引） |
| `mDisplayImePolicyCache` | 652 | `volatile Map<Integer, Integer>` | displayId → `DisplayImePolicy` 缓存，可无锁读 |

### 2.3 策略与外部服务依赖

| 字段 | 行号 | 类型 | 作用与负责的功能 |
|---|---|---|---|
| `mPolicy` | 601 | `WindowManagerPolicy`（`PhoneWindowManager`） | **系统 UI 策略中枢**：`checkAddPermission` `:1532`、窗口层级/SystemUI 调整、Keyguard、全局动作、折叠屏；构造 `:1301` 注入、`init` `:1222`，回调运行在 **UiThread** |
| `mFlags` | 603 | `WindowManagerFlags` | 只读系统能力开关（低电动画、高刷转场、boot 消息等） |
| `mConstants` | 478 | `WindowManagerConstants` | Settings 动态常量（动画缩放、超时阈值等，由 `SettingsObserver` 更新） |
| `mAtmService` | 1056 | `ActivityTaskManagerService` | 共享全局锁来源、Task/Activity 协同 |
| `mActivityManager` / `mAmInternal` | 605 / 606 | `IActivityManager` / `ActivityManagerInternal` | 进程与 AMS 双向交互 |
| `mPmInternal` / `mUmInternal` / `mAppOps` | 610 / 607 / 609 | 系统服务内部接口 | 包信息、多用户、AppOps 权限校验 |
| `mInputManager` | 1053 | `InputManagerService` | 输入窗口/焦点同步的落点 |
| `mInputManagerCallback` | 5421 | `InputManagerCallback` | WMS 侧 IMS 回调实现 |
| `mDisplayManager` / `mDisplayManagerInternal` | 1055 / 1054 | `DisplayManager` / `DisplayManagerInternal` | display 增删与显示模式 |
| `mDisplayWindowSettings` | 616 | `DisplayWindowSettings` | 持久化显示配置（旋转、尺寸、模式覆盖） |
| `mDisplayAreaPolicyProvider` | 483 | `DisplayAreaPolicy.Provider` | 构造 DisplayArea 层级策略（分屏/系统 UI 区域） |
| `mAccessibilityController` | 682 | `AccessibilityController` | 无障碍焦点、放大镜、无障碍窗口通知 |
| `mAnrController` | 789 | `AnrController` | 焦点变化时通知 ANR 控制器 `:5644`，提供窗口状态给 ANR dump |

### 2.4 布局、Surface 与动画引擎

| 字段 | 行号 | 类型 | 作用与负责的功能 |
|---|---|---|---|
| `mWindowPlacerLocked` | 527 | `WindowSurfacePlacer` | **布局遍历执行器**：`performSurfacePlacement` `:114`，有 6 轮重入上限防布局震荡 |
| `mTransaction` | 1115 | `SurfaceControl.Transaction` | 批量 Surface 操作事务，最终提交给 SurfaceFlinger 合成 |
| `mTransactionFactory` / `mSurfaceControlFactory` | 1113 / 1112 | `Supplier` / `Function` | 可注入工厂，便于测试替换 |
| `mSyncEngine` | 709 | `BLASTSyncEngine` | BLAST 事务同步（Activity 切换、窗口可见性原子提交） |
| `mSurfaceSyncGroupController` | 805 | `SurfaceSyncGroupController` | 跨进程 Surface 同步组 |
| `mAnimator` | 1078 | `WindowAnimator` | 窗口动画统一调度入口 |
| `mSurfaceAnimationRunner` | 1079 | `SurfaceAnimationRunner` | 基于 `SurfaceControl.Transaction` 运行动画（`:1417` 创建） |
| `mAnimationTransferMap` | 1085 | `ArrayMap<AnimationAdapter, SurfaceAnimator>` | 动画转移追踪（转场/窗口动画接力） |
| `mStartingSurfaceController` | 505 | `StartingSurfaceController` | 启动窗口（splash screen）创建 |
| `mTaskSnapshotController` / `mSnapshotController` | 764 / 765 | 快照控制器 | 任务快照保存/恢复与最近任务 |
| `mTaskPositioningController` / `mDragDropController` | 1065 / 1066 | 控制器 | 自由窗口拖拽调位、跨屏拖拽 |
| `mRotationWatcherController` | 724 | `RotationWatcherController` | 屏幕旋转监听分发 |
| `mEmbeddedWindowController` | 788 | `EmbeddedWindowController` | 嵌入式窗口（如 fold/多屏）管理 |
| `mBlurController` / `mLetterboxConfiguration` / `mHighRefreshRateDenylist` | 767 / 1049 / 1103 | 控制器与配置 | 模糊效果、宽高比黑边、高刷黑名单 |
| `mDisplayNotificationController` / `mTaskSystemBarsListenerController` | 732 / 733 | 监听器 | display 变更与 Task 系统栏监听回调 |
| `mWindowTracing` / `mTransitionTracer` | 480 / 481 | Tracer | `dumpsys window --trace` / 转场 tracing |

## 3. 窗口层级树（WindowContainer 体系）

WMS 不直接持有窗口列表，而是通过一棵容器树管理。继承链均在 wm 包内：

```
RootWindowContainer (RootWindowContainer.java:170)
└── DisplayContent (DisplayContent.java:285)
    └── RootDisplayArea / TaskDisplayArea (TaskDisplayArea.java:74)
        └── Task (Task.java:218) / TaskFragment
            └── ActivityRecord (ActivityRecord.java:425) — WindowToken 子类
                └── WindowState (WindowState.java:274)
                    └── WindowContainer (WindowContainer.java:139)
```

- `WindowContainer<E>`：通用树节点，持有父引用、child 列表、Configuration、`SurfaceControl`。
- `WindowToken`：窗口令牌，标识一组窗口（WindowToken.java:62）。
- `WindowState`：单窗口状态，包含 LayoutParams、帧区、可见性、Surface 等（WindowState.java:274）。
- `DisplayContent`：一屏的容器，内含 `InputMonitor`、`DisplayRotation`、`DisplayPolicy`。

## 4. 核心 IPC 链路（Session → WMS）

客户端通过 `IWindowSession` 与 WMS 通信，`Session.java:105` 的 `Session extends IWindowSession.Stub`。

| 客户端调用 | Session 方法 | WMS 方法 | 行号 |
|---|---|---|---|
| `addToDisplay` | Session.addToDisplay (241) | WMS.addWindow (1523) | 布局：token/参数校验、创建 WindowState |
| `relayout` | Session.relayout (283) | WMS.relayoutWindow (2272) → relayoutWindowInner (2313) | 重新布局、同步 surface |
| `remove` | Session.remove (273) | WMS.removeClientToken (2056) | 移除窗口客户端 |
| `finishDrawing` | Session.finishDrawing | WMS.finishDrawing | 首帧绘制完成上报 |
| `setInsetsWindow` | Session.setInsetsWindow | WMS.setInsetsWindow (2174) | Ime/系统 UI insets 上报 |

### 4.1 relayoutWindow 关键步骤（核心路径）

`relayoutWindowInner`（WindowManagerService.java:2313）约 300 行，典型流程：

1. 校验 Session/WindowState 存在，检查调用权限。
2. 应用新 LayoutParams、请求宽高、viewVisibility。
3. 若窗口首次可见 → 申请 Surface（`getSurface`，Trace tag：relayoutWindow: getSurface，行 2587）。
4. 更新焦点与输入窗口（`updateFocusedWindowLocked`，行 2607）。
5. 触发布局（`mWindowPlacerLocked.performSurfacePlacement()`，行 2123/2207 等）。
6. 处理方向变化导致的 configuration 更新（行 2635）。

### 4.2 布局执行器 WindowSurfacePlacer

`WindowSurfacePlacer.java:36`，WMS 持有唯一实例 `mWindowPlacerLocked`。

```java
class WindowSurfacePlacer {
    final void performSurfacePlacement()   // 行 114：遍历窗口、assign layers、apply surface
    void requestTraversal()                // 行 217：请求下一帧布局
}
```

- 每次窗口增删改后都会触发 `performSurfacePlacement`，这是"窗口树 → SurfaceFlinger 命令"的落地点。
- Surface 操作通过 `SurfaceControl.Transaction` 批量提交（WMS 持 `mTransaction`，行 1299），由 SurfaceFlinger 合成。

### 4.3 焦点管理

`updateFocusedWindowLocked`（WindowManagerService.java:6421）→ 委托 `mRoot.updateFocusedWindowLocked` 遍历整棵树找焦点窗口。焦点变化后：

- 更新 `mFocusedInputTarget`（行 5635，reportFocusChanged）
- 通知 ANR 控制器与无障碍（`mAnrController.onFocusChanged`，行 5644）
- 分发 `notifyFocusChanged` 给客户端

## 5. 系统就绪与显示管理

### 5.1 systemReady（系统就绪）

`WindowManagerService.java:5532`

```java
public void systemReady() {
    mSystemReady = true;
    mPolicy.systemReady();
    mRoot.forAllDisplayPolicies(DisplayPolicy::systemReady);
    mSnapshotController.systemReady();
    UiThread.getHandler().post(mSettingsObserver::loadSettings);
    // VR 模式监听注册 ...
}
```

### 5.2 Display 增删

- 显示新增：`DisplayContent` 创建（`onDisplayAdded` 在 DisplayManager 回调中触发，DisplayContent.java:1231 `onDisplayChanged(this)`）
- 显示移除：`InputMonitor.onDisplayRemoved`、`DisplayRotation.onDisplayRemoved`、无障碍、Keyguard 等逐一下线（DisplayContent.java:3350-3357）
- 焦点屏：`mRoot.getTopFocusedDisplayContent()`（WindowManagerService.java:5446/5455）

## 6. 动画体系

| 类 | 职责 |
|---|---|
| `WindowAnimator` | 窗口动画调度（窗口动画统一在 WindowAnimator 中驱动） |
| `AppTransitionController` | App 启动/退出转场动画 |
| `SurfaceAnimationRunner` | 基于 SurfaceControl.Transaction 的动画运行器（WMS 行 1417 创建） |
| `AppTransition` | 转场动画状态机 |

动画超时有失败保护：`ANIMATION_FAILSAFE`（H.WINDOW 消息 60）、`WINDOW_FREEZE_TIMEOUT`（消息 11，2s，常量行 410）。

## 7. 关键常量与超时

| 常量 | 值 | 行号 |
|---|---|---|
| `MAX_ANIMATION_DURATION` | 10s | 407 |
| `WINDOW_FREEZE_TIMEOUT_DURATION` | 2000ms | 410 |
| `SYNC_INPUT_TRANSACTIONS_TIMEOUT_MS` | 5000ms | 419 |
| `BOOT_ANIMATION_POLL_INTERVAL` | 50ms | 423 |
| `LAYOUT_REPEAT_THRESHOLD` | 4 | 400 |

## 8. 与周边系统的关系

```
App (ViewRootImpl) ──IWindowSession──▶ Session
                                         │ addToDisplay / relayout / remove
                                         ▼
                            WindowManagerService (mGlobalLock)
                                         │
          ┌──────────────────┬──────────┼──────────────┬──────────────┐
          ▼                  ▼          ▼              ▼              ▼
   WindowSurfacePlacer   DisplayContent  WindowState   H (Handler)  SurfaceControl.Transaction
   performSurfacePlacement  └─InputMonitor  └─Surface          │          │
          │                                                      ▼          ▼
          ▼                                                  异步消息   SurfaceFlinger (native)
   SurfaceControl.Transaction ────────────────────────────────────────────▶ 合成
```

## 9. 研读建议（按主题）

| 主题 | 入口文件:行号 |
|---|---|
| 窗口如何 add | `WindowManagerService.java:1523` addWindow |
| relayout 全流程 | `WindowManagerService.java:2313` relayoutWindowInner |
| Surface 落地 | `WindowSurfacePlacer.java:114` performSurfacePlacement |
| 焦点如何切换 | `WindowManagerService.java:6421` updateFocusedWindowLocked |
| 客户端会话 | `Session.java:105`（IWindowSession.Stub 代理） |
| 屏幕旋转 | `DisplayRotation.java`（DisplayContent 持有） |
| Task/Activity 容器 | `Task.java:218`、`ActivityRecord.java:425` |
| 输入与窗口关联 | `DisplayContent.java` 内 `InputMonitor` |

## 10. WMS 负责的功能域（属性 → 职责映射）

| # | 功能域 | 关键属性 | 主要入口 / 协作对象 |
|---|---|---|---|
| 1 | **窗口生命周期与 IPC 边界**：接受 app 进程添加/重布局/移除窗口，校验权限与参数，维护 `IWindow` ↔ `WindowState` 映射 | `mSessions`、`mWindowMap`、`mPolicy`、`mGlobalLock` | `Session.addToDisplay` → `addWindow:1523`；`Session.relayout` → `relayoutWindow:2272/2301`；`removeClientToken:2056` |
| 2 | **窗口层级与 Z 序**：以容器树组织 Display → DisplayArea → Task → ActivityRecord → WindowState，计算 `mBaseLayer`/`mSubLayer` | `mRoot`、`mDisplayAreaPolicyProvider`、`mPolicy` | `RootWindowContainer`、`DisplayContent`、`Task`、`WindowState` |
| 3 | **布局与 Surface 提交**：按窗口属性计算 frame、Insets、可见性，生成 `SurfaceControl.Transaction` 提交给 SurfaceFlinger | `mWindowPlacerLocked`、`mTransaction`、`mSyncEngine`、`mResizingWindows`、`mDestroySurface` | `requestTraversal:6412` → `WindowSurfacePlacer.performSurfacePlacement:114` → `DisplayContent.prepareSurfaces:5575` → SF |
| 4 | **焦点与输入分发**：决定焦点窗口、更新 InputWindowHandle、联动 IMS 与 ANR/无障碍 | `mFocusedInputTarget`、`mInputToWindowMap`、`mInputManager`、`mAnrController`、`mAccessibilityController` | `updateFocusedWindowLocked:6421`、`DisplayContent.InputMonitor` |
| 5 | **动画、转场与同步**：窗口动画、App 转场、启动窗口、任务快照、BLAST 原子提交 | `mAnimator`、`mSurfaceAnimationRunner`、`mSyncEngine`、`mStartingSurfaceController`、`mTaskSnapshotController`、`mH` | `WindowAnimator`、`AppTransitionController`、`SurfaceAnimationRunner` |
| 6 | **显示、旋转与系统策略**：多屏增删、方向/配置切换、Keyguard/SystemUI 协调、Insets 契约、持久化显示设置 | `mDisplayManager`、`mPolicy`、`mDisplayWindowSettings`、`mRotationWatcherController`、`mScreenFrozenLock`、`mConstants` | `displayReady:5507`、`systemReady:5532`、`DisplayRotation`、`DisplayPolicy` |

**一句话概括**：WMS 是"窗口状态的唯一事实源 + 布局/Surface 生产者 + 输入焦点仲裁者"，与 ATMS 共用 `mGlobalLock` 保证 Activity 与窗口状态一致，向下通过 `SurfaceControl.Transaction` 对接 SurfaceFlinger，横向通过 `WindowManagerPolicy` 对接 SystemUI/Keyguard。

## 11. 易混淆：应用侧 `WindowManager.LayoutParams` 核心属性

若"属性"指 app 传给 `WindowManager.addView()` 的布局参数，定义位于 `frameworks_base_15/framework15/core/java/android/view/WindowManager.java` 的 `LayoutParams` 内部类，WMS 在 `addWindow:1523` 读取并受 `mPolicy` 校正：

| 属性 | 行号 | 作用 |
|---|---|---|
| `type` | 2107 | 窗口类型（应用/子窗口/系统窗口），决定 Z 序层级与 `checkAddPermission` `:1532` 权限校验 |
| `flags` | 3250 | `FLAG_NOT_FOCUSABLE` / `FLAG_NOT_TOUCHABLE` / `FLAG_KEEP_SCREEN_ON` / `FLAG_LAYOUT_NO_LIMITS` 等行为开关 |
| `privateFlags` | 3652 | 系统/私有标志（如 `PRIVATE_FLAG_NO_MOVE_ANIMATION`），部分由框架注入 |
| `softInputMode` | 3821 | 软键盘弹出与窗口调整策略（adjustResize / adjustPan），影响 Insets 计算 |
| `gravity` | 3839 | 窗口在 display 中的对齐方式 |
| `format` | 3900 | Surface 像素格式（OPAQUE / TRANSLUCENT），影响合成与内存 |
| `windowAnimations` | 3907 | 窗口动画资源样式 |
| `alpha` | 3913 | 窗口整体透明度 |
| `screenOrientation` | 4040 | 请求的方向，经 `DisplayRotation` 影响系统旋转 |
| `preferredDisplayModeId` | 4078 | 首选显示模式（分辨率/刷新率） |
| `layoutInDisplayCutoutMode` | 4204 | 刘海/挖孔区域布局策略 |

> 区分：`LayoutParams` 是 **客户端声明的窗口需求**；第 2 节的 `m*` 字段是 **WMS 服务端持有的全局状态与引擎**。前者经 `addWindow`/`relayoutWindow` 进入 `WindowState.mAttrs`，由 `mPolicy` 与 `DisplayPolicy` 校验调整后生效。
