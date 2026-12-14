# ATMS 与 WMS 核心源码分析：共享锁、启动链与跨层调用

> 分析日期：2026-12-14
> 版本坐标：`frameworks_base_15/framework15`（`Build.java:1238 VANILLA_ICE_CREAM = 35`，Android 15 / API 35）。
> 分析对象：`services/core/java/com/android/server/wm/` 下的 ATMS、ActivityStarter、WMS、RootWindowContainer、WindowSurfacePlacer 等 12 个核心文件（合计 62013 行）。
> 取证方式：本机源码逐行核对，所有行号锚点均来自真实文件，路径不带 `frameworks/base/` 单仓前缀。

---

## 一、结论先行

**ATMS 与 WMS 是两个 Binder 服务，但共享同一把全局锁、同一个包、同一棵容器树。** 这是理解整个 Android 窗口系统的第一原则。

1. **同锁**：ATMS 在 `ActivityTaskManagerService.java:401` 创建 `mGlobalLock`，WMS 构造函数在 `WindowManagerService.java:1239` 通过 `atm.getGlobalLock()` 取同一实例。跨服务调用是同锁同步重入，不是两个独立临界区。
2. **同包**：两者都在 `com.android.server.wm`，共用 `RootWindowContainer` 作为数据桥梁——ATMS 的 Task 树与 WMS 的 DisplayContent/WindowState 树挂在同一棵容器树上。
3. **职责边界**：ATMS 管 Activity/Task 的逻辑生命周期与启动模式；WMS 管窗口挂载、布局周期、Surface 与输入。交界点是 `resumeFocusedTasksTopActivities()` 与 `requestTraversal()`。

一句话定位：**Activity 启动不是"ATMS 做完通知 WMS"，而是在同一把锁内、同一棵树上，从 Task 决策一路走到窗口布局的连续过程。**

---

## 二、总览：架构与调用链全景

### 2.1 服务初始化关系

```mermaid
sequenceDiagram
    participant SS as system_server
    participant ATMS as ActivityTaskManagerService
    participant WMS as WindowManagerService
    participant RWC as RootWindowContainer

    SS->>ATMS: Lifecycle :1200 new ActivityTaskManagerService
    ATMS->>ATMS: :401 new WindowManagerGlobalLock()
    SS->>WMS: main() :1189/1204
    WMS->>ATMS: :1239 mGlobalLock = atm.getGlobalLock()
    Note over ATMS,WMS: 同一把锁实例，跨服务调用同步重入
    SS->>ATMS: setWindowManager(wm) :1057
    ATMS->>RWC: :1069 setWindowManager(wm)
    ATMS->>RWC: :1068 TaskSupervisor.setWindowManager(wm)
```

### 2.2 从 startActivity 到窗口布局的完整链路

```mermaid
flowchart TD
    A["ATMS.startActivity :1230"] --> B["startActivityAsUser :1271"]
    B --> C["obtainStarter → ActivityStarter.execute :716"]
    C --> D["startActivityUnchecked :1510"]
    D --> E["computeLaunchingTaskFlags :2642"]
    E --> F["resolveReusableTask :2737"]
    F --> G{"命中可复用 Task?"}
    G -->|是| H["复用 intentActivity.getTask()"]
    G -->|否| I["computeTargetTask :1973"]
    I --> J["setNewTask :2927 / addOrReparent :1831"]
    H --> K["resumeFocusedTasksTopActivities :2470"]
    J --> K
    K --> L["Task.resumeTopActivityUncheckedLocked :5142"]
    L --> M["resumeTopActivityInnerLocked :5211"]
    M --> N["startSpecificActivity :1088"]
    N --> O["realStartActivityLocked :790 → app onCreate"]

    O --> P["客户端 ViewRootImpl.addWindow"]
    P --> Q["WMS.addWindow :1523"]
    Q --> R["new WindowState :1739 → token.addWindow :1834"]
    R --> S["requestTraversal :6412"]
    S --> T["performSurfacePlacement :114/118"]
    T --> U["RootWindowContainer.performSurfacePlacement :748"]
    U --> V["DisplayContent.prepareSurfaces :5575"]
    V --> W["SurfaceFlinger（见显示链路报告）"]
```

