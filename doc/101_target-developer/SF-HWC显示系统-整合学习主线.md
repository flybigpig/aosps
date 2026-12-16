# SF/HWC 显示系统 · 整合学习主线

> 定位：把 `05-Display-SF与Weston`（SF 进程内）与 `08-HWC与GPU`（合成出口）串成一条「一帧如何上屏」的主线。
> **不重复**两份目录已有的逐节拆解；本文只做导航、串联、补缺。细节回到对应章节。
> 基线：Android 15（`platform_frameworks_native`，本机两个 checkout 关键文件 md5 一致）；所有行号已实测核验。

---

## 一、结论前置

**理解 SF/HWC 显示系统，只需回答一个问题：从 App 提交 buffer 到 Panel 亮起，一帧经过哪几道关口、每道关口由谁负责、耗时归属谁。**

答案是五段流水线：

| 段 | 职责 | 主导模块 | 归属章节 |
|---|---|---|---|
| ① 生产 | App 画内容，产出 graphic buffer | RenderThread/HWUI → Surface → BLASTBufferQueue | 05 §2、08 §5 |
| ② 同步 | 状态(Transaction)与 buffer 就绪汇合 | `syncNextTransaction` | 05 §2、more/BLAST |
| ③ 合成决策 | 决定每层走 DEVICE/CLIENT | Layer → CompositionEngine | 05 §3、08 §2 |
| ④ 上屏提交 | 命令下发 + present + fence | HWComposer → Composer AIDL → DPU | 08 §2~3 |
| ⑤ 归因 | 定位哪段超时 | FrameTimeline / Scheduler | 05 §5 |

一句话记忆：**App 画内容，SF 排图层，HWC 定合成，DPU 扫上屏，FrameTimeline 定责任。**

---

## 二、总览：一帧的完整时序

```mermaid
sequenceDiagram
    autonumber
    participant V as Vsync (HW/SF)
    participant A as App RenderThread
    participant B as BLASTBufferQueue
    participant S as SurfaceFlinger
    participant C as CompositionEngine
    participant H as HWComposer/HWC HAL
    participant D as DPU/DRM → Panel

    V->>A: doFrame (Choreographer)
    A->>B: queueBuffer (graphic buffer + acquire fence)
    B->>S: onFrameAvailable:764 + Transaction
    Note over B,S: syncNextTransaction:872 等所有 buffer ready
    V->>S: Scheduler::run:198 驱动一帧
    S->>S: commit:2645 / commitTransactions:3398
    S->>C: present:130 (CompositionRefreshArgs)
    C->>C: 每层选 composition type
    C->>H: getDeviceCompositionChanges:506
    H-->>C: changedCompositionTypes / requests
    opt 存在 CLIENT 层
        C->>C: RenderEngine drawLayers:99 → client target
    end
    H->>H: presentOrValidate:553 (快路径) 或 validate
    H->>D: presentAndGetReleaseFences:627 → executeCommands:358
    D-->>A: present fence / release fence 回传生产者
```

**读图顺序建议**：先顺着 ①→⑤ 走一遍，再针对感兴趣的段跳进对应章节看代码。

---

## 三、分层拆解：五段主线的源码锚点

### 3.1 生产段 — App 侧 buffer 从哪来

| 环节 | 源码入口（AOSP15 实测） | 说明 |
|---|---|---|
| 帧起点 | Choreographer `doFrame` | 对齐 Vsync 触发 |
| 绘制 | `frameworks_base_15/framework15/libs/hwui/renderthread/CanvasContext.cpp:572 draw()` | Skia 生成 GL/Vulkan 命令 |
| 提交 | `libs/gui/BLASTBufferQueue.cpp:764 onFrameAvailable` | buffer 入队 + fence 携带 |
| 同步 | `libs/gui/BLASTBufferQueue.cpp:872 syncNextTransaction` | 等所有 buffer ready 才 flush Transaction |

**AOSP15 关键变化**：`BLASTSyncEngine` 已移除，同步能力收进 `BLASTBufferQueue::syncNextTransaction`（05 知识地图 §2.3 已记录）。这是 14→15 最容易踩的认知坑——老资料里的 `setupSync/finishSync` 在 15 全仓 grep 无果。

> 深入：`05-Display-SF与Weston/more/BLASTBufferQueue.md`（303 行）、`05/01-逐节教程.md` §2。

### 3.2 同步段 — 状态与 buffer 如何原子汇合

核心机制：**Transaction 描述"图层该怎么摆"，BLASTBufferQueue 描述"图层的像素在哪"，两者必须同时生效，否则会出现"新位置配旧画面"的撕裂。**

