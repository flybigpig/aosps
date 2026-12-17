# InputManager 核心代码解析（AOSP 15）

> 源码基线：`platform_frameworks_native/services/inputflinger/InputManager.cpp`（A15，302 行）
> 配套：`InputManager.h`、`InputListener.h/.cpp`、`InputDispatcherFactory.cpp`、`InputReaderFactory.cpp`、`rust/lib.rs`
> 所有行号经 `nl -ba` / `grep -n` 实测，非推算。

---

## 一、结论前置

`InputManager.cpp` 本身**不处理任何输入事件**——它是一个**管道组装器（Pipeline Assembler）**：把 7 个独立 Stage 按"事件流的反序"构造出来，用 `TracedInputListener` 逐层包裹，再对外暴露 `start/stop/monitor/dump` 与 Binder 接口。

理解这个文件的钥匙在 `:117–126` 的事件流注释——**构造顺序与事件流方向正好相反**：

```
事件流：InputReader → UnwantedInteractionBlocker → InputFilter → PointerChoreographer
                    → InputProcessor → InputDeviceMetricsCollector → InputDispatcher
构造序：InputDispatcher（终点）→ …逐层往外包… → InputReader（入口）
```

A15 三个最值得注意的点：

1. **Rust FFI 引导**（`:85–113`）：`InputFilter` 可由 Rust 实现，经 cxxbridge + Binder 指针双向移交——这是 AOSP 把 Rust 引入 InputFlinger 的桥接范式。
2. **protected 析构**（`InputManager.h:118`）：强制经 `sp<>` 引用计数管理生命周期，禁止栈上创建。
3. **`dump(int fd)` 是空壳**（`:288–295`）：只写固定头，真正内容在 `dump(std::string&)`（`:240`）——容易被误导。

---

## 二、类定位与所有权

### 2.1 双角色声明

`InputManager.h:116`：

```cpp
class InputManager : public InputManagerInterface, public BnInputFlinger {
```

| 基类 | 头文件位置 | 角色 |
|---|---|---|
| `InputManagerInterface` | `InputManager.h:79`（继承 `virtual RefBase`） | 本地 C++ 接口：`start/stop/monitor/dump` 纯虚（`:86/89/110/113`） |
| `BnInputFlinger` | `BnInputFlinger.h`（AIDL 生成） | 系统服务对外 Binder 端点：`createInputChannel`/`setFocusedWindow` 等 |

一个文件承载两个身份：既持有 InputFlinger 内部管道，又是跨进程 Binder 服务端。

### 2.2 所有权语义（精确到成员）

`InputManager.h:145–161`：

| 成员 | 类型 | 行号 | 所有权 |
|---|---|---|---|
| `mReader` | `unique_ptr<InputReaderInterface>` | `:145` | 独占 |
| `mBlocker` | `unique_ptr<UnwantedInteractionBlockerInterface>` | `:147` | 独占 |
| `mInputFilter` | `unique_ptr<InputFilterInterface>` | `:149` | 独占 |
| `mChoreographer` | `unique_ptr<PointerChoreographerInterface>` | `:151` | 独占 |
| `mProcessor` | `unique_ptr<InputProcessorInterface>` | `:153` | 独占 |
| `mCollector` | `unique_ptr<InputDeviceMetricsCollectorInterface>` | `:155` | 独占 |
| `mDispatcher` | `unique_ptr<InputDispatcherInterface>` | `:157` | 独占 |
| `mInputFlingerRust` | `shared_ptr<IInputFlingerRust>` | `:159` | **共享**（与 Rust 侧） |
| `mTracingStages` | `vector<unique_ptr<TracedInputListener>>` | `:161` | 独占（装饰器链） |

7 个 Stage 全 `unique_ptr`——独占语义精确表达"InputManager 是唯一所有者"；唯独 `mInputFlingerRust` 用 `shared_ptr`，因为它同时被 C++ 与 Rust 两侧引用。

### 2.3 继承与构造关系图

