# 17-AMS · 核心源码深度分析

> 基线：AOSP 15（`frameworks_base_15/framework15`，Android 15 / API 35）。
> 分析对象：ActivityStarter、ActivityManagerService、AnrHelper、BroadcastQueueModernImpl 四大核心类。
> 取证方式：本机源码逐行核对，所有行号锚点来自真实文件。中文注释为本文添加，非源码原文。

---

## 一、结论先行

**Android 15 的 AMS 是"门面 + 调度中心"：四类核心操作（启动、fork、ANR、广播）的实现主体均已下沉到专职类，AMS 自身只保留入口、锁与跨服务协调。** 三条判据：

1. `ActivityStarter` 是对象池复用组件，每次启动第一行必须 `setInitialState`（`:1708`）清状态；
2. `AnrHelper` 用"入队瞬间 early dump + 四道去重 + 异步串行消费"解决 ANR 堆栈过期与 ANR 风暴；
3. `BroadcastQueueModernImpl` 以 per-process 队列替代全局队列，慢接收者隔离，超时统一回灌 ANR。

---

## 二、ActivityStarter：启动事务的对象池复用

### 2.1 类定位与关键字段

| 字段 | 行号 | 作用 |
|---|---|---:|
| `mRequest` | `:283` 起 | Request 封装所有启动参数（Builder 设参结果） |
| `mStartActivity` | `:2453` 起重置 | 本次启动的 ActivityRecord |
| `mSourceRecord` | 同上 | 发起方 ActivityRecord |
| `mInTask` / `mLaunchFlags` | 同上 | 目标 Task / Intent flags |

**对象池证据**：ATMS `:1314` 的 `getActivityStartController().obtainStarter(intent, ...)`——`obtainStarter` 从池中取对象而非 `new`。这直接决定了 `setInitialState` 的必要性。

### 2.2 `execute()`（`:716`）：总控分流

```java
int execute() {
    if (mRequest.mayWait) {
        return startActivityMayWait(...);      // 需等待结果：新开线程 + CountDownLatch
    } else {
        return startActivity(...);             // 常规同步路径 → :1361
    }
}
```

- `mayWait = true`：调用方需要启动结果（`startActivityForResult` 或需要解析 ActivityInfo），会开线程等待；
- `mayWait = false`：直接走 `startActivity` → `:1361` 的 `startActivityUnchecked`。

### 2.3 `startActivityUnchecked`（`:1510`）：结果决策层

```java
private int startActivityUnchecked(final ActivityRecord r, ActivityRecord sourceRecord,
        IVoiceInteractionSession voiceSession, ...) {
    setInitialState(...);                      // （注：由 startActivityInner 再确认）
    int result = START_SUCCESS;
    // ...
    result = startActivityInner(r, sourceRecord, voiceSession, ...);   // :1544
    // 失败清理：mTargetRootTask 回滚、ActivityRecord 移除
    if (result == START_SUCCESS && mDoResume) { /* resume 目标 */ }
    return result;
}
```

**职责边界**：不管"如何找到目标 Task"，只管"启动结果如何处理"——结果码、ForResult 回填、resume 决策、失败回滚。

### 2.4 `startActivityInner`（`:1703`）：决策中心

```java
int startActivityInner(final ActivityRecord r, ActivityRecord sourceRecord,
        IVoiceInteractionSession voiceSession, ...) {
    setInitialState(r, options, inTask, inTaskFragment, startFlags,
            sourceRecord, voiceSession, voiceInteractor, ...);        // :1708 ★ 状态重置

    mTargetRootTask = mRootWindowContainer.getLaunchRootTask(...);    // 目标根 Task
    // 1. flags 计算：mLaunchFlags = adjustLaunchFlagsToDocumentMode(...)
    // 2. 任务查找：computeTargetTask() / findTask(...)
    // 3. 启动模式分支：singleTop / singleTask / singleInstance / standard
    // 4. 进程分支：进程在 → realStartActivityLocked；不在 → startProcessAsync
}
```

**`setInitialState`（`:2453`）逐项重置**：`mStartActivity`、`mSourceRecord`、`mInitialTask`、`mInTask`、`mLaunchFlags`、`mAddingToTask`、`mReuseTask`、`mOptions` 等。漏掉任何一项都可能导致跨启动的状态污染——这是对象池模式的典型陷阱。

### 2.5 与 ATMS/WMS 的衔接点

