# SurfaceFlinger 结构分析

> 源码：`platform_frameworks_native/services/surfaceflinger/`
> 主类：`SurfaceFlinger.cpp`（约 9500 行）+ `SurfaceFlinger.h`（约 1450 行）
> 报告日期：2026-12-13 · 全部行号经源码核实

## 1. 类的定位与职责

SurfaceFlinger（简称 SF）是 Android 图形系统的**合成器**（Composer），独立进程运行，由 `main_surfaceflinger.cpp` 的 `main()` 启动。核心职责：

- 接收 app/system 提交的 **Layer 事务（Transaction）**，维护 layer 层级树
- 在 **VSYNC 驱动**下，把各 layer 的 buffer 合成为一帧（GPU client 合成或 HWC 硬件合成）
- 把合成结果通过 HAL 输出到显示设备
- 提供帧时间线（FrameTimeline）、刷新率选择（RefreshRateSelector）等调度能力

## 2. 整体架构（官方 readme 五阶段）

`FrontEnd/readme.md` 明确定义了流水线的五个阶段：

```
① TransactionHandler  ── 排队/过滤已就绪的事务（queueTransaction 入队）
② LayerLifecycleManager ── 处理 layer 生命周期，维护服务端状态 RequestedLayerState
③ LayerHierarchyBuilder ── 生成遍历树（z 序 + BFS，镜像层共享节点不克隆）
④ LayerSnapshotBuilder ── 生成扁平化 z 序 LayerSnapshot 列表
⑤ 回调 ── 向客户端发出监听回调（transactionCommitted 等）
```

设计目标：**热路径避免锁竞争和上下文切换**，简单 buffer 更新保持一致的低延迟。

## 3. 代码目录结构

| 目录 | 职责 |
|---|---|
| `SurfaceFlinger.cpp/h` | 主类：状态机、事务处理、合成调度 |
| `FrontEnd/` | 客户端 API 前端：layer 生命周期、事务合并、快照生成 |
| `CompositionEngine/` | 合成引擎：GPU/HWC 策略选择、Output/Layer 合成 |
| `DisplayHardware/` | HWComposer HAL 封装、显示能力查询 |
| `Scheduler/` | VSYNC 调度：EventThread、VSyncReactor、RefreshRateSelector |
| `Layer.cpp/h` | 单 layer 服务端状态（缓冲区、几何、属性） |
| `Client.cpp/h` | 客户端代理（BnSurfaceComposerClient） |
| `DisplayDevice.cpp/h` | 显示设备抽象（含 DisplayMode 管理） |
| `FrameTimeline/`、`TimeStats/`、`Jank/` | 帧时间线、统计、卡顿检测 |
| `Effects/`、`Tracing/` | 特效（模糊等）、系统级 trace |

## 4. 类继承与核心成员

```
SurfaceFlinger : public BnSurfaceComposer,          (SurfaceFlinger.h:209)
                 private scheduler::ISchedulerCallback  (SurfaceFlinger.h:214)
```

| 成员 | 行号 | 说明 |
|---|---|---|
| `mScheduler` | 1375 | 唯一实例，`scheduler::Scheduler`，接管 VSYNC 与帧调度 |
| `mTransactionHandler` | 1471 | `frontend::TransactionHandler`，事务入队过滤 |
| `mCompositionEngine` | — | 合成引擎（`compositionengine::CompositionEngine`） |
| `mRenderEngine` | — | GPU 渲染引擎（GLES/Vulkan，init 中创建，行 897 起） |
| `mHwcComposer`/`mHwComposer` | — | HWComposer HAL 封装 |
| `mDisplayModeController` | — | 显示模式/刷新率切换 |
| `mPowerAdvisor` | — | 功耗提示（power hint session） |
| `mFrameTimeline` | — | 帧时间线（app 侧预期 vs 实际） |
| `mTimeStats` | — | 每帧统计 |

## 5. 事务入口链路（setTransactionState）

客户端通过 `ISurfaceComposer::setTransactionState` 提交事务（SurfaceFlinger.cpp:4856）：

1. **权限净化**：按调用方 pid/uid 计算权限，`sanitize()` 各 composer state（行 4870-4880）。
2. **buffer 缓存处理**：`uncacheBufferIds` 清除 ClientCache 中不再使用的 buffer。
3. **解析为 ResolvedComposerState**：通过 `LayerHandle::getLayerId/getLayer` 关联 layer；buffer 变化时取外部纹理（行 4900-4920）。
4. **入队**：`mTransactionHandler.queueTransaction(...)` 后调用 `setTransactionFlags(eTransactionFlushNeeded, schedule, ...)` 触发一帧（行 4920-4930）。

**事务合并语义**（readme）：事务按 ApplyToken 排队；同一 ApplyToken 内保序；跨进程互不阻塞。`a.merge(b) ≠ b.merge(a)`（不交换律）。

