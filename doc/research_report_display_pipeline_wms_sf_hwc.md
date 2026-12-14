# WMS → SurfaceFlinger → HWC 显示链路：核心代码逐层取证

> 分析日期：2026-12-14  
> 版本坐标：Java 层 Android 15（`Build.VERSION_CODES.VANILLA_ICE_CREAM = 35`，`frameworks_base_15/framework15/core/java/android/os/Build.java:1238`）；Native 层为本工作区平铺单仓 `platform_frameworks_native`（Android 15 / main 快照，**路径不带 `frameworks/native/` 前缀**）。  
> 取证方式：工作区真实源码逐行核对，所有行号锚点均来自本机文件。

---

## 一、结论先行

**这条链路在 Android 15 上依然成立，但帧驱动入口和事务消费机制与常见的"旧版直觉"有三处关键差异。**

1. **帧驱动入口不是 `SurfaceFlinger::onMessageReceived`，而是 `MessageQueue::Handler` → `Scheduler::onFrameSignal` → `ICompositor::commit()`**。`SurfaceFlinger.cpp` 中并不存在 `onFrameSignal` 符号；它在 `Scheduler/Scheduler.cpp:204`，经纯虚接口 `ICompositor`（`Scheduler/include/scheduler/interface/ICompositor.h:43`）回调 SF，这是 Android 14+ 调度器重构的结果。
2. **客户端 apply() 之后不存在"客户端队列"**。`Transaction.apply()` 经 Binder `setTransactionState()` 一次性推入 SF 端，SF 在 commit 阶段由 `TransactionHandler::flushTransactions` 批量消费（`SurfaceFlinger.cpp:2461-2475`）。队列在 SF 进程内，不在客户端。
3. **DEVICE/CLIENT 分配是"两步裁决"**：SF 先用 `anyLayersRequireClientComposition()` 预判（`Display.cpp:253`），再由 HWC `getDeviceCompositionChanges()` 终裁（`Display.cpp:258` → `HWComposer.cpp:579`）。HWC 可改写 SF 的预判结果，因此 RenderEngine 的绘制必须在终裁之后按最终结果执行。

一句话定位：**WMS 只负责把窗口状态写成 Transaction 并提交；真正的合成策略协商、GPU 绘制、HWC 提交与 fence 回传全部在 SurfaceFlinger 进程完成。**



---

## 二、总览：四层链路与版本矩阵

### 2.1 版本矩阵

| 层              | 工作区路径                                                 | 版本证据                                                              | 备注                |
| -------------- | ----------------------------------------------------- | ----------------------------------------------------------------- | ----------------- |
| Java 框架        | `frameworks_base_15/framework15/`                     | `core/java/android/os/Build.java:1238` `VANILLA_ICE_CREAM = 35`   | Android 15        |
| Native 客户端     | `platform_frameworks_native/libs/gui/`                | `SurfaceComposerClient.cpp:1285` `Transaction::apply(bool, bool)` | Android 15 / main |
| SurfaceFlinger | `platform_frameworks_native/services/surfaceflinger/` | `SurfaceFlinger.cpp:2645` `commit()` 新签名                          | 调度器已重构            |
| HWC HAL        | `.../DisplayHardware/`                                | `AidlComposerHal.cpp` / `HidlComposerHal.cpp` 并存                  | AIDL/HIDL 双后端     |

### 2.2 全链路总览

```mermaid
sequenceDiagram
    participant App as App/ViewRootImpl
    participant WMS as WMS(Java)
    participant SC as SurfaceControl(JNI)
    participant SFC as SurfaceComposerClient(Native)
    participant SF as SurfaceFlinger
    participant Sch as Scheduler/MessageQueue
    participant CE as CompositionEngine
    participant HWC as HWComposer/HAL
    participant DRV as Display Driver

    App->>WMS: relayoutWindow (Binder)
    WMS->>WMS: performSurfacePlacement → prepareSurfaces
    WMS->>SC: Transaction.show/setBuffer + apply()
    SC->>SFC: nativeApplyTransaction (零拷贝强转)
    SFC->>SF: setTransactionState (Binder)
    Note over SF: 事务入 SF 端队列，等待 commit

    Sch->>Sch: VSync → Handler.dispatchFrame
    Sch->>SF: onFrameSignal → ICompositor.commit()
    SF->>SF: updateLayerSnapshots / flushTransactions
    SF->>SF: commitTransactions → composite()

    SF->>CE: prepareFrame → chooseCompositionStrategy
    CE->>HWC: getDeviceCompositionChanges (validate)
    HWC-->>CE: changedTypes (DEVICE/CLIENT 终裁)
    CE->>CE: RenderEngine 绘制 CLIENT layers
    CE->>HWC: setLayerBuffer + setClientTarget
    HWC->>DRV: present
    DRV-->>HWC: presentFence
    HWC-->>SF: releaseFences
```



