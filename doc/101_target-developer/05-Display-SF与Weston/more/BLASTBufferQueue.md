# BLASTBufferQueue（BBQ）源码剖析

**结论先行**：BLASTBufferQueue（下称 BBQ，Android 12 引入）的核心目的只有一句——**把"buffer 提交"与"SurfaceControl 事务（位置/尺寸/变换/crop 等）"合并进同一笔事务，一次性原子提交给 SurfaceFlinger**，从而消除旧架构中两者分两次 Binder 上报导致的帧错位（buffer 变了但 geometry 还是上一帧），并顺带把背压与 buffer 生命周期收归客户端控制。

> 源码基线：native 侧 `platform_frameworks_native/libs/gui/BLASTBufferQueue.cpp`（本机 AOSP 15 树，1477 行；行号以 15 实测为准，见下方对照表）。Java 侧 `frameworks_base_15/framework15/graphics/java/android/graphics/BLASTBufferQueue.java`。机制上 14/15/16 同构，仅行号随版本偏移。
>
> **AOSP15 行号对照表**（15 树实测，正文若写 16.0 值按此映射）：
>
> | 锚点 | 16.0 实测 | AOSP15 |
> |------|-----------|--------|
> | `BLASTBufferItemConsumer` 创建（initialize 区） | `:230-235` | `:200-205` |
> | `setFrameAvailableListener(this)` | `:243` | `:220` |
> | `BufferReleaseChannel::open` | `:240` | `:240` |
> | `mQueuedBufferTrace`（Perfetto 标签） | `:241` | `:218` |
> | `setDequeueTimeout(MAX)` | `:238` | `:212` |
> | `setMaxDequeuedBufferCount(2)` | `:261` | `:272` |
> | `eEnableBackpressure` 置位 | `:323` | `:299-300` |
> | 头文件 one-way 注释 | `:330-331` | `.h:308` |
> | `transactionCallback` | `:416` | `:394` |
> | `acquireNextBufferLocked` 定义 | `:590` | `:565` |
> | `acquireBuffer()` 调用 | `:623` | `:598/:754` |
> | `t->setBuffer()` + geometry | `:690-710` | `:664-690` |
> | `mSyncTransaction` 复用（getAndClearBuffer） | `:777-781` | `:777-781` |
> | `t->setApplyToken(mApplyToken).apply(false, true)` | `:749` | `:725` |
> | `makeReleaseBufferCallbackThunk` | `:676` | `:463` |
> | `releaseBufferCallback` | `:112` | `:479` |
> | `onFrameAvailable` | `:794` | `:764` |
> | `syncNextTransaction` | `:902` | `:872` |
> | `stopContinuousSyncTransaction` | `:911` | `:892` |
> | `mergePendingTransactions` | `:1075` | `:1056` |
> | `BBQBufferQueueCore` 定义 | `:1338` 区 | `:1163` |
> | `BBQBufferQueueProducer::connect`（异步 listener） | `:1236` | `:1194` |
> | `BBQBufferQueueProducer::query` | `:1271` | `:1228` |
> | `waitForBufferRelease` | `:1279` | `:1232` |
> | `BufferReleaseReader::readBlocking` | `:1294` | `:1415` |
> | `releaseBufferCallback`（Backpressure 回收） | `:1308` | `:479-488` |
> | `createBufferQueue` | `:1329` | `:1272` |
> | 三件套创建（Core/Producer/Consumer + setAllowExtraAcquire） | `:1338/1341/1346/1347` | `:1278/1284/1288/1289` |
> | `AsyncProducerListener` | `:1242` | `:1134-1139` |

---

## 一、它要解决什么（旧架构的病根）

旧路径：`Surface.queueBuffer()` → BufferQueue → SurfaceFlinger 的 `GLConsumer/Layer` 去 acquire；与此同时，客户端**另发一笔** `SurfaceControl.Transaction` 改 geometry。问题有三：

1. **两次独立的 Binder 事务**，buffer 与 geometry 可能在不同 vsync 生效 → 缩放/旋转时抖动、撕裂。
2. **事务是异步的**（one-way），客户端无法知道 buffer 何时被 latch，做不了精确同步。
3. **背压不可控**：BufferQueue 满了之后的行为由 SF 端决定，客户端难以按自身节奏节流。

---

## 二、BBQ 的实现手段（源码可验证）