| 调用 | 位置 | 场景 |
|---|---|---|
| `realStartActivityLocked` | `ActivityTaskSupervisor.java:790` | 进程已存在，直接走 lifecycle 事务 |
| `startProcessAsync` | `ActivityTaskSupervisor.java:1121` | 进程不存在，切 AMS 域 fork |

---

## 三、ActivityManagerService：门面、锁与协调

### 3.1 双锁模型（`:684-724`）

```java
final ActivityManagerGlobalLock mGlobalLock = ActivityManagerService.this;   // :688
private static final boolean ENABLE_PROC_LOCK = true;                        // :691
final ActivityManagerGlobalLock mProcLock = ENABLE_PROC_LOCK                 // :724
        ? new ActivityManagerProcLock() : mGlobalLock;
```

- `mGlobalLock` 就是 AMS 对象自身，类型 `ActivityManagerGlobalLock` 是空接口（仅类型标注，24 行文件）；
- `mProcLock` 独立保护进程状态；
- `LockGuard.installLock(this, INDEX_ACTIVITY)`（`:2551`）注入优先级提升，防优先级反转。

**四个后缀**（源码注释 `:699-718`）：

| 后缀 | 展开 | 调用要求 |
|---|---|---|
| `-LOSP` | Locked with any Of global am Service or Process lock | 两锁之一 |
| `-LSP` | Locked with both of global am Service and Process lock | 两锁同时 |
| `-Locked` | Locked with global am service lock alone | 仅全局锁 |
| `-LPr` | Locked with Process lock alone | 仅进程锁 |

**锁顺序铁律**：持 `mProcLock` 时不得反取 `mGlobalLock`（源码注释明确警告），否则死锁。

### 3.2 Lifecycle 静态工厂（`:2296-2348`）

```java
private static ActivityTaskManagerService sAtm;                       // :2298 静态桥

public static Lifecycle startService(SystemServiceManager ssm,
        ActivityTaskManagerService atm) {
    sAtm = atm;                                                       // 桥接反射与工厂
    return ssm.startService(Lifecycle.class);                         // :2305
}

private Lifecycle(Context context) { super(context); }                // :2300 Context 单参
```

**三重约束**：`SystemServiceManager.startService(Class)` 用 `getConstructor(Context.class)` 反射构造（`SystemServiceManager.java:241`），只能传 Context；AMS 必须拿到已创建的 ATMS 实例；于是用静态字段 `sAtm` 桥接——这是 Android 框架里少见的"反射 + 静态桥"模式。

### 3.3 三个门面方法对照

```java
// 进程启动（:3010）
final ProcessRecord startProcessLocked(String processName, ApplicationInfo info, ...) {
    return mProcessList.startProcessLocked(processName, info, ...);   // :3014 转发
}

// ANR（:7071）
void appNotResponding(@NonNull ProcessRecord anrProcess,
        @NonNull TimeoutRecord timeoutRecord) {
    mAnrHelper.appNotResponding(anrProcess, timeoutRecord);           // :7072 转发
}

// adj（:17506）
final void updateOomAdjLocked(@OomAdjReason int oomAdjReason) {
    mOomAdjuster.updateOomAdjLocked(oomAdjReason);                    // :17507 转发
}
```

**统一模式**：AMS 的三个核心操作全是"一行转发"。这印证了结论——AMS 的职责是入口、锁与协调，不是实现。

### 3.4 `systemReady`（`:9025`）

系统就绪回调，关键动作：`:9035` `mActivityTaskManager.onSystemReady()` 联动 ATMS。AMS 的 `setSystemProcess()`（`:2049`）在更早阶段发布系统服务。

---

## 四、AnrHelper：异步 ANR 流水线

### 4.1 线程池构造（`:102-108`）

```java
AnrHelper(final ActivityManagerService service) {
    this(service,
        makeExpiringThreadPoolWithSize(1, sDefaultThreadFactory),           // :104 辅助任务
        makeExpiringThreadPoolWithSize(2, sMainProcessDumpThreadFactory));   // :105 early dump
}
```

- `mAuxiliaryTaskExecutor`：1 线程；
- `mEarlyDumpExecutor`：2 线程，专做主进程提前 dump；
- 均为 expiring pool——ANR 低频，空闲后自动回收。线程/类名：`AnrConsumerThread`（`:205`，extends Thread）/ `AnrMainProcessDumpThread` / `AnrAuxiliaryTaskExecutor`（`:75-78`）（`:75-78`）。

### 4.2 入口与四道去重（`:117-155`）

