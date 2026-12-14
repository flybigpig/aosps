# AMS（ActivityManagerService）核心源码分析

> 分析日期：2026-12-14
> 版本坐标：`frameworks_base_15/framework15`（`Build.java:1238 VANILLA_ICE_CREAM = 35`，Android 15 / API 35）。
> 分析对象：`services/core/java/com/android/server/am/` 目录（127 个文件），核心为 AMS（21170 行）、ProcessList（5894 行）、OomAdjuster（4103 行）、AnrHelper（317 行）等。
> 取证方式：本机源码逐行核对，所有行号锚点均来自真实文件。
> **注意**：本报告的 Android 15 锁模型、进程启动与 ANR 实现与你此前的 Android 14 baseline 有实质差异，版本对照见第六节。

---

## 一、结论先行

**Android 15 的 AMS 已从"Activity 管理者"彻底转型为"进程与组件调度中心"——Activity/Task 管理归 ATMS，AMS 专注进程生命周期、OomAdj、广播/服务/Provider、ANR 与内存。**

1. **AMS 与 ATMS/WMS 不是同一把锁**：AMS 的 `mGlobalLock = ActivityManagerService.this`（`ActivityManagerService.java:688`），是 AMS 对象自身；而 ATMS/WMS 共享的是 `WindowManagerGlobalLock`（见 `research_report_atms_wms_core.md` 3.1）。两套锁体系并存，跨包调用需注意锁顺序。
2. **AMS 内部是双锁模型**：`mGlobalLock`（全局）+ `mProcLock`（进程锁，`:724`），并用方法后缀 `-LOSP/-LSP/-Locked/-LPr` 显式标注加锁要求——这是 Android 15 相对 14 最重要的可维护性改造。
3. **进程启动与 ANR 均已外迁**：`startProcessLocked` 实现主体在 `ProcessList.java`，ANR 主体在 `AnrHelper.java`，AMS 只做转发与门面。照着 AMS 本体找 `Process.start` 或 ANR dump 逻辑会扑空。

一句话定位：**AMS 是 system_server 的"进程大管家"，它持有进程的生杀大权（fork/adj/kill），ATMS 持有 Activity 的调度权，二者通过 `mAtmInternal` 双向协作。**

---

## 二、总览：架构与初始化链

### 2.1 AMS 在 system_server 中的位置

```mermaid
sequenceDiagram
    participant SS as SystemServer
    participant ATMS as ActivityTaskManagerService
    participant AMS as ActivityManagerService
    participant PL as ProcessList
    participant AH as AnrHelper
    participant Z as Zygote

    SS->>ATMS: Lifecycle :1200 创建 ATMS
    SS->>AMS: Lifecycle.startService(ssm, atm) :2305
    Note over AMS: sAtm = atm → new AMS(context, atm) :2301
    AMS->>AMS: LockGuard.installLock(this, INDEX_ACTIVITY) :2551
    AMS->>AMS: mGlobalLock = this :688 / mProcLock = new ProcLock :724
    AMS->>AMS: mAtmInternal = LocalServices.getService :2624
    AMS->>PL: mProcessList.init(...) :2576
    SS->>AMS: start() → setSystemProcess() :2049
    SS->>AMS: systemReady() :9025
    AMS->>ATMS: mActivityTaskManager.onSystemReady() :9035
    AMS->>AH: new AnrHelper(this) :102
    PL->>Z: Process.start(...) :2557
```

### 2.2 双锁模型（核心差异点）

`ActivityManagerService.java:684-725`：

```java
/**
 * The global lock for AMS, it's de-facto the ActivityManagerService object as of now.
 */
final ActivityManagerGlobalLock mGlobalLock = ActivityManagerService.this;   // :688

private static final boolean ENABLE_PROC_LOCK = true;                        // :691

final ActivityManagerGlobalLock mProcLock = ENABLE_PROC_LOCK                 // :724
        ? new ActivityManagerProcLock() : mGlobalLock;
```