| 目的             | 关键方法 / 位置                                              | 机制                                                         |
| ---------------- | ------------------------------------------------------------ | ------------------------------------------------------------ |
| 本地消费者       | `BLASTBufferQueue.cpp:230-246`                               | 进程内 `createBufferQueue()`，`BLASTBufferItemConsumer` 作为消费者，`setFrameAvailableListener(this)` 回连自己 |
| 收 buffer 进事务 | `acquireNextBufferLocked()` `:590`                           | `acquireBuffer()` 拿到 `BufferItem`（`:623`），把 buffer 塞进 `Transaction::setBuffer()`（`:690`），连同 dataspace/HDR/damage/transform/crop（`:692-710`） |
| 合并 geometry    | `mergePendingTransactions()` `:1075`                         | 按 `frameNumber` 把客户端排队的 `SurfaceControl.Transaction` 合并进同一笔事务（`:1084 t->merge()`）——**这就是"原子"的实现** |
| 一次提交         | `:749` `t->setApplyToken(mApplyToken).apply(false, true)`    | 用专属 apply token、one-way Binder 提交，保证顺序且不阻塞客户端线程（头文件 `:330-331` 注释） |
| 帧同步           | `syncNextTransaction()` `:902` / `onFrameAvailable()` `:794` | 提供回调，让 WMShell 等调用方在"buffer 已加入事务"时注入自己的事务，实现同步事务 |
| 背压             | `updateBufferReleaseProducer()` → `:323 eEnableBackpressure`，`:238 setDequeueTimeout(MAX)`，`:261 setMaxDequeuedBufferCount(2)` | 渲染侧 dequeue 会阻塞，倒逼按 SF 消费节奏生产                |
| 生命周期         | `makeReleaseBufferCallbackThunk()` `:676`、`releaseBufferCallback()` `:112` | buffer 被 SF 释放后回调客户端，配合 `mSubmitted`（`:654`）管理已提交 buffer |

流程骨架：

```
生产者 queueBuffer → onFrameAvailable(:794)
   → acquireNextBufferLocked(:590)
        → acquireBuffer(:623)
        → Transaction.setBuffer + geometry(:690-710)
        → mergePendingTransactions(:1075)   ← buffer 与窗口事务合一
        → apply(:749)  → SurfaceFlinger 一次 latch
   → SF latch 完成 → transactionCallback(:416) / releaseBufferCallback(:112)
```

---

## 三、目的的本质：从"两个对象两次上报"到"一个对象一次上报"

BBQ 相当于在客户端进程里放了一个**适配器**：对外暴露 `IGraphicBufferProducer`（`getIGraphicBufferProducer()` `:91`）伪装成普通 Surface 给 RenderThread 用；对内把消费者拿到的 buffer 翻译成一笔事务。于是：

- **一致性**：buffer 与 transform/crop/destination frame 在同一事务里，天然不会错位；
- **低延迟**：省掉客户端→SF 的额外 Binder 往返，acquire 在本地完成；
- **可同步**：`syncNextTransaction` 让窗口动画、截图、Wallpaper 等需要"帧级同步"的场景有了确定锚点（Java 侧 `nativeSyncNextTransaction` `BLASTBufferQueue.java:37`）；
- **可节流**：背压 + release callback 让"生产过快"变成可控阻塞，而不是无界堆积。

---

## 四、速查表

| 你关心的点       | 看哪里                                                       |
| ---------------- | ------------------------------------------------------------ |
| 一句话目的       | 本文结论 + `BLASTBufferQueue.cpp:690,746,749`                |
| 为什么不会帧错位 | `mergePendingTransactions()` `:1075`                         |
| 背压怎么来的     | `:238,261,323`                                               |
| 同步事务怎么用   | `syncNextTransaction()` `:902`，Java `:37`                   |
| 调试 trace       | `BBQ_TRACE` 宏 `:130`，Perfetto 里搜 `QueuedBuffer - <name>BLAST#<id>`（`:241`） |

---

**结论先行**：BufferQueue 与 BLASTBufferQueue 是**嵌套合作**关系——BBQ 内部完整创建了一套 BufferQueue（`core + producer + consumer`），BufferQueue 负责"buffer 状态机 + fence"这段标准流程，BBQ 负责在 BufferQueue 的消费者回调点（`onFrameAvailable`）**劫持 buffer 并翻译成 SurfaceFlinger 事务**。两者不是并列，而是"BBQ 包着 BufferQueue"。

## 完整调用链（App 一帧的旅程）