### 2.3 文件与规模清单

| 文件 | 行数 | 归属 | 核心职责 |
|---|---:|---|---|
| `ActivityTaskManagerService.java` | 7436 | ATMS | 服务门面、全局锁、Activity 启动入口 |
| `ActivityStarter.java` | 3391 | ATMS | 启动流程编排、Task 决策、启动模式 |
| `ActivityTaskSupervisor.java` | 2979 | ATMS | resume 调度、进程启动、生命周期 |
| `ActivityRecord.java` | 11304 | ATMS | Activity 状态与数据结构 |
| `Task.java` | 6966 | 共用 | Task 容器、resumeTopActivity |
| `TaskDisplayArea.java` | 1939 | 共用 | Task 显示区域 |
| `RootWindowContainer.java` | 3857 | 共用 | 容器树根、ATMS/WMS 数据桥梁 |
| `WindowManagerService.java` | 10255 | WMS | 窗口管理门面、addWindow、relayout |
| `WindowSurfacePlacer.java` | 236 | WMS | 布局周期调度 |
| `DisplayContent.java` | 7203 | WMS | 显示内容、Surface 准备 |
| `WindowState.java` | 6126 | WMS | 窗口状态对象 |
| `WindowAnimator.java` | 321 | WMS | 动画与事务合入 |

---

## 三、分层拆解

### 3.1 共享锁机制：一把锁，两种类型名

`ActivityTaskManagerService.java:401`：

```java
/* Global service lock used by the package the owns this service. */
final WindowManagerGlobalLock mGlobalLock = new WindowManagerGlobalLock();
```

`:409` 紧接着声明了同一对象的另一种类型视图：

```java
/**
 * It is the same instance as {@link #mGlobalLock}, just declared as a type that the
 * locked-region-code-injection doesn't recognize it. It is used to skip wrapping priority
 * booster for places that are already in the scope of another booster (e.g. computing oom-adj).
 */
final Object mGlobalLockWithoutBoost = mGlobalLock;
```

WMS 侧（`WindowManagerService.java:633` 声明、`:1239` 赋值）：

```java
final WindowManagerGlobalLock mGlobalLock;
...
mGlobalLock = atm.getGlobalLock();   // :1239，取的是 ATMS 创建的同一个对象
```

**设计意图**：`WindowManagerGlobalLock` 类型会被优先级注入器识别，在 `synchronized` 块内自动套上 `WindowManagerThreadPriorityBooster`（提升调用线程优先级以避免优先级反转）。而 `mGlobalLockWithoutBoost` 用 `Object` 类型声明，让注入器"认不出"它，从而在已经处于 booster 作用域内的代码路径（如 oom-adj 计算）中避免重复包装。这是同一把锁的两种编译期视图，不是两把锁。

双向绑定发生在 `ActivityTaskManagerService.setWindowManager()`（`:1057`），它向下传递 WMS 引用：`TransitionController`（`:1061`）、`LifecycleManager`（`:1062`）、`LockTaskController`（`:1067`）、`TaskSupervisor`（`:1068`）、`RootWindowContainer`（`:1069`）、`BackNavigationController`（`:1070`）。

### 3.2 ATMS 启动入口

`ActivityTaskManagerService.java:1230` 的 `startActivity()` 转发到 `:1255` 的 public `startActivityAsUser()`，再到 `:1271` 的 private 实现。核心在 `:1299` 起：

```java
return getActivityStartController().obtainStarter(intent, "startActivityAsUser")
        .setCaller(caller)
        .setCallingPackage(callingPackage)
        ...
```

`ActivityStarter.execute()`（`:716`）先做 Intent FD 检查与 metric 记录，关键段：

