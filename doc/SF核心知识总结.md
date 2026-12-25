# SurfaceFlinger（SF）核心知识总结

> 源码基准：`C:/D/android_project/aosps/platform_frameworks_native/services/surfaceflinger/`（Android 15，`SurfaceFlinger.cpp` 9515 行）。
> 关键版本特征：**Layer 状态管理已迁移至 `FrontEnd/` 模块**，不再是经典 `mCurrentState.layers` 双缓冲排序模型；`mCurrentState`/`mDrawingState` 仅保留 Display/Color 等状态。

---

## 1. 结论

SurfaceFlinger 是 Android 图形合成的唯一服务端进程，职责是**把多个客户端提交的 Buffer + 属性（Transaction）按 Z 序合成并送到屏幕**。其架构由四条主线咬合：

1. **一条主循环**：VSync → `Scheduler::onFrameSignal` → `commit()` → `composite()` → `HWC present`。
2. **一套前端流水线（FrontEnd）**：`TransactionHandler` → `LayerLifecycleManager` → `LayerHierarchyBuilder` → `LayerSnapshotBuilder` → 回调。
3. **一把状态锁 + 两条状态通道**：`mStateLock` 保护 Display/全局状态（主线程主导）；Layer 状态由 FrontEnd 用 `RequestedLayerState` + change flags 无锁化生成快照。
4. **一个合成后端**：`CompositionEngine`（prepare / offload / present）→ `RenderEngine`（GPU 合成）＋ `HWComposer`（HWC2/AIDL 设备合成）。

与 WMS 的关系：WMS 产出 `SurfaceControl.Transaction` → JNI → `ISurfaceComposer::setTransactionState` → SF 的 `mTransactionHandler`；WMS 只描述"图层树和几何"，SF 决定"如何合成与何时上屏"。

---

## 2. 概览：启动与线程模型

`main_surfaceflinger.cpp`：

| 行号 | 动作 |
|---|---|
| 94 / 126 | `setSchedAttr(true)` / binder 线程池 `SCHED_FIFO`，SF 是实时优先级进程 |
| 130 | `surfaceflinger::createSurfaceFlinger()` 实例化 |
| 144 | `flinger->init()`（注册 RenderEngine、HWC、热插拔、Scheduler） |
| 148 / 156 | 注册 `SurfaceFlinger`（旧 Binder）与 `SurfaceFlingerAIDL` 服务 |
| 166 | `flinger->run()` 进入 `Scheduler::run()` 的 `while(true) waitMessage()` |

`SurfaceFlinger::init():897` 关键顺序：`addTransactionReadyFilters()` → 建 `mRenderEngine:915` → `mCompositionEngine->setRenderEngine()` → `createHWComposer():927` → `composer.setCallback(*this)` → `configureLocked()` 触发启动期热插拔 → `processDisplayAdded()` → `initScheduler():4453`。

**线程约定**（`SurfaceFlinger.h:1195-1204` 原生注释）：
```cpp
// mStateLock has conventions related to the current thread, because only
// the main thread should modify variables protected by mStateLock.
// - read access from a non-main thread must lock mStateLock...
// - write access from a non-main thread is not permitted.
// - read access from the main thread can use an ftl::FakeGuard...
// - write access from the main thread must lock mStateLock...
mutable Mutex mStateLock;
```
即：**只有主线程能写**，非主线程只读且必须加锁；主线程读可用 `ftl::FakeGuard`（静态规避锁开销），主线程写仍需加锁以排斥读者。

---

## 3. 核心属性（字段）与职责