```plaintext
[WMS/App Java]
 ViewRootImpl.relayoutWindow()            ViewRootImpl.java:3667
  → WMS 布局周期 performSurfacePlacement() WindowSurfacePlacer.java:118/133
  → WindowAnimator.animate() 合入 pendingTransaction  WindowAnimator.java:111/168
  → DisplayContent.prepareSurfaces()       DisplayContent.java:5575
  → SurfaceControl.Transaction.show/setBuffer/...
  → Transaction.apply()                    SurfaceControl.java:2869 → :2917 nativeApplyTransaction
        │ JNI 桥接（jlong 强转指针，无拷贝）  android_view_SurfaceControl.cpp:541
        ▼ Binder IPC
 SurfaceComposerClient::Transaction::apply → sf->setTransactionState()   SurfaceComposerClient.cpp:1184/1361
        ▼
[SurfaceFlinger 进程 · 主线程]
 setTransactionState() 收事务 + 权限 sanitize   SurfaceFlinger.cpp:4856
 Scheduler/FrameTargeter 驱动帧（非 onFrameSignal）
  → updateLayerSnapshots() → TransactionHandler::flushTransactions → LayerSnapshotBuilder  :2461
  → commitTransactions() / commitTransactionsLocked()                    :3398 / :4101
  → composite(pacesetterId, frameTargeters)                              :2788
        │
        ├─① Output::prepareFrame() → chooseCompositionStrategy()          Output.cpp:1149/1159
        │      → Display::chooseCompositionStrategy()                     Display.cpp:237
        │      → anyLayersRequireClientComposition()【SF 预判】            Display.cpp:253
        │      → hwc.getDeviceCompositionChanges()【HWC validate 终裁】    Display.cpp:258
        │
        ├─② RenderEngine 绘制 CLIENT layers → client target buffer        Output.cpp:1296
        │      （HWC 若改CompositionType，需按终裁结果重绘）
        └─③ HWC 提交
               setLayerBuffer(DEVICE layers) / setClientTarget(CLIENT)     HWComposer.cpp:494
               → presentAndGetReleaseFences()                             HWComposer.cpp:627
                    hwcDisplay->present(&lastPresentFence)                 :652
                    hwcDisplay->getReleaseFences(&releaseFences)           :656
        ▼
[Kernel/Display] panel 点亮 → presentFence 上屏确认 / releaseFence 旧 buffer 复用

```

---





## 三、分层拆解

### 3.1 第一层：WMS 布局周期（Java）

布局入口在 `ViewRootImpl`，经 Binder 进入 WMS 的 surface placement 循环，最终由 `WindowAnimator` 提交事务。

| 步骤 | 方法                                               | 文件:行号                                                                     |
| -- | ------------------------------------------------ | ------------------------------------------------------------------------- |
| 1  | `relayoutWindow()`                               | `core/java/android/view/ViewRootImpl.java:3667`                           |
| 2  | `performSurfacePlacement(force)`                 | `services/core/java/com/android/server/wm/WindowSurfacePlacer.java:118`   |
| 3  | `performSurfacePlacementLoop()`                  | 同上 `:133`                                                                 |
| 4  | `mRoot.performSurfacePlacement()`                | 同上 `:177`                                                                 |
| 5  | `DisplayContent.prepareSurfaces()`               | `services/core/java/com/android/server/wm/DisplayContent.java:5575`       |
| 6  | `WindowAnimator.animate()` 合入 pendingTransaction | `services/core/java/com/android/server/wm/WindowAnimator.java:111`、`:168` |
| 7  | `mTransaction.apply()`                           | 同上 `:203`                                                                 |