```java
final LaunchingState launchingState;
synchronized (mService.mGlobalLock) {                    // :729
    final ActivityRecord caller = ActivityRecord.forTokenLocked(mRequest.resultTo);
    final int callingUid = ...;
    launchingState = mSupervisor.getActivityMetricsLogger()
            .notifyActivityLaunching(mRequest.intent, caller, callingUid);
}
```

随后 `startActivityUnchecked()`（`:1510`）进入 `startActivityInner()`，在 `:1708` 调用 `setInitialState()`（定义于 `:2453`），`:1711` 调用 `computeLaunchingTaskFlags()`（定义于 `:2642`）——**launchMode 在这里被翻译成 FLAG**，而非在 `startActivityUnchecked` 里直接判定。

### 3.3 resolveReusableTask 完整判定树（深挖一）

`ActivityStarter.java:2737-2801`，这是启动模式落地的核心。判定顺序严格如下：

```mermaid
flowchart TD
    S["resolveReusableTask :2737"] --> T{"mOptions 指定 LaunchTaskId?"}
    T -->|是| T1["anyTaskForId :2741<br/>是 leaf task → 直接返回"]
    T -->|否/无效| U["计算 putIntoExistingTask :2749"]
    U --> U1["(NEW_TASK && !MULTIPLE_TASK)<br/>|| singleInstance/singleTask"]
    U1 --> U2["&= inTask==null && resultTo==null :2755"]
    U2 --> V{"putIntoExistingTask?"}
    V -->|否| Z["返回 null → 走 computeTargetTask"]
    V -->|是| W{"mLaunchMode?"}
    W -->|singleInstance| W1["findActivity compareIntentFilters=false :2764"]
    W -->|LAUNCH_ADJACENT| W2["findActivity compareIntentFilters=!(singleTask) :2776"]
    W -->|其他| W3["findTask(mStartActivity, preferredDA, includeBubble) :2780"]
    W1 --> X{"home activity 冗余?"}
    X -->|是| X1["destroyIfPossible :2770<br/>intentActivity=null"]
    X -->|否| Y
    W2 --> Y
    W3 --> Y
    Y{"singleInstancePerTask<br/>且不是 task root?"} -->|是| Y1["intentActivity=null :2791"]
    Y -->|否| Y2{"home activity<br/>跨 DisplayArea?"}
    Y2 -->|是| Y3["intentActivity=null :2798"]
    Y2 -->|否| R["return intentActivity.getTask() :2801"]
    X1 --> Z
    Y1 --> Z
    Y3 --> Z
```

**逐步取证**：

**第 1 步——显式 TaskId 优先**（`:2739-2745`）：

```java
if (mOptions != null && mOptions.getLaunchTaskId() != INVALID_TASK_ID) {
    Task launchTask = mRootWindowContainer.anyTaskForId(mOptions.getLaunchTaskId());
    if (launchTask != null && launchTask.isLeafTask()) {
        return launchTask;
    }
    return null;
}
```

只要显式指定了 taskId，就不再走后面的 affinity/mode 判定；找不到 leaf task 直接返回 null（新建）。

**第 2 步——是否尝试复用已有 Task**（`:2749-2755`）：

```java
boolean putIntoExistingTask = ((mLaunchFlags & FLAG_ACTIVITY_NEW_TASK) != 0 &&
        (mLaunchFlags & FLAG_ACTIVITY_MULTIPLE_TASK) == 0)
        || isLaunchModeOneOf(LAUNCH_SINGLE_INSTANCE, LAUNCH_SINGLE_TASK);
putIntoExistingTask &= mInTask == null && mStartActivity.resultTo == null;
```

- `singleTask`/`singleInstance` **无条件**进入复用分支；
- `NEW_TASK` 需同时没有 `MULTIPLE_TASK`；
- 有显式 `inTask` 或需要返回结果（`resultTo != null`）时不复用。

**第 3 步——三种查找策略**（`:2759-2782`）：

