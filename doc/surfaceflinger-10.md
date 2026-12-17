本地已有源码树；我先确认其中的 Android 10 SurfaceFlinger 版本。

已找到本地的 Android 10 源码树（`cells-android10`），现在直接在其中核对消息投递链路中的源码。

行号以本机 Android 10 源码树 `C:\D\android_project\cells-android10` 为准（该树带中文注释，行号与纯 AOSP `android-10.0.0_r1` 略有偏移）。

## 结论

Android 10 里 `SurfaceFlinger::onMessageReceived(int32_t what)` 没有"外部发件人"。SF 主线程就是一个 `Looper` 循环，能进 `onMessageReceived` 的只有两种 Looper 消息：

| what                       | 值   | 谁 sendMessage                                               | 含义                                       |
| -------------------------- | ---- | ------------------------------------------------------------ | ------------------------------------------ |
| `MessageQueue::INVALIDATE` | 0    | `Handler::dispatchInvalidate()`，由 VSYNC 事件经 BitTube 的 fd 回调触发 | 处理事务 + latch 新 buffer，决定要不要刷新 |
| `MessageQueue::REFRESH`    | 1    | `Handler::dispatchRefresh()`，几乎总是 INVALIDATE 处理完自己投的 | 走完整合成 + HWC present                   |