> 关键：`WindowAnimator.java:168` 的 `mTransaction.merge(dc.getPendingTransaction())` 把每个 DisplayContent 的待提交操作合并到全局事务，这是 WMS 侧唯一的批量出口。

### 3.2 第二层：Java → Native 桥接（零拷贝 JNI）

`frameworks_base_15/framework15/core/java/android/view/SurfaceControl.java:2917`：

```java
private void apply(boolean sync, boolean oneWay) {
    applyResizedSurfaces();          // 处理尺寸变更回调
    notifyReparentedSurfaces();      // 处理重父级回调
    nativeApplyTransaction(mNativeObject, sync, oneWay);
}
```

JNI 侧 `core/jni/android_view_SurfaceControl.cpp:541`：

```cpp
static void nativeApplyTransaction(JNIEnv* env, jclass clazz, jlong transactionObj,
                                   jboolean sync, jboolean oneWay) {
    auto transaction = reinterpret_cast<SurfaceComposerClient::Transaction*>(transactionObj);
    transaction->apply(sync, oneWay);
}
```

**机制要点**：`mNativeObject` 是 `SurfaceComposerClient::Transaction*` 的整数句柄，JNI 仅做 `reinterpret_cast`，**无数据拷贝**。注册点在同文件 `:2265-2266`。

### 3.3 第三层：Native 客户端 → SurfaceFlinger（Binder）

`platform_frameworks_native/libs/gui/SurfaceComposerClient.cpp:1285` `Transaction::apply(bool, bool)`，核心提交段在 `:1360-1362`：

```cpp
sp<ISurfaceComposer> sf(ComposerService::getComposerService());
status_t binderStatus =
        sf->setTransactionState(mFrameTimelineInfo, composerStates, displayStates, flags,
                                applyToken, mInputWindowCommands, mDesiredPresentTime,
                                mIsAutoTimestamp, mUncacheBuffers, hasListenerCallbacks,
                                listenerCallbacks, mId, mMergedTransactionIds);
```

- Binder 接口声明：`libs/gui/ISurfaceComposer.cpp:63`；转发实现 `:200`。
- `oneWay` 时置 `eOneWay` 标志（`SurfaceComposerClient.cpp:1344`），同步与 one-way 冲突时同步优先（`:1340-1343`）。

### 3.4 第四层：SF 接收事务与帧驱动

**接收端** `services/surfaceflinger/SurfaceFlinger.cpp:4856`：

```cpp
status_t SurfaceFlinger::setTransactionState(
        const FrameTimelineInfo& frameTimelineInfo, Vector<ComposerState>& states, ...) {
    IPCThreadState* ipc = IPCThreadState::self();
    const int originPid = ipc->getCallingPid();
    uint32_t permissions = LayerStatePermissions::getTransactionPermissions(originPid, originUid);
    for (auto& composerState : states) {
        composerState.state.sanitize(permissions);   // 按权限裁剪 layer 状态
    }
    ...
}
```

**帧驱动入口（重点校准）**：

| 环节            | 方法                                       | 文件:行号                                                |
| ------------- | ---------------------------------------- | ---------------------------------------------------- |
| VSync 到达，投递消息 | `MessageQueue::Handler::dispatchFrame()` | `Scheduler/MessageQueue.cpp:33`                      |
| Looper 处理消息   | `MessageQueue::Handler::handleMessage()` | `Scheduler/MessageQueue.cpp:44`                      |
| 纯虚帧信号         | `onFrameSignal()`                        | `Scheduler/MessageQueue.cpp:46`、`MessageQueue.h:114` |
| 调度器实现         | `Scheduler::onFrameSignal()`             | `Scheduler/Scheduler.cpp:204`                        |
| 开始帧计时         | `FrameTargeter::beginFrame()`            | `Scheduler/Scheduler.cpp:217`                        |
| 回调合成器 commit  | `compositor.commit()`                    | `Scheduler/Scheduler.cpp:242`                        |
| SF 实现 commit  | `SurfaceFlinger::commit()`               | `SurfaceFlinger.cpp:2645`                            |

> `Scheduler::onFrameSignal` 先为 pacesetter 与所有 follower display 调用 `beginFrame`（`Scheduler.cpp:217`、`:236`），再调用 `compositor.commit(pacesetterId, targets)`。ICompositor 接口定义在 `Scheduler/include/scheduler/interface/ICompositor.h:43`（commit）与 `:47`（composite）。

