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

## 12. 核心属性追问与解答（源码取证）

### Q1：`mGlobalLock` 为什么不归 WMS 创建，而由 ATMS 创建？
**A**：`ActivityTaskManagerService.java:401` 建锁 `:401`，WMS 构造 `:1239` 通过 `atm.getGlobalLock()` 取同一实例。ATMS 负责 Activity/Task 生命周期，WMS 负责窗口布局，两者状态强耦合（如 Activity 暂停时窗口必须同步不可见），共用一把锁让跨服务调用变成**同锁同步重入**，从根上避免 Task 与 Window 中间态。注意 `mGlobalLockWithoutBoost`（ATMS:409）是同一对象的 `Object` 类型视图，用于绕开优先级注入器重复包装，并非第二把锁。

### Q2：`mWindowMap` 和 `mInputToWindowMap` 都是 `IBinder → WindowState`，为何两张？
**A**：**key 语义不同、写入时机不同**。
- `mWindowMap:627`：key = `IWindow.asBinder()`（app 侧 `ViewRootImpl` 的窗口 Binder），`addWindow:1822` put、`removeClientToken:2079` remove，是 Binder IPC 的窗口索引。
- `mInputToWindowMap:630`：key = `InputWindowHandle` 的 `mInputChannelToken`，由 `WindowState.openInputChannel()`（`WindowState.java:2635` put、`:2655` remove）写入，**与 InputChannel 同生命周期**。IMS 回调 `InputManagerCallback.java:83`、拖拽 `DragState.java:357` 等按 input token 反查时用它，无需绕道 `IWindow`。
结论：`addWindow` 阶段 `mWindowMap` 已有条目，但 `mInputToWindowMap` 尚未建立；InputChannel 创建后才补齐。

### Q3：`mPolicy` 为什么必须在 UiThread 初始化，而非 DisplayThread？
**A**：`initPolicy()` `:1217` 用 `UiThread.getHandler().runWithScissors()` 同步执行，并调用 `WindowManagerPolicyThread.set(Thread.currentThread(), Looper.myLooper())` `:1221`，随后 `mPolicy.init()` `:1222`。`PhoneWindowManager` 内部持有 Handler、Context 与 SystemUI/Keyguard 回调，这些 UI 策略基础设施绑定在 UiThread；`runWithScissors` 保证构造流程等待初始化完成，且后续策略回调都在 UiThread 上执行，与 DisplayThread 的布局遍历解耦。

### Q4：`mDisplayReady` 与 `mSystemReady` 谁先置位，各拦什么？
**A**：`displayReady()` `:5507` 先于 `systemReady()` `:5532`（前者由 DisplayManager 回调触发，后者由 SystemServer 就绪广播触发）。`displayReady()` 里做强制显示属性、wide-color/HDR/触控能力探测、`mAnimator.ready()`、各 display `reconfigureDisplayLocked`，最后置 `mDisplayReady = true` `:5518`；它拦的是 `addWindow:1545`（display 未就绪不允许加窗口）。`mSystemReady` 拦的是策略/快照的就绪初始化 `systemReady():5532` → `mPolicy.systemReady():5534`。

### Q5：`mTransaction` 就是窗口布局用的那个 Transaction 吗？
**A**：**不是**。常规窗口层级/几何变更累积在 `DisplayContent.getPendingTransaction()`（`DisplayContent.java:4041-4043` 注释明确：延迟到动画 pass 的 `prepareSurfaces()` 才 apply，以便与 surface 显隐同步 Z 序）。WMS 的 `mTransaction:1115` 主要服务 WMS 自身发起的系统级覆盖层与动画：模拟 display overlay `:4161`、StrictModeFlash `:4199`、旋转动画 dismiss `:6572`、`:6649` 等，并各自显式 `apply()`。二者的工厂同源（`mTransactionFactory:1113`），但**生命周期与提交节奏不同**；排查普通窗口画面问题应看 `getPendingTransaction()` 而非 `mTransaction`。

