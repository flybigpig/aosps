# App 帧提交：跨进程通知 SurfaceFlinger 专项（A15）

**结论先行**：Android 15 上 app 通知 SurfaceFlinger 新帧，**跨进程点不在 `queueBuffer`，而在 `Transaction::apply() → sf->setTransactionState()` 这一 Binder 调用**。

- `queueBuffer` 在普通窗口路径上**不跨进程**：BBQ 在 app 进程内自建 BufferQueue，producer 与 consumer（BBQ 自身）同进程。
- 真正的"跨进程通知"是一次 `ISurfaceComposer::setTransactionState()` Binder 调用，把 `layer_state_t`（含 buffer/crop/transform/frameTimeline）整包送到 SF。
- SF 侧 `BufferLayer` 已**不再实现 `onFrameAvailable`**（本机 grep 零匹配），旧版"回调驱动"模型被"事务驱动"取代。

> **源码基线**：AOSP 15，`platform_frameworks_native`（本机 `C:/D/android_project/aosps/platform_frameworks_native`）。所有行号均为本机实测，未依赖网络。
>
> **与既有文档的分工**（避免同主题分叉）：
> - [`BLASTBufferQueue-App端专项教程.md`](BLASTBufferQueue-App端专项教程.md)：app 端进程归属、接口出口、构造链路、两种同步模式、C++ 手法、背压/merge 机制。
> - [`BLASTBufferQueue.md`](BLASTBufferQueue.md)：BBQ 全局剖析 + `mergePendingTransactions` 与背压深挖。
> - **本文**：补上两文之间的桥——从 `Surface::queueBuffer` 到 SF `setTransactionState` 的**完整跨进程提交链**，以及与 Android 10 传统路径的版本差异。

---

## 一、全景链路

```mermaid
sequenceDiagram
    participant RT as RenderThread (App进程)
    participant BBQ as BLASTBufferQueue (App进程)
    participant BQP as BufferQueueProducer (App进程)
    participant SC as SurfaceComposerClient::Transaction
    participant SF as SurfaceFlinger (SF进程)

    RT->>BQP: Surface::queueBuffer → mGraphicBufferProducer->queueBuffer
    BQP->>BBQ: frameAvailableListener->onFrameAvailable 【进程内回调】
    BBQ->>BBQ: acquireNextBufferLocked → acquireBuffer
    BBQ->>SC: t->setBuffer(mSurfaceControl, buffer, fence, frameNumber)
    BBQ->>SC: t->setApplyToken(mApplyToken).apply(false, true)
    Note over SC: apply() 打包 Vector<ComposerState>
    SC->>SF: ★ sf->setTransactionState(...) 【Binder 跨进程】
    SF->>SF: sanitize 权限校验 → getExternalTextureFromBufferData
    SF->>SF: 封装 TransactionState → queueTransaction (lockless)
    SF->>SF: setTransactionFlags(eTransactionFlushNeeded) → 下一帧合成
```

文本链路（便于复制/检索）：

```
【App 进程】
Surface::queueBuffer                       Surface.cpp:1199 / :1331
  └─ mGraphicBufferProducer->queueBuffer   Surface.cpp:1238 / :1358   ← BBQ 本地 adapter producer
       └─ BufferQueueProducer::queueBuffer BufferQueueProducer.cpp:935
            └─ frameAvailableListener->onFrameAvailable  :1200        ← listener = BBQ 自身(:220)
                 └─ BLASTBufferQueue::onFrameAvailable   BLASTBufferQueue.cpp:764  【进程内回调】
                      └─ acquireNextBufferLocked         :565
                           ├─ mBufferItemConsumer->acquireBuffer  :598
                           ├─ t->setBuffer(mSurfaceControl, ...)  :664  ← buffer 入事务
                           └─ t->setApplyToken(mApplyToken).apply(false, true)  :725
                                │
【跨进程边界 · Binder】          │
SurfaceComposerClient::Transaction::apply  SurfaceComposerClient.cpp:1285
  └─ sf->setTransactionState(...)          :1361   ★ 唯一的跨进程提交点
                                │
【SF 进程】                      │
SurfaceFlinger::setTransactionState        SurfaceFlinger.cpp:4856
  ├─ getExternalTextureFromBufferData      :4917  (bufferData → GraphicBuffer)
  ├─ 构造 TransactionState                 :4940
  ├─ mTransactionHandler.queueTransaction   :4972  (lockless queue，非主线程亦可入队)
  └─ setTransactionFlags(eTransactionFlushNeeded, ...)  :4980  (置脏)
       └─ applyTransactionState             :4984 → layer buffer 落地
            └─ Scheduler/MessageQueue::scheduleFrame  MessageQueue.cpp:191 → VSync → refresh
```

