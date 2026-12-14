# SurfaceFlinger 主线程的常驻消息循环

> 分析日期：2026-12-14  
> 版本坐标：Native 层为本工作区平铺单仓 `platform_frameworks_native`（Android 15 / main 快照，路径**不带** `frameworks/native/` 前缀）。  
> 分析对象：`services/surfaceflinger/Scheduler/Scheduler.cpp:198-202` + `Scheduler/MessageQueue.cpp:148`  
> 取证方式：本机源码逐行核对，所有行号锚点均来自真实文件。

---

## 一、结论先行

**`Scheduler::run()` 的真实实现就是三行——`while(true) { waitMessage(); }`，与常见的简化伪代码逐字一致。** 但要看懂它，必须澄清两点：

1. **`waitMessage()` 不在 Scheduler 里**。`Scheduler` 继承 `android::impl::MessageQueue`（`Scheduler.h:86`），`waitMessage()` 的实际实现是 `MessageQueue::waitMessage()`（`MessageQueue.cpp:148`）。这是 Android 14+ 调度器重构的结果：Scheduler 管帧调度策略，MessageQueue 管线程消息循环。
2. **循环体不止"等消息"**。每次 `pollOnce(-1)` 阻塞前都调用 `IPCThreadState::flushCommands()`——这是 Binder 与 Looper 混合线程模型的关键同步点，也是本主题与 Binder 线程池文档的交点。

一句话定位：**这段循环是 SF 主线程的最终归宿——`main()` 一路调用到这里后永久交出控制权，进程靠 VSync 回调唤醒它，驱动一帧帧的 commit/composite/present。**

---

## 二、总览：从 main 到永久循环

### 2.1 调用链全景

```mermaid
sequenceDiagram
    participant Main as main()
    participant SF as SurfaceFlinger
    participant Sch as Scheduler
    participant MQ as MessageQueue(Looper)
    participant VSync as VSyncDispatch
    participant IPC as IPCThreadState

    Main->>SF: flinger->run()
    SF->>Sch: mScheduler->run()
    Sch->>Sch: while(true) waitMessage()
    Sch->>MQ: waitMessage() [继承]
    MQ->>IPC: flushCommands() 清空 Binder 待发命令
    MQ->>MQ: pollOnce(-1) 无限阻塞

    Note over VSync: 硬件 VSync 到来
    VSync->>MQ: vsyncCallback() 生成 VsyncId
    MQ->>MQ: dispatchFrame() 原子去重 + sendMessage
    MQ-->>MQ: pollOnce 被唤醒 (POLL_CALLBACK)
    MQ->>Sch: handleMessage → onFrameSignal(compositor,...)
    Sch->>SF: compositor.commit() → commit()
    Sch->>SF: compositor.composite() → composite()
    SF->>SF: present + fence
    Note over Sch: 回到循环顶部，继续阻塞
```

### 2.2 三层代码位置

| 层     | 文件                           | 行号      | 代码                               |
| ----- | ---------------------------- | ------- | -------------------------------- |
| 入口    | `main_surfaceflinger.cpp`    | 165     | `flinger->run()`                 |
| SF 转发 | `SurfaceFlinger.cpp`         | 585-587 | `mScheduler->run()`              |
| 永久循环  | `Scheduler/Scheduler.cpp`    | 198-202 | `while(true) waitMessage()`      |
| 循环实现  | `Scheduler/MessageQueue.cpp` | 148-166 | `flushCommands() + pollOnce(-1)` |

### 2.3 上游全景：`main()` 的八阶段启动序列

`Scheduler::run()` 不是凭空进入的——它是 `main_surfaceflinger.cpp:80-169` 完整启动序列的终点。理解这段 main，才能理解主线程带着什么状态进入永久循环。