### Q6：`mResizingWindows` 为什么不在 resize 当下就通知客户端？
**A**：`WindowState.java:1491-1493` 在 `applySurfaceChangesTransaction` 阶段把窗口加入队列，注释说明要等关闭底层 surface 变更事务后再发通知，避免 app 拿到新尺寸时 Surface 尚未就位。真正的消费点是 `RootWindowContainer.handleResizingWindows()`（`:997-1008`）：若 `win.mAppFreezing` 或 `dc.mWaitingForConfig`（旋转/配置切换未完成）则**跳过并保留在队列**，否则 `win.reportResized()` 后移除。dumpsys 中对应 `Windows waiting to resize:`（WMS:6973），该队列长期非空通常是配置切换卡住的信号。

### Q7：`mWaitingForDrawnCallbacks` 怎么结束等待？
**A**：由 `checkDrawnWindowsLocked()` `:6361` 在布局遍历中驱动：遍历每个 `container.mWaitingForDrawn`，若窗口 `mRemoved || !mHasSurface || !isVisibleByPolicy()` 则直接中止等待（`:6374`）；否则检查 `win.hasDrawn()` `:6382`。当容器等待列表清空时，`mH.removeMessages(H.WAITING_FOR_DRAWN_TIMEOUT, container)` 取消超时保护并 `mWaitingForDrawnCallbacks.removeAt(i).sendToTarget()` `:6391` 派发原 Message。dumpsys 对应 `Clients waiting for these windows to be drawn:` `:6990`。

### Q8：`mRoot` 与 `mWindowMap` 谁是窗口的权威数据源？
**A**：职责不同，**`mRoot` 是层级与遍历的权威，`mWindowMap` 是 Binder 定位的索引**。`mWindowMap` 解决"给定 `IWindow` Binder 找 `WindowState`"（`relayoutWindow` `:6315`），`mRoot` 决定 Z 序、可见性、配置、焦点与 Surface 放置的遍历顺序（`updateFocusedWindowLocked:6423` 直接委托 `mRoot`）。因此布局结果以容器树为准，不能用 `mWindowMap` 的插入顺序推断 Z 序——Z 序是 `DisplayContent` 子列表的下标 + `mBaseLayer/mSubLayer`。

### Q9：`mH` 与 `mAnimationHandler` 为何拆成两个 Handler？
**A**：源码注释 `:775-779` 写明分工：`mAnimationHandler:780` 跑在 `AnimationThread`，处理**直接影响动画的消息**（动画 tick、layout、starting window 创建）；`mH:773` 跑在 WMS 所在的 DisplayThread，处理"重要但没那么关键"的异步消息（超时、动画失败保护、Boot 检测、`WAITING_FOR_DRAWN_TIMEOUT`）。拆开是为了让动画关键路径不被普通异步消息阻塞，同时避免在动画线程执行需要持 `mGlobalLock` 的重活。

### Q10：`mFocusedInputTarget` 与 `DisplayContent.mCurrentFocus` 是否重复？
**A**：不重复。**`mCurrentFocus` 是单屏维度的 `WindowState`**（供该屏布局/输入窗口更新使用，见 WMS:7164）；**`mFocusedInputTarget:800` 是全局维度的 `InputTarget`**（可以是 `WindowState` 或 `EmbeddedWindow` 等非 WindowState 目标，`getInputTargetFromWindowTokenLocked:5616` 会先查 `mWindowMap` 再查 `mEmbeddedWindowController`）。它在 `reportFocusChanged():5625` 由 `newTarget` 赋值 `:5635`，并驱动无障碍 `:5638`、ANR `:5644`、客户端焦点通知 `:5646`；`onPointerDownOutsideFocusLocked` `:9048` 用它判定点击是否落在焦点之外。

## 13. 专题：`mInputToWindowMap` 全链路