源码注释（`:699-718`）定义了四个后缀约定，这是读懂 am/ 包方法名的钥匙：

| 后缀 | 含义 | 加锁要求 |
|---|---|---|
| `-LOSP` | Locked with **any** Of global am Service or Process lock | 两把锁之一 |
| `-LSP` | Locked with **both** of global am Service and Process lock | 两把锁同时 |
| `-Locked` | Locked with **global** am service lock alone | 仅 mGlobalLock |
| `-LPr` | Locked with **Process** lock alone | 仅 mProcLock |

**锁顺序纪律**（源码注释原文）：`mProcLock` 应位于 `mGlobalLock` 之下、其余锁之上；"avoid from acquiring the `mGlobalLock` while holding this lock"——持进程锁时不得反取全局锁，否则死锁。

对比上一份 ATMS/WMS 报告：ATMS 用 `mGlobalLockWithoutBoost`（同对象不同类型视图绕过 booster），AMS 用 `LockGuard.installLock(this, INDEX_ACTIVITY)`（`:2551`）注入优先级提升。**两套机制目的相同（防优先级反转），实现不同。**

### 2.3 核心文件与规模

| 文件 | 行数 | 职责 |
|---|---:|---|
| `ActivityManagerService.java` | 21170 | 服务门面、锁、systemReady、组件调度入口 |
| `ProcessList.java` | 5894 | 进程记录管理、startProcessLocked、LRU、 kill |
| `OomAdjuster.java` | 4103 | adj 计算与更新（双锁 -LSP 主战场） |
| `ActivityManagerConstants.java` | 2552 | 可配置常量（feature flag / sysprop） |
| `ProcessRecord.java` | 1714 | 进程记录数据结构 |
| `ProcessStateRecord.java` | 1422 | 进程 adj/state 数据（挂 ProcessRecord.mState） |
| `AppErrors.java` | 1182 | 崩溃与 ANR 对话框 |
| `AnrHelper.java` | 317 | ANR 去重、排队、线程池调度 |
| `ActivityManagerGlobalLock.java` | 24 | 标记接口（空接口，仅用于类型标注） |

**注意**：本树**不存在** `ProcessLruCache.java`（该文件在部分分支出现）；Android 15 的 LRU 逻辑在 `ProcessList` 内。写脚本前先 `ls` 确认，不要照搬旧版本路径。

---

## 三、分层拆解

### 3.1 初始化链：Lifecycle → 构造 → start → systemReady

#### 3.1.1 为什么是 `ActivityManagerService.Lifecycle.class`

`SystemServer.java:1160-1163` 的启动顺序是先 ATMS 后 AMS：

```java
ActivityTaskManagerService atm = mSystemServiceManager.startService(
        ActivityTaskManagerService.Lifecycle.class).getService();     // :1160
mActivityManagerService = ActivityManagerService.Lifecycle.startService(
        mSystemServiceManager, atm);                                  // :1162
```

注意两者写法不同：ATMS 直接传 `.class` 给 `startService()`，AMS 却要先经一个自定义静态工厂。这不是风格差异，而是**三重约束的必然结果**。

**约束一：反射框架只接受 `Context` 单参数构造**

`SystemServiceManager.startService(Class)`（`SystemServiceManager.java:228`）用反射构造服务：

```java
Constructor<T> constructor = serviceClass.getConstructor(Context.class);   // :241
service = constructor.newInstance(mContext);                               // :242
```

异常分支文案明确契约：**"service must have a public constructor with a Context argument"**（`:248`/`:251`）。而 AMS 构造函数是 `ActivityManagerService(Context, ActivityTaskManagerService)`（`:2550`）——两个参数，反射框架无法直接构造。于是用一个只有 `Context` 构造的内部类适配（`ActivityManagerService.java:2296-2303`）：