### 3.5 第五层：commit 阶段（FrontEnd / LayerSnapshot）

`SurfaceFlinger.cpp:2461` `updateLayerSnapshots()` 是事务批处理与快照生成的汇合点：

```cpp
bool SurfaceFlinger::updateLayerSnapshots(VsyncId vsyncId, nsecs_t frameTimeNs,
                                          bool flushTransactions, bool& outTransactionsAreEmpty) {
    frontend::Update update;
    if (flushTransactions) {
        SFTRACE_NAME("TransactionHandler:flushTransactions");
        // 在 mStateLock 外保留 transactions 副本，避免销毁回调死锁
        ...
    }
    mLayerSnapshotBuilder.update(args);   // 生成 LayerSnapshot (:2532)
}
```

| 组件                      | 文件                                   | 职责                         |
| ----------------------- | ------------------------------------ | -------------------------- |
| `TransactionHandler`    | `FrontEnd/TransactionHandler.cpp`    | 事务排队与 flush                |
| `LayerSnapshotBuilder`  | `FrontEnd/LayerSnapshotBuilder.cpp`  | 由 RequestedLayerState 构建快照 |
| `LayerSnapshot`         | `FrontEnd/LayerSnapshot.cpp:102`     | 快照对象，含 unique sequence id  |
| `LayerLifecycleManager` | `FrontEnd/LayerLifecycleManager.cpp` | 层生命周期与全局变更标志               |

`updateLayerSnapshots` 产出三类全局变更标志（`SurfaceFlinger.cpp:2534-2543`）：`InputInfo`、`VisibleRegionsDirty`、`Hierarchy/FrameRate` 相关同步——这解释了为什么一次事务提交可能影响输入派发（与 ANR 报告中的 `InputMonitor` 链路衔接）。

随后 `SurfaceFlinger.cpp:3398` `commitTransactions()` 调用 `:3407` `commitTransactionsLocked(clearTransactionFlags(eTransactionMask))`，把已缓存状态推进到当前帧。

### 3.6 第六层：composite 与合成策略协商

`SurfaceFlinger.cpp:2788` `composite(PhysicalDisplayId, const FrameTargeters&)` 组装 `CompositionRefreshArgs`，把物理屏与虚拟屏的 composition display 加入 `refreshArgs.outputs`（`:2812`、`:2825`）。

每个 Output 的策略协商在 `CompositionEngine/src/Output.cpp:1149`：

```cpp
void Output::prepareFrame() {
    auto& outputState = editState();
    if (!outputState.isEnabled) return;

    std::optional<android::HWComposer::DeviceRequestedChanges> changes;
    bool success = chooseCompositionStrategy(&changes);   // ← HWC validate
    resetCompositionStrategy();
    outputState.strategyPrediction = CompositionStrategyPredictionState::DISABLED;
    outputState.previousDeviceRequestedChanges = changes;
    if (success) {
        applyCompositionStrategy(changes);               // 应用 DEVICE/CLIENT 终裁
    }
    finishPrepareFrame();
}
```

`chooseCompositionStrategy` 在 `CompositionEngine/src/Display.cpp:237`，两步裁决：

```cpp
auto& hwc = getCompositionEngine().getHwComposer();
const bool requiresClientComposition = anyLayersRequireClientComposition();  // ① SF 预判 (:253)

status_t result = hwc.getDeviceCompositionChanges(*halDisplayId, requiresClientComposition,
        getState().earliestPresentTime, getState().expectedPresentTime,
        getState().frameInterval, outChanges);   // ② HWC 终裁 (:258)
```

HWC 终裁结果来自 `HWComposer.cpp:579` 的 `getChangedCompositionTypes(&changedTypes)`。RenderEngine 实例由 `CompositionEngine.cpp:68` `getRenderEngine()` 提供，在 `Output.cpp:1296` 取得引用用于 CLIENT 层绘制。


### 3.7 第七层：HWC 提交与双 fence