| 阶段           |         行号 | 核心动作                                                                                                                                          | 目的                                                                 |
| ------------ | ---------: | --------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------ |
| ① 进程基础       |   `:81-87` | `signal(SIGPIPE, SIG_IGN)`、`configureRpcThreadpool(1)`、`startGraphicsAllocatorService()`                                                      | 忽略管道破裂信号；启动 HIDL RPC 池（仅 1 线程）；注册 allocator passthrough            |
| ② Binder 池参数 |      `:90` | `setThreadPoolMaxThreadCount(4)`                                                                                                              | 限制 Binder 线程上限为 4                                                  |
| ③ uclamp     |   `:93-95` | `SurfaceFlinger::setSchedAttr(true)`                                                                                                          | 提升 uclamp.min（读 `ro.surface_flinger.uclamp.min`）                   |
| ④ 池线程调度      | `:104-116` | 临时设 `SCHED_FIFO` prio 1                                                                                                                       | 让池线程继承实时策略                                                         |
| ⑤ 线程池启动      | `:119-120` | `ProcessState::self()` + `startThreadPool()`                                                                                                  | 主线程入池（详见 Binder 线程池文档）                                             |
| ⑥ 主线程调度      | `:129-141` | `createSurfaceFlinger()`、`setMinSchedulerPolicy`、`setpriority(PRIO_PROCESS, 0, PRIORITY_URGENT_DISPLAY)`、`set_sched_policy(0, SP_FOREGROUND)` | 实例化 SF；设节点最低调度策略；主线程 nice 与前台组                                     |
| ⑦ 初始化 + 服务发布 | `:144-160` | `flinger->init()`、`addService()` ×2、`startDisplayService()`、`setSchedFifo(true)`                                                              | 创建 DisplayDevice/HWC/RenderEngine；发布传统 + AIDL 双接口；主线程设 FIFO prio 2 |
| ⑧ 进入循环       |     `:165` | `flinger->run()`                                                                                                                              | 主线程交出控制权 → `mScheduler->run()` → 本文主题                              |

**关键衔接点**：

- `main_surfaceflinger.cpp:165` 的 `flinger->run()` 经 `SurfaceFlinger.cpp:585` 转发的 `mScheduler->run()`，正是本文 2.2 表中"入口 → 转发 → 永久循环"的前两级。
- `:165` 之后的 `return 0`（`:167`）永远不会执行——`Scheduler::run()` 内是无限循环。
- 服务发布（`:147`、`:155`）在 `init()`（`:144`）之后、进入循环（`:165`）之前——保证"initialize before clients can connect"，客户端能连上时 SF 已完全就绪，且主线程随后立刻进入消息循环处理这些客户端请求。

**调度策略全景**（进入循环时各线程的实际状态）：

| 线程/节点       | 策略         | 优先级                       | 设置位置                                                                       |
| ----------- | ---------- | ------------------------- | -------------------------------------------------------------------------- |
| Binder 池线程  | SCHED_FIFO | 1（min RT）                 | `:104-116` + `:119` 继承                                                     |
| SF 主线程      | SCHED_FIFO | 2                         | `setSchedFifo(true)` `:160`（`SurfaceFlinger.cpp:7035`，`kFifoPriority = 2`） |
| SF 主线程 nice | —          | `PRIORITY_URGENT_DISPLAY` | `:139`                                                                     |
| SF 节点最低策略   | SCHED_FIFO | 1                         | `setMinSchedulerPolicy` `:135`                                             |
| HIDL RPC 线程 | 继承默认       | —                         | `configureRpcThreadpool(1)` `:84`                                          |

**设计逻辑**：合成主线程（prio 2）> Binder 池线程（prio 1）> 普通线程；SF 节点设最低策略兜底。主线程以最高实时优先级进入 `Scheduler::run()` 的消息循环，保证 VSync 唤醒后的 commit/composite 不被抢占。

**双接口服务发布**（`:147`、`:155`，Android 15 架构要点）：

```cpp
// 传统 Binder 接口（ISurfaceComposer 的 C++ Binder 实现）
sm->addService(String16(SurfaceFlinger::getServiceName()), flinger, false, ...);       // :147
// 新的 AIDL 接口 gui::ISurfaceComposer（同一个 flinger 实例的门面）
sp<SurfaceComposerAIDL> composerAIDL = sp<SurfaceComposerAIDL>::make(flinger);          // :151
sm->addService(String16("SurfaceFlingerAIDL"), composerAIDL, false, ...);               // :155
```

`SurfaceComposerAIDL` 包装同一个 `sp<SurfaceFlinger>`，两个服务名并存；`FlagManager::misc1()` 控制 AIDL 接口是否也应用最低调度策略。

---

## 三、分层拆解

### 3.1 第一层：`Scheduler::run()` —— 永久阻塞，永不返回

`Scheduler.cpp:198`：

```cpp
void Scheduler::run() {
    while (true) {
        waitMessage();
    }
}
```

- 这是 `main_surfaceflinger.cpp:165` → `SurfaceFlinger.cpp:585` 的最终落点。
- SF 主线程执行到这里后永久阻塞，**永远不会回到 main 的 `return 0`**（除非进程退出）。
- 注意 `Scheduler.h:86` 的继承声明：

```cpp
class Scheduler : public IEventThreadCallback, android::impl::MessageQueue {
    using Impl = android::impl::MessageQueue;
```