```java
void appNotResponding(ProcessRecord anrProcess, TimeoutRecord timeoutRecord) {
    appNotResponding(anrProcess, null, null, null, null, false, timeoutRecord, false);
}

void appNotResponding(...) {
    final int incomingPid = anrProcess.mPid;
    synchronized (mAnrRecords) {
        if (incomingPid == 0) { Slog.i(TAG, "Skip zero pid ANR..."); return; }        // :131
        if (mProcessingPid == incomingPid) { Slog.i(TAG, "Skip duplicated ANR..."); return; }  // :135
        if (!mTempDumpedPids.add(incomingPid)) { Slog.i(TAG, "Skip ANR being predumped..."); return; } // :141
        for (int i = mAnrRecords.size() - 1; i >= 0; i--) {
            if (mAnrRecords.get(i).mPid == incomingPid) {
                Slog.i(TAG, "Skip queued ANR..."); return;                            // :148
            }
        }
        // ... 接受 → early dump → 排队
    }
}
```

**四道 Skip 的语义**：zero pid（zygote 异常）、duplicated（同 pid 正在处理）、being predumped（同 pid 正提前 dump）、queued（同 pid 已在队列）。这是 ANR 合并风暴的核心。

### 4.3 提前抓栈（`:164-171`）

```java
Future<File> firstPidDumpPromise = mEarlyDumpExecutor.submit(() -> {
    // AnrLatencyTracker 非线程安全，但临时 dump 线程触及的值都是 volatile/atomic
    File tracesFile = StackTracesDumpHelper.dumpStackTracesTempFile(
            incomingPid, timeoutRecord.mLatencyTracker);
    mTempDumpedPids.remove(incomingPid);
    return tracesFile;
});
```

**因果链**：ANR 堆栈几百ms 后过期 → 入队瞬间抓临时文件 → `Future<File>` 传到 `ProcessErrorStateRecord` → `StackTracesDumpHelper.copyFirstPidTempDump` 合并进正式 traces → 抓到真凶。

### 4.4 串行消费与降级（`:205-258`）

```java
private class AnrConsumerThread extends Thread {
    public void run() {
        while (true) {
            final AnrRecord r;
            synchronized (mAnrRecords) {
                if (mAnrRecords.isEmpty()) { mAnrConsumerThread = null; return; }  // 无活即退
                r = mAnrRecords.remove(0);
                mProcessingPid = r.mPid;
            }
            final long startTime = SystemClock.uptimeMillis();
            final long reportLatency = startTime - r.mTimestamp;
            final boolean onlyDumpSelf = reportLatency > EXPIRED_REPORT_TIME_MS     // 10s
                    || startTime < SELF_ONLY_AFTER_BOOT_MS;                         // 10min
            r.appNotResponding(onlyDumpSelf);                                       // :241
            synchronized (mAnrRecords) { mProcessingPid = 0; }
            if (!mAnrRecords.isEmpty()) startAnrConsumerIfNeeded();                 // :253
        }
    }
}
```

**三个常量**（`:58-68`）：`EXPIRED_REPORT_TIME_MS = 10s`、`CONSECUTIVE_ANR_TIME_MS = 2min`、`SELF_ONLY_AFTER_BOOT_MS = 10min`。连续 ANR（< 2min）触发 Binder Heavy Hitter 采样（`:260-272`）。

### 4.5 最终执行（`:305-311`）

```java
void appNotResponding(boolean onlyDumpSelf) {
    mTimeoutRecord.mLatencyTracker.anrProcessingStarted();
    mApp.mErrorState.appNotResponding(                                         // :307
            mActivityShortComponentName, mAppInfo, mParentShortComponentName,
            mParentProcess, mAuxiliaryTaskExecutor, onlyDumpSelf,
            mIsContinuousAnr, mFirstPidFilePromise);
    mTimeoutRecord.mLatencyTracker.anrProcessingEnded();
}
```

`mApp.mErrorState` 是 `ProcessErrorStateRecord`——真正做 firstPids/nativePids/extraPids 分层抓栈、写 `/data/anr/anr_*`、DropBox、EventLog、StatsLog 的地方。

---

## 五、BroadcastQueueModernImpl：per-process 广播队列

### 5.1 模型声明（类注释 `:117-138`）

源码明确声明从全局队列转向"每进程一个 `BroadcastProcessQueue`"，每个队列有"runnable at"时间点，支持按进程暂停/延迟派发。强制调用顺序：

```
updateRunnableList → updateRunningList → scheduleReceiverColdLocked / scheduleReceiverWarmLocked → finishReceiverLocked
```

### 5.2 核心字段表