## 6. VSYNC 驱动的主循环（Scheduler 接管）

Android 15 已把旧的 `MessageQueue invalidate/refresh` 消息对替换为 **Scheduler 直接回调 SF**：

```
HWComposer present fence
        ▼
VSyncReactor.addPresentFence  (VSyncReactor.cpp:54) —— 检测 vsync 周期变化
        ▼
VSyncDispatchTimerQueue（MessageQueue 内，MessageQueue.h:64/84）
        ▼
MessageQueue.onFrameSignal → Scheduler.onFrameSignal (Scheduler.cpp:204)
        ▼
FrameTargeter.beginFrame（计算目标时间/是否错过帧）
        ▼
compositor.commit(pacesetterId, frameTargets)  (SurfaceFlinger.cpp:2645)
        ▼
SurfaceFlinger::composite → CompositionEngine.present (CompositionEngine.cpp:130)
        ▼
Output::present (Output.cpp:437) → chooseCompositionStrategy → HWC/GPU
```

要点：
- **FrameTargets**：每个 display 一个 `FrameTargeter`，主屏（pacesetter）决定 vsync 相位，从屏跟随（Scheduler.cpp:238-252）。
- **背压处理**：`wouldBackpressureHwc()` 时重新调度下一帧（Scheduler.cpp:269-278，`scheduleCommit`）。
- **`onCommitNotComposited`**：commit 失败时通知 FrameTimeline 记录（SF.cpp:4447）。

## 7. CompositionEngine 合成流程

`CompositionEngine::present`（CompositionEngine.cpp:130）：

```
preComposition(args)  —— 解析未兑现的 release fence（行 134）
输出并（多线程时并行）调用 output->present(args)（行 152-165）
postComposition(args) —— 释放本帧资源（行 165）
```

`Output::present`（Output.cpp:437）：
- `setColorTransform`（行 467）
- `chooseCompositionStrategy`（行 1159）→ 决策 **HWC 硬件合成 / GPU client 合成 / 混合**
- `presentFrameAndReleaseLayers`（行 1638）→ 提交给 HWC 或 RenderEngine

## 8. Layer 服务端状态

`Layer : public virtual RefBase`（Layer.h:80）

| 方法 | 行号 | 说明 |
|---|---|---|
| `setBuffer` | Layer.cpp:885 | 绑定新 buffer（含 frameNumber） |
| `setBufferReleaseChannel` | Layer.cpp:1582 | 释放通道 |
| `commitTransaction` | Layer.cpp:365 | 应用客户端事务到服务端状态 |

Layer 属性（几何、alpha、z-order、transform）由 FrontEnd 的 `RequestedLayerState` 合并事务后通过 snapshot 传给合成引擎。

## 9. 显示与热插拔

- 显示配置：`initializeDisplays`（SurfaceFlinger.cpp:5433），HWC 启动时热插拔上报。
- 模式切换：`initiateDisplayModeChanges`（行 1515）、`finalizeDisplayModeChange`（commit 内，行 2673）。
- 刷新率选择：`RefreshRateSelector`（Scheduler/RefreshRateSelector.h），按 layer 帧率/功耗策略动态调。
- 显示移除：`onDisplayRemoved` 走 `DisplayDevice` 销毁与 InputMonitor 清理。

## 10. 研读建议（按主题）

| 主题 | 入口文件:行号 |
|---|---|
| 事务如何进入 SF | `SurfaceFlinger.cpp:4856` setTransactionState |
| 帧主循环驱动 | `Scheduler.cpp:204` onFrameSignal |
| commit 决策 | `SurfaceFlinger.cpp:2645` commit |
| 合成引擎 | `CompositionEngine.cpp:130` present |
| 输出合成策略 | `Output.cpp:1159` chooseCompositionStrategy |
| layer 事务应用 | `Layer.cpp:365` commitTransaction |
| vsync 反馈 | `VSyncReactor.cpp:54` addPresentFence |
| 前端架构说明 | `FrontEnd/readme.md`（五阶段流水线） |

## 11. 与 WMS 的关系

```
App (ViewRootImpl) ── BufferQueue ──▶ Layer ──┐
SystemUI/窗口 ──── WMS relayout ──▶ Surface ──┤
                                                ▼
                                     TransactionHandler ──▶ SF 状态树
                                                          │
                          VSYNC ──▶ Scheduler ──▶ commit/composite
                                                          │
                                                   HWC / RenderEngine ──▶ 屏幕
```

WMS 管"窗口放哪、多大、可见性"，SF 管"buffer 怎么合成"；二者通过 `ISurfaceComposer`（setTransactionState / createDisplay）和 input 侧 WindowInfo 监听解耦。