```
【1】初始化：BBQ 内部造出一套 BufferQueue
BLASTBufferQueue::initialize() [BLASTBufferQueue.cpp:228]
  └─ createBufferQueue() [:1329]
       ├─ open BufferReleaseChannel                  [:1334-1336]  背压通道
       ├─ sp<BBQBufferQueueCore>::make()              [:1338]  ← 改造过的 Core
       ├─ sp<BBQBufferQueueProducer>::make()          [:1341]  ← 改造过的 Producer
       └─ sp<BufferQueueConsumer>::make()             [:1346]  ← 标准 Consumer
            └─ setAllowExtraAcquire(true)             [:1347]
  └─ BLASTBufferItemConsumer(..., listener=this)      [:231-235]  ← BBQ 自消费
       └─ setFrameAvailableListener(BBQ)              [:243]  回调接回自己
```

```
【2】生产端：RenderThread 画一帧（走的是 BBQ 改造过的 Producer）
Surface.queueBuffer()  →  IGraphicBufferProducer
  └─ BBQBufferQueueProducer::queueBuffer()           [继承 BufferQueueProducer]
       ├─ 标准 BufferQueue 状态机: FREE→DEQUEUED→QUEUED
       │    （BufferQueueCore / BufferQueueProducer 原生逻辑）
       └─ listener 回调被改成 AsyncProducerListener   [:1242] 避免死锁
  └─ dequeueBuffer 无可用槽时 → waitForBufferRelease():1279
       └─ BufferReleaseReader::readBlocking()        [:1294]  ← 背压：阻塞渲染线程
            └─ releaseBufferCallback()               [:1308] 回收已 latch 的 buffer
```

```
【3】消费端：buffer 到达，BBQ 劫持（合作的核心接缝）
BufferQueueProducer::queueBuffer() 通知 frame available
  └─ BLASTBufferItemConsumer::onFrameAvailable()
       └─ BLASTBufferQueue::onFrameAvailable()        [:794]  ← 跳回 BBQ
            └─ acquireNextBufferLocked()              [:590]
                 ├─ BufferQueueConsumer::acquireBuffer()[:623]  QUEUED→ACQUIRED
                 │    （这里用的就是第 1 步造的 BufferQueue consumer）
                 ├─ Transaction::setBuffer()          [:690]  buffer+fence 进事务
                 ├─ setDataspace/crop/transform...    [:692-710]
                 ├─ mergePendingTransactions()        [:746,1075]  合入窗口事务
                 └─ Transaction.apply(oneWay)         [:749]  → SurfaceFlinger
```

```
【4】SurfaceFlinger 侧
  └─ latch buffer → 合成 → 显示
  └─ release fence 信号 → BufferReleaseChannel
       └─ 回到【2】的 waitForBufferRelease，槽位释放，ACQUIRED→FREE
```

## 合作的本质分工

| 环节                          | 谁负责                                        | 源码依据                                                   |
| ----------------------------- | --------------------------------------------- | ---------------------------------------------------------- |
| buffer 槽位分配 / 状态机      | **BufferQueue**（Core+Producer+Consumer）     | `:1338,1341,1346` 三件套照常创建                           |
| fence 同步（acquire/release） | **BufferQueue**                               | `BufferItem.mFence` → dup 进事务（`:677-678`）             |
| 消费者在哪                    | **BBQ 决定**——放在 App 本地（旧路径在 SF 侧） | `:231-235`                                                 |
| buffer → 事务翻译             | **BBQ**                                       | `onFrameAvailable():794` + `acquireNextBufferLocked():590` |
| geometry 合并                 | **BBQ**                                       | `mergePendingTransactions():1075`                          |
| 背压阻塞                      | **BBQ** 扩展 Producer                         | `waitForBufferRelease():1279` + ReleaseChannel             |

## 关键改造点（BBQ 对 BufferQueue 做了什么手脚）

1. **换 Core**：`BBQBufferQueueCore`（`:1338`）而非标准 Core，接入 `BufferReleaseReader` 实现背压。
2. **换 Producer**：`BBQBufferQueueProducer`（`:1341`）继承标准 Producer，只覆写 `connect`（异步 listener，`:1236`）、`query`（`:1271`）、`waitForBufferRelease`（`:1279`），其余 `queueBuffer`/`dequeueBuffer` **完全复用父类**——这就是"状态机不变"。
3. **Consumer 留在本地**：`BLASTBufferItemConsumer` 消费后不送给 SF，而是回调 BBQ 转成事务。

一句话记忆：**BufferQueue 管"buffer 怎么流转"，BBQ 管"流转到终点后怎么变成一次屏幕提交"**；接缝就在 `onFrameAvailable()` 这一行回调。