```java
public static final class Lifecycle extends SystemService {         // :2296
    private final ActivityManagerService mService;
    private static ActivityTaskManagerService sAtm;                 // :2298
    public Lifecycle(Context context) {                             // :2300
        super(context);
        mService = new ActivityManagerService(context, sAtm);       // :2302
    }
}
```

**约束二：额外依赖 ATMS 只能经静态字段桥接**

AMS 构造必须在拿到已创建的 ATMS 之后进行，但反射入口传不进第二个参数。解决方案是静态字段 `sAtm`（`:2298`）+ 静态工厂（`:2305-2307`）：

```java
public static ActivityManagerService startService(
        SystemServiceManager ssm, ActivityTaskManagerService atm) {
    sAtm = atm;                                                      // :2306 先塞入静态字段
    return ssm.startService(ActivityManagerService.Lifecycle.class)
            .getService();                                           // :2307
}
```

调用顺序（`SystemServer:1160` → `:1162`）保证反射构造 `Lifecycle` 时 `sAtm` 已赋值。这是用静态字段绕开反射参数限制的经典手法。

**约束三：生命周期职责隔离（组合优于继承）**

`SystemServiceManager` 维护 `mServices` 列表（`:275`），`startBootPhase()` 遍历所有注册服务广播 `onBootPhase()`（`:318`）。`Lifecycle` 继承 `SystemService` 承担这份框架职责，再转发给内部 AMS 实例（`/ActivityManagerService.java:2312/2317`）：

```java
@Override public void onStart() { mService.start(); }                // :2312

@Override public void onBootPhase(int phase) {                       // :2317
    mService.mBootPhase = phase;
    if (phase == PHASE_SYSTEM_SERVICES_READY) {
        mService.mBatteryStatsService.systemServicesReady();
        mService.mServices.systemServicesReady();
    } else if (phase == PHASE_ACTIVITY_MANAGER_READY) {
        mService.startBroadcastObservers();
    } else if (phase == PHASE_THIRD_PARTY_APPS_CAN_START) {
        mService.mPackageWatchdog.onPackagesReady();
        mService.scheduleHomeTimeout();
    }
}
```

AMS 本体（21170 行）不继承 `SystemService`——用组合把"框架生命周期回调"与"业务实现"分离，避免海量业务代码混入 `@Override` 样板。`getService()`（`:2348`）返回内部真实实例，所以 `SystemServer` 拿到的是 `ActivityManagerService` 而非外壳。三个 boot phase 的实际触发点在 `SystemServer.java:2875/3040/3185`。

| 问题 | 答案 | 证据 |
|---|---|---|
| 为什么不能直接 `new AMS()` | 构造函数需两个参数，反射只支持 `Context` | `AMS:2550` / `SSM:241-242` |
| 为什么 `sAtm` 是静态的 | 反射构造时无法传 atm，只能经静态字段桥接 | `AMS:2298` / `:2306` |
| 为什么要继承 `SystemService` | 接入 `mServices` 列表，接收 `onBootPhase` 广播 | `SSM:275` / `:318` |
| `getService()` 返回什么 | 内部的 AMS 实例，不是外壳 | `AMS:2348` |
| 为什么 ATMS 写法不同 | ATMS 构造仅需 Context，无需额外依赖 | `SystemServer:1160` |

**踩坑**：①`sAtm` 是静态字段，进程内只能桥接一个 ATMS 实例，测试中多次调用需注意覆盖；②`startService(service)` 按类名去重（`SSM:268`），重复启动同一 `Lifecycle.class` 被静默跳过；③`onBootPhase` 抛异常会直接终止启动（`SSM:320-324`），回调内代码必须健壮。

#### 3.1.2 构造函数与启动序列

**构造函数**（`:2550`）关键动作顺序：

