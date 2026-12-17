# BLASTBufferQueue（BBQ）App 端专项教程

**结论先行**：App 端的 `BLASTBufferQueue` 是一个**驻留在 app 进程内的 BufferQueue 消费者适配器**。它对外伪装成普通 `Surface`/`IGraphicBufferProducer` 供 RenderThread 绘制，对内把消费者收到的 buffer 翻译成一笔 `SurfaceComposerClient::Transaction`，通过 `t->setBuffer()`（`:664`）把"画面内容"与"窗口几何"合并为一次 Binder 提交。**本教程聚焦 app 端视角**——即"生产者侧如何组织、如何同步、如何与 SF 端调度衔接"。

> **源码基线**：AOSP 15（`platform_frameworks_native/libs/gui/BLASTBufferQueue.cpp`，213 行可见实现 / 全文件 63034 bytes）与 `include/gui/BLASTBufferQueue.h`，行号均为本机 15 树实测。
>
> **与既有文档的分工**（避免同主题分叉）：
> - 本文（`BLASTBufferQueue-App端专项教程.md`）：app 端**进程归属、接口出口 `getSurface`、构造链路、两种同步模式、C++ 手法、与 Scheduler 的衔接**。
> - [`BLASTBufferQueue.md`](BLASTBufferQueue.md)：BBQ 全局剖析 + 两个深挖专题——`mergePendingTransactions`（frameNumber 门控合并器）与**背压**（BufferReleaseChannel / epoll 阻塞），含 15/16 版本行号对照表。背压与 merge 机制本文不重复，需要时跳转该文。

---

## 一、定位：BBQ 为什么在 app 端

传统 BufferQueue 的消费者在 **SF 进程**（`Layer` 持有 `GLConsumer`）；BBQ 把消费者搬到了 **app 进程**——这是理解全部代码的起点。

| 维度 | 传统路径 | BBQ（A15） |
|---|---|---|
| 消费者位置 | SF 进程的 `Layer::mBufferConsumer` | **app 进程**的 `BLASTBufferItemConsumer` |
| buffer → SF | producer `queueBuffer` 异步通知 | 本地 acquire 后 `t->setBuffer()` 随事务提交 |
| geometry 提交 | 独立 Transaction | 与 buffer **同一笔** Transaction |
| 背压控制 | SF 端决定 | app 端 `BufferReleaseChannel` + epoll 阻塞 |

构造（`:190–215`）在本地建立完整 BufferQueue 三件套：

```cpp
createBufferQueue(&mProducer, &mConsumer);            // :198 本地 producer + consumer
mBufferItemConsumer = new BLASTBufferItemConsumer(...); // :200-205 条件编译适配 15
mProducer->setDequeueTimeout(std::numeric_limits<int64_t>::max()); // :212 阻塞式 dequeue
mBufferItemConsumer->setFrameAvailableListener(this);  // :220 消费回调接回 BBQ 自己
static std::atomic<uint32_t> nextId = 0;               // :214 全局 producer id
mProducerId = nextId++;                                 // :215 用于 trace 标签去重
```

`onFirstRef()`（`:270–272`）设默认 `setMaxDequeuedBufferCount(2)`——这是背压前提。`getMaxAcquiredBufferCount` 经 `ComposerServiceAIDL` 从 SF 侧查询（`:222`），保证客户端 acquire 上限与 SF 能力一致。

---

## 二、接口出口：`getSurface()` 与 `BBQSurface`

App 拿到的不是裸 `Surface`，而是 BBQ 定制的 `BBQSurface`（`:941` 起）：

```cpp
sp<Surface> BLASTBufferQueue::getSurface(bool includeSurfaceControlHandle) {
    std::lock_guard _lock{mMutex};
    sp<IBinder> scHandle = nullptr;
    if (includeSurfaceControlHandle && mSurfaceControl) {
        scHandle = mSurfaceControl->getHandle();
    }
    return new BBQSurface(mProducer, true, scHandle, this);  // :1031
}
```

`BBQSurface : public Surface`（`:941`）关键 override：

