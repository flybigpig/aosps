# App 帧提交：IGraphicBufferProducer::queueBuffer 的下一步（AOSP10）

**结论先行**：AOSP10 里 `IGraphicBufferProducer::queueBuffer` 的"下一步"是一次**真正的跨进程 Binder 调用**——app 侧 Bp 端 `transact(QUEUE_BUFFER)` → SF 侧 Bn 端解包 → `BufferQueueProducer::queueBuffer` → **回调 SF 内建的 `BufferQueueLayer::onFrameAvailable`** → `signalLayerUpdate()` → `invalidate()` 预约下一个 VSYNC。

BufferQueue 本体在 **SF 进程**（与 A15 的 app 进程 BBQ 相反），因此 producer 入队与 consumer 回调全在 SF 内完成，buffer 不经 Binder 回传。

> **源码基线**：本机 `cells-android10`（Android 10 / `android-10.0.0_r33` 适配树，带中文注释，行号与纯 AOSP r1 略有偏移）。所有行号均为本机实测。
>
> **与 A15 专项的对照关系**：
> - 本文（A10）：传统路径——`queueBuffer` 即跨进程点，回调驱动。
> - [`App帧提交-跨进程通知SurfaceFlinger专项.md`](App帧提交-跨进程通知SurfaceFlinger专项.md)（A15）：BLAST 路径——跨进程点后移到 `Transaction::apply → setTransactionState`，事务驱动。
> - 另见 [`surfaceflinger-10.md`](../../../surfaceflinger-10.md)：A10 的 SF 主线程消息循环（INVALIDATE/REFRESH）全景。

---

## 一、全景链路

```mermaid
sequenceDiagram
    participant App as RenderThread (App进程)
    participant Bp as BpGraphicBufferProducer
    participant Bn as BnGraphicBufferProducer (SF进程)
    participant BQP as BufferQueueProducer (SF进程)
    participant BQL as BufferQueueLayer (SF进程)
    participant SF as SurfaceFlinger 主线程

    App->>Bp: queueBuffer(slot, input, output)
    Bp->>Bn: ★ transact(QUEUE_BUFFER) 【Binder 跨进程】
    Bn->>Bn: QueueBufferInput input(data) 解包
    Bn->>BQP: queueBuffer(buf, input, &output) :865
    BQP->>BQP: input.deflate + 持 mMutex 入队 BufferItem
    BQP->>BQL: frameAvailableListener->onFrameAvailable(item) :997
    Note over BQL: ConsumerBase::onFrameAvailable 转发 :115
    BQL->>BQL: mQueueItems.push_back(item) :467 / mQueuedFrames++ :468
    BQL->>SF: mFlinger->signalLayerUpdate() :483
    SF->>SF: mEventQueue->invalidate() → requestNextVsync()
    Note over SF: 下一个 VSYNC 到来 → MessageQueue::INVALIDATE → onMessageReceived
    Bn-->>App: reply->write(output) :866 回执
```

文本链路（便于复制/检索）：

```
【App 进程 · BpGraphicBufferProducer】
BpGraphicBufferProducer::queueBuffer              IGraphicBufferProducer.cpp:264-268
  └─ remote()->transact(QUEUE_BUFFER, data, &reply)  :266   ★ 跨进程边界
                    │
【SF 进程 · BnGraphicBufferProducer（BufferQueue 在 SF 侧）】
BnGraphicBufferProducer::onTransact case QUEUE_BUFFER  :859
  ├─ QueueBufferInput input(data)                      :863  解包
  ├─ queueBuffer(buf, input, &output)                  :865  → Producer 实现
  │    └─ BufferQueueProducer::queueBuffer             BufferQueueProducer.cpp:763
  │         ├─ input.deflate(...)                      :777
  │         ├─ 持 mMutex 入队 BufferItem（mCore 队列）
  │         └─ frameAvailableListener->onFrameAvailable(item)  :997  ★ SF 内回调
  │              └─ ConsumerBase::onFrameAvailable     ConsumerBase.cpp:104
  │                   └─ mFrameAvailableListener->onFrameAvailable  :115
  │                        └─ BufferQueueLayer::onFrameAvailable    BufferQueueLayer.cpp:442
  │                             ├─ mQueueItems.push_back(item)      :467
  │                             ├─ mQueuedFrames++                  :468
  │                             ├─ mConsumer->onBufferAvailable     :485
  │                             └─ mFlinger->signalLayerUpdate()    :483  ★ 唤醒
  │                                  └─ SurfaceFlinger::signalLayerUpdate  :1469
  │                                       └─ mEventQueue->invalidate()  :1471
  │                                            └─ mEvents->requestNextVsync()
  └─ reply->write(output)                           :866  回执给 app
```