| 条件 | 调用 | 匹配方式 | 行号 |
|---|---|---|---|
| `singleInstance` | `mRootWindowContainer.findActivity(intent, info, false)` | 严格比较 `mActivityComponent`（不用 intent filter） | `:2764` |
| `FLAG_ACTIVITY_LAUNCH_ADJACENT` | `findActivity(intent, info, !(singleTask))` | singleTask 时按组件，否则按 intent filter | `:2776` |
| 其他（含 singleTask） | `mRootWindowContainer.findTask(activity, preferredDA, includeBubble)` | 按 taskAffinity + intent 找最佳 Task | `:2780` |

`findActivity()` 实现于 `RootWindowContainer.java:2998`，用 `PooledPredicate` + `RootWindowContainer::matchesActivity`（`:3014`）遍历：`compareIntentFilters=true` 走 `r.intent.filterEquals(intent)`，否则走 `r.mActivityComponent.equals(cls)`——后者考虑了 `targetActivity` alias（`:3000-3002`）。

注意 `:2780` 的 `findTask()` 返回类型是 `ActivityRecord` 而非 `Task`（`RootWindowContainer.java:2386/2393`），所以 `:2801` 必须再取 `.getTask()`。

**第 4 步——两道否决**（`:2786-2799`）：

```java
if (intentActivity != null && mLaunchMode == LAUNCH_SINGLE_INSTANCE_PER_TASK
        && !intentActivity.getTask().getRootActivity().mActivityComponent.equals(
        mStartActivity.mActivityComponent)) {
    intentActivity = null;   // taskAffinity 命中但非 task root → 不复用
}
if (intentActivity != null
        && (mStartActivity.isActivityTypeHome() || intentActivity.isActivityTypeHome())
        && intentActivity.getDisplayArea() != mPreferredTaskDisplayArea) {
    intentActivity = null;   // home activity 不跨 DisplayArea 复用
}
```

`singleInstance` 还有一道专属否决（`:2768-2772`）：若以 home 类型启动、而已有实例不是 home 类型，则 `destroyIfPossible("Removes redundant singleInstance")` 后清空查找结果。

**失败去向**：`resolveReusableTask()` 返回 null 后，`startActivityInner` 的 `:1745` 走 `computeTargetTask()`（`:1973`）：

```java
if (mStartActivity.resultTo == null && mInTask == null && !mAddingToTask
        && (mLaunchFlags & FLAG_ACTIVITY_NEW_TASK) != 0) {
    return null;                              // 新建 Task
} else if (mSourceRecord != null) {
    return mSourceRecord.getTask();           // 放入调用者 Task
} else if (mInTask != null) { ... }
else {
    final Task rootTask = getOrCreateRootTask(...);
    final ActivityRecord top = rootTask.getTopNonFinishingActivity();
    if (top != null) return top.getTask();
    rootTask.removeIfPossible("computeTargetTask");
}
```

这是 `singleInstance` 独占 Task 的源码依据：它走 `resolveReusableTask` 的 `findActivity` 分支，找不到时 `computeTargetTask` 因 NEW_TASK 标志返回 null，最终在 `setNewTask()`（`:2927`）里新建 Task。

### 3.4 resumeFocusedTasksTopActivities 跨层调用链（深挖二）

`ActivityTaskSupervisor.java:1656` 和 `:2680` 调用 `mRootWindowContainer.resumeFocusedTasksTopActivities()`，进入 `RootWindowContainer.java:2470` 的三个重载：

```java
boolean resumeFocusedTasksTopActivities() {                    // :2470
    return resumeFocusedTasksTopActivities(null, null, null);
}
boolean resumeFocusedTasksTopActivities(Task t, ActivityRecord target,
        ActivityOptions options) { ... }                        // :2474
boolean resumeFocusedTasksTopActivities(Task t, ActivityRecord target,
        ActivityOptions options, boolean deferPause) {          // :2480
    if (!mTaskSupervisor.readyToResume()) return false;
    ...
}
```

**核心是四参重载**（`:2480-2536`），三段式：

**① 目标 Task 优先**（`:2485-2489`）：