| 行号 | 动作 | 说明 |
|---:|---|---|
| `:2551` | `LockGuard.installLock(this, INDEX_ACTIVITY)` | 安装锁优先级提升 |
| `:2562` | `new ServiceThread(TAG, ...)` + `mHandlerThread.start()` | AMS 主线程（非 system_server 主线程） |
| `:2568` | `new ServiceThread(TAG + ":procStart", ...)` | **独立进程启动线程**（避免 fork 阻塞主 handler） |
| `:2571` | `new ProcStartHandler(...)` | 进程启动消息队列 |
| `:2574` | `new ActivityManagerConstants(...)` | 常量/flag |
| `:2576` | `mProcessList.init(...)` | 进程列表初始化 |
| `:2621` | `mActivityTaskManager = atm` | 持有 ATMS 引用 |
| `:2624` | `mAtmInternal = LocalServices.getService(...)` | 本地内部接口（同进程零 Binder 开销） |

**`setSystemProcess()`**（`:2049`）发布一串系统服务：`activity`（AMS 自身）、`ProcessStats`、`meminfo`、`gfxinfo`、`dbinfo`、`permission`、`processinfo`、`cacheinfo`，并把 `framework-res` 的 ApplicationInfo 装进 system_server 的 `ProcessRecord`。

**`systemReady()`**（`:9025`）关键顺序：

```java
synchronized(this) {
    if (mSystemReady) { goingCallback.run(); return; }   // :9028-9034 幂等
    mLocalDeviceIdleController = LocalServices.getService(DeviceIdleInternal.class);
    mActivityTaskManager.onSystemReady();                // :9035 先通知 ATMS
    mUserController.onSystemReady();
    mAppOpsService.systemReady();
    mProcessList.onSystemReady();
    mAppRestrictionController.onSystemReady();
    mSystemReady = true;
}
// 出锁后：killProcesses 清理不应存活的进程（:9054 起）
```

注意 `synchronized(this)`——因为 `mGlobalLock == this`，这就是全局锁。

### 3.2 进程启动：AMS 只是转发，主体在 ProcessList

AMS 侧入口（`:2985`、`:3001`、`:3010`）全部转调 `mProcessList.startProcessLocked(...)`：

```java
final ProcessRecord startProcessLocked(String processName, ...) {   // :3010
    return mProcessList.startProcessLocked(processName, info, ...); // :3014
}
```

`ProcessList.java` 的三层启动：

```mermaid
flowchart TD
    A["AMS.startProcessLocked :3010"] --> B["ProcessList.startProcessLocked :2635"]
    B --> C["startProcessLocked(app, hostingRecord) :1838/:2627"]
    C --> D["startProcessLocked(hostingRecord, entryPoint, app, ...) :2127"]
    D --> E["startProcess(...) :2414"]
    E --> F{"isTopApp?"}
    F -->|是| G["setHasForegroundActivities(true) :2425<br/>临时调度提示"]
    F -->|否| H["常规分支"]
    G --> I["Process.start(...) :2557"]
    H --> I
    I --> J["Zygote fork → handleProcessStartedLocked :4630"]
```

`startProcess()`（`:2414`）的关键细节：

- `:2422-2427`：`isTopApp` 时临时设 `setHasForegroundActivities(true)`，源码注释说明这是"attach 前不丢调度组"的临时提示，真正状态在 oom-adj 计算时刷新。
- `:2435-2453`：数据隔离判定（`mAppDataIsolationEnabled` + `APP_DATA_DIRECTORY_ISOLATION` change），决定 bind mount 应用数据目录。
- `:2557`：`Process.start(entryPoint, processName, uid, uid, gids, runtimeFlags, ...)` ——**最终 fork 点**，最后一个参数是 `PROC_START_SEQ_IDENT + app.getStartSeq()`，用于追踪启动时序。
- `:2564`：`app.mProcessGroupCreated = true`（Zygote 已建进程组）。

AMS 侧回收结果：`ActivityManagerService.java:4630` 的 `mProcessList.handleProcessStartedLocked(pending, pid, ...)`。

### 3.3 OomAdj：双锁下的分级更新

`OomAdjuster.java:575`：