```
Transaction（位置/裁剪/alpha/buffer）
  + syncNextTransaction 等 buffer ready
  → applyTransactions（一次原子提交）
  → Layer 状态更新
```

锚点：`SurfaceFlinger.cpp:3398 commitTransactions` → `:4101 commitTransactionsLocked(uint32_t transactionFlags)`，标志位机制确保只在状态变化时提交。

> 深入：`05/02-源码拆解.md`、`04-SurfaceFlinger源码深度分析.md`（313 行）。

### 3.3 合成决策段 — 每层走哪条路

| 决策者 | 源码 | 职责 |
|---|---|---|
| `Layer` | `Layer.cpp:365 commitTransaction` | 把 setter 积累的状态写进绘制状态 |
| `CompositionEngine` | `CompositionEngine.cpp:130 present(CompositionRefreshArgs&)` | 按 output 归并 layer，逐层定 composition type |
| `RenderEngine` | `RenderEngine.cpp:99 drawLayers` | 仅 CLIENT 层需要，Skia 合成到 client target |

**AOSP15 全 Skia 化**：`libs/renderengine/skia/` 下有 `SkiaGLRenderEngine`、`GaneshVkRenderEngine`、`GraphiteVkRenderEngine`；`RenderEngine.cpp:41 create()` 按 `GraphicsApi`(`RenderEngine.h:129`) 与 `SkiaBackend`(`:134`) 选后端。GL/Vulkan 只是 Skia 的绘制后端，不再是两套独立实现。

> 深入：`08/01-逐节教程.md` §7、`08/02-源码拆解.md` 六。

### 3.4 上屏段 — 从 C++ 对象到 DPU 寄存器

这是两个目录的**接缝处**，也是整合的核心价值所在：

```
CompositionEngine::present:130
  → HWComposer::getDeviceCompositionChanges:506   ← 旧名 validateDisplay
      → presentOrValidate:553 快路径 (canSkipValidate:531)
      ← changedCompositionTypes / requests
  → HWComposer::presentAndGetReleaseFences:627
      → AidlComposer::executeCommands:358  一次 binder 批量下发
      → dpu/DRM atomic commit
      ← present fence + release fences
```

| 方法 | 行号 | 为什么重要 |
|---|---|---|
| `getDeviceCompositionChanges` | `HWComposer.cpp:506` | 改名反映语义：不是单纯 validate，而是「取回合成决策」 |
| `canSkipValidate` | `:531` | 无 CLIENT 层且已过最早上屏时间 → 省一次 binder 往返 |
| `presentOrValidate` | `:553` | HAL 回填 `state==1` 表示已 present，跳过慢路径 |
| `presentAndGetReleaseFences` | `:627` | 快路径下只 flush 命令、回报 `presentError` |
| `executeCommands` | `AidlComposerHal.cpp:358` | `std::shared_mutex` 共享锁，多 display 并发提交 |

> 深入：`08/02-源码拆解.md` 二、补充 1/2/3（含逐行注释的真实代码片段）。

### 3.5 归因段 — 卡了到底怪谁

FrameTimeline 在三个点埋观测：

- App 起点：Choreographer `doFrame`
- SF 合成耗时：Layer/CompositionEngine
- HWC present 耗时：`getDeviceCompositionChanges` / `presentAndGetReleaseFences`

AOSP15 主循环由 `Scheduler::run:198` 驱动，`onMessageRefresh` 已消失（05 版本差异表已记录）——老资料里"onMessageRefresh 里做合成"的说法在 15 不适用。

> 深入：`05/00-知识地图.md` §2.1（虚线观测点）、`05/01-逐节教程.md` §5、12 性能章。

---

## 四、速查表：两目录内容索引

| 想解决什么问题 | 去哪个文件 | 章节 |
|---|---|---|
| 建立整体认知 | `05/00-知识地图.md` | §1/§2 双链路 Mermaid |
| App buffer 怎么来 | `05/01-逐节教程.md` | §2 |
| BLAST 同步细节 | `05/more/BLASTBufferQueue.md` | 全文 |
| SF 状态提交机制 | `05/02-源码拆解.md`、`05/04-...深度分析.md` | commit/Layer |
| Vsync / FrameTimeline | `05/01-逐节教程.md` | §5 |
| Composer HAL 接口演进 | `08/01-逐节教程.md` | §2 |
| HWC/DRM plane 分配 | `08/01-逐节教程.md`、`08/02-源码拆解.md` | §3 / 三 |
| gralloc / DMA-BUF / fence | `08/01-逐节教程.md` | §4 |
| GPU 驱动栈 / HWUI | `08/01-逐节教程.md` | §5 |
| RenderEngine 合成 | `08/01-逐节教程.md` | §7 |
| AOSP15 专项面试题 | `08/03-面试题.md` | §5（Q23~Q29） |
| Weston/Wayland/DRM 对照 | `05/01-逐节教程.md` | §6~7 |