因此 `waitMessage()` 绑定到 `MessageQueue::waitMessage()`，而非 Scheduler 自身方法。

### 3.2 第二层：`MessageQueue::waitMessage()` —— Binder flush + Looper 阻塞

`MessageQueue.cpp:148`：

```cpp
void MessageQueue::waitMessage() {
    do {
        IPCThreadState::self()->flushCommands();     // ① 清空 Binder 待发命令
        int32_t ret = mLooper->pollOnce(-1);         // ② 无限期阻塞
        switch (ret) {
            case Looper::POLL_WAKE:
            case Looper::POLL_CALLBACK:
                continue;                            // ③ 唤醒 → 回到顶部重新 flush+poll
            case Looper::POLL_ERROR:
                ALOGE("Looper::POLL_ERROR");
                continue;
            case Looper::POLL_TIMEOUT:
                continue;                            // 理论上不发生（-1 无超时）
            default:
                ALOGE("Looper::pollOnce() returned unknown status %d", ret);
                continue;
        }
    } while (true);
}
```

**要点 A：`flushCommands()` 为什么在这里**

`IPCThreadState.cpp:625`：

```cpp
void IPCThreadState::flushCommands() {
    if (mProcess->mDriverFD < 0) return;
    talkWithDriver(false);
    // flush 可能触发 post-write 引用计数递减，进而把 BC_RELEASE/BC_DECREFS
    // 排入 mOut，所以需要再 flush 一次。
    if (mOut.dataSize() > 0) talkWithDriver(false);
    if (mOut.dataSize() > 0) ALOGW("mOut.dataSize() > 0 after flushCommands()");
}
```

SF 主线程同时承担 Binder 服务职责（客户端 `setTransactionState`、`createLayer` 等经 Binder 池线程调用后，回复命令会缓存在主线程的 `IPCThreadState.mOut`）。**每次进入阻塞前 flush，确保这些回复不会积压**。这是"Binder 线程池 + Looper 主线程"混合模型的核心同步点。

**要点 B：`pollOnce(-1)` 无限等待**

超时值 -1 表示线程挂起直到有 fd 事件或消息。任何唤醒（POLL_WAKE / POLL_CALLBACK）都会 `continue` 回到循环顶部，先 flush 再 poll——保证每次处理完消息后 Binder 状态都是干净的。

### 3.3 第三层：唤醒源之一 —— VSync 回调链

消息来源的主路径（全部在 `MessageQueue.cpp`）：

**① VSync 注册**（`onNewVsyncScheduleLocked`，`:113`）：

```cpp
mVsync.registration = std::make_unique<scheduler::VSyncCallbackRegistration>(
        std::move(dispatch),
        std::bind(&MessageQueue::vsyncCallback, this, _1, _2, _3),
        "sf");
```

把 `vsyncCallback` 注册为 `VSyncDispatch` 的回调（线程名 "sf"）。`initVsyncInternal`（`:77`）是初始化入口，`onNewVsyncSchedule`（`:92`）在刷新率变化时重建注册——后者特意在锁外析构旧 registration，注释解释了避免与 timer 回调线程死锁。

**② VSync 回调**（`vsyncCallback`，`:58`）：

```cpp
void MessageQueue::vsyncCallback(nsecs_t vsyncTime, nsecs_t targetWakeupTime, nsecs_t readyTime) {
    mVsync.value = (mVsync.value + 1) % 2;              // 调试用翻转标记
    const auto expectedVsyncTime = TimePoint::fromNs(vsyncTime);
    { std::lock_guard lock(mVsync.mutex);
      mVsync.lastCallbackTime = expectedVsyncTime;
      mVsync.scheduledFrameTimeOpt.reset(); }
    const auto vsyncId = VsyncId{mVsync.tokenManager->generateTokenForPredictions(
            {targetWakeupTime, readyTime, vsyncTime})};  // FrameTimeline token
    mHandler->dispatchFrame(vsyncId, expectedVsyncTime);
}
```

`vsyncId` 由 `TokenManager` 为三个预测时间生成，贯穿整帧的 FrameTimeline 统计。

**③ 投递消息**（`Handler::dispatchFrame`，`:32`）：

```cpp
void MessageQueue::Handler::dispatchFrame(VsyncId vsyncId, TimePoint expectedVsyncTime) {
    if (!mFramePending.exchange(true)) {               // 原子去重
        mVsyncId = vsyncId;
        mExpectedVsyncTime = expectedVsyncTime;
        mQueue.mLooper->sendMessage(sp<MessageHandler>::fromExisting(this), Message());
    }
}
```