```java
void updateOomAdjLocked(@OomAdjReason int oomAdjReason) {
    synchronized (mProcLock) {
        updateOomAdjLSP(oomAdjReason);       // :577 注意后缀 LSP = 两把锁
    }
}

@GuardedBy({"mService", "mProcLock"})
private void updateOomAdjLSP(@OomAdjReason int oomAdjReason) {
    if (checkAndEnqueueOomAdjTargetLocked(null)) {
        return;                              // :583 已有更新在进行 → 入队后返回
    }
    try {
        mOomAdjUpdateOngoing = true;
        performUpdateOomAdjLSP(oomAdjReason);
    } finally {
        mOomAdjUpdateOngoing = false;
        updateOomAdjPendingTargetsLocked(oomAdjReason);   // :592 处理期间排队的 target
    }
}
```

**三个关键机制**：

1. **防重入 + 排队**：`mOomAdjUpdateOngoing` 为 true 时，`checkAndEnqueueOomAdjTargetLocked()` 把待更新进程入队，避免并发 adj 计算互相踩踏；结束后 `updateOomAdjPendingTargetsLocked()` 统一补算（`:592`）。
2. **全量 vs 增量**：无参 `updateOomAdjLSP(reason)` 走 `performUpdateOomAdjLSP`（`:598`）全量；带 `ProcessRecord` 的 `updateOomAdjLSP(app, reason)`（`:616`）在 `OOMADJ_UPDATE_QUICK` 开启时增量更新。
3. **跨服务取状态**：`:603` 的 `mService.mAtmInternal.getTopProcessState()` —— OomAdj 计算需要 ATMS 的顶层进程状态，这是 AMS→ATMS 的典型本地调用。

AMS 侧的触发点遍布各处，按 reason 分类：`SYSTEM_INIT`（`:2082`）、`PROCESS_BEGIN`（`:4882`）、`PROCESS_END`（`:3556`）、`UI_VISIBILITY`（`:5912`）、`SHELL`（`:10443`）、`BACKUP`（`:14429`）。

### 3.4 ANR：从 AMS 迁移到 AnrHelper（深挖）

**AMS 侧只留门面**（`:7050-7086`）：

```java
public void appNotResponding(final String reason) {           // :7050
    appNotResponding(reason, /*isContinuousAnr*/ false);
}
void appNotResponding(@NonNull ProcessRecord anrProcess,
        @NonNull TimeoutRecord timeoutRecord) {               // :7071
    mAnrHelper.appNotResponding(anrProcess, timeoutRecord);   // :7072 纯转发
}
```

其他来源也统一走 helper：进程启动超时（`:5108` `TimeoutRecord.forAppStart`）、输入超时（`:20085`）。

**AnrHelper 的两级线程池**（`:102-108`）：

```java
AnrHelper(final ActivityManagerService service) {
    // All the ANR threads need to expire after a period of inactivity...
    this(service, makeExpiringThreadPoolWithSize(1, sDefaultThreadFactory),
            makeExpiringThreadPoolWithSize(2, sMainProcessDumpThreadFactory));
}
```

- `mAuxiliaryTaskExecutor`：1 线程，辅助任务；
- `mEarlyDumpExecutor`：2 线程，**主进程提前 dump**（源码注释："main process's dump can go stale in a few hundred ms"）；
- 均为 expiring pool——ANR 低频，线程空闲后自动回收。

**四道去重**（`AnrHelper.java:123-155`）——这是 ANR 归因的重要判据：

```mermaid
flowchart TD
    A["appNotResponding(anrProcess, ...) :123"] --> B["latency 计时开始"]
    B --> C{"synchronized(mAnrRecords)"}
    C --> D{"incomingPid == 0?"}
    D -->|是| D1["Skip zero pid ANR（zygote 未返回 pid）:131"]
    D -->|否| E{"mProcessingPid == incomingPid?"}
    E -->|是| E1["Skip duplicated ANR :135"]
    E -->|否| F{"mTempDumpedPids.add(pid)?"}
    F -->|false| F1["Skip ANR being predumped :141"]
    F -->|true| G{"mAnrRecords 中已存在该 pid?"}
    G -->|是| G1["Skip queued ANR :148"]
    G -->|否| H["接受 → 排队/立即 dump"]
```