```mermaid
classDiagram
    class RefBase
    class InputManagerInterface {
        <<interface>>
        +start() status_t
        +stop() status_t
        +monitor() void
        +dump(string) void
    }
    class BnInputFlinger {
        <<AIDL stub>>
        +createInputChannel()
        +setFocusedWindow()
    }
    class InputManager {
        -mReader unique_ptr
        -mBlocker unique_ptr
        -mInputFilter unique_ptr
        -mChoreographer unique_ptr
        -mProcessor unique_ptr
        -mCollector unique_ptr
        -mDispatcher unique_ptr
        -mInputFlingerRust shared_ptr
        -mTracingStages vector
        +start() status_t
        +stop() status_t
    }
    RefBase <|-- InputManagerInterface
    InputManagerInterface <|-- InputManager
    BnInputFlinger <|-- InputManager
```

---

## 三、构造函数：责任链的构建期倒序组装

### 3.1 构造序 vs 事件流

构造函数 `:127–164`。源码顶部注释 `:117–126` 给出事件流方向，而构造代码**从终点往入口倒着建**——每一步都把 `*mTracingStages.back()`（上一层的 trace 包装）作为下游 listener 传入：

| 构造次序 | 行号 | 创建的对象 | Traced 包装 |
|---|---|---|---|
| ① 最内层（终点） | `:133` | `mDispatcher = createInputDispatcher(...)` | `"InputDispatcher"` `:134–135` |
| ② | `:138` | `mInputFilter = make_unique<InputFilter>(*back(), *mInputFlingerRust, ...)` | `"InputFilter"` `:140–141` |
| ③ | `:145` | `mCollector = make_unique<InputDeviceMetricsCollector>(*back())` | `"MetricsCollector"` `:146–147` |
| ④ | `:150` | `mProcessor = make_unique<InputProcessor>(*back())` | `"InputProcessor"` `:151–152` |
| ⑤ | `:154` | `mChoreographer = ...` | `"PointerChoreographer"` `:156–157` |
| ⑥ | `:159` | `mBlocker = make_unique<UnwantedInteractionBlocker>(*back())` | `"UnwantedInteractionBlocker"` `:160–161` |
| ⑦ 最外层（入口） | `:163` | `mReader = createInputReader(readerPolicy, *back())` | 无（链入口） |

关键代码（`:133–135`）：

```cpp
mDispatcher = createInputDispatcher(dispatcherPolicy);
mTracingStages.emplace_back(
        std::make_unique<TracedInputListener>("InputDispatcher", *mDispatcher));
```

### 3.2 为什么倒序：责任链模式的构建期实现

每个 Stage 构造时接收 `*mTracingStages.back()` 作为下游 listener（`:138`、`:145`、`:150`、`:159`、`:163`）。这是**责任链模式的构建期实现**：

1. 先造终点 Dispatcher（`:133`），压入它的 Traced 包装（`:134–135`）；
2. 再造 InputFilter（`:138`），把 `*back()`（即刚压入的 Dispatcher 包装）作为下游传入，然后压入自己的包装（`:140–141`）；
3. 依此类推，直到最外层 Reader（`:163`）拿到的是包裹了全部 6 层的 listener。

事件到达时，从 Reader 出发逐层调用 `notify()`，每层 `TracedInputListener` 加 systrace 点后转发给下一层——这就是 Perfetto 里看到 `InputDispatcher::notifyMotion` 等分段标签的来源。

### 3.3 TracedInputListener：装饰器模式

`InputListener.h:80` 定义：

```cpp
class TracedInputListener : public InputListenerInterface {
    explicit TracedInputListener(const char* name, InputListenerInterface& innerListener);  // :82
    InputListenerInterface& mInnerListener;  // :94
};
```

持有 `InputListenerInterface& mInnerListener`（`:94`），在 `notifyKey`（`InputListener.cpp:117`）里加 trace 后转发：

```cpp
void TracedInputListener::notifyKey(const NotifyKeyArgs& args) {
    constexpr static auto& fnName = __func__;
    ATRACE_NAME_IF(ATRACE_ENABLED(),
                   StringPrintf("%s::%s(id=0x%" PRIx32 ")", mName, fnName, args.id));
    mInnerListener.notify(args);   // :121
}
```

`notifyMotion` 同构（`:124–128`）。**装饰器模式的价值**：给每个 Stage 加 tracing，却不改动任何 Stage 自身代码——横向关注点（可观测性）与业务逻辑解耦。