> 声明：`WindowManagerService.java:629-630` —— `final HashMap<IBinder, WindowState> mInputToWindowMap`，注释 "Mapping from an InputWindowHandle token to the server's Window object."
> 全部读写点均受 `synchronized (mGlobalLock)` 保护（唯一例外是外部按 token 读时仍需持锁）。

### 13.1 Key 的本质
key 不是 `IWindow`，而是 **`WindowState.mInputChannelToken`**（`WindowState.java:643`，注释明确：该 token 会赋给 `InputWindowHandle#token` 若窗口可接收输入；即便 handle token 被清，此字段仍保留直至 InputChannel 真正 dispose）。赋值链在 `WindowState.openInputChannel()` `:2627-2639`：

```java
mInputChannel = mWmService.mInputManager.createInputChannel(name);   // :2632
mInputChannelToken = mInputChannel.getToken();                        // :2633
mInputWindowHandle.setToken(mInputChannelToken);                      // :2634
mWmService.mInputToWindowMap.put(mInputChannelToken, this);           // :2635
mInputChannel.copyTo(outInputChannel);                                // :2636
```

即：**IMS 创建的 InputChannel 的 token**，同一 token 同时写入 `InputWindowHandle.token` 下发给 IMS，因此 IMS 回调带回来的 token 可以直接 O(1) 反查 `WindowState`。

### 13.2 建立与销毁时机
| 阶段 | 位置 | 行为 |
|---|---|---|
| 建窗 | `WMS.addWindow:1754-1758` | `outInputChannel != null` 且未设 `INPUT_FEATURE_NO_INPUT_CHANNEL` → 当场 `win.openInputChannel(outInputChannel)`。**不是首次 relayout**，而是 addWindow 阶段 |
| 建 embedded window | `WMS.addEmbeddedWindow:9215/9220` | 先用 `hostInputTransferToken.getToken()` 查宿主 `WindowState`，再 `win.openInputChannel()` |
| 销毁 | `WindowState.disposeInputChannel():2650-2657` | `mInputManager.removeInputChannel(token)` → `mKeyInterceptionInfoForToken.remove(token)` → `mInputToWindowMap.remove(token)` → `mInputChannelToken = null`；调用点 `WindowState.java:2380`（removeWindow）、`:2426`（销毁路径） |

### 13.3 全部消费点（wm 包内 12 处，按功能分类）
| 功能 | 位置 | 说明 |
|---|---|---|
| **token → InputTarget 统一入口** | `WMS.getInputTargetFromToken:5601` | 先查 `mInputToWindowMap`，未命中再查 `mEmbeddedWindowController.get()` `:5607`，故可返回 `WindowState` 或 `EmbeddedWindow` |
| 焦点切换 | `WMS.reportFocusChanged:5629-5635` | 用 `oldToken/newToken` 反查，赋值 `mFocusedInputTarget` 并通知无障碍/ANR/客户端 |
| 点击焦点外 | `WMS:5941` | `onPointerDownOutsideFocusLocked(getInputTargetFromToken(touchedToken))` |
| ANR 归因 | `AnrController.java:99 / 179 / 240` | 通过 `getInputTargetFromToken` 将 IMS 的 `focusToken`/`inputToken` 归责到具体 `InputTarget` |
| 输入通道断开 | `InputManagerCallback.notifyInputChannelBroken:83-88` | IMS 报通道 broken → `windowState.removeIfPossible()`，打日志 `WINDOW DIED` |
| 按键拦截 | `WMS:8481` | `mKeyInterceptionInfoForToken.get(inputToken)`，与 `mInputToWindowMap` 共享同一 token 生命周期 |
| 拖拽落点 | `DragState.reportDropWindowLockInner:357` | 按 token 找被拖到的 `WindowState` |
| **Embedded ↔ Host 手势转移方向判定** | `WMS.transferTouchGesture:9244-9252` | 若 `transferToToken` 在 `mInputToWindowMap` 中 → embedded→host (`transferToHost`)；否则 host→embedded (`transferToEmbedded`)。**用这张表当"是否为主窗口"的判据** |
| Embedded 宿主查找 | `WMS.addEmbeddedWindow:9215` | `hostInputTransferToken.getToken()` 查宿主 `WindowState` |