四道跳过的原因各有不同：
- **zero pid**（`:131`）：极端情况 Zygote 尚未返回 pid；
- **duplicated**（`:135`）：同一进程正在处理 ANR；
- **predumped**（`:141`）：已被 early dump 线程接管；
- **queued**（`:148`）：已在队列中，避免重复 dump。

被跳过的 ANR 在日志中都有 `Skip ... ANR` 前缀——排查"为什么没生成 ANR trace"时应先搜这些日志。

最终执行（`AnrRecord.appNotResponding`，`:305`）：

```java
void appNotResponding(boolean onlyDumpSelf) {
    mTimeoutRecord.mLatencyTracker.anrProcessingStarted();
    mApp.mErrorState.appNotResponding(..., mTimeoutRecord,
            mAuxiliaryTaskExecutor, onlyDumpSelf, mIsContinuousAnr,
            mFirstPidFilePromise);                            // :307 → AppErrors
    mTimeoutRecord.mLatencyTracker.anrProcessingEnded();
}
```

注意 `onlyDumpSelf` 参数——决定只 dump 自身还是连同系统进程一起 dump，这直接影响 ANR trace 的内容完整性。

### 3.5 与 ATMS/WMS 报告的衔接

上一份报告（`research_report_atms_wms_core.md`）结束于 `ActivityTaskSupervisor.realStartActivityLocked():790`。AMS 的接入点在这里闭合：

| 方向 | 调用 | 位置 |
|---|---|---|
| ATMS → AMS | `startProcessAsync()` 经 `ActivityManagerInternal` | `ActivityTaskSupervisor:1088` 进程不存在分支 |
| AMS → ATMS | `mAtmInternal.onProcessMapped(pid, wpc)` | `ActivityManagerService.java:998` |
| AMS → ATMS | `mAtmInternal.getTopProcessState()` | `OomAdjuster.java:603` |
| AMS → ATMS | `mActivityTaskManager.onSystemReady()` | `ActivityManagerService.java:9035` |
| 双向初始化 | `mActivityTaskManager = atm` / `mAtmInternal = LocalServices.getService(...)` | `:2621` / `:2624` |

---

## 四、速查表