`mFramePending.exchange(true)` 保证同一时刻只有一个待处理帧消息——若上一帧尚未处理，新的 VSync 不会重复入队，防止消息堆积。

**④ 唤醒并分发**（`Handler::handleMessage`，`:44`）：

```cpp
void MessageQueue::Handler::handleMessage(const Message&) {
    mFramePending.store(false);
    mQueue.onFrameSignal(mQueue.mCompositor, mVsyncId, mExpectedVsyncTime);
}
```

`sendMessage` 唤醒 `pollOnce`，Looper 回调 `handleMessage`，进而调用纯虚 `onFrameSignal`——由 `Scheduler::onFrameSignal`（`Scheduler.cpp:204`）实现，最终触发 `compositor.commit()`（`:242`）与 `composite()`，即前面显示链路文档的核心内容。

### 3.4 第四层：唤醒源之二 —— 主动预约帧 `scheduleFrame()`

`MessageQueue.cpp:191`：

```cpp
void MessageQueue::scheduleFrame(Duration workDurationSlack) {
    std::lock_guard lock(mVsync.mutex);
    const auto workDuration = Duration(mVsync.workDuration.get() - workDurationSlack);
    mVsync.scheduledFrameTimeOpt =
            mVsync.registration->schedule({.workDuration = workDuration.ns(),
                                           .readyDuration = 0,
                                           .lastVsync = mVsync.lastCallbackTime.ns()});
}
```

这不是等 VSync 被动到来，而是**主动向 VSyncDispatch 预约一个回调**。上游入口是 `SurfaceFlinger::scheduleCommit`（`SurfaceFlinger.cpp:2241`）：

```cpp
void SurfaceFlinger::scheduleCommit(FrameHint hint, Duration workDurationSlack) {
    if (hint == FrameHint::kActive) mScheduler->resetIdleTimer();
    mPowerAdvisor->notifyDisplayUpdateImminentAndCpuReset();
    mScheduler->scheduleFrame(workDurationSlack);
}
```

**典型触发场景**：`SurfaceFlinger.cpp:2652` 检测到 `didMissFrame()` 时（`:2686` 调 `scheduleCommit`），或 `:4301` 事务提交后需要重绘。预约的回调仍走 `vsyncCallback → dispatchFrame → pollOnce 唤醒`同一路径。


### 3.5 第五层：完整闭环

```
[被动] 硬件 VSync → vsyncCallback(:58) ─┐
                                        ├→ dispatchFrame(:32) → sendMessage(:37) → pollOnce 唤醒
[主动] scheduleFrame(:191) → 预约 VSync ┘
                                        ↓
        handleMessage(:44) → onFrameSignal(Scheduler.cpp:204)
        → compositor.commit()(:242) → SF::commit(:2645) → updateLayerSnapshots(:2461)
        → SF::composite(:2788) → CE 策略协商 → HWC present
                                        ↓
        回到 waitMessage 顶部：flushCommands → pollOnce(-1) 继续阻塞
```

---

## 四、速查表

### 4.1 核心方法索引

| 方法                                 | 文件（工作区相对路径）                                                                  | 行号     | 作用                     |
| ---------------------------------- | ---------------------------------------------------------------------------- | ------ | ---------------------- |
| `main()`                           | `platform_frameworks_native/services/surfaceflinger/main_surfaceflinger.cpp` | 80-169 | 进程启动全景                 |
| `flinger->run()`                   | 同上                                                                           | 165    | 进入消息循环的调用点             |
| `setSchedFifo()`                   | `platform_frameworks_native/services/surfaceflinger/SurfaceFlinger.cpp`      | 7035   | 主线程设 FIFO prio 2       |
| `SurfaceFlinger::run()`            | 同上                                                                           | 585    | 转发到 Scheduler          |
| `Scheduler::run()`                 | `platform_frameworks_native/services/surfaceflinger/Scheduler/Scheduler.cpp` | 198    | 永久循环入口                 |
| `Scheduler::onFrameSignal()`       | 同上                                                                           | 204    | 帧信号 → commit/composite |
| `compositor.commit()` 调用           | 同上                                                                           | 242    | 回调 SF::commit          |
| `MessageQueue::waitMessage()`      | `.../Scheduler/MessageQueue.cpp`                                             | 148    | flush + pollOnce       |
| `Handler::dispatchFrame()`         | 同上                                                                           | 32     | 原子去重投递                 |
| `Handler::handleMessage()`         | 同上                                                                           | 44     | 唤醒后分发                  |
| `vsyncCallback()`                  | 同上                                                                           | 58     | VSync → VsyncId        |
| `onNewVsyncScheduleLocked()`       | 同上                                                                           | 113    | 注册 VSync 回调            |
| `scheduleFrame()`                  | 同上                                                                           | 191    | 主动预约帧                  |
| `IPCThreadState::flushCommands()`  | `libs/binder/IPCThreadState.cpp`                                             | 625    | 清空 Binder mOut         |
| `SurfaceFlinger::scheduleCommit()` | `.../SurfaceFlinger.cpp`                                                     | 2241   | 预约帧的上游                 |
| `SurfaceFlinger::run()`            | 同上                                                                           | 585    | main → scheduler 转发    |