| 动作                | 方法                                       | 文件:行号                                             |
| ----------------- | ---------------------------------------- | ------------------------------------------------- |
| 设置 CLIENT 合成目标    | `HWComposer::setClientTarget()`          | `DisplayHardware/HWComposer.cpp:494`（实际下发 `:501`） |
| 终裁类型查询            | `getChangedCompositionTypes()`           | 同上 `:579`                                         |
| present + 取 fence | `presentAndGetReleaseFences()`           | 同上 `:627`                                         |
| 真正 present        | `hwcDisplay->present(&lastPresentFence)` | 同上 `:652`                                         |
| 取 release fence   | `hwcDisplay->getReleaseFences()`         | 同上 `:656`                                         |

```cpp
// HWComposer.cpp:652-660
auto error = hwcDisplay->present(&displayData.lastPresentFence);
RETURN_IF_HWC_ERROR_FOR("present", error, displayId, UNKNOWN_ERROR);

std::unordered_map<HWC2::Layer*, sp<Fence>> releaseFences;
error = hwcDisplay->getReleaseFences(&releaseFences);
RETURN_IF_HWC_ERROR_FOR("getReleaseFences", error, displayId, UNKNOWN_ERROR);
displayData.releaseFences = std::move(releaseFences);
```

**fence 语义**：

- `presentFence`：本帧已被显示管线接收，用于确认"上屏"；
- `releaseFence`：上一帧的 buffer 已不再被 HWC 引用，可回环复用。

若 `validateWasSkipped`（`HWComposer.cpp:637`），走 `executeCommands()` 快路径，直接返回缓存的 `presentError`。

---

## 四、速查表

### 4.1 核心方法索引

| 层          | 文件（工作区相对路径）                                                               | 方法                                | 行号          |
| ---------- | ------------------------------------------------------------------------- | --------------------------------- | ----------- |
| App        | `frameworks_base_15/framework15/core/java/android/view/ViewRootImpl.java` | `relayoutWindow`                  | 3667        |
| WMS        | `.../services/core/java/com/android/server/wm/WindowSurfacePlacer.java`   | `performSurfacePlacement`         | 118 / 133   |
| WMS        | `.../WindowAnimator.java`                                                 | `animate` / `apply`               | 111 / 203   |
| WMS        | `.../DisplayContent.java`                                                 | `prepareSurfaces`                 | 5575        |
| Java 事务    | `.../core/java/android/view/SurfaceControl.java`                          | `Transaction.apply`               | 2869 / 2917 |
| JNI        | `.../core/jni/android_view_SurfaceControl.cpp`                            | `nativeApplyTransaction`          | 541         |
| Native 客户端 | `platform_frameworks_native/libs/gui/SurfaceComposerClient.cpp`           | `Transaction::apply`              | 1285        |
| Binder 接口  | `platform_frameworks_native/libs/gui/ISurfaceComposer.cpp`                | `setTransactionState`             | 63 / 200    |
| SF 接收      | `.../services/surfaceflinger/SurfaceFlinger.cpp`                          | `setTransactionState`             | 4856        |
| 帧信号        | `.../Scheduler/MessageQueue.cpp`                                          | `dispatchFrame` / `handleMessage` | 33 / 44     |
| 帧调度        | `.../Scheduler/Scheduler.cpp`                                             | `onFrameSignal`                   | 204         |
| SF 提交      | `.../SurfaceFlinger.cpp`                                                  | `commit` / `composite`            | 2645 / 2788 |
| FrontEnd   | `.../SurfaceFlinger.cpp`                                                  | `updateLayerSnapshots`            | 2461        |
| FrontEnd   | `.../FrontEnd/LayerSnapshot.cpp`                                          | `LayerSnapshot` ctor              | 102         |
| 事务提交       | `.../SurfaceFlinger.cpp`                                                  | `commitTransactions`              | 3398 / 4101 |
| 策略协商       | `.../CompositionEngine/src/Display.cpp`                                   | `chooseCompositionStrategy`       | 237         |
| Output 准备  | `.../CompositionEngine/src/Output.cpp`                                    | `prepareFrame`                    | 1149        |
| HWC        | `.../DisplayHardware/HWComposer.cpp`                                      | `setClientTarget`                 | 494         |
| HWC        | `.../DisplayHardware/HWComposer.cpp`                                      | `presentAndGetReleaseFences`      | 627         |

### 4.2 与用户初稿的差异对照