---

## 二、分段拆解

### 2.1 App 进程内（不跨进程）

`BLASTBufferQueue.cpp:220` 的 `mBufferItemConsumer->setFrameAvailableListener(this)` 决定了 `queueBuffer(:935)` 触发的 `onFrameAvailable(:1200)` 回调落在 BBQ 自己身上。BBQ 在 `:1272` 用专用 adapter 创建 BufferQueue（`createBufferQueue` 注释：*"creates an adapter specific bufferqueue producer"*），consumer 与 producer 均在 app 进程。

关键认知：**`mGraphicBufferProducer->queueBuffer` 这里的 producer 是 BBQ 本地 adapter，不是通向 SF 的 Binder 代理**。若沿用 Android 10 的心智模型，会误以为此处发生跨进程。

### 2.2 入事务

`onFrameAvailable(:764)` → `acquireNextBufferLocked(:565)`：

- `:598` `mBufferItemConsumer->acquireBuffer(&bufferItem, 0, false)` 取出 buffer；
- `:664` `t->setBuffer(mSurfaceControl, buffer, fence, frameNumber, mProducerId, releaseBufferCallback, dequeueTime)` 把 `GraphicBuffer/fence/frameNumber/producerId` 写进 `Transaction`；
- `:666-720` 同一笔事务附带 `setDataspace / setHdrMetadata / setSurfaceDamageRegion / setBufferCrop / setTransform / setFrameTimelineInfo`，实现"画面内容 + 窗口几何"原子提交；
- `:725` `t->setApplyToken(mApplyToken).apply(false, true)` —— `synchronous=false, oneWay=true`，异步、不等回执。

### 2.3 跨进程边界

`SurfaceComposerClient::Transaction::apply(:1285)`：

- `:1324` `cacheBuffers()`；
- `:1330-1334` 把 `mComposerStates` 摊平为 `Vector<ComposerState>`；
- `:1339-1345` `oneWay` 时置 `ISurfaceComposer::eOneWay`；
- `:1359` `ComposerService::getComposerService()` 取 `ISurfaceComposer`；
- `:1361` `sf->setTransactionState(mFrameTimelineInfo, composerStates, displayStates, flags, applyToken, ...)` —— **唯一的跨进程提交点**。

### 2.4 SF 侧接收

`SurfaceFlinger::setTransactionState(:4856)`：

- `:4865-4868` `IPCThreadState::getCallingPid/Uid()` → `LayerStatePermissions::getTransactionPermissions()`；
- `:4869-4875` 对 `composerState.state.sanitize(permissions)`、`display.sanitize()`；
- `:4883-4892` early-wakeup flag 单独校验 `WAKEUP_SURFACE_FLINGER` 权限；
- `:4911-4923` 有 buffer 变更时 `getExternalTextureFromBufferData` 解析 bufferData，`mBufferCountTracker.increment`；
- `:4940` 封装 `TransactionState`；
- `:4961-4965` 由 flags 决定 `TransactionSchedule`（EarlyStart / EarlyEnd / Late）；
- `:4972` `mTransactionHandler.queueTransaction(std::move(state))` —— lockless 队列，注释明确"不需要从主线程加入"；
- `:4980` `setTransactionFlags(eTransactionFlushNeeded, schedule, applyToken, frameHint)` 置脏；
- `:4984` `applyTransactionState()` 完成 layer buffer 落地，随后由 Scheduler VSync 驱动合成。

---

## 三、版本差异（高频考点）

| 维度 | Android 10 传统路径 | Android 15（BLAST） |
|---|---|---|
| 跨进程点 | `IGraphicBufferProducer::queueBuffer`（BufferQueue 在 SF 侧） | `Transaction::apply → setTransactionState` |
| BufferQueue 归属 | SF 进程 | app 进程（BBQ 自建） |
| consumer | SF 侧 `Layer::mBufferConsumer`（GLConsumer） | app 进程 `BLASTBufferItemConsumer` |
| SF 侧唤醒 | `BufferLayer::onFrameAvailable` 回调 | 事务入队 + `setTransactionFlags` |
| BufferLayer 回调 | 实现 `onFrameAvailable` | 已移除（本机 grep 零匹配） |
| 提交粒度 | 单 buffer 入队 | 整包 `layer_state_t` 事务 |
| 背压控制 | SF 端决定 | app 端 `BufferReleaseChannel` + epoll 阻塞 |