| 主题 | 方法 / 符号 | 文件 | 行号 |
|---|---|---|---:|
| 全局锁 | `mGlobalLock = ActivityManagerService.this` | `ActivityManagerService.java` | 688 |
| 进程锁 | `mProcLock = new ActivityManagerProcLock()` | 同上 | 724 |
| 锁安装 | `LockGuard.installLock(...)` | 同上 | 2551 |
| ATMS 引用 | `mActivityTaskManager = atm` / `mAtmInternal` | 同上 | 2621 / 2624 |
| Lifecycle 类 | `class Lifecycle extends SystemService` | 同上 | 2296 |
| 静态桥接字段 | `private static ActivityTaskManagerService sAtm` | 同上 | 2298 |
| Lifecycle 构造 | `Lifecycle(Context context)` | 同上 | 2300 |
| Lifecycle 工厂 | `startService(ssm, atm)` | 同上 | 2305 |
| 生命周期回调 | `onStart()` / `onBootPhase()` / `getService()` | 同上 | 2312 / 2317 / 2348 |
| 反射构造 | `getConstructor(Context.class)` | `SystemServiceManager.java` | 241 |
| 服务注册/去重 | `mServices.add()` / `mServiceClassnames.contains()` | 同上 | 275 / 268 |
| boot phase 广播 | `service.onBootPhase(mCurrentPhase)` | 同上 | 318 |
| 构造函数 | `ActivityManagerService(Context, ATMS)` | `ActivityManagerService.java` | 2550 |
| procStart 线程 | `new ServiceThread(TAG + ":procStart")` | 同上 | 2568 |
| 系统服务发布 | `setSystemProcess()` | 同上 | 2049 |
| 系统就绪 | `systemReady()` | 同上 | 9025 |
| ANR 门面 | `appNotResponding(...)` | 同上 | 7050 / 7071 |
| 启动转发 | `startProcessLocked()` | 同上 | 3010 / 3014 |
| 进程启动入口 | `startProcessLocked(...)` | `ProcessList.java` | 2635 / 1838 / 2127 |
| fork 主体 | `startProcess(...)` | 同上 | 2414 |
| Zygote fork | `Process.start(...)` | 同上 | 2557 |
| 启动确认 | `handleProcessStartedLocked` 调用 | `ActivityManagerService.java` | 4630 |
| adj 全量/增量 | `updateOomAdjLSP(reason)` / `(app, reason)` | `OomAdjuster.java` | 575 / 616 |
| adj 核心 | `performUpdateOomAdjLSP()` | 同上 | 598 |
| adj 防重入 | `checkAndEnqueueOomAdjTargetLocked()` | 同上 | 582 |
| ANR 入口 | `appNotResponding(proc, timeoutRecord)` | `AnrHelper.java` | 117 / 123 |
| ANR 线程池 | `makeExpiringThreadPoolWithSize(1/2, ...)` | 同上 | 104-105 |
| ANR 去重 | 四道 Skip 判定 | 同上 | 131 / 135 / 141 / 148 |
| ANR 执行 | `AnrRecord.appNotResponding()` | 同上 | 305 |
| 崩溃/对话框 | `appNotResponding(...)` | `AppErrors.java` | — |

---

## 五、调试验证

```bash
AM="C:/D/android_project/aosps/frameworks_base_15/framework15/services/core/java/com/android/server/am"
SRV="C:/D/android_project/aosps/frameworks_base_15/framework15/services/core/java/com/android/server"

# Lifecycle 反射启动机制
grep -nE "class Lifecycle|sAtm|getConstructor\(Context.class\)|mServiceClassnames.contains|service.onBootPhase" "$AM/ActivityManagerService.java" "$SRV/SystemServiceManager.java" | head -20

# 双锁模型与后缀约定
grep -nE "mGlobalLock =|mProcLock =|ENABLE_PROC_LOCK|-LOSP|-LSP|-LPr" "$AM/ActivityManagerService.java" | head -25

# 初始化链
grep -nE "startService\(|new ActivityManagerService\(|setSystemProcess|systemReady\(|mAtmInternal =" "$AM/ActivityManagerService.java" | head -20

# 进程启动全链
grep -nE "startProcessLocked\(|startProcess\(|Process.start\(" "$AM/ActivityManagerService.java" "$AM/ProcessList.java" | head -25

# OomAdj
grep -nE "updateOomAdjLSP|performUpdateOomAdjLSP|checkAndEnqueueOomAdjTargetLocked" "$AM/OomAdjuster.java" | head -15

# ANR
grep -nE "appNotResponding|Skip .*ANR|mProcessingPid|mTempDumpedPids" "$AM/AnrHelper.java" | head -20
```

**运行时验证**：

| 目标 | 命令 | 观察点 |
|---|---|---|
| 进程列表与 adj | `dumpsys activity processes` | 每个 ProcessRecord 的 adj / procState / LRU 位置 |
| oom-adj 详情 | `dumpsys activity oom` | adj 计算历史、最近 reason |
| 进程启动时序 | `adb logcat -s ActivityManager` | `Start proc` + `PROC_START_SEQ_IDENT` 序号 |
| ANR 去重判定 | `adb logcat \| grep "Skip .*ANR"` | 四种 Skip 原因（zero/duplicated/predumped/queued） |
| ANR trace | `data/anr/anr_*` + `dumpsys activity anr` | `onlyDumpSelf` 决定内容完整性 |
| 锁竞争 | Perfetto `system_server` track | `mGlobalLock` 长持锁；持 `mProcLock` 反取全局锁会死锁 |