### 3.4 两个条件编译 Stage

| Feature flag | 声明 | 控制的 Stage |
|---|---|---|
| `ENABLE_INPUT_DEVICE_USAGE_METRICS` | `:41–42`（sysprop，默认 true） | `mCollector`（`:144–148`） |
| `ENABLE_INPUT_FILTER_RUST` | `:44`（编译期 flag） | `mInputFilter`（`:137–142`） |

关闭时对应 `unique_ptr` 为空——但 `getInputFilter()`（`:226–228`）无条件解引用 `*mInputFilter`，调用方必须自己确认 flag（详见踩坑清单）。

---

## 四、Rust FFI 引导（A15 新增）

### 4.1 整体链路

`createInputFlingerRust()`（`:85–113`）在构造函数第一行被调用（`:131`，仅 Rust filter flag 开启时）。它完成"语言边界 + Binder 边界"双重移交：

```mermaid
sequenceDiagram
    participant IM as InputManager (C++)
    participant CB as Callback (BnInputFlingerRustBootstrapCallback)
    participant BR as cxxbridge
    participant RS as Rust (lib.rs)

    IM->>CB: SharedRefBase::make<Callback>() (:106)
    IM->>BR: create_inputflinger_rust(binderToPointer(*callback)) (:107)
    BR->>RS: unsafe fn create_inputflinger_rust(ptr) (lib.rs:71)
    RS->>CB: onProvideInputFlingerRust(service) (:89)
    Note over CB: mService = service
    IM->>CB: consumeInputFlingerRust() (:108)
    CB-->>IM: mService.reset() 交出所有权 (:98)
    IM->>IM: LOG_ALWAYS_FATAL_IF(!service) (:109)
```

### 4.2 四个关键点

**1. `binderToPointer()`（`:68–74`）——跨 FFI 所有权转移**

```cpp
IInputFlingerRustBootstrapCallbackAIBinder* binderToPointer(
        const sp<IInputFlingerRustBootstrapCallback>& callback) {
    AIBinder* ptr = callback->asBinder().get();
    AIBinder_incStrong(ptr);   // :72 —— 手动增加强引用，所有权交给 Rust 侧
    return reinterpret_cast<...>(ptr);
}
```

`AIBinder_incStrong(ptr)`（`:72`）把强引用计数交给 Rust——Rust 侧用完必须 `AIBinder_decStrong`，否则泄漏。这是 FFI 边界上最容易出错的地方。

**2. `Callback` 局部类（`:88–104`）**

继承 `BnInputFlingerRustBootstrapCallback`，`onProvideInputFlingerRust()`（`:89`）接收 Rust 回传的实现存入 `mService`。局部类把实现细节限制在函数内，不污染命名空间。

**3. `consumeInputFlingerRust()`（`:96–100`）——移动语义转移**

```cpp
std::shared_ptr<IInputFlingerRust> consumeInputFlingerRust() {
    std::shared_ptr<IInputFlingerRust> service = mService;
    mService.reset();   // :98 —— 交出唯一引用
    return service;
}
```

`reset()` 实现所有权的移动——返回后 callback 不再持有，唯一强引用归 `mInputFlingerRust`。

**4. `LOG_ALWAYS_FATAL_IF(!service)`（`:109–111`）**

引导失败直接 fatal，无降级路径——Rust InputFilter 是硬依赖，不存在"C++ 兜底实现"。

### 4.3 Rust 侧入口

`rust/lib.rs:71`：

```rust
unsafe fn create_inputflinger_rust(
    callback: *mut ffi::IInputFlingerRustBootstrapCallbackAIBinder) {
    if callback.is_null() {
        panic!("create_inputflinger_rust cannot be called with a null callback");  // :80
    }
    ...
}
```

cxxbridge 声明在 `lib.rs:53–54`，`IInputFlingerRust` 类型在 `:35–37`。Rust 侧用 `panic!` 对应 C++ 侧的 fatal——两侧都不容忍引导失败。

---

## 五、start / stop：严格的顺序契约

### 5.1 start（`:170–186`）