| 字段 | 行号 | 含义 |
|---|---|---:|
| `mProcessQueues` | `:175` | UID → `BroadcastProcessQueue` 映射 |
| `mRunnableHead` | `:185` | 按 `getRunnableAt()` 排序的待运行队列 |
| `mRunning` | `:195` | 运行队列数组（`:161` 按 `getMaxRunningQueues()` 分配） |
| `mRunningColdStart` | `:203` | 正在冷启动的队列 |
| `mAnrTimer` | `:163` | `BroadcastAnrTimer` 实例 |

### 5.3 入队（`:782-845`）

```java
public void enqueueBroadcastLocked(@NonNull BroadcastRecord r) {
    // 定位/创建 BroadcastProcessQueue
    skipAndCancelReplacedBroadcasts(replacedBroadcasts);              // :870 替换广播清理
    applyDeliveryGroupPolicy(r);                                      // :883 派发组策略
    // ...
    updateRunnableList(queue);                                        // :845 提升为 runnable
}
```

### 5.4 两级提升与派发（`:405 / :447 / :555 / :561`）

```java
private void updateRunnableList(@NonNull BroadcastProcessQueue queue) {  // :405
    // 插入 mRunnableHead 链表，按 getRunnableAt() 排序
}

private void updateRunningList() {                                       // :447
    // 从 mRunnableHead 提升到 mRunning 空位
    // ...
    completed = scheduleReceiverWarmLocked(queue);                       // :555 已运行进程
    ...
    completed = scheduleReceiverColdLocked(queue);                       // :561 需冷启动
}
```

- `scheduleReceiverColdLocked`（`:980`）：请求冷启动，结果经 `onApplicationAttachedLocked`（`:654`）回调；
- `scheduleReceiverWarmLocked`（`:1054`）：直接派发到运行进程；
- `finishReceiverLocked`（`:1356`）：收回执，`updateRunnableList`（`:1529`）驱动下一轮。

### 5.5 ANR 回灌（`:1336`）

```java
private class BroadcastAnrTimer extends AnrTimer<BroadcastProcessQueue> {
    BroadcastAnrTimer(@NonNull Handler handler) { ... }
}
```

广播不单独实现 dump，超时后经 `AnrHelper` 统一处理——这是 Android 14+ 的设计统一：所有 ANR 来源汇入同一条流水线。

---

## 六、四线合一：完整时序图

```mermaid
sequenceDiagram
    participant App
    participant ATMS
    participant Starter as ActivityStarter
    participant AMS
    participant PL as ProcessList
    participant Z as Zygote
    participant AH as AnrHelper
    participant BQ as BroadcastQueueModernImpl

    App->>ATMS: startActivity (Binder) :1230
    ATMS->>Starter: obtainStarter().execute() :1314 → :716
    Starter->>Starter: startActivityInner :1703 / setInitialState :2453
    alt 进程不存在
        Starter->>AMS: startProcessAsync → startProcessLocked :3010
        AMS->>PL: startProcessLocked :2635 → :2127
        PL->>Z: Process.start :2557
        Z-->>AMS: pid 回填 handleProcessStartedLocked :2831
    else 进程存在
        Starter->>Starter: realStartActivityLocked :790
    end

    App->>AMS: sendBroadcast (Binder)
    AMS->>BQ: enqueueBroadcastLocked :782 → updateRunnableList :405
    BQ->>BQ: updateRunningList :447 → warm :1054 / cold :980
    BQ->>AH: BroadcastAnrTimer 超时 :1336

    App--xATMS: 输入未响应
    ATMS->>AMS: inputDispatchingTimedOut :20085
    AMS->>AH: appNotResponding :7072
    AH->>AH: 四道去重 :131/:135/:141/:148 + early dump :164
    AH->>AH: AnrConsumerThread :205 → onlyDumpSelf :235
    AH->>AH: AnrRecord.appNotResponding :305 → ProcessErrorStateRecord :293
```

---

## 七、速查表