---

## 六、版本对照与踩坑清单

### 6.1 与 Android 14 baseline 的差异（重点）

| 主题 | Android 14 | 本机 Android 15 | 影响 |
|---|---|---|---|
| AMS 锁 | 单一 `mGlobalLock`（部分版本已有 procLock） | `mGlobalLock == AMS.this` + 独立 `mProcLock`，四后缀约定（`:699-718`） | 阅读 am/ 方法先看后缀判断锁要求 |
| 进程启动 | AMS 内 `startProcessLocked` 主体较大 | 主体迁至 `ProcessList.java:2127/2414`，AMS 仅转发（`:3010`） | 在 AMS 里 grep `Process.start` 会落空 |
| ANR | `AMS.appNotResponding` 含完整 dump 逻辑 | 门面保留（`:7050`），主体在 `AnrHelper.java`，两级 expiring 线程池 + 四道去重 | ANR 归因需看 AnrHelper 的 Skip 日志 |
| LRU | 部分分支有 `ProcessLruCache` | 本树无此类，逻辑在 `ProcessList` | 不要照搬旧版文件路径 |
| 优先级注入 | `mGlobalLockWithoutBoost` 类型视图（ATMS 侧） | AMS 用 `LockGuard.installLock`（`:2551`） | 两包机制不同，勿混用结论 |

### 6.2 踩坑清单

1. **两套锁不要混为一谈**：AMS 的 `mGlobalLock` 是 AMS 对象自身；ATMS/WMS 的 `WindowManagerGlobalLock` 是另一把锁。跨包调用时锁顺序是死锁高发区。
2. **`-LSP` 方法必须两把锁同时持有**：`updateOomAdjLSP` 标注 `@GuardedBy({"mService", "mProcLock"})`（`:580`）。只持一把就调用是错误用法。
3. **持 `mProcLock` 时禁止反取 `mGlobalLock`**：源码注释明确警告（`:716-718`）。这是本包最重要的锁纪律。
4. **`startProcessLocked` 有多个重载且分散**：AMS:2985/3001/3010 是转发，`ProcessList:1838/2127/2627/2635` 是主体。定位时先确认在哪一层。
5. **ANR "没生成 trace" 先查 Skip 日志**：四道去重（`:131/135/141/148`）都会静默跳过，日志有明确前缀。
6. **`onlyDumpSelf` 影响 ANR trace 内容**：`AnrRecord.appNotResponding`（`:305`）传入该标志，决定是单进程还是全系统 dump。
7. **OomAdj 有防重入排队**：看到 adj 未及时更新，先查 `mOomAdjUpdateOngoing` 与 `updateOomAdjPendingTargetsLocked`（`:592`），可能只是延后补算。
8. **路径前缀**：本工作区 `frameworks_base_15/framework15` 是单仓，源码直接在 `services/core/java/...` 下，写脚本时不要加 `frameworks/base/`。

---

## 附：五份报告的完整链路

| 报告 | 覆盖区间 |
|---|---|
| `research_report_ams_core.md`（本文） | 进程 fork / adj / ANR / 组件调度 |
| `research_report_atms_wms_core.md` | Activity 启动 → Task 决策 → 窗口挂载 → 布局 |
| `research_report_display_pipeline_wms_sf_hwc.md` | prepareSurfaces → 事务提交 → SF 合成 → HWC present |
| `research_report_scheduler_message_loop.md` | SF 主线程消息循环与 VSync 驱动 |
| `research_report_binder_threadpool_startup.md` | Binder 线程池启动（跨进程通信基础） |

合起来覆盖：**system_server 进程管理 → Activity 启动 → 窗口布局 → 跨进程事务 → SF 帧合成 → 显示上屏** 的全链路。