```cpp
status_t InputManager::start() {
    status_t result = mDispatcher->start();   // :171 —— 先派发线程
    if (result) { ALOGE(...); return result; }
    result = mReader->start();                // :177 —— 后读取线程
    if (result) {
        ALOGE(...);
        mDispatcher->stop();                  // :181 —— 失败回滚
        return result;
    }
    return OK;
}
```

**为什么 Dispatcher 先、Reader 后**：Reader 一旦开始读设备就立即产生事件，必须有已就绪的 Dispatcher 接收，否则事件丢失。

**失败回滚（`:181`）**：Reader 启动失败时主动 `mDispatcher->stop()`——异常路径的资源回收。这与 RAII 精神一致，但手工实现（因为 `start()` 不是构造函数，无法靠栈展开触发析构）。

### 5.2 stop（`:188–204`）

```cpp
status_t InputManager::stop() {
    status_t status = OK;
    status_t result = mReader->stop();        // :191 —— 先断水源
    if (result) { ALOGW(...); status = result; }
    result = mDispatcher->stop();             // :197 —— 后关下游
    if (result) { ALOGW(...); status = result; }
    return status;                            // :203
}
```

与启动**反向**：先停 Reader 再停 Dispatcher——先断水源再关下游。注意 stop 会累积两个错误（`:194`、`:200`），最终返回最后一个非 OK 状态。

### 5.3 析构与调用方

- **析构**（`:166–168`）直接调 `stop()`。析构是 `protected`（`InputManager.h:118`），只能通过 `InputManagerInterface` 的 `sp<>` 引用计数销毁——禁止栈上创建。
- **JNI 调用链**：`com_android_server_input_InputManagerService.cpp:1765 nativeStart()` → `:1768 im->getInputManager()->start()`，失败抛 Java RuntimeException。JNI 方法注册表在 `:2735`（`{"start", "()V", nativeStart}`）。这就是 Java 层 `InputManagerService.start()` 走到 native 的终点。

---

## 六、Binder 接口与异常映射

### 6.1 `exceptionCodeFromStatusT()`（`:46–63`）

`status_t` → Binder 异常码的映射表：

| `status_t` | Binder 异常码 | 行号 |
|---|---|---|
| `OK` | `EX_NONE` | `:48–49` |
| `INVALID_OPERATION` | `EX_UNSUPPORTED_OPERATION` | `:50–51` |
| `BAD_VALUE` / `BAD_TYPE` / `NAME_NOT_FOUND` | `EX_ILLEGAL_ARGUMENT` | `:52–55` |
| `NO_INIT` | `EX_ILLEGAL_STATE` | `:56–57` |
| `PERMISSION_DENIED` | `EX_SECURITY` | `:58–59` |
| 其余 | `EX_TRANSACTION_FAILED` | `:60–61` |

### 6.2 `createInputChannel()`（`:262–281`）

- **UID 白名单**（`:265–272`）：`ipc->getCallingUid()` 取调用者 UID，仅 `AID_SHELL`/`AID_ROOT` 放行，否则 `EX_SECURITY`（`:270`）。这是测试专用接口，不对普通 app 开放。
- **错误路径**（`:275–277`）：`base::Result` 失败时用上面的映射转成 Binder 异常。
- **成功路径**（`:279`）：`InputChannel::moveChannel(std::move(*channel), *outChannel)`——移动语义转移 channel 所有权，避免拷贝。

### 6.3 其他 Binder 方法

| 方法 | 行号 | 实现 |
|---|---|---|
| `removeInputChannel` | `:283–286` | 直接转发 `mDispatcher->removeInputChannel()` |
| `setFocusedWindow` | `:297–300` | 直接转发 `mDispatcher->setFocusedWindow(request)` |

### 6.4 `dump(int fd)` 空壳陷阱（`:288–295`）

```cpp
status_t InputManager::dump(int fd, const Vector<String16>& args) {
    std::string dump;
    dump += " InputFlinger dump\n";   // :291 —— 只有固定头
    TEMP_FAILURE_RETRY(::write(fd, dump.c_str(), dump.size()));  // :293
    return NO_ERROR;
}
```

**它从未调用 `dump(std::string&)`（`:240`）**——真正的逐 Stage 内容在后者，由 `dumpsys input` 的另一条路径调用。`TEMP_FAILURE_RETRY` 宏处理 `write()` 被信号中断（EINTR）的重试，是 Android 系统代码的常见写法。