> A10 侧完整机制见 [`surfaceflinger-10.md`](../../../surfaceflinger-10.md)（结论：SF 主线程 `onMessageReceived` 只收 INVALIDATE/REFRESH 两类消息；BufferQueue 生产者回调经 `signalLayerUpdate()` 触发 `invalidate()`）。两版对照阅读可清晰看到"回调驱动 → 事务驱动"的迁移。

---

## 四、关键行号速查表

| 方法 / 动作 | 文件 | 行号 |
|---|---|---|
| `Surface::queueBuffer` | `libs/gui/Surface.cpp` | 1199, 1331 |
| producer 提交 | `libs/gui/Surface.cpp` | 1238, 1358 |
| `BufferQueueProducer::queueBuffer` | `libs/gui/BufferQueueProducer.cpp` | 935 |
| `onFrameAvailable` 回调点 | `libs/gui/BufferQueueProducer.cpp` | 1200 |
| 注册 BBQ 为 listener | `libs/gui/BLASTBufferQueue.cpp` | 220 |
| adapter producer 创建 | `libs/gui/BLASTBufferQueue.cpp` | 1272 |
| `BLASTBufferQueue::onFrameAvailable` | `libs/gui/BLASTBufferQueue.cpp` | 764 |
| `acquireNextBufferLocked` | `libs/gui/BLASTBufferQueue.cpp` | 565 |
| `setBuffer` / `apply` | `libs/gui/BLASTBufferQueue.cpp` | 664 / 725 |
| `Transaction::apply` | `libs/gui/SurfaceComposerClient.cpp` | 1285 |
| `sf->setTransactionState` | `libs/gui/SurfaceComposerClient.cpp` | 1361 |
| `SurfaceFlinger::setTransactionState` | `services/surfaceflinger/SurfaceFlinger.cpp` | 4856 |
| buffer 解析 / 事务封装 | `services/surfaceflinger/SurfaceFlinger.cpp` | 4917 / 4940 |
| 事务入队 / 置脏 | `services/surfaceflinger/SurfaceFlinger.cpp` | 4972 / 4980 |
| `applyTransactionState` | `services/surfaceflinger/SurfaceFlinger.cpp` | 4984 |
| `MessageQueue::scheduleFrame` | `services/surfaceflinger/Scheduler/MessageQueue.cpp` | 191 |

---

## 五、调试与验证

- **Binder 边界观测**：`adb shell atrace -a com.xxx gfx view`，trace 中 `setTransactionState` 与 `BLASTBufferQueue::onFrameAvailable` 的先后关系即本文链路：先有 app 进程内 `onFrameAvailable`，再有跨进程 `setTransactionState`。
- **帧序号追踪**：`adb shell dumpsys SurfaceFlinger --latency <layer>` 输出的 frameNumber 对应 `BLASTBufferQueue.cpp:664` `setBuffer` 写入的 `bufferItem.mFrameNumber`。
- **权限失败定位**：若日志出现 `sanitize` 相关告警，回到 `SurfaceFlinger.cpp:4868` 检查调用方 pid/uid 的 `LayerStatePermissions`；early-wakeup 失败对应 `:4888` 的 `WAKEUP_SURFACE_FLINGER`。
- **源码核对**：所有行号基于本机 `platform_frameworks_native` A15 单仓；跨树引用（如 A10）以对应源码树为准。

---

## 六、踩坑清单

1. **不要把 `queueBuffer` 当成跨进程点**——A15 普通窗口它是 app 进程内调用，跨进程在 `Transaction::apply`。
2. **不要拿 A10 的 `BufferLayer::onFrameAvailable` 套 A15**——该类在 A15 已无此回调，机制改为事务入队 + 置脏。
3. **`apply(false, true)` 的两个布尔参数**分别是 `synchronous=false`、`oneWay=true`；不要误读为"同步等待回执"。`SurfaceComposerClient.cpp:1339-1345` 明确 oneWay 与 synchronous 互斥时 synchronous 优先。
4. **A15 buffer 提交是"整包事务"**——crop/transform/dataspace/frameTimeline 与 buffer 同批过界，单独分析某一字段会丢掉原子性语境。
5. **`queueTransaction` 用 lockless 队列**（`:4969-4972` 注释）——不要假设它必须从 SF 主线程调用。