---

## 二、分段拆解

### 2.1 跨进程点：Bp::transact

`IGraphicBufferProducer.cpp:264-268` 的 `BpGraphicBufferProducer::queueBuffer` 把 slot 与 `QueueBufferInput` 序列化后，在 `:266` 调用 `remote()->transact(QUEUE_BUFFER, data, &reply)`。**这是 A10 唯一的跨进程提交点**——与 A15 后移到 Transaction 形成鲜明对比。

### 2.2 Bn 端解包与分发

`BnGraphicBufferProducer::onTransact` 的 `case QUEUE_BUFFER`（`:859-870`）：

- `:863` `QueueBufferInput input(data)` 从 Parcel 还原参数；
- `:865` `status_t result = queueBuffer(buf, input, &output)` 调到本地 `BufferQueueProducer` 实现（因为 SF 持有 BufferQueue 的 producer 端）；
- `:866-867` 把 `QueueBufferOutput` 与状态码写回 reply。

### 2.3 Producer 入队与回调

`BufferQueueProducer::queueBuffer`（`:763`）：

- `:777-779` `input.deflate(...)` 解出时间戳、crop、scalingMode、transform、acquireFence 等；
- 持 `mCore->mMutex` 把 `BufferItem` 推入 BufferQueue 核心队列（`:806` Autolock 起）；
- `:977-982` **关键优化**：`if (!mConsumerIsSurfaceFlinger) item.mGraphicBuffer.clear()` —— 因 consumer 是 SF 且同进程，GraphicBuffer 不清空、不经 Binder 回传；注释明确"there will be no Binder call"；
- `:990-1000` 在 `mCallbackMutex` 保护下（保证回调有序），`:997` `frameAvailableListener->onFrameAvailable(item)` 触发 SF 内回调。

### 2.4 回调转发到 Layer

- `ConsumerBase::onFrameAvailable`（`ConsumerBase.cpp:104-116`）：`:110` `mFrameAvailableListener.promote()`，`:115` 转发给 listener。
- listener 的绑定链：`BufferQueueLayer::onFirstRef`（`:524-550`）建立三件套——`:530` `BufferQueue::createBufferQueue(&producer, &consumer, true)`（第三参 `consumerIsSurfaceFlinger=true`）、`:531` `mProducer = new MonitoredProducer(...)`（交给 app 的 Bp 代理）、`:535` `mConsumer = new BufferLayerConsumer(...)`、`:539` `mConsumer->setContentsChangedListener(this)`。
- `BufferQueueLayer::onFrameAvailable`（`:442-486`）：`:460-465` 用 `mQueueItemCondition.waitRelative` 保证 frameNumber 顺序；`:467` `mQueueItems.push_back(item)`、`:468` `mQueuedFrames++`；`:485` `mConsumer->onBufferAvailable(item)`；`:483` `mFlinger->signalLayerUpdate()` 唤醒合成。

### 2.5 唤醒合成

`SurfaceFlinger::signalLayerUpdate`（`SurfaceFlinger.cpp:1469-1472`）只做两件事：`mScheduler->resetIdleTimer()` + `mEventQueue->invalidate()`。后者内部 `mEvents->requestNextVsync()`，等下一个 VSYNC 到来才产生 `MessageQueue::INVALIDATE` 消息进入 SF 主线程——与 [`surfaceflinger-10.md`](../../../surfaceflinger-10.md) 第 2 节完全吻合。

---

## 三、A10 → A15 迁移对照（高频考点）