- `allocateBuffers()`（`:952`）——起独立线程调用 `gbp->allocateBuffers(...)`，避免首次 dequeue 阻塞渲染线程。
- 持有 `sp<BLASTBufferQueue> mBbq GUARDED_BY(mMutex)`（`:944`），析构时置 `mDestroyed` 防止悬垂回调。

这就是为什么 RenderThread 感知不到 BBQ 的存在——它只看到一个标准 `ANativeWindow`。

---

## 三、核心方法链：app 提交一帧

```mermaid
sequenceDiagram
    autonumber
    participant RT as RenderThread(app)
    participant BBQ as BLASTBufferQueue(app 进程)
    participant C as BLASTBufferItemConsumer
    participant T as SurfaceComposerClient::Transaction
    participant SF as SurfaceFlinger(SF 进程)
    participant Sch as Scheduler(SF 进程)

    RT->>BBQ: dequeueBuffer / queueBuffer (经 BBQSurface)
    C->>BBQ: onFrameAvailable(:764) 本地回调
    Note over BBQ: 持锁 UNIQUE_LOCK_WITH_ASSERTION(mMutex) :770
    alt sync 模式（mTransactionReadyCallback != null）
        BBQ->>BBQ: mSyncedFrameNumbers.emplace(frameNumber) :840
        BBQ->>BBQ: acquireNextBufferLocked(mSyncTransaction) :833
        BBQ->>BBQ: addTransactionCommittedCallback :840
        BBQ->>RT: prevCallback(prevTransaction) 锁外回调 :853
        RT->>T: callback 内追加 geometry → apply()
    else 非 sync 模式
        BBQ->>BBQ: acquireNextBufferLocked(nullopt) :851
    end
    BBQ->>T: t->setBuffer(...) :664 + crop :682 + barrier :729
    T->>SF: 一次 Binder Transaction（buffer + geometry 原子）
    Note over SF,Sch: VSync 到达 → Scheduler::onFrameSignal(Scheduler.cpp:204)
    Sch->>SF: compositor.commit(:239) / composite(:277)
    SF->>C: release fence → BufferReleaseChannel → 槽位归还
```

### 3.1 `syncNextTransaction`（`:872–889`）——预约同步点

```cpp
bool BLASTBufferQueue::syncNextTransaction(
        std::function<void(Transaction*)> callback, bool acquireSingleBuffer) {
    LOG_ALWAYS_FATAL_IF(!callback, "...must not be NULL");  // :877 空回调直接 fatal
    std::lock_guard _lock{mMutex};
    if (mTransactionReadyCallback) {                        // :881 已有回调 → 拒绝
        ALOGW("Attempting to overwrite transaction callback...");
        return false;
    }
    mTransactionReadyCallback = callback;                   // :886
    mSyncTransaction = new Transaction();                   // :887
    mAcquireSingleBuffer = acquireSingleBuffer;             // :888
    return true;
}
```

它本身不做事，只是"挂号"：把 app 的回调和一笔新事务存进成员。真正的动作发生在下一帧 `onFrameAvailable`。

### 3.2 `onFrameAvailable`（`:764–857`）——劫持 buffer 的接缝

| 阶段 | 行号 | 机制 |
|---|---|---|
| 加锁 | `:769` | `UNIQUE_LOCK_WITH_ASSERTION(mMutex)`——带运行期断言的 unique_lock |
| 判定模式 | `:773` | `syncTransactionSet = mTransactionReadyCallback != nullptr` |
| 复用清理 | `:779–785` | continuous 模式下 `getAndClearBuffer` 释放上一帧 buffer 腾槽位 |
| 背压等待 | `:797/806` | `while (mNumFrameAvailable > 0) mCallbackCV.wait(_lock)` 等影子队列清空 |
| 入影子队列 | `:814` | `mNumFrameAvailable++`（注意：非真实 consumer 计数） |
| 强制 acquire | `:832` | `while (acquireNextBufferLocked(mSyncTransaction) == NO_BUFFER_AVAILABLE) mCallbackCV.wait(_lock)` |
| 提交确认 | `:840` | `addTransactionCommittedCallback` 保证 buffer 确已送 SF |
| 锁外回调 | `:853` | `if (prevCallback) prevCallback(prevTransaction)`——避免持锁执行 app 代码 |