唯一直接调用 `onMessageReceived` 的地方是 `impl::MessageQueue::Handler::handleMessage()`（[MessageQueue.cpp:70-81](file:///C:/D/android_project/cells-android10/frameworks/native/services/surfaceflinger/Scheduler/MessageQueue.cpp#L70)）。WMS/应用/HWC/EventThread 都不直接调它，它们只做"置事务标志 + 调 `invalidate()` 预约下一个 VSYNC"。

## 1. 主线程收消息的骨架

- 构造：`mEventQueue(mFactory.createMessageQueue())`（SurfaceFlinger.cpp:282）；`onFirstRef()` → `mEventQueue->init(this)`（408-412）→ 创建 `new Looper(true)` 和 `new Handler(*this)`（MessageQueue.cpp:88-92）。
- `main()`：`flinger->init()`（main_surfaceflinger.cpp:128）→ `flinger->run()`（1493-1497）→ `waitMessage()`（MessageQueue.cpp:126-146）→ `mLooper->pollOnce(-1)`。
- `Handler::handleMessage(const Message&)`（70-81）：`case INVALIDATE/REFRESH` 都只是清掉 pending 位后 `mQueue.mFlinger->onMessageReceived(message.what)`。
- 去重：`dispatchInvalidate()/dispatchRefresh()`（64-68 / 55-59）用 `android_atomic_or` 操作 `mEventMask`（MessageQueue.h:103），已有同类型 pending 就**不重复** `sendMessage`；`handleMessage` 里先 `atomic_and(~bit)` 再回调。
- 关键区分（MessageQueue.cpp:158-164）：

```cpp
void MessageQueue::invalidate() {
    mEvents->requestNextVsync();   // 只是向 EventThread 预约下一个 VSYNC，不发 Looper 消息
}
void MessageQueue::refresh() {
    mHandler->dispatchRefresh();   // 立刻 sendMessage(mHandler, Message(REFRESH))
}
```

所以 INVALIDATE 是"VSYNC 到了才产生"的副作用，REFRESH 是同步塞进 Looper 消息队列的。

## 2. INVALIDATE 的"发件人"：`"sf"` EventThread 送来的 VSYNC

1. 注册 fd（SF::init，644-653）：`mScheduler->createConnection("sf", …)` 建一条带 sf 相位偏移的 EventThread 连接，`mEventQueue->setEventConnection(mScheduler->getEventConnection(mSfConnectionHandle))` → `mEvents->stealReceiveChannel(&mEventTube)`（把 `EventThreadConnection` 的 BitTube 接收端拿过来，EventThread.cpp:131-134）+ `mLooper->addFd(mEventTube.getFd(), 0, Looper::EVENT_INPUT, cb_eventReceiver, this)`（MessageQueue.cpp:112-121）。
2. 预约 vsync：任意线程调 `invalidate()` → `mEvents->requestNextVsync()`（EventThread.cpp:141-144）→ `EventThread::requestNextVsync`（257-268）：`connection->vsyncRequest == None` 时置 `Single` 并 `mCondition.notify_all()`，纯异步置位。
3. EventThread 线程（线程名 `"sf"`，`SCHED_FIFO`，EventThread.cpp:176-194）的 `threadMain`（312-403）：`onVSyncEvent()`（290-296）把 VSYNC 推入 `mPendingEvents`；`shouldConsumeEvent()`（414-420）对 `Single` 消费一次并复位为 `None`；`dispatchEvent()`（432-450）→ `EventThreadConnection::postEvent()`（146-149）→ `DisplayEventReceiver::sendEvents(&mChannel)` 写入 BitTube。
4. SF 主线程 `pollOnce` 被 fd 唤醒 → `cb_eventReceiver`（166-169）→ `eventReceiver`（171-185）：读出 `DisplayEventReceiver::Event`，遇 `DISPLAY_EVENT_VSYNC` 就 `mHandler->dispatchInvalidate()`（179）→ `sendMessage(Handler, Message(INVALIDATE))`。注意这里是"再发一条 Looper 消息"，而不是在 fd 回调里直接调 `onMessageReceived`；`pollOnce` 回来后由消息队列按序派发到 `Handler::handleMessage` → `onMessageReceived(INVALIDATE)`。

## 3. VSYNC 源头：HWC + DispSync

- 硬 VSYNC：HWC2 的 `ComposerCallbackBridge`（[HWC2.cpp:63-90](file:///C:/D/android_project/cells-android10/frameworks/native/services/surfaceflinger/DisplayHardware/HWC2.cpp#L63)，`onVsync` 在 82-86）→ `SurfaceFlinger::onVsyncReceived`（1515-1539，hwbinder 线程）→ `getHwComposer().onVsync(...)` → `mScheduler->addResyncSample`（[Scheduler.cpp:302-317](file:///C:/D/android_project/cells-android10/frameworks/native/services/surfaceflinger/Scheduler/Scheduler.cpp#L302)）→ `DispSync::addResyncSample`（DispSync.cpp:547 起）校准周期/相位模型。**这条不是消息，只是喂模型**。
- 软 VSYNC：`DispSyncThread::threadLoop`（[DispSync.cpp:133-210](file:///C:/D/android_project/cells-android10/frameworks/native/services/surfaceflinger/Scheduler/DispSync.cpp#L133)）按模型算下一个事件时刻 → `fireCallbackInvocations`（424-429）→ `DispSyncSource::onDispSyncEvent`（[DispSyncSource.cpp:100-115](file:///C:/D/android_project/cells-android10/frameworks/native/services/surfaceflinger/Scheduler/DispSyncSource.cpp#L100)）→ `EventThread::onVSyncEvent` → 按各 connection 的 `vsyncRequest` 分发给 `sf`、`app` 及各应用自己的 EventThread 连接。
- 硬 VSYNC 开关：`Scheduler::enableHardwareVsync/disableHardwareVsync`（227-246）→ `EventControlThread::setVsyncEnabled`（EventControlThread.cpp:51-56）→ SF 构造 Scheduler 时传入的回调 `setPrimaryVsyncEnabled`（1608-1615）`postMessageAsync(LambdaMessage)` → 主线程 `setPrimaryVsyncEnabledInternal`（1617-1629）→ `setVsyncEnabledInHWC`。这条同样是"给 SF 主线程发消息"，但走 `LambdaMessage`，不经过 `onMessageReceived`。

## 4. 谁在触发 invalidate() / refresh()

### invalidate()（预约 VSYNC → 下个 VSYNC 得到 INVALIDATE）

| 触发者                                                       | 位置                                                       | 场景                                                         |
| ------------------------------------------------------------ | ---------------------------------------------------------- | ------------------------------------------------------------ |
| `setTransactionFlags()` → `signalTransaction()`              | 3751-3759，1464-1467                                       | 只有 `fetch_or` 出现新 bit 才 `invalidate()`                 |
| ↳ `applyTransactionState()`                                  | 3981                                                       | **跨进程主入口**：客户端/WMS 经 Binder 调 `setTransactionState`（3850）；同步事务随后 `mTransactionCV.waitRelative`（3875/3912/4000）等主线程 commit |
| ↳ `createLayer` / `markLayerPendingRemovalLocked` / `updateColorMatrixLocked` / `updateVrFlinger` / `onHotplugReceived` / `createDisplay` / `destroyDisplay` / dump 1005 / `flushTransactionQueues` | 4437 / 4534 / 5270 / 1721 / 1597 / 448 / 484 / 5430 / 3778 | 图层增删、热插拔、延迟事务续约等                             |
| BufferQueue 生产者回调 → `signalLayerUpdate()`               | 1469-1472                                                  | BufferQueueLayer.cpp:312/371/483/518、BufferStateLayer.cpp:290、BufferLayer.cpp:424（`onFrameAvailable`、`latchBuffer` 等，在调用 `queueBuffer` 的 Binder 线程执行） |
| 主线程自触发 `signalLayerUpdate()`                           | 2120 / 3467 / 1808                                         | `preComposition` 有动画要下一帧；`handlePageFlip` 有 queued frame 本帧 latch 不到；INVALIDATE 背压分支 |
| 直接 `mEventQueue->invalidate()`                             | 1109 / 5742                                                | `performSetActiveConfig`；`repaintEverythingForHWC` ← `onRefreshReceived`（1600-1606，HWC refresh 回调，hwbinder 线程） |
| `repaintEverything()`                                        | 5735-5738                                                  | → `signalTransaction()`                                      |

### refresh()（`signalRefresh()` 1474-1477 → `mEventQueue->refresh()` → Looper 消息 REFRESH）

- 主路径：`onMessageReceived(INVALIDATE)` 结尾（1818-1830）：

```cpp
bool refreshNeeded = handleMessageTransaction();
refreshNeeded |= handleMessageInvalidate();
refreshNeeded |= mRepaintEverything;
if (refreshNeeded && Boot阶段允许) signalRefresh();
```

常规一帧 = 一条 INVALIDATE 消息里再自投一条 REFRESH 消息。
- 调试口：`onTransact` case 1006 "send empty update"（5436-5438）直接 `signalRefresh()`。

## 5. 你贴的 `commitTransaction()` 在这条链的哪一段

```
onMessageReceived(INVALIDATE)                     SurfaceFlinger.cpp:1759-1832
  ├─ populateExpectedPresentTime / frameMissed 统计
  ├─ performSetActiveConfig()                     1801（换刷新率直接 break）
  ├─ updateVrFlinger()
  ├─ handleMessageTransaction()                   1843-1873
  │     peekTransactionFlags() + flushTransactionQueues()
  │     └─ handleTransaction(eTransactionMask)    1861 → 定义 2668
  │            handleTransactionLocked(flags)     2958
  │            …
  │            commitInputWindowCommands(); commitTransaction();   ← 3090，全文件唯一调用点
  ├─ handleMessageInvalidate()                    1933 → handlePageFlip() latch buffer
  ├─ updateCursorAsync() / updateInputFlinger()
  └─ refreshNeeded → signalRefresh()              1829
```

`commitTransaction()` 定义在 3178-3225，对应你贴的代码，做三件事：
1. 清理 `mLayersPendingRemoval`（记录 buffering stats、已 removed 的 layer 释放 buffer、无 parent 的进 `mOffscreenLayers`）；
2. `mAnimCompositionPending = mAnimTransactionPending;`
3. `withTracingLock` 内 `mDrawingState = mCurrentState`、`commitChildList()`、清 `mOffscreenLayers`、`commitOffscreenLayers()`；
4. 末尾 `mTransactionPending = false; mAnimTransactionPending = false; mTransactionCV.broadcast();` —— 唤醒卡在 `setTransactionState/applyTransactionState` 里等同步事务的 Binder 线程（3875/3912/4000）。

之后 REFRESH 消息进来：`handleMessageRefresh()`（1879-1928）→ `preComposition` → `rebuildLayerStacks` → `calculateWorkingSet` → `beginFrame/prepareFrame/doComposition` → `postFrame` → `postComposition` → `mVsyncModulator.onRefreshed`。

## 6. 常规一帧时序图

```mermaid
sequenceDiagram
    participant C as 客户端/WMS (Binder线程)
    participant SF as SF主线程 Looper
    participant ET as "sf" EventThread
    participant DS as DispSyncThread
    participant HWC as HWC2 (hwbinder线程)

    C->>SF: setTransactionState → applyTransactionState → setTransactionFlags
    Note over SF: 首次置位 → signalTransaction() → mEventQueue->invalidate()
    SF->>ET: requestNextVsync (vsyncRequest=Single)
    HWC-->>SF: onVsyncReceived(ts) → addResyncSample（只校准 DispSync，非消息）
    DS->>ET: DispSync 模型到点 → onDispSyncEvent → onVSyncEvent
    ET->>SF: 写 BitTube → pollOnce 回调 eventReceiver → dispatchInvalidate() → sendMessage(INVALIDATE)
    Note over SF: Handler::handleMessage → onMessageReceived(INVALIDATE)
    SF->>SF: handleMessageTransaction → handleTransaction → commitTransaction → mTransactionCV.broadcast()
    SF-->>C: 同步事务 wait 返回
    SF->>SF: handleMessageInvalidate (latch) → refreshNeeded → signalRefresh() → sendMessage(REFRESH)
    Note over SF: Handler::handleMessage → onMessageReceived(REFRESH) → handleMessageRefresh → HWC present
```

## 7. 源码位置表

| 文件                               | 行                                 | 内容                                                         |
| ---------------------------------- | ---------------------------------- | ------------------------------------------------------------ |
| `Scheduler/MessageQueue.h`         | 80-83, 101-140                     | `INVALIDATE=0/REFRESH=1`；`impl::MessageQueue` 及私有 `Handler` |
| `Scheduler/MessageQueue.cpp`       | 55-81                              | `dispatchRefresh/dispatchInvalidate/handleMessage`（唯一调 `onMessageReceived` 处） |
| 同上                               | 88-121                             | `init`（Looper+Handler）、`setEventThread`、`setEventConnection`（`addFd` + `cb_eventReceiver`） |
| 同上                               | 126-185                            | `waitMessage`、`postMessage`、`invalidate`、`refresh`、`eventReceiver` |
| `SurfaceFlinger.h`                 | 302, 1047                          | `onMessageReceived(int32_t)` 声明、`mEventQueue`             |
| `SurfaceFlinger.cpp`               | 282, 408-412, 1493-1497            | 创建队列、`onFirstRef→init`、`run→waitMessage`               |
| 同上                               | 644-653                            | `createConnection("sf")` + `setEventConnection`              |
| 同上                               | 1464-1477                          | `signalTransaction / signalLayerUpdate / signalRefresh`      |
| 同上                               | 1759-1838                          | `onMessageReceived`（INVALIDATE / REFRESH）                  |
| 同上                               | 1843-1954                          | `handleMessageTransaction / handleMessageRefresh / handleMessageInvalidate` |
| 同上                               | 3089-3090, 3178-3225               | `commitTransaction()` 调用点与定义                           |
| 同上                               | 3751-3759, 3981, 3999-4000         | `setTransactionFlags → signalTransaction`；Binder 侧同步等待 |
| `Scheduler/EventThread.cpp`        | 131-149, 257-268, 290-296, 312-450 | `requestNextVsync`、`postEvent`、`onVSyncEvent`、`threadMain/shouldConsumeEvent/dispatchEvent` |
| `Scheduler/DispSync.cpp`           | 133-210, 424-429, 547+             | 软 vsync 生成、回调派发、`addResyncSample`                   |
| `Scheduler/DispSyncSource.cpp`     | 100-115                            | `onDispSyncEvent → EventThread::onVSyncEvent`                |
| `Scheduler/Scheduler.cpp`          | 134-164, 227-246, 302-317          | 建连接（DispSyncSource+EventThread）、硬 vsync 开关、`addResyncSample` |
| `Scheduler/EventControlThread.cpp` | 51-75                              | `setVsyncEnabled` 线程                                       |
| `DisplayHardware/HWC2.cpp`         | 63-90                              | HWC2 回调桥（onHotplug/onRefresh/onVsync）                   |

## 8. 版本差异

- 以上是 **Android 10（Q）** 形态：`onMessageReceived(int32_t what)` 是 SF 自己的私有方法，SF 不继承 `MessageHandler`，Handler 是 `impl::MessageQueue` 的私有嵌套类；`MessageQueue.*` 位于 `Scheduler/` 目录。
- 本机另一棵较新树 `aosps/platform_frameworks_native` 里这套已换形态：`MessageQueue::Handler::dispatchFrame(VsyncId, TimePoint)` → `sendMessage(Message())` → `handleMessage` → `onFrameSignal(compositor, vsyncId, expectedVsyncTime)`，`INVALIDATE/REFRESH` 两个 int 常量已不存在（`Scheduler/MessageQueue.cpp:28-46`、`MessageQueue.h:101-114`）。具体从哪个版本切换未在本机验证，引用时以目标源码树为准。

## 9. 调试

- `adb shell dumpsys SurfaceFlinger`：`Scheduler::doDump()` 会输出各连接 `EventThread::dump` 的 `state=VSync/Idle`、`VSyncState`、pending events 和 `DispSync::dump` 的模型（周期/相位/参考时间），判断卡在"没人 requestNextVsync"还是"vsync 没分发"最直接。
- `adb shell atrace -t 3 -b 65536 gfx`：代码里有 `ATRACE_NAME("requestNextVsync")`、`ATRACE_NAME("SF onVsync")`、`onMessageReceived` 的 `ATRACE_CALL`，trace 里可直接看到每条 INVALIDATE/REFRESH 的耗时与来源节奏。
- `onMessageReceived` 的入参只可能是 0 或 1；如果在这里下断点想看"谁发的"，往上追 `Handler::handleMessage` 只能分到两类——INVALIDATE（来自 VSYNC）或 REFRESH（来自 1829 的自身投递 / 5437 的调试口）。