### 3.1 状态与同步
| 字段 | 行号 | 职责 |
|---|---|---|
| `mStateLock` | `SurfaceFlinger.h:1204` | 全局状态锁，主线程独占写入（见上） |
| `mCurrentState` | `:1205` | `State{LayerVector::StateSet::Current}`，当前 Display/Color 状态；`init():960` 读取其 `displays` |
| `mDrawingState` | `:1232` | `State{StateSet::Drawing}`，正在合成使用的 Display/Color 快照；`composite():2838` 读 `colorMatrixChanged` |
| `mTransactionFlags` | `:1206` | `atomic<int32_t>` 事务脏标记；`commitTransactions():3405` 用 `clearTransactionFlags(eTransactionMask)` 取出 |
| `mUniqueTransactionId` | `:1207` | 事务唯一 ID 生成器 |
| `mDisplays` | `:1292` | `ui::DisplayMap<wp<IBinder>, sp<DisplayDevice>>`，**合成顺序即 `mDisplays` 迭代顺序**（`:1288` 注释） |
| `mPhysicalDisplays` | `:1294` | 物理屏集合 |
| `mActiveDisplayId` | `:1301` | `atomic<PhysicalDisplayId>`，当前主屏（pacesetter 依据） |

### 3.2 脏标记与合成决策
| 字段 | 行号 | 职责 |
|---|---|---|
| `mMustComposite` | `:1222` | `atomic_bool`，本帧是否必须合成；`commit()` 返回值 |
| `mGeometryDirty` | `:1223` | `atomic_bool`，几何变更标记，`composite():2835` 用 `exchange(false)` 消费 |
| `mVisibleRegionsDirty` | `:1233` | 可见区域脏标记，驱动 `updatingOutputGeometryThisFrame` |
| `mLayersAdded` / `mLayersRemoved` | `:1219/1220` | Layer 增减标记 |
| `mUpdateInputInfo` | `:1253` | 需要向 `InputFlinger` 同步窗口信息 |

### 3.3 引擎与依赖
| 字段 | 行号 | 职责 |
|---|---|---|
| `mRenderEngine` | `:1362` | GPU 合成后端（GLES / Vulkan），`init():915` 创建 |
| `mCompositionEngine` | `:1365` | 合成引擎，`composite():2918` 调 `present(refreshArgs)` |
| `mScheduler` | `:1375` | VSync/帧调度与刷新率决策，`onFrameSignal:204` |
| `mLayerLifecycleManager` | `:1457` | FrontEnd：合并 Transaction → `RequestedLayerState` + change flags |
| `mLayerHierarchyBuilder` | `:1458` | FrontEnd：构建 Layer 层级图（含镜像层多父节点） |
| `mLayerSnapshotBuilder` | `:1459` | FrontEnd：输出展平的 Z 序 `LayerSnapshot` 列表 |
| `mTransactionHandler` | `:1471` | FrontEnd：按 `ApplyToken` 排队与过滤就绪事务 |
| `mWindowInfosListenerInvoker` | `:1437` | 把 `LayerSnapshot` 中的窗口信息推给 Input / Accessibility |
| `mInputFlinger` / `mInputWindowCommands` | `:1389/1390` | 输入窗口命令透传，`setTransactionState:4876` 校验权限 |
| `mPowerAdvisor` | `:1392` | ADPF 功耗提示与帧耗时预算 |

---

## 4. 分层拆解：两条主链路

### 4.1 FrontEnd 五阶段（官方 `FrontEnd/readme.md`）

> 原文要点：`Transactions are queued in SurfaceFlinger per ApplyToken so order is only guaranteed for Transactions with the same applyToken.` — 顺序只在同一 ApplyToken 内保证；每个进程与每个 BufferProducer 默认有独立 token，避免相互拖慢。

| 阶段 | 组件 | 关键方法 |
|---|---|---|
| ① 收集/过滤就绪事务 | `TransactionHandler` | `collectTransactions()`、`flushTransactions():48`、`applyFilters():127` |
| ② Layer 生命周期与状态合并 | `LayerLifecycleManager` | `applyTransactions():185`、`commitChanges():285` |
| ③ 生成层级图 | `LayerHierarchyBuilder` | `getHierarchy()` / `getPartialHierarchy()` |
| ④ 生成 Z 序快照 | `LayerSnapshotBuilder` | `updateSnapshots():423`、`update():511`、`updateSnapshot():718` |
| ⑤ 客户端回调 | `TransactionCallbackInvoker` | `sendCallbacks()`（`commit():2752/2755`） |