**关键设计**：`prevCallback` 与 `prevTransaction` 先在锁内拷出、置空成员（`:845–846`），出锁后才调用（`:853`）。这与 MessageQueue 的"锁外析构旧 registration"（`MessageQueue.cpp:94–109`）是同一类死锁规避思路。

### 3.3 `acquireNextBufferLocked`（`:565–748`）——BLAST 的落点

```cpp
mBufferItemConsumer->acquireBuffer(&bufferItem, 0 /* expectedPresent */, false); // :598
auto buffer = bufferItem.mGraphicBuffer;                                          // :607
mNumAcquired++;                                                                  // :626
t->setBuffer(mSurfaceControl, buffer, fence, bufferItem.mFrameNumber,
             mProducerId, ...);                                                  // :664 ★
t->setBufferCrop(mSurfaceControl, crop);                                         // :682
t->setBufferHasBarrier(mSurfaceControl, mLastAppliedFrameNumber);                // :729
```

`★ :664` 是整篇的核心——buffer、fence、frameNumber、producerId 一并写入事务。`t` 默认为栈上 `localTransaction`（`:587`），sync 模式下才指向 `mSyncTransaction`。超过 `mMaxAcquiredBuffers + 2`（`:576`）时拒绝继续 acquire，形成第一层流控。

---

## 四、两种同步模式对照

| 维度 | sync 模式（`acquireSingleBuffer=true`，默认） | continuous 模式（`false`） |
|---|---|---|
| 设置入口 | `syncNextTransaction(cb)` | `syncNextTransaction(cb, false)` |
| 事务复用 | 单帧后清空（`:845–846`） | 复用同一 `mSyncTransaction` |
| 旧 buffer 处理 | 事务已清空，无残留 | `getAndClearBuffer` + `releaseBuffer`（`:778–784`） |
| 终止方式 | 回调后自动结束 | `stopContinuousSyncTransaction()`（`:893`） |
| 典型场景 | SurfaceView 单次 positionSync | 连续窗口动画 / Wallpaper |
| frameNumber 同步 | 每帧独立 committed callback | 靠 `mSyncedFrameNumbers` 集合追踪 |

配套方法：`clearSyncTransaction()`（`:915`）中止单次同步。`mSyncedFrameNumbers` 非空时置 `waitForTransactionCallback=true`（`:771`），`onFrameAvailable` 会先 flush 影子队列再同步（`:789–795`），确保取到**正确帧**而非旧帧。

---

## 五、与 SF 端 Scheduler 的衔接

App 端 BBQ 与上一章的 Scheduler 通过**一次 Binder 事务**对接：

| 环节 | 代码位置 | 说明 |
|---|---|---|
| SF 注入自身为 ICompositor | `SurfaceFlinger.cpp:4490` | `make_unique<Scheduler>(static_cast<ICompositor&>(*this), ...)` |
| 主线程启动 | `SurfaceFlinger.cpp:586` → `Scheduler.cpp:197` | `mScheduler->run()` → `while(true) waitMessage()` |
| VSync 驱动 | `MessageQueue.cpp:74` → `:46` | `dispatchFrame` → `handleMessage` → `onFrameSignal` |
| 帧决策 | `Scheduler.cpp:204` | `onFrameSignal`：beginFrame / commit(`:239`) / composite(`:277`) |
| 消费 BBQ 的 buffer | `SurfaceFlinger.cpp` Layer latch | 消费的正是 app 端 `:664` 挂进事务的 buffer |

一句话：**BBQ 是生产者侧的最后一道加工，Scheduler 是消费者侧的调度中枢**——前者把画面塞进事务，后者在 VSync 到来时把事务兑现成一帧。

---

## 六、C++ 手法对照表（串基础→进阶→高级学习系列）