| 初稿表述                             | 源码事实                                                          | 判定      |
| -------------------------------- | ------------------------------------------------------------- | ------- |
| `onFrameSignal (VSync)` 直接触发 SF  | 在 `Scheduler::onFrameSignal`，经 `ICompositor::commit()` 回调 SF  | 需修正归属   |
| `Native SurfaceFlinger 客户端队列`    | 队列在 SF 端 `TransactionHandler`，客户端无队列                          | 需修正位置   |
| commit: FrontEnd → LayerSnapshot | `updateLayerSnapshots` → `LayerSnapshotBuilder`               | 正确      |
| composite 协商合成策略                 | `Output::prepareFrame` → `Display::chooseCompositionStrategy` | 正确      |
| RenderEngine 绘制 CLIENT layers    | `Output.cpp:1296` 取 RenderEngine                              | 正确      |
| HWC validate → 最终分配              | 预判 + 终裁两步                                                     | 需补充两步语义 |
| presentFence / releaseFence 回传   | `HWComposer.cpp:652` / `:656`                                 | 正确      |

---

## 五、调试验证

| 目的       | 命令 / 工具                                              | 观察点                                                  |
| -------- | ---------------------------------------------------- | ---------------------------------------------------- |
| 帧时间线     | `dumpsys SurfaceFlinger --latency <layer>`           | presentFence 延迟与掉帧                                   |
| VSync 调度 | `dumpsys SurfaceFlinger --displaysync`               | `FrameTargeter` 相位与 deadline                         |
| 合成类型     | `dumpsys SurfaceFlinger \| grep -E "CLIENT\|DEVICE"` | 预判 vs 终裁是否被改写                                        |
| 逐帧时序     | Perfetto `gfx` + `SurfaceFlinger` track              | `onFrameSignal` → `commit` → `composite` → `present` |
| 事务追踪     | `atrace ... gfx,view,wm`                             | `TransactionHandler:flushTransactions` 段             |
| 行号核对     | `grep -n "VANILLA_ICE_CREAM = 35" .../Build.java`    | 版本锚点                                                 |

---

## 六、踩坑清单

1. **路径前缀**：本工作区 native 是平铺单仓，写脚本用 `platform_frameworks_native/services/surfaceflinger/...`，**不要**带 `frameworks/native/`。
2. **CRLF 污染**：改动这些源码前先 `git config core.autocrlf false`，否则 `git diff` 会被行尾符伪差异淹没（见 `project_analysis.md` P4）。
3. **别在 SF 里 grep `onFrameSignal`**：该符号在 `Scheduler/Scheduler.cpp`，SF 侧入口是 `commit()` / `composite()`。
4. **合成类型会被 HWC 改写**：`getChangedCompositionTypes()` 可能推翻 SF 预判，不能假定一次绘制定终身。
5. **fence 语义不可混用**：presentFence = 上屏确认；releaseFence = 旧 buffer 可回收。ANR/掉帧归因时二者含义不同。
6. **线程上下文**：`SurfaceFlinger::commit()` 运行在 main thread context（`FTL_FAKE_GUARD(kMainThreadContext)`），而 `setTransactionState()` 运行在 Binder 线程——跨线程状态同步依赖 `mStateLock`。
7. **版本错位风险**：`doc/Binder数据传输示例流程分析.md` 标题写 android14-6.1，而本工作区内核为 6.15.0；本文只涵盖 Java 15 + Native 15，跨内核引用行号前务必重新核对。

---

## 附：核查命令清单

```bash
FW="C:/D/android_project/aosps/frameworks_base_15/framework15"
SF="C:/D/android_project/aosps/platform_frameworks_native/services/surfaceflinger"

# 版本取证
grep -n "VANILLA_ICE_CREAM = 35" "$FW/core/java/android/os/Build.java"

# 帧入口
grep -n "onFrameSignal" "$SF/Scheduler/Scheduler.cpp" "$SF/Scheduler/MessageQueue.cpp"

# SF 核心方法边界
grep -nE "SurfaceFlinger::(commit|composite|updateLayerSnapshots|setTransactionState)" "$SF/SurfaceFlinger.cpp"

# HWC 提交
grep -nE "presentAndGetReleaseFences|getChangedCompositionTypes|setClientTarget" "$SF/DisplayHardware/HWComposer.cpp"
```