---

## 七、monitor / dump：遍历顺序与遗漏

### 7.1 `monitor()`（`:230–238`）

```cpp
mReader->monitor();       // :231
mBlocker->monitor();      // :232
mProcessor->monitor();    // :233
if (ENABLE_INPUT_DEVICE_USAGE_METRICS) mCollector->monitor();  // :234–236
mDispatcher->monitor();   // :237
```

**遗漏**：`mChoreographer` 和 `mInputFilter` 都没有 `monitor()` 调用。

### 7.2 `dump(std::string&)`（`:240–259`）

```cpp
mReader->dump(dump); dump += '\n';       // :241–242
mBlocker->dump(dump); dump += '\n';      // :243–244
mChoreographer->dump(dump); dump += '\n'; // :245–246
mProcessor->dump(dump); dump += '\n';    // :247–248
if (ENABLE_INPUT_DEVICE_USAGE_METRICS) { mCollector->dump(dump); dump += '\n'; }  // :249–252
if (ENABLE_INPUT_FILTER_RUST) { mInputFilter->dump(dump); dump += '\n'; }         // :253–256
mDispatcher->dump(dump); dump += '\n';   // :257–258
```

**与 monitor 的不对称**：dump 覆盖了 Choreographer（`:245`）和 InputFilter（`:253`），而 monitor 没有。新增 Stage 时必须**同时**更新构造链、`monitor`、`dump` 三处——漏一处会导致 `dumpsys input` 缺段或 watchdog 漏检。

**遍历顺序**：dump 按事件流顺序（Reader → … → Dispatcher），与构造序相反。

---

## 八、速查表

### 8.1 方法与行号

| 方法 | 行号 | 职责 |
|---|---|---|
| `exceptionCodeFromStatusT` | `:46–63` | `status_t` → Binder 异常码 |
| `binderToPointer` | `:68–74` | Binder 引用转裸指针，`incStrong` 转移所有权 |
| `createInputFlingerRust` | `:85–113` | Rust FFI 引导 |
| 事件流注释 | `:117–126` | 7 个 Stage 的事件流向 |
| 构造函数 | `:127–164` | 倒序组装责任链 |
| 析构 | `:166–168` | 调 `stop()` |
| `start` | `:170–186` | Dispatcher 先、Reader 后，失败回滚 |
| `stop` | `:188–204` | Reader 先、Dispatcher 后 |
| `getReader` | `:206–208` | 返回 `*mReader` |
| `getInputFilter` | `:226–228` | 返回 `*mInputFilter` |
| `monitor` | `:230–238` | 逐 Stage 监控（漏 Choreographer/Filter） |
| `dump(std::string&)` | `:240–259` | 逐 Stage 输出（真正内容） |
| `createInputChannel` | `:262–281` | UID 白名单 + Binder 端点 |
| `removeInputChannel` | `:283–286` | 转发 Dispatcher |
| `dump(int fd)` | `:288–295` | 空壳，只写固定头 |
| `setFocusedWindow` | `:297–300` | 转发 Dispatcher |

### 8.2 C++ 手法对照（接基础→进阶→高级系列）

| 手法 | 位置 | 对应章节 |
|---|---|---|
| 装饰器模式 | `TracedInputListener` `InputListener.h:80` | 进阶·多态 |
| 责任链构建期倒序 | 构造 `:133–163` | 进阶·设计模式 |
| `unique_ptr` + `emplace_back` | `h:145–157`、`:134` | 进阶·移动语义 |
| `shared_ptr` 跨语言共享 | `h:159` | 进阶·所有权 |
| FFI 强引用转移 | `:72` + `:98` | 高级·资源跨越 |
| 移动语义 `std::move` | `:279` `moveChannel` | 进阶·移动语义 |
| 失败回滚 | `:181` | 基础·异常安全（手工版） |
| protected 析构 | `h:118` | 进阶·生命周期约束 |
| `TEMP_FAILURE_RETRY` | `:293` | 系统编程·EINTR |

---

## 九、调试验证

### 9.1 命令清单