**绘制顺序**（`FrontEnd/readme.md` 伪代码）：按中序遍历，负 Z 值子节点在父节点之前绘制，非负 Z 值在父节点之后；同 Z 值按 layer id（创建序，新者在上，但不建议依赖）。镜像层在图里是同一节点的多个父边，不克隆 Layer。

### 4.2 完整的「一帧」链路（源码锚点）

```
WMS SurfaceControl.Transaction.apply()
  → android_view_SurfaceControl.cpp:541 (JNI 零拷贝)
  → SurfaceFlinger::setTransactionState():4856
      LayerStatePermissions::getTransactionPermissions → states/display.sanitize()
      → mTransactionHandler 按 ApplyToken 入队
  → VSync: MessageQueue.cpp:32 Handler::dispatchFrame()
      mFramePending.exchange(true) 去重 → sendMessage → :44 handleMessage
  → Scheduler.cpp:204 onFrameSignal()
      FrameTargeter::beginFrame() → compositor.commit():241
  → SurfaceFlinger.cpp:2645 commit()
      :2733 updateLayerSnapshots()
          → :2477 collectTransactions + 收集 mCreatedLayers/mNewLayers
          → :2491 mLayerLifecycleManager.addLayers()
          → :2492 mTransactionHandler.flushTransactions()
          → LayerSnapshotBuilder.updateSnapshots():423
      :2752/:2755 mTransactionCallbackInvoker.sendCallbacks()
      :2768 mScheduler->chooseRefreshRateForContent()
  → Scheduler.cpp:275 compositor.composite() → SurfaceFlinger.cpp:2788 composite()
      :2918 mCompositionEngine->present(refreshArgs)
  → CompositionEngine.cpp:130 present()
      preComposition → output->prepare():143 → offloadOutputs():149
      → output->present():155 → 等待 presentFutures:161 → postComposition:165
  → HWComposer.cpp:627 presentAndGetReleaseFences()
      :648 hwcDisplay->present(&lastPresentFence)
      :653 hwcDisplay->getReleaseFences(&releaseFences)
```

**关键原生注释摘录**

`SurfaceFlinger.cpp:3398-3407`（`commitTransactions`）：
```cpp
// Here we're guaranteed that some transaction flags are set
// so we can call commitTransactionsLocked unconditionally.
// We clear the flags with mStateLock held to guarantee that
// mCurrentState won't change until the transaction is committed.
mScheduler->modulateVsync({}, &VsyncModulator::onTransactionCommit);
commitTransactionsLocked(clearTransactionFlags(eTransactionMask));
```
清标记与 `mStateLock` 配合，保证从清标记到事务提交之间 `mCurrentState` 不被修改。

`SurfaceFlinger.cpp:2466-2478`（`updateLayerSnapshots` 锁顺序三段注释）：
1. 必须在持有 `mStateLock` 之外保留事务副本，防止 `onHandleDestroyed` 在持锁期间回调；
2. 事务与新创建 Layer 不同锁，先收集事务再提交新建 Layer，避免 transaction 应用到尚未入队的 Layer；
3. 事务只能在 addLayers 之后 flush，因为目标可能是刚创建的 Layer。

`CompositionEngine.cpp:146-149`（多屏 offload）：
```cpp
// Offloading the HWC call for `present` allows us to simultaneously call it
// on multiple displays. This is desirable because these calls block and can
// be slow.
```

---

## 5. Cheatsheet