| 主题 | 方法 / 符号 | 文件 | 行号 |
|---|---|---|---:|
| 全局锁 | `mGlobalLock = this` | `ActivityManagerService.java` | 688 |
| 进程锁 | `mProcLock` | 同上 | 724 |
| Lifecycle 工厂 | `startService(ssm, atm)` | 同上 | 2305 |
| 系统就绪 | `systemReady()` | 同上 | 9025 |
| 启动转发 | `startProcessLocked()` | 同上 | 3010 / 3014 |
| ANR 门面 | `appNotResponding()` | 同上 | 7050 / 7071 / 20085 |
| adj 门面 | `updateOomAdjLocked()` | 同上 | 17506 |
| ATMS 启动 | `startActivityAsUser()` | `ActivityTaskManagerService.java` | 1271 |
| Starter 总控 | `execute()` | `ActivityStarter.java` | 716 |
| Starter 决策 | `startActivityInner()` | 同上 | 1703 |
| 状态重置 | `setInitialState()` | 同上 | 2453 |
| 进程切点 | `startProcessAsync()` | `ActivityTaskSupervisor.java` | 1121 |
| fork 唯一出口 | `Process.start()` | `ProcessList.java` | 2557 |
| adj 实现 | `updateOomAdjLocked()` | `OomAdjuster.java` | 575 / 616 |
| ANR 去重 | 四道 Skip | `AnrHelper.java` | 131 / 135 / 141 / 148 |
| early dump | `mEarlyDumpExecutor.submit` | 同上 | 164 |
| ANR 执行 | `AnrRecord.appNotResponding()` | 同上 | 305 |
| ANR 主体 | `appNotResponding()` | `ProcessErrorStateRecord.java` | 293 |
| 广播入队 | `enqueueBroadcastLocked()` | `BroadcastQueueModernImpl.java` | 782 |
| 广播队列提升 | `updateRunnableList()` / `updateRunningList()` | 同上 | 405 / 447 |
| 广播冷/热派发 | `scheduleReceiverColdLocked()` / `WarmLocked()` | 同上 | 980 / 1054 |
| 广播 ANR | `BroadcastAnrTimer` | 同上 | 1336 |

---

## 八、调试验证

```bash
# 1. 进程与 adj
adb shell dumpsys activity processes | grep -E "adj=|proc#"

# 2. 广播队列（对应 mProcessQueues :175 / mRunnableHead :185 / mRunning :195）
adb shell dumpsys activity broadcasts

# 3. ANR 事件与 traces
adb logcat -b events | grep am_anr
adb shell ls -lt /data/anr/ | head

# 4. ANR 去重排查
adb logcat | grep -E "Skip (zero pid|duplicated|ANR being predumped|queued) ANR"
```

**判读要点**：

- `am_anr` 有事件但 `/data/anr/` 无 traces → 先查四道 Skip 与 `Skipping debugged app ANR`；
- traces 里看到 `AnrConsumerThread` / `AnrMainProcessDumpThread` 线程名 → 确认走的是异步 ANR 流水线；
- 广播队列 "Runnable/Running" 段为空但广播未送达 → 检查 `getRunnableAt()` 时间点是否因进程 frozen 被推迟。

---

## 九、版本对照与踩坑清单

### 9.1 Android 15 相对 14 的差异

| 维度 | Android 14 | Android 15 |
|---|---|---|
| ANR dump | AMS 主线程同步 | `AnrHelper` 异步 + early dump |
| ANR 计时 | `sendMessageDelayed` 散落 | `AnrTimer` 抽象（extend/freeze） |
| 广播 | `BroadcastQueue` 为主 | `BroadcastQueueModernImpl` 默认 |
| 锁 | `mGlobalLock` 为主 | 双锁 + 后缀标注 |
| LRU | `ProcessLruCache` | 并入 `ProcessList` |

### 9.2 踩坑清单

1. 本树**不存在** `ProcessLruCache.java`——LRU 逻辑在 `ProcessList` 内，写脚本前先 `ls`。
2. AMS 里找不到 fork / ANR dump / adj 计算的实现主体——都是一行转发，主体在 `ProcessList` / `ProcessErrorStateRecord` / `OomAdjuster`。
3. `AnrController` 有两个同名类：`wm/AnrController.java`（系统侧入口）与 `core/java/android/app/AnrController.java`（应用可插拔策略）。
4. `ActivityStarter.execute()` 不是决策点——决策在 `startActivityInner`（`:1703`），`execute` 只做 mayWait 分流。
5. `-LSP` 等后缀不是注释而是约束——违反会在 `LockGuard` 断言处崩溃。
6. `BroadcastQueue` 是抽象基类（`:118` 抽象方法），实际实现是 `BroadcastQueueModernImpl`——不要照旧版本找 `processNextBroadcast`。

---

## 十、与已有报告的关系

本文与 `doc/research_report_ams_core.md`（AMS 核心）、`doc/research_report_ams_anr.md`（ANR 全链路）共享同一套行号取证；本文聚焦"四线合一"的教学结构，两份报告提供更细的分支展开（如 ANR 的 PID 集合构造规则、日志块逐行来源）。需要深挖某一分支时交叉参考。