```java
if (targetRootTask != null && (targetRootTask.isTopRootTaskInDisplayArea()
        || getTopDisplayFocusedRootTask() == targetRootTask)) {
    result = targetRootTask.resumeTopActivityUncheckedLocked(target, targetOptions, deferPause);
}
```

只有目标 Task 处于 display 顶部或聚焦状态时才直接 resume，避免打断其他 display 的前台任务。

**② 遍历所有 Display/RootTask**（`:2491-2520`）：从最后一个 display 往前遍历（`getChildCount()-1 → 0`），对每个 `isFocusableAndVisible()` 且 `topRunningActivity() != null` 的 rootTask：
- 若就是 `targetRootTask`：跳过（已在 ① 处理，注释明确"避免第二次 launch failure"）；
- 若顶层 Activity 已 RESUMED 且是 display 顶部：只执行 `executeAppTransition()`；
- 否则：`makeActiveIfNeeded(target)` 激活。

**③ 兜底唤醒**（`:2521-2532`）：若某个 display 上一个都没 resume 成功（设备刚启动、Launcher 崩溃），强制对 focusedRoot 调用 `resumeTopActivityUncheckedLocked()`；仍无 focusedRoot 则 `resumeHomeActivity()` 拉起 home。注释明确这是为了避免递归。

**往下进入 Task 与进程启动**：

| 层 | 方法（行号） | 动作 |
|---|---|---|
| Task | `resumeTopActivityUncheckedLocked` `Task.java:5142` | 防重入标志 → `:5156` 调 inner |
| Task | `resumeTopActivityInnerLocked` `Task.java:5211` | 暂停上层、计算可见性 |
| Supervisor | `startSpecificActivity` `ActivityTaskSupervisor.java:1088` | 查 `WindowProcessController` |
| Supervisor | `realStartActivityLocked` `:790` | 进程存在 → 发 `LAUNCH_ACTIVITY`事务；`:1015` 置 RESUMED |
| 兜底 | `:1088` else 分支 | 进程不存在 → `startProcessAsync()` 拉起 Zygote |

`startSpecificActivity()` 的关键判定（`:1092-1097`）：

```java
final WindowProcessController wpc =
        mService.getProcessController(r.processName, r.info.applicationInfo.uid);
if (wpc != null && wpc.hasThread()) {
    realStartActivityLocked(r, wpc, andResume, checkConfig);   // :1096
    return;
}
```

若 `RemoteException`（Binder 死亡），置 `knownToBeDead=true` 并从 `mProcessNames/mProcessMap` 移除，落到后面的进程重启分支——这是"进程被杀后重新启动 Activity"的代码路径。

### 3.5 WMS 侧：窗口挂载与布局周期

`WMS.addWindow()`（`WindowManagerService.java:1523`）全程持 `mGlobalLock`：

```java
res = mPolicy.checkAddPermission(attrs.type, isRoundedCornerOverlay,
        attrs.packageName, appOp);                       // :1531 权限检查
if (res != ADD_OKAY) return res;
...
synchronized (mGlobalLock) {                             // :1541
    final DisplayContent displayContent =
            getDisplayContentOrCreate(displayId, attrs.token);   // :1553
    ...
    final WindowState win = new WindowState(this, session, client, token,
            parentWindow, ...);                          // :1739
    ...
    win.mToken.addWindow(win);                           // :1834 挂入容器树
}
```

布局周期由 `requestTraversal()`（`:6412`）投递，`WindowSurfacePlacer.java:118` 的核心是**6 轮重入上限**：

```java
int loopCount = 6;
do {
    mTraversalScheduled = false;
    performSurfacePlacementLoop();
    mService.mAnimationHandler.removeCallbacks(mPerformSurfacePlacement);
    loopCount--;
} while (mTraversalScheduled && loopCount > 0);
```