### 13.4 与 `mWindowMap` 的对照（排障要点）
| 维度 | `mWindowMap:627` | `mInputToWindowMap:630` |
|---|---|---|
| Key | `IWindow.asBinder()`（app 窗口 Binder） | `InputChannel.getToken()`（IMS 输入通道 token） |
| 写入 | `addWindow:1822` | `WindowState.openInputChannel:2635` |
| 移除 | `removeClientToken:2079` | `WindowState.disposeInputChannel:2655` |
| 存在条件 | 窗口已加入 WMS | 仅在 `outInputChannel != null` 且未设 `INPUT_FEATURE_NO_INPUT_CHANNEL` 时存在 |
| 典型用途 | `relayoutWindow:6315` 按 Binder 定位窗口 | IMS 回调、焦点、ANR、拖拽、touch gesture 转移 |

**排障信号**：`notifyInputChannelBroken` 打 `WINDOW DIED` 说明 IMS 侧通道先断，WMS 据此移除窗口；若两张表生命周期出现偏差（例如 `INPUT_FEATURE_NO_INPUT_CHANNEL` 窗口仍期待输入），先查 `addWindow:1754` 的 `openInputChannels` 判定。注意 `dumpsys window` 并不直接 dump `mInputToWindowMap`，需看 `Windows waiting to resize:`（`:6973`）与 `dumpsys input` 的 `InputWindowHandle` token 交叉比对。

## 14. 专题：`mFocusedInputTarget` 全链路

> 声明：`WindowManagerService.java:800` —— `private InputTarget mFocusedInputTarget;`
> **全部读写仅 3 处**：定义 `:800`、唯一赋值 `:5635`、唯一读取 `:9048-9049`。属于高度收敛的 IMS 侧焦点镜像。

### 14.1 `InputTarget` 契约与两个实现
`InputTarget.java:30`（wm 包内接口）抽象"可接收输入的对象"，实现者仅两个：
| 实现 | 位置 | `receiveFocusFromTapOutside()` | `handleTapOutsideFocusOutsideSelf()` |
|---|---|---|---|
| `WindowState` | `WindowState.java:274-275`（implements 列表含 `InputTarget`）、`:6050` | `canReceiveKeys(true)` `:6051` | **空实现** `:6055-6058`（注释：抬起另一窗口自然会使其失焦） |
| `EmbeddedWindowController.EmbeddedWindow` | `EmbeddedWindowController.java:203`、`:343` | `mIsFocusable` `:344` | `handleTap(false)` → `grantEmbeddedWindowFocus(..., false)` `:367/352` |

`InputTarget` 还提供 `getWindowState()`、`getDisplayId()`、`getWindowToken()`、`getPid/getUid()`、`shouldControlIme()`、`getImeControlTarget()`、`getActivityRecord()` 等统一视图，使 WMS 焦点/ANR/无障碍逻辑无需区分普通窗口与嵌入式窗口。

### 14.2 唯一赋值链：IMS → mH → reportFocusChanged
```
InputManagerCallback.notifyFocusChanged(oldToken, newToken)   :243
  → mService.mH.sendMessage(PooledLambda.obtainMessage(
        mService::reportFocusChanged, oldToken, newToken))     :244-245   (异步切到 DisplayThread)
  → WMS.reportFocusChanged()                                   :5625      (synchronized mGlobalLock)
      → getInputTargetFromToken(old/newToken)                  :5629-5630 → :5601
          → mInputToWindowMap.get(token) 未命中 → mEmbeddedWindowController.get(token) :5607
      → mFocusedInputTarget = newTarget                        :5635      【唯一写点】
      → mAccessibilityController.onFocusChanged(last, new)     :5638
      → mAnrController.onFocusChanged(newFocusedWindow)        :5644      (仅 mInputChannelToken == newToken)
      → newFocusedWindow.reportFocusChangedSerialized(true)    :5645      (IWindowFocusObserver.focusGained)
      → notifyFocusChanged()                                   :5646 → :5363 (WindowChangeListener.focusChanged)
      → lastFocusedWindow.reportFocusChangedSerialized(false)  :5651
```
若 `newTarget == null && lastTarget == null`，打 `Unknown focus tokens, dropping reportFocusChanged` `:5632` 直接返回，不更新字段。