---

### 4.5 关键路径速查（AOSP15 实测）

| 模块 | 正确路径 | 常见错写 |
|---|---|---|
| SF 主体 | `platform_frameworks_native/services/surfaceflinger/` | `frameworks/native/services/...`（14 及以前） |
| BLAST | `platform_frameworks_native/libs/gui/BLASTBufferQueue.cpp` | 带 `frameworks/native/` 前缀 |
| HWUI | `frameworks_base_15/framework15/libs/hwui/` | `frameworks_base_15/libs/hwui/`（缺 `framework15/`） |
| RenderEngine | `platform_frameworks_native/libs/renderengine/skia/` | `.../renderengine/gl/`（15 已无独立 GL 实现） |

---

## 五、调试验证：把主线映射到观测点

```bash
# 看合成决策与 HWC 行为
adb shell dumpsys SurfaceFlinger
adb shell dumpsys SurfaceFlinger --latency <layer>

# 看帧时间线归因（App/SF/HWC 三段）
adb shell dumpsys framestats
# 或 Perfetto: FrameTimeline + SurfaceFlinger 合成 trace

# 看 GPU/HWC 状态
adb shell dumpsys gfxinfo <pkg> framestats
adb shell cat /sys/kernel/debug/dma_buf/bufinfo    # DMA-BUF 泄漏
adb shell modetest -M <driver> -p                 # DRM plane 占用
```

观测点与段落对应：`dumpsys SurfaceFlinger` 看 ③④ 段；`gfxinfo/Perfetto FrameTimeline` 看 ⑤ 归因；`bufinfo` 看 ① 的 buffer 生命周期。

---

## 六、踩坑清单

1. **路径变迁**：AOSP15 的 SF 在 `services/surfaceflinger/`，BLAST 在兄弟仓 `libs/gui/`，均不带 `frameworks/native/` 前缀——沿用 14 的路径会找不到文件。
2. **`BLASTSyncEngine` 已移除**：15 里同步在 `BLASTBufferQueue::syncNextTransaction:872`，别再找 `setupSync/finishSync`。
3. **`validateDisplay` 已改名**：`getDeviceCompositionChanges:506`，且新增 `presentOrValidate` 快路径（`:553`）。旧资料的方法名全部失效。
4. **`onMessageRefresh` 消失**：15 由 `Scheduler::run:198` 驱动主循环，`SurfaceFlinger.cpp` 中已无 `onMessageRefresh`。
5. **RenderEngine 不再是 GL/Vulkan 两套实现**：全 Skia 化，后端只是 Skia 的绘制 API（`GraphicsApi:129` / `SkiaBackend:134`）。
6. **两个 checkout 等价**：`C:\D\otherproject\aosps` 与 `C:\D\android_project\aosps` 的 `platform_frameworks_native` 关键文件 md5 一致，行号可互用。

---

## 七、章节导航（去哪里看细节）

| 想搞清楚 | 去哪 |
|---|---|
| App 侧 buffer 生产与 BLAST 同步 | `05/01-逐节教程.md` §2、`05/more/BLASTBufferQueue.md` |
| Layer 树 / Transaction / 原子提交 | `05/04-SurfaceFlinger源码深度分析.md`、`05/02-源码拆解.md` |
| client/device 合成决策 | `05/00-知识地图.md` §2.1、`08/01-逐节教程.md` §2 |
| Composer AIDL 命令批量下发 | `08/02-源码拆解.md` 补充 3 |
| HWC plane 分配（DRM） | `08/01-逐节教程.md` §3、`08/02-源码拆解.md` 三 |
| gralloc / DMA-BUF / fence | `08/01-逐节教程.md` §4 |
| GPU 驱动栈 / HWUI / 调频 | `08/01-逐节教程.md` §5、§9 |
| FrameTimeline / jank 归因 | `05/00-知识地图.md` §2.1 虚线、`05/01-逐节教程.md` §5 |
| AOSP15 专项考点 | `08/03-面试题.md` Q23–Q29 |

> 学习法：先按本文主线走通一遍，再带着问题跳进对应章节深挖；最后用 `07` 章节导航复盘。