`performSurfacePlacementLoop()`（`:133`）经 `:177` 的 `mService.mRoot.performSurfacePlacement()` 下探到 `RootWindowContainer.java:748`，最终到 `DisplayContent.prepareSurfaces()`（`:5575`），此后进入 SurfaceFlinger（见 `research_report_display_pipeline_wms_sf_hwc.md`）。

**布局抖动的关键**：布局过程中任何窗口再次 `requestTraversal()` 会置 `mTraversalScheduled=true`，触发下一轮；超过 6 轮静默退出。这是"窗口没更新"或"布局抖动掉帧"排查时必须考虑的硬阈值。

---

## 四、速查表

| 主题 | 方法 / 符号 | 文件（工作区相对路径） | 行号 |
|---|---|---|---:|
| 共享锁创建 | `mGlobalLock = new WindowManagerGlobalLock()` | `.../ActivityTaskManagerService.java` | 401 |
| 无 boost 视图 | `mGlobalLockWithoutBoost` | 同上 | 409 |
| 锁获取接口 | `getGlobalLock()` | 同上 | 1000 |
| 双向绑定 | `setWindowManager(wm)` | 同上 | 1057 |
| ATMS 创建 | `new ActivityTaskManagerService(context)` | 同上 | 1200 |
| 启动入口 | `startActivity()` / `startActivityAsUser()` | 同上 | 1230 / 1271 |
| Starter 执行 | `execute()` | `.../ActivityStarter.java` | 716 |
| 启动主体 | `startActivityUnchecked()` | 同上 | 1510 |
| 初始状态 | `setInitialState()` | 同上 | 1708 / 2453 |
| 标志计算 | `computeLaunchingTaskFlags()` | 同上 | 1711 / 2642 |
| 复用判定 | `resolveReusableTask()` | 同上 | 1734 / 2737 |
| 目标 Task | `computeTargetTask()` | 同上 | 1745 / 1973 |
| 加入 Task | `addOrReparentStartingActivity()` | 同上 | 1831 / 2957 |
| 新建 Task | `setNewTask()` / `reuseOrCreateTask()` | 同上 | 2927 / 2929 |
| 查找 Activity | `findActivity()` / `matchesActivity()` | `.../RootWindowContainer.java` | 2998 / 3014 |
| 查找 Task | `findTask()` | 同上 | 2386 / 2393 |
| resume 入口 | `resumeFocusedTasksTopActivities()` | 同上 | 2470 / 2474 / 2480 |
| Task resume | `resumeTopActivityUncheckedLocked()` | `.../Task.java` | 5142 |
| resume 内部 | `resumeTopActivityInnerLocked()` | 同上 | 5211 |
| 进程判定 | `startSpecificActivity()` | `.../ActivityTaskSupervisor.java` | 1088 |
| 真实启动 | `realStartActivityLocked()` | 同上 | 790 / 1096 |
| WMS 取锁 | `mGlobalLock = atm.getGlobalLock()` | `.../WindowManagerService.java` | 1239 |
| 窗口添加 | `addWindow()` | 同上 | 1523 |
| WindowState 创建 | `new WindowState(...)` | 同上 | 1739 |
| 挂载容器树 | `win.mToken.addWindow(win)` | 同上 | 1834 |
| 布局触发 | `requestTraversal()` | 同上 | 6412 |
| 布局周期 | `performSurfacePlacement()` | `.../WindowSurfacePlacer.java` | 114 / 118 |
| 布局循环体 | `performSurfacePlacementLoop()` | 同上 | 133 / 177 |
| Surface 准备 | `prepareSurfaces()` | `.../DisplayContent.java` | 5575 |

---

## 五、调试验证