### 14.3 唯一读取链：服务端点击焦点外检测
两条入口最终都汇入 `onPointerDownOutsideFocusLocked(InputTarget t)` `:9022`：
1. `InputManagerCallback.onPointerDownOutsideFocus(touchedToken)` `:239` → `mH.obtainMessage(ON_POINTER_DOWN_OUTSIDE_FOCUS, touchedToken)` → `WMS:5941` `onPointerDownOutsideFocusLocked(getInputTargetFromToken(touchedToken))`。
2. `WMSInternal.requestWindowFocus(windowToken)` `:7964` → `getInputTargetFromWindowTokenLocked()` `:5616` → `onPointerDownOutsideFocusLocked()` `:7967`。

方法体 `:9022-9056`：
- 早退：`t == null || !t.receiveFocusFromTapOutside()` `:9023`（嵌入式窗口不可聚焦时，不把 display 提到顶部）；活跃 Recents 动画命中目标 `:9030`；transient hide 的 Task `:9039`。
- **字段读取** `:9048-9049`：`if (mFocusedInputTarget != t && mFocusedInputTarget != null) mFocusedInputTarget.handleTapOutsideFocusOutsideSelf();` —— 对 `WindowState` 是 no-op，对 `EmbeddedWindow` 才是真正撤销嵌入式窗口焦点（`grantEmbeddedWindowFocus(false)`）。
- 随后 `mAtmService.mTaskSupervisor.mUserLeaving = true` → `t.handleTapOutsideFocusInsideSelf()` → 复位 `:9052-9054`；`WindowState` 实现为 `moveDisplayToTopInternal()` + `handleTaskFocusChange()` `:6061-6064`（触发 `Activity#onUserLeaveHint`），`EmbeddedWindow` 实现为 `handleTap(true)` `:372` 并连带让宿主 `mHostWindowState.handleTapOutsideFocusInsideSelf()` `:358`。

### 14.4 与 `DisplayContent.mCurrentFocus` 的区别（最易混淆）
| 维度 | `DisplayContent.mCurrentFocus` | `WMS.mFocusedInputTarget` |
|---|---|---|
| 声明 | `DisplayContent.java:599`（`WindowState`） | `WMS.java:800`（`InputTarget`） |
| 维度 | 每屏（per-Display） | 全局 |
| 驱动源 | WMS 侧 `DisplayContent.updateFocusedWindow():3894-3919` 计算 | IMS 侧 `notifyFocusChanged():243` 异步回调 |
| 用途 | InputMonitor `setInputFocusLw`（`WMS:1909`）、IME layering target、`dumpsys` 的 `FOCUSED_WINDOW`（`:6899`） | 仅 tap-outside-focus 时判定旧焦点 `:9048` |
| 可否是 EmbeddedWindow | 否 | 是 |

二者**不保证时刻一致**：EmbeddedWindow 拥有输入焦点时 `mFocusedInputTarget` 可以是 `EmbeddedWindow` 而 `mCurrentFocus` 仍是宿主窗口；IMS 焦点回调经 `mH` 异步投递，也可能滞后于 WMS 的布局焦点重算。因此 `dumpsys window` 的 `mCurrentFocus` 不能直接等同于 IMS 认定的输入焦点；焦点异常需结合 `WM_DEBUG_FOCUS_LIGHT` ProtoLog（`:5639`、`:9046`）与 `WindowState.canReceiveKeysReason():2920` 交叉验证。