| 手法 | 本文位置 | 对应章节 |
|---|---|---|
| `std::atomic<uint32_t>` 静态 id | `:214` | 并发基础 |
| `std::lock_guard` / `UNIQUE_LOCK_WITH_ASSERTION` | `:879` / `:769` | RAII + 锁 |
| `std::function` 回调类型擦除 | `.h:269` `mTransactionReadyCallback` | 高级：类型擦除 |
| `std::optional<Transaction*>` 参数 | `:565` `acquireNextBufferLocked` | 模板：optional 三态 |
| `GUARDED_BY(mMutex)` | `.h:176/241/333` | 编译期线程注解 |
| 条件变量 `mCallbackCV.wait(_lock)` | `:808/:834` | unique_lock 实战（你验证过的场景） |
| 锁外执行回调 | `:853` | 死锁规避范式（同 MessageQueue 锁外析构） |
| `friend class` 精准授权 | `.h:152` `BLASTBufferQueueHelper` | 访问控制 |

---

## 七、速查表

| 你关心的点 | 看哪里 |
|---|---|
| 一句话目的 | 本文结论 + `t->setBuffer` `:664` |
| app 端消费者在哪 | 构造 `:200–205` + `setFrameAvailableListener(this)` `:220` |
| RenderThread 拿到什么 | `getSurface()` `:1025` → `BBQSurface` `:941` |
| 同步事务怎么挂号 | `syncNextTransaction` `:872` |
| buffer 何时被劫持 | `onFrameAvailable` `:764` → `acquireNextBufferLocked` `:565` |
| 为什么不会帧错位 | 姊妹篇 `BLASTBufferQueue.md` 的 `mergePendingTransactions` 专题 |
| 背压怎么来的 | 姊妹篇 `BLASTBufferQueue.md` 的背压专题（epoll 9 步链路） |
| 与 SF 怎么衔接 | 本文第五章 + `Scheduler.cpp:204/239/277` |
| Perfetto trace | `BBQ_TRACE`；`QueuedBuffer - <name>BLAST#<id>`（ `:218`） |

---

## 八、调试验证

1. **确认 BBQ 在 app 端**：Perfetto 抓 `QueuedBuffer - <name>BLAST#<id>` 轨道（`mQueuedBufferTrace` 于 `:218` 构造），看其进程归属是否为你关注的 app 进程，而非 `surfaceflinger`。
2. **验证 sync 模式生效**：在 `onFrameAvailable:773` 打点观察 `syncTransactionSet`；true 时下一帧应走到 `:840` 的 committed callback。
3. **验证原子提交**：在 `t->setBuffer:664` 与 `Transaction::apply` 处同时打 trace，确认同一 frameNumber 下 buffer 与 geometry 在**一笔**事务内。
4. **C++ 可编译验证**：本教程的机制判断均可对照 `levels/` 下的 C++ demo（尤其 `ch01_unique_lock_min.cpp` 验证 `unique_lock` 的 `unlock/lock`，对应 `:808/:834` 的 `mCallbackCV.wait(_lock)`）。

---

## 九、踩坑清单

1. **`mNumFrameAvailable` 不是真实 consumer 计数**：它是 BBQ 自己维护的影子队列长度（`:814`），与 `BufferQueue` 的 available 数不同步。调试 backlog 时勿混淆。
2. **回调必须锁外执行**：`:853` 的 `prevCallback(prevTransaction)` 若改为锁内调用，app 回调里再访问 BBQ 会自锁死锁——这是刻意设计，勿"优化"。
3. **重复挂号返回 false 而非崩溃**：`syncNextTransaction:881` 发现已有 callback 时只打 warning 返回 false（`:883`），调用方必须检查返回值，否则同步静默失效。
4. **`LOG_ALWAYS_FATAL_IF(!callback)`**：`:877` 传空回调会直接 fatal，不是可恢复错误。
5. **`setDequeueTimeout(MAX)`**：`:212` 是刻意的阻塞等待（源码注释说明 adapter 在 client 进程），不要误改为有限超时。
6. **双版本行号陷阱**：姊妹篇 `BLASTBufferQueue.md` 混用 15/16 行号（其对照表首部已声明），本文纯 15 基线。交叉引用时注意区分，例如同方法 `onFrameAvailable` 本文 `:764`、该文 16.0 列 `:794`。