| 想查什么 | 第一现场 |
|---|---|
| SF 进程优先级/启动 | `main_surfaceflinger.cpp:94/126/144/166` |
| 事务入口与权限 | `SurfaceFlinger.cpp:4856 setTransactionState`、`LayerStatePermissions` |
| 事务队列/阻塞 | `FrontEnd/TransactionHandler.cpp:48/149/191`（`getStalledTransactionInfo` `SF.cpp:8199`） |
| Layer 状态与 Z 序 | `FrontEnd/LayerSnapshotBuilder.cpp:423/511/522` |
| VSync/刷新率 | `Scheduler/Scheduler.cpp:204/731`、`VSyncModulator`、`FrameTargeter` |
| 本帧是否合成 | `SurfaceFlinger.cpp:2660-2785 commit()` 返回 `mustComposite` |
| GPU vs HWC 合成决策 | `CompositionEngine/src/Output.cpp::prepare()`、`devOptForceClientComposition`（`SF.cpp:2844`） |
| 上屏确认 vs 缓冲回收 | `HWComposer.cpp:648 present()` → `lastPresentFence`；`:653 getReleaseFences()` → release fence |

常用调试命令：
- `adb shell dumpsys SurfaceFlinger` —— 顶层含 `mCurrentState`/`mDrawingState`、Display 模式、Layer 树、FrontEnd 信息（`dumpVisibleFrontEnd` `SF.cpp:1133`、`:6078`）
- `adb shell dumpsys SurfaceFlinger --latency <layer>` —— 帧耗时/掉帧
- Perfetto `android.surfaceflinger` / `android.vsync` / `gpu` track；`SFTRACE_CALL()` 对应 trace slice
- `debug.sf.disable_hwc`（`mDebugDisableHWC` `SF.h:1311`）强制 GPU 合成对比定位 HWC 问题

---

## 6. 调试与踩坑

### 6.1 与 WMS 链路的对照
WMS 侧 `DisplayContent.getPendingTransaction()` 延迟到 `prepareSurfaces()` 才 `apply()`，目的就是让 Z 序与 Surface 显隐在同一 `SurfaceControl.Transaction` 内原子提交到 SF；SF 侧则以 `ApplyToken` 为序单元，同 token 严格保序，跨 token 不保证相对顺序。跨进程动画与输入同步依赖 BLAST / `SurfaceSyncGroup` 在 WMS 侧完成 barrier，而非 SF 侧排序。

### 6.2 高频误区
1. **不要再用 Android 14 的 `mCurrentState.layers` 心智模型**：本树 Layer 状态在 `FrontEnd/RequestedLayerState` + `LayerSnapshot`，`mCurrentState` 主要是 Display/Color 状态（`SF.h:1205/1232` 注释 `LayerVector::StateSet` 仅为兼容遗留枚举）。
2. **`presentFence` ≠ `releaseFence`**：前者表示这一帧已上屏，后者表示客户端 Buffer 可安全复用/释放；`HWComposer.cpp:648/653` 分别获取，掉帧排查看 present，内存/Buffer 卡顿看 release。
3. **`mStateLock` 只允许主线程写**（`SF.h:1195-1203`）：非主线程写状态会破坏 `ftl::FakeGuard` 的正确性前提。
4. **`Transaction` 合并满足结合律但不满足交换律**（`FrontEnd/readme.md`）：`a.merge(b) != b.merge(a)`，对齐/顺序错误会直接表现为闪烁或一帧错位。
5. **Layer handle 必须由客户端显式释放**：只要 handle 强引用或父 Layer 存在，Layer 就不会被回收，仅离屏（`FrontEnd/readme.md`）；Java 侧不应依赖 GC。
6. **HWC present 是阻塞调用**：`CompositionEngine.cpp:146` 的 offload 正是为避免多屏串行阻塞；分析 SF 主线程卡顿要重点看 `Waiting on HWC` slice。

---

## 7. 关联文档
- `doc/WMS核心知识问答-源码注释版.md` —— WMS → JNI → SF 提交链路（D4）
- `doc/WMS核心知识总结.md`、`doc/WindowManagerService分析.md` —— WMS 侧事务与层级权威