```bash
FW="C:/D/android_project/aosps/frameworks_base_15/framework15/services/core/java/com/android/server/wm"

# 共享锁与双向绑定
grep -nE "mGlobalLock = new|mGlobalLockWithoutBoost|getGlobalLock|setWindowManager" "$FW/ActivityTaskManagerService.java" | head
grep -nE "mGlobalLock = atm.getGlobalLock|private WindowManagerService" "$FW/WindowManagerService.java" | head

# 启动模式判定树
grep -nE "resolveReusableTask|computeTargetTask|computeLaunchingTaskFlags|setNewTask" "$FW/ActivityStarter.java" | head -20

# resume 跨层链
grep -nE "resumeFocusedTasksTopActivities|realStartActivityLocked|startSpecificActivity" "$FW/RootWindowContainer.java" "$FW/ActivityTaskSupervisor.java" | head -20

# 窗口与布局
grep -nE "public int addWindow|new WindowState|win.mToken.addWindow|requestTraversal" "$FW/WindowManagerService.java" | head -15
grep -nE "loopCount = 6|performSurfacePlacementLoop" "$FW/WindowSurfacePlacer.java"
```

**运行时验证**：

| 目标 | 命令 | 观察点 |
|---|---|---|
| Task 树与复用结果 | `dumpsys activity activities` | Task/ActivityRecord 层级、顶层 Activity、affinity |
| 启动计时 | `dumpsys activity metricslogger` | `notifyActivityLaunching` 时间戳（`Starter:731`） |
| 窗口树 | `dumpsys window windows` / `dumpsys window displays` | WindowState 挂载位置、DisplayContent |
| 锁竞争 | Perfetto `system_server` track + `dumpsys activity processes` | `mGlobalLock` 持有时长；长持锁是 ANR 常见根因 |
| 布局抖动 | `dumpsys window` 的 traversal 计数 | 是否触及 6 轮上限 |

---

## 六、踩坑清单

1. **ATMS/WMS 不是独立进程**：两者同在 `system_server`、同包、同锁，跨服务调用是同线程同步重入。不要按"两个服务各自加锁"来推理死锁。
2. **`mGlobalLockWithoutBoost` 不是第二把锁**：它和 `mGlobalLock` 是同一对象，仅用 `Object` 类型声明以绕过 priority booster 注入器。
3. **launchMode 不在 `startActivityUnchecked` 里直接判定**：先在 `computeLaunchingTaskFlags():2642` 转成 FLAG，再由 `computeTargetTask():1973` 消费。照着 `startActivityUnchecked` 找 switch-case 会扑空。
4. **`findTask()` 返回 `ActivityRecord` 而非 `Task`**（`RootWindowContainer.java:2386/2393`）——`resolveReusableTask():2801` 必须再取 `.getTask()`。混淆两者会导致复用判定理解错误。
5. **`singleInstance` 有专属否决**：以 home 类型启动时若已有非 home 实例，会 `destroyIfPossible` 后重建（`:2768-2772`），这是"桌面模式切换时 Activity 重建"的源码依据。
6. **`WindowSurfacePlacer` 的 6 轮上限**意味着布局重入超过 6 次会被静默丢弃——排查"窗口没更新"必须考虑此阈值。
7. **路径前缀**：本工作区 `frameworks_base_15/framework15` 是单仓，源码直接在 `services/core/java/...` 下，写脚本时不要加 `frameworks/base/`。
8. **`remoteStart` 失败会走进程重启分支**：`startSpecificActivity():1092` 捕获 `RemoteException` 后清除 `mProcessNames/mProcessMap` 记录，再 `startProcessAsync()`——这是进程被杀后 Activity 重建的路径，不要误判为"启动失败即放弃"。

---

## 附：与已有报告的关系

| 报告 | 衔接点 |
|---|---|
| `research_report_display_pipeline_wms_sf_hwc.md` | 本文 3.5 节的 `DisplayContent.prepareSurfaces():5575` 是其起点 |
| `research_report_scheduler_message_loop.md` | `main()` → `Scheduler::run()` → 帧循环，是窗口提交后的驱动源 |
| `research_report_binder_threadpool_startup.md` | ATMS/WMS 的 Binder 调用由 SF 侧线程池接收（对称视角） |

四份报告合起来构成：`Activity 启动 → Task 决策 → 窗口挂载 → 布局 → 事务提交 → SF 帧合成` 的完整跨层链路。