### 4.2 常见误解对照

| 误解                              | 事实                                                       |
| ------------------------------- | -------------------------------------------------------- |
| `run()` 是简化伪代码                  | AOSP 15 真实实现就是 `while(true) waitMessage()` 三行            |
| `waitMessage()` 是 Scheduler 的方法 | 继承自 `android::impl::MessageQueue`（`Scheduler.h:86`）      |
| 循环只是等 VSync                     | 还要每次 flush Binder 命令；且有 VSync 被动 + scheduleFrame 主动两种唤醒源 |
| `pollOnce(-1)` 会超时退出            | -1 表示无限等待，只有 fd 事件/消息唤醒                                  |
| 多个 VSync 会堆积消息                  | `mFramePending.exchange(true)` 原子去重                      |

---

## 五、调试验证

| 目的        | 命令 / 工具                                       | 观察点                                                   |
| --------- | --------------------------------------------- | ----------------------------------------------------- |
| 线程阻塞状态    | `adb shell ps -T -p $(pidof surfaceflinger)`  | 主线程状态（S/轮询）                                           |
| 帧信号时序     | Perfetto `gfx` + `SurfaceFlinger` track       | `VSYNC-sf` → `onFrameSignal` → `commit` → `composite` |
| 掉帧检测      | `dumpsys SurfaceFlinger --latency`            | `didMissFrame` 触发的额外 scheduleCommit                   |
| Binder 积压 | `logcat -s IPCThreadState`                    | `mOut.dataSize() > 0 after flushCommands()` 告警        |
| Looper 异常 | `logcat -s MessageQueue`                      | `Looper::POLL_ERROR`                                  |
| 帧预约       | `grep -n "scheduleCommit" SurfaceFlinger.cpp` | 全仓库 12 处调用点                                           |

---

## 六、踩坑清单

1. **路径前缀**：本工作区 native 是平铺单仓，用 `platform_frameworks_native/services/surfaceflinger/Scheduler/...`，不要带 `frameworks/native/`。
2. **继承关系易错**：`waitMessage`、`scheduleFrame`、`onFrameSignal` 分属 MessageQueue / Scheduler 两个类，grep 时别找错文件——`waitMessage` 在 `MessageQueue.cpp:148`，不在 `Scheduler.cpp`。
3. **`flushCommands` 不可省**：若在定制中改写 `waitMessage` 去掉 flush，Binder 回复会积压，表现为客户端调用卡顿/ANR。
4. **原子去重的副作用**：`dispatchFrame` 去重意味着高频 VSync 下只会处理最新一帧——若合成耗时超过一帧，不能指望消息队列"补帧"。
5. **VSync 注册析构死锁**：`onNewVsyncSchedule` 必须在锁外析构旧 registration（`:92-108` 注释详述），照搬代码时勿改动此顺序。
6. **CRLF 污染**：改动这些源码前先 `git config core.autocrlf false`，否则 `git diff` 会被伪差异淹没。

---

## 附：核查命令清单

```bash
SF="C:/D/android_project/aosps/platform_frameworks_native/services/surfaceflinger"
SCH="$SF/Scheduler"
BINDER="C:/D/android_project/aosps/platform_frameworks_native/libs/binder"

# main 启动全景
grep -nE "ProcessState|startThreadPool|createSurfaceFlinger|flinger->(init|run)|addService|setSchedFifo" "$SF/main_surfaceflinger.cpp"

# 循环入口与帧信号
grep -nE "Scheduler::(run|onFrameSignal)|compositor.commit" "$SCH/Scheduler.cpp"

# 消息循环
grep -nE "MessageQueue::(waitMessage|vsyncCallback|scheduleFrame|onNewVsyncScheduleLocked)|Handler::(dispatchFrame|handleMessage)" "$SCH/MessageQueue.cpp"

# 继承关系
grep -n "class Scheduler" "$SCH/Scheduler.h"

# Binder flush
grep -n "IPCThreadState::flushCommands" "$BINDER/IPCThreadState.cpp"
```