```bash
# 1. 查看 InputManager 完整 dump（走 dump(std::string&) 路径）
adb shell dumpsys input

# 2. 查看输入事件实时流（验证 TracedInputListener 的 trace 标签）
adb shell atrace -c -w 10 input
adb shell atrace --async_start -c input dalvik view
adb shell atrace --async_stop > /sdcard/input_trace.html

# 3. 查看 feature flag 状态（决定 Rust Filter / Metrics 是否启用）
adb shell getprop persist.input.enable_input_device_usage_metrics
adb shell am getprop-enabled-flags 2>/dev/null | grep input_filter

# 4. 验证 UID 白名单（普通 shell 可调用，普通 app 不可）
adb shell cmd input channel --help
```

### 9.2 验证锚点

| 想验证什么 | 看哪里 |
|---|---|
| 责任链是否完整 | `dumpsys input` 是否输出 7 个 Stage 的分段 |
| trace 装饰器是否生效 | Perfetto 中搜 `InputDispatcher::notifyMotion` 等标签 |
| Rust Filter 是否启用 | `dumpsys input` 中 InputFilter 段是否由 Rust 实现输出 |
| start 顺序是否正确 | logcat 搜 `Could not start InputDispatcher thread` / `Could not start InputReader` |
| UID 白名单 | 用普通 app UID 调 `createInputChannel` 应得 `EX_SECURITY` |

---

## 十、踩坑清单

1. **`dump(int fd)` 是空壳**（`:288–295`）：只写 `" InputFlinger dump\n"` 固定头，从不调用 `dump(std::string&)`（`:240`）。想看真实内容走 `dumpsys input`，别读错函数。

2. **`monitor()` 漏了两个 Stage**（`:230–238`）：只覆盖 Reader/Blocker/Processor/Dispatcher（+条件 Metrics），**没有** Choreographer 和 InputFilter。而 `dump(std::string&)` 覆盖了。新增 Stage 时必须同步构造链 + monitor + dump 三处。

3. **`getInputFilter()` 无条件解引用**（`:226–228`）：`ENABLE_INPUT_FILTER_RUST` 关闭时 `mInputFilter` 为空，调用 `*mInputFilter` 会崩。调用方必须先查 flag。

4. **Rust FFI 强引用必须配对**：`AIBinder_incStrong(ptr)`（`:72`）把强引用交给 Rust，Rust 侧必须 `decStrong`，否则 Binder 对象泄漏——这是跨语言边界最容易遗漏的配对。

5. **引导失败无降级**（`:109`）：`LOG_ALWAYS_FATAL_IF(!service)` 直接 fatal。Rust 实现崩溃会导致 system_server 重启，不存在 C++ 兜底。

6. **构造序 ≠ 事件序**：构造从 Dispatcher 往 Reader 倒着建（`:133→163`），事件从 Reader 往 Dispatcher 正向流（`:119–125`）。读代码时混淆这两个方向会导致对 listener 传递方向的误判。

7. **`stop()` 的错误累积**（`:194`、`:200`）：两个 Stage 都失败时只返回最后一个错误（`:203`），前一个被覆盖。调试停止失败时需分别看两处 ALOGW。

8. **`emplace_back` 的准确语义**：`:134` 的 `mTracingStages.emplace_back(std::make_unique<TracedInputListener>(...))` 由 `make_unique` 负责异常安全地分配对象，`emplace_back` 把 `unique_ptr` 移入容器——真正的价值是异常安全（对比 `push_back(unique_ptr<T>(new T))`），不是"避免一次移动"。

---

## 十一、章节导航

| 文档 | 内容 |
|---|---|
| 本文 | InputManager 管道组装器：构造链、Rust FFI、start/stop、Binder、monitor/dump |
| `05-Display-SF与Weston/more/BLASTBufferQueue-App端专项教程.md` | app 端 BBQ：buffer 如何挂进 Transaction 提交 SF |
| `09-HWC与GPU/` | 合成出口：Composer HAL → HWC/DPU → GPU |
| `16-Android-Framework/` | Framework 侧 InputManagerService / Input 事件分发 |

> 三条链路在此汇合：Input 事件（本文）→ 上层 WindowManager 消费；图形 buffer（BBQ）→ SF 合成（09）→ 上屏。