| 环节 | AOSP10（传统，本文） | AOSP15（BLAST，另文） |
|---|---|---|
| 跨进程点 | `Bp::transact(QUEUE_BUFFER)` `IGraphicBufferProducer.cpp:266` | `Transaction::apply → setTransactionState` `SurfaceComposerClient.cpp:1361` |
| BufferQueue 位置 | SF 进程 | app 进程（BBQ 自建） |
| producer | SF 侧 `MonitoredProducer`，app 持 Bp 代理 | app 侧 BBQ adapter producer |
| consumer | SF 侧 `BufferLayerConsumer` | app 侧 `BLASTBufferItemConsumer` |
| 回调接收方 | `BufferQueueLayer::onFrameAvailable` `:442` | `BLASTBufferQueue::onFrameAvailable` `:764`（app 内） |
| SF 唤醒方式 | `signalLayerUpdate → invalidate` `:1469` | 事务入队 + `setTransactionFlags` `SurfaceFlinger.cpp:4980` |
| buffer 过界 | Binder 传句柄；同进程共享跳过 clear `:980` | buffer 随 `setTransactionState` 整包过界 |
| BufferLayer 回调 | 实现 `onFrameAvailable` | 已移除（A15 grep 零匹配） |

---

## 四、关键行号速查表

| 方法 / 动作 | 文件（相对 `cells-android10/frameworks/native/`） | 行号 |
|---|---|---|
| `Bp::queueBuffer` | `libs/gui/IGraphicBufferProducer.cpp` | 264-268 |
| `transact(QUEUE_BUFFER)` | `libs/gui/IGraphicBufferProducer.cpp` | 266 |
| `Bn::onTransact` case QUEUE_BUFFER | `libs/gui/IGraphicBufferProducer.cpp` | 859-870 |
| `BufferQueueProducer::queueBuffer` | `libs/gui/BufferQueueProducer.cpp` | 763 |
| `input.deflate` / listener 回调点 | `libs/gui/BufferQueueProducer.cpp` | 777 / 997 |
| `mConsumerIsSurfaceFlinger` 优化 | `libs/gui/BufferQueueProducer.cpp` | 977-982 |
| `ConsumerBase::onFrameAvailable` | `libs/gui/ConsumerBase.cpp` | 104, 115 |
| `BufferQueueLayer::onFirstRef` | `services/surfaceflinger/BufferQueueLayer.cpp` | 524-550 |
| `BufferQueueLayer::onFrameAvailable` | `services/surfaceflinger/BufferQueueLayer.cpp` | 442-486 |
| `signalLayerUpdate` | `services/surfaceflinger/SurfaceFlinger.cpp` | 1469-1472 |

---

## 五、调试与验证

- **Binder trace**：`adb shell atrace -t 5 gfx view` 中观察 `BnGraphicBufferProducer::onTransact` 的 `QUEUE_BUFFER` 与随后 `BufferQueueLayer::onFrameAvailable`（两者均带 `ATRACE_CALL`，分别在 `IGraphicBufferProducer.cpp` 与 `BufferQueueLayer.cpp:443`）。
- **帧序号**：`BufferQueueLayer::onFrameAvailable` 的 `:460-465` 是 frameNumber 顺序门控；若日志出现 `Timed out waiting on callback`（`:463`），说明有 channel 未 commit 或帧序号断档。
- **VSYNC 预约**：`dumpsys SurfaceFlinger` 看 `EventThread` 的 `state=VSync/Idle` 与 pending events，判断卡在"没人 requestNextVsync"还是"VSYNC 没分发"。
- **源码核对**：全链路行号基于本机 `cells-android10`；引用纯 AOSP 时需按 r1 微调偏移。

---

## 六、踩坑清单

1. **不要把 A10 的 `queueBuffer` 与 A15 混为一谈**——A10 它是跨进程点，A15 它是 app 进程内调用，跨进程后移到 Transaction。
2. **`mConsumerIsSurfaceFlinger=true` 是 A10 的性能命门**——BufferQueue 在 SF 侧，GraphicBuffer 不清空、不走 Binder 回传；A15 把 consumer 搬到 app 后这条优化逻辑不复存在。
3. **回调在 Binder 线程执行**——`frameAvailableListener->onFrameAvailable(:997)` 与 `BufferQueueLayer::onFrameAvailable(:442)` 都跑在调用 `queueBuffer` 的 Binder 线程上，不是 SF 主线程；真正的合成要等 VSYNC 后的 `INVALIDATE` 消息。
4. **回调有序性由两把锁保证**——Producer 侧 `mCallbackMutex`（`:991-1009` 的 callbackTicket 等待），Layer 侧 `mQueueItemLock` + `mQueueItemCondition`（`:460-465`）；排障时勿只看其中一处。
5. **`onFrameAvailable` 不是合成的起点**——它只是入队 + `signalLayerUpdate()`；合成起点是 VSYNC 到来后的 `onMessageReceived(INVALIDATE)`，见 `surfaceflinger-10.md`。
