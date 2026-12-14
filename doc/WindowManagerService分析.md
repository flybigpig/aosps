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

## 2. 核心字段与成员架构

| 字段 | 行号 | 说明 |
|---|---|---|
| `mRoot` | — | `RootWindowContainer`，窗口层级树根（内含所有 DisplayContent） |
| `mPolicy` | 601 | `WindowManagerPolicy` 实现（PhoneWindowManager），系统 UI 决策 |
| `mSessions` | 624 | 已注册的 `Session` 集合（每个 app 进程一个 Binder 会话） |
| `mTaskSnapshotController` | 764 | 任务快照管理 |
| `mFocusedInputTarget` | 800 | 当前输入焦点目标 |
| `mWindowPlacerLocked` | 527 | `WindowSurfacePlacer`，实际执行 `performSurfacePlacement` |
| `mTransactionFactory` | 1113 | SurfaceControl.Transaction 工厂（可注入，测试用） |
| `mDisplayManager` | — | DisplayManagerService 引用，负责 display 增减 |
| `mAtmService` | — | ActivityTaskManagerService，全局锁与 Task/Activity 协调 |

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
