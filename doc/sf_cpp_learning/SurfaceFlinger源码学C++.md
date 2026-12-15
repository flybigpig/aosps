# 跟着 SurfaceFlinger 源码学 C++

> 基线：Android 15（aosps/platform_frameworks_native + platform_system_core）  
> 配套可编译示例：`ch01_raii_demo.cpp`（`g++ -std=c++17`，实测 MinGW 15.2.0 通过）

---

## 〇、结论前置

**SurfaceFlinger 是学习工业级 C++ 的最佳范本之一**，原因有三：

1. **RAII 是它的血液，不是点缀**：`sp<>`/`wp<>` 智能指针、`Mutex::Autolock`、自研 `ConditionalLock`/`TimedLock`，构成一套完整的"资源即对象"体系。看懂它，就理解了 Android native 层为什么几乎不写裸 `delete`。
2. **现代 C++ 特性密集且务实**：`noexcept` 移动构造、`[[nodiscard]]`、`std::shared_ptr<T>&&` + `std::move`、`SCOPED_CAPABILITY` 线程安全注解、可变参数模板 `make()`——每个特性都解决一个具体工程问题，不是语法展示。
3. **代码可本地验证**：472 个 `.cpp/.h`，配套 `libutils` 头文件齐全，每个结论都能落到真实文件 + 行号，不靠记忆。

**学习策略**：不按 C++ 教材章节顺序，而是按"**SF 真实代码 → 提炼语言机制 → 最小可编译复刻 → 回到 SF 验证**"的闭环推进。第一章从 RAII 切入（你的当前焦点），后续章节按依赖顺序展开。

---

## 一、总览：三层学习体系

```mermaid
flowchart TD
    A["地基：C++ 系统路线"] --> A1["内存模型 / 值语义"]
    A --> A2["类与 RAII"]
    A --> A3["模板 / 泛型"]
    A --> A4["移动语义 / 并发"]
    A1 & A2 & A3 & A4 --> B

    B["主干：特性驱动（逐章）"] --> B1["Ch1 RAII 与锁 ← 当前"]
    B --> B2["Ch2 智能指针 sp/wp/RefBase"]
    B --> B3["Ch3 移动语义与 noexcept"]
    B --> B4["Ch4 模板与可变参数"]
    B --> B5["Ch5 线程安全注解"]

    B1 & B2 & B3 & B4 & B5 --> C

    C["应用：SF 关键类拆解"] --> C1["FrameTracker"]
    C --> C2["Layer / LayerFE"]
    C --> C3["Scheduler / MessageQueue"]
    C --> C4["CompositionEngine"]
```

**三层的分工**：地基提供语言坐标系，主干逐特性深挖（本章即 Ch1），应用层把特性放回真实类里看它们如何协作。三者不是三选一，而是同一条路径的三个视角——这也是把你选的 1/2/3 合并为一套的原因。

### 源码地图（本系列引用基线的真实路径）

| 角色      | 路径                                                                                    | 说明                                                       |
| ------- | ------------------------------------------------------------------------------------- | -------------------------------------------------------- |
| SF 主体   | `aosps/platform_frameworks_native/services/surfaceflinger/`                           | 472 文件，`SurfaceFlinger.cpp/.h`、`Layer*`、`FrameTracker` 等 |
| 锁原语     | `aosps/platform_system_core/systemcore/libutils/include/utils/Mutex.h`                | `Mutex::Autolock` 定义                                     |
| 智能指针    | `aosps/platform_system_core/systemcore/libutils/binder/include/utils/StrongPointer.h` | `sp<>` 定义（软链接真实位置）                                       |
| 引用计数基类  | `aosps/platform_system_core/systemcore/libutils/include/utils/RefBase.h`              | `incStrong`/`decStrong`                                  |
| SF 自定义锁 | `surfaceflinger/MutexUtils.h`                                                         | `ConditionalLock`/`TimedLock` + 线程注解宏                    |

> 路径坑：`StrongPointer.h` 在 libutils 顶层是软链接（`../../binder/include/utils/StrongPointer.h`），grep 时若结果为空需追到 binder 子目录。

---

## 二、分层拆解 · Ch1：RAII（资源获取即初始化）

### 2.1 一句话本质

**把"资源"绑定到"栈对象的生命周期"**：构造函数获取资源，析构函数释放资源，利用 C++ 保证栈对象在作用域退出（**包括异常路径**）时必定析构。

RAII 解决的核心问题不是"省事"，而是**异常安全**和**多出口函数的资源泄漏**。这正是 native 系统服务的生命线——一个锁忘了解，整个 system_server 里的 SF 线程就会死锁。

### 2.2 案例一：`Mutex::Autolock`——最经典的 RAII 锁

源码：`libutils/include/utils/Mutex.h:131-141`

```cpp
class Autolock {
public:
    inline explicit Autolock(Mutex& mutex) ACQUIRE(mutex) : mLock(mutex) { mLock.lock(); }   // 132
    inline ~Autolock() RELEASE() { mLock.unlock(); }                                          // 134
private:
    Mutex& mLock;                                                                              // 137
    Autolock(const Autolock&);                                                                 // 139 禁用拷贝
    Autolock& operator=(const Autolock&);                                                      // 140 禁用赋值
};
```

**逐点拆解**：

| 语言机制       | 在源码中的体现                       | 为什么必须这样                              |
| ---------- | ----------------------------- | ------------------------------------ |
| 构造即获取      | `:132` 构造函数里 `mLock.lock()`   | 对象一旦存在，锁已在手，无"半初始化"窗口                |
| 析构即释放      | `:134` 析构函数里 `mLock.unlock()` | 作用域退出（含 `return`/`throw`）必释放         |
| 引用成员       | `:137` `Mutex& mLock`         | 锁对象不可拷贝、不可为空，引用语义正合适                 |
| 禁用拷贝       | `:139-140` 私有声明（C++11 前写法）    | 防止两个 guard 持有同一把锁导致重复解锁              |
| `explicit` | `:132`                        | 禁止 `Mutex::Autolock l = mutex;` 隐式转换 |

SF 中的真实调用点——`FrameTracker.cpp:34-68`，每个 setter 都是两行模式：

```cpp
void FrameTracker::setDesiredPresentTime(nsecs_t presentTime) {
    Mutex::Autolock lock(mMutex);   // 构造加锁
    mFrameRecords[mOffset].desiredPresentTime = presentTime;
}                                   // 析构解锁，无需手写 unlock
```

> 对比：若手写 `lock()/unlock()`，中途一个 `return` 或异常就会漏掉 `unlock()`。RAII 把"记得释放"从人的纪律变成编译器保证。

### 2.3 案例二：`MutexUtils.h`——SF 自研 RAII 与编译期线程注解

源码：`surfaceflinger/MutexUtils.h:24-61`。这是比教科书更硬核的部分：**RAII + 静态线程安全分析**。

```cpp
struct SCOPED_CAPABILITY ConditionalLock {                              // 24
    ConditionalLock(Mutex& mutex, bool lock) ACQUIRE(mutex)              // 25
          : mutex(mutex), lock(lock) { if (lock) mutex.lock(); }
    ~ConditionalLock() RELEASE() { if (lock) mutex.unlock(); }           // 29
    Mutex& mutex;
    const bool lock;                                                      // 条件加锁状态，随对象存活
};

struct SCOPED_CAPABILITY TimedLock {                                     // 37
    TimedLock(Mutex& mutex, nsecs_t timeout, const char* whence) ACQUIRE(mutex)
          : mutex(mutex), status(mutex.timedLock(timeout)) {
        ALOGE_IF(!locked(), "%s timed out locking: %s (%d)", whence, strerror(-status), status);
    }
    ~TimedLock() RELEASE() { if (locked()) mutex.unlock(); }             // 43
    bool locked() const { return status == NO_ERROR; }
    Mutex& mutex;
    const status_t status;
};
```

三个关键设计：

1. **条件化 RAII**：`ConditionalLock` 用 `const bool lock` 记住"是否真的加了锁"，析构时据此决定解不解锁。这是 RAII 的一个进阶形态——资源获取是**有条件**的，析构必须对称。
2. **失败也算获取**：`TimedLock` 把 `timedLock()` 的返回值存为 `const status_t status`，析构时 `if (locked())` 才解锁。避免"加锁超时失败却仍解锁"的未定义行为。
3. **编译期线程注解**：`SCOPED_CAPABILITY`、`ACQUIRE()`、`RELEASE()`、`REQUIRES()` 是 Clang 线程安全分析（`-Wthread-safety`）的注解宏，把"这把锁在此作用域内被持有"**写进类型系统**，编译器能在编译期发现漏锁/重复加锁。配套的断言宏：
   | 宏                          | 行号    | 语义                                                                       |
   | -------------------------- | ----- | ------------------------------------------------------------------------ |
   | `REQUIRE_MUTEX(expr)`      | `:54` | 要求编译器认为锁已持有，否则编译失败                                                       |
   | `ASSERT_MUTEX(expr)`       | `:57` | 告知编译器"我知道锁已持有"                                                           |
   | `MUTEX_ALIAS(held, alias)` | `:61` | 声明两把锁是别名（如 `SurfaceFlinger::mStateLock` 与 `Layer::mFlinger->mStateLock`） |

> 这是 RAII 的高阶价值：从"运行时不泄漏"升级到"编译期不犯错"。

### 2.4 案例三：`sp<>` 引用计数——RAII 管理堆对象生命周期

源码：`libutils/binder/include/utils/StrongPointer.h:31-84, 254-287`

`sp<T>`（strong pointer）是 Android 的侵入式智能指针，RAII 的第三类资源——**堆对象生命周期**：

```cpp
sp(T* other);                          // :64  原始指针构造（隐式，NOLINT）
sp(const sp<T>& other);                // :72  拷贝构造：incStrong
sp(sp<T>&& other) noexcept;            // :73  移动构造：noexcept
~sp();                                 // :84  析构：decStrong
[[nodiscard]] inline T* release() noexcept { ... }   // :104 释放所有权
```

实现（`:254-287`）：

```cpp
sp<T>::sp(const sp<T>& other) : m_ptr(other.m_ptr) {
    if (m_ptr) m_ptr->incStrong(this);       // 拷贝：引用计数 +1
}
sp<T>::sp(sp<T>&& other) noexcept : m_ptr(other.m_ptr) {
    other.m_ptr = nullptr;                    // 移动：窃取指针，计数不变，源置空
}
sp<T>::~sp() {
    if (m_ptr) m_ptr->decStrong(this);        // 析构：引用计数 -1，归零则 delete
}
```

**要点**：

- **侵入式计数**：引用计数存在对象自身（`RefBase` 的 `mStrong`），不在控制块里。这与 `std::shared_ptr` 不同——优点是对象自己能感知"还有没有人引用我"（`RefBase` 的 `onFirstRef`/`onLastRef` 钩子），代价是只有继承 `RefBase` 的类才能用。
- **`noexcept` 移动**：移动构造标记 `noexcept`，保证放进 `std::vector<sp<T>>` 时走移动而非拷贝（否则扩容时逐个 `incStrong/decStrong`，性能与语义都受损）。这是 Ch3 的主题。
- **`[[nodiscard]] release()`**：`:104` 用 C++17 属性强制调用者接收返回值——因为 `release()` 会放弃所有权，丢弃返回值等于制造泄漏。

### 2.5 案例四：`std::shared_ptr<T>&&` + `std::move`——标准 RAII 与移动语义合流

源码：`surfaceflinger/FrameTracker.cpp:44-47`

```cpp
void FrameTracker::setFrameReadyFence(
        std::shared_ptr<FenceTime>&& readyFence) {          // 45 右值引用
    mFrameRecords[mOffset].frameReadyFence = std::move(readyFence);  // 47 移动赋值
}
```

SF 在部分新代码（尤其 `FrontEnd/` 重构后）改用标准库 `std::shared_ptr`，与自研 `sp<>` 并存。这里展示的正是 RAII 与移动语义的配合：**参数用 `&&` 表明"我接管你的所有权"，函数体用 `std::move` 触发移动赋值而非拷贝**，避免一次原子引用计数操作。

---

## 三、调试验证：配套示例的真实运行输出

示例 `ch01_raii_demo.cpp` 复刻了上述三种 RAII 手法，用桩对象替换 AOSP 依赖，使其独立可编译。

**构建命令**：

```bash
g++ -std=c++17 -Wall -Wextra -o ch01_raii_demo.exe ch01_raii_demo.cpp
```

**实测输出**（MinGW g++ 15.2.0，`-Wall -Wextra` 零告警）：

```
[demo1] Mutex::Autolock + exception          [demo2] sp<T>: copy vs move
    [Mutex] lock()                             -- create a from raw pointer --
    inside critical section (throwInside=0)      [RefBase] incStrong -> 1
    normal exit                                -- copy b = a --
    [Mutex] unlock()                             [RefBase] incStrong -> 2
                                                 [sp] copy ctor: incStrong
[demo1] Mutex::Autolock + exception          -- move c = std::move(a) --
    [Mutex] lock()                               [sp] move ctor (noexcept): steal pointer, no incStrong
    inside critical section (throwInside=1)    -- scope exit: destruct c, b --
    [Mutex] unlock()       ← 注意：在 catch 之前    [RefBase] decStrong -> 1
    caught: simulated failure                    [RefBase] decStrong -> 0
                                                 [RefBase] refs==0, DELETE @...
```

**三个验证点**：

1. **异常安全**：`throwInside=1` 时，`[Mutex] unlock()` 出现在 `caught:` 之前——证明栈展开（stack unwinding）触发了 guard 的析构，锁被释放。手写 `unlock()` 在此路径必然泄漏。
2. **拷贝增计数、移动不增**：`copy b = a` 触发 `incStrong -> 2`；`move c = std::move(a)` 只打印 move ctor，计数不变。
3. **析构顺序与所有权**：作用域退出时 `c`、`b` 依次 `decStrong`，归零时自动 `DELETE`——全程没有一行手写 `delete`。

---

## 四、速查表

| 概念              | SF 源码位置                  | 核心机制                          | 本章示例                                 |
| --------------- | ------------------------ | ----------------------------- | ------------------------------------ |
| 构造获取/析构释放       | `Mutex.h:132-134`        | 栈对象绑定资源生命周期                   | `Autolock`                           |
| 禁用拷贝防重复释放       | `Mutex.h:139-140`        | 私有声明（现代写法 `= delete`）         | `Autolock(const Autolock&) = delete` |
| 条件化 RAII        | `MutexUtils.h:24-32`     | 状态成员决定析构行为                    | 未复刻（概念讲解）                            |
| 超时锁的失败对称        | `MutexUtils.h:37-48`     | `status` 成员 + `if (locked())` | 未复刻                                  |
| 侵入式引用计数         | `StrongPointer.h:31-84`  | 对象内计数 + `incStrong/decStrong` | `RefBase`/`sp` 桩                     |
| `noexcept` 移动   | `StrongPointer.h:73,261` | 窃取指针、源置空                      | `sp(sp&&)`                           |
| `[[nodiscard]]` | `StrongPointer.h:104`    | 强制接收返回值防泄漏                    | 概念（未复刻）                              |
| 右值引用 + move     | `FrameTracker.cpp:45-47` | 接管所有权、避免拷贝                    | 概念（未复刻）                              |
| 编译期锁注解          | `MutexUtils.h:54-61`     | Clang `-Wthread-safety`       | 概念（概念讲解）                             |

---


## 五、踩坑清单

1. **`sp<>` 迭代陷阱**：`sp` 移动构造虽为 `noexcept`，但 **`sp<T> a = new T` 这类隐式构造在 A15 已被 `ANDROID_UTILS_REF_BASE_DISABLE_IMPLICIT_CONSTRUCTION` 宏约束**（`StrongPointer.h:58-62`）。新代码应使用 `sp<T>::make(...)`（`:51`）——它用可变参数模板在对象内部构造，规避隐式转换。这是 Ch4 的引子。
2. **别把 `Autolock` 当可重入锁**：它只是 guard，锁的可重入性取决于底层 `Mutex` 类型。SF 里另有 `RecursiveMutex`，两者不要混用 guard。
3. **软链接路径**：grep `StrongPointer.h` 在 libutils 根目录可能得到软链接内容为空，需追到 `libutils/binder/include/utils/StrongPointer.h`。
4. **`ConditionalLock` 的 `lock` 成员是 `const bool`**：一旦构造时确定，无法改变。若需要运行中切换加锁状态，应构造两个不同 guard，而非试图修改它。
5. **本示例是教学桩，不是生产代码**：`mStrong` 用普通 `int`，AOSP 真实实现是原子操作（`atomic_int`）+ 弱引用计数（`mWeak`），多线程下语义更复杂。Ch2 会展开真实 `RefBase` 的完整计数模型。
6. **`-Wall -Wextra` 下必须零告警**：本示例已验证。若你在 Windows 用 MSVC 而非 MinGW，`noexcept` 移动与 `[[nodiscard]]` 语义一致，但线程安全注解宏（`ACQUIRE`/`RELEASE`）依赖 Clang，MSVC 下不可用——SF 本身也主要用 Clang 构建。

---

## 六、Ch2：虚函数与回调（接口设计与事件分发）

### 6.1 结论前置

**SF 的回调机制是纯虚接口 + 私有继承 + 桥接适配三者的组合**，而不是简单的函数指针。三个真实回调接口在析构设计上出现关键分歧，这个分歧决定了接口能否被多态删除：

| 接口                              | 文件:行                         | 析构设计                                                  | 语义                |
| ------------------------------- | ---------------------------- | ----------------------------------------------------- | ----------------- |
| `HWC2::ComposerCallback`        | `HWC2.h:81-95`               | `protected: ~ComposerCallback() = default;` (`:94`)   | 禁止基类指针删除，生命周期归实现者 |
| `scheduler::ISchedulerCallback` | `ISchedulerCallback.h:27-39` | `protected: ~ISchedulerCallback() = default;` (`:38`) | 同上                |
| `IEventThreadCallback`          | `EventThread.h:150-157`      | `virtual ~IEventThreadCallback() = default;` (`:151`) | 允许多态删除            |

**为什么前两者用 protected 非虚析构？** 这些接口是"能力注入点"，实现者（`SurfaceFlinger`）的生命周期由框架统一管理，框架只持有引用、不拥有对象。把析构设为 protected，可在**编译期**阻止 `delete callbackInterfacePtr` 这种误操作——因为通过非虚基类指针删除派生对象会导致派生部分析构被跳过（未定义行为）。既然永远不该这么删，就在类型系统层面禁掉它。

### 6.2 完整回调链路（真实源码）

```mermaid
sequenceDiagram
    participant HAL as Composer HAL (hwbinder线程)
    participant Wrap as AidlIComposerCallbackWrapper
    participant Reg as HWComposer::registerCallback
    participant SF as SurfaceFlinger (private 继承接口)

    Reg->>Wrap: make<Wrapper>(callback) 注册 (AidlComposerHal.cpp:347)
    HAL->>Wrap: onHotplug(display, connected) (Binder 回调)
    Wrap->>SF: mCallback.onComposerHalHotplugEvent(...) (:174)
    Note over SF: 纯虚函数分发 → 派生类 override 实现
```

**关键节点逐一定位**：

1. **接口定义**——`HWC2.h:81-95`，8 个纯虚函数（`= 0`），全是 HAL 事件：
   ```cpp
   struct ComposerCallback {
       virtual void onComposerHalHotplugEvent(hal::HWDisplayId, DisplayHotplugEvent) = 0;
       virtual void onComposerHalVsync(hal::HWDisplayId, nsecs_t, ...) = 0;
       // ... 共 8 个
   protected:
       ~ComposerCallback() = default;   // :94
   };
   ```
2. **实现者**——`SurfaceFlinger.h:209-216`，`SurfaceFlinger` 同时私有继承 5 个接口：
   ```cpp
   class SurfaceFlinger : public BnSurfaceComposer,
                          public PriorityDumper,
                          private IBinder::DeathRecipient,
                          private HWC2::ComposerCallback,          // :213
                          private ICompositor,
                          private scheduler::ISchedulerCallback,   // :215
                          private compositionengine::ICEPowerCallback {
   ```
   **`private` 继承的含义**：这是"is-implemented-in-terms-of"关系，而非 is-a。`SurfaceFlinger` 用这些接口接收框架事件，但不对外暴露"我是一个 ComposerCallback"——外部无法把 `SurfaceFlinger*` 隐式转成 `ComposerCallback*`。这比 public 继承更精确地表达了设计意图。
3. **注册点**——`HWComposer.cpp:115`：`mComposer->registerCallback(callback)`，带防重复注册检查（`:109-113`）。
4. **桥接适配**——`AidlComposerHal.cpp:169-176`，`AidlIComposerCallbackWrapper` 把 AIDL Binder 接口 `BnComposerCallback` 转成 SF 的 `ComposerCallback`：
   ```cpp
   class AidlIComposerCallbackWrapper : public BnComposerCallback {
   public:
       explicit AidlIComposerCallbackWrapper(HWC2::ComposerCallback& callback)
             : mCallback(callback) {}                          // 持有引用，非所有权
       ::ndk::ScopedAStatus onHotplug(int64_t display, bool connected) override {
           const auto event = in_connected ? CONNECTED : DISCONNECTED;
           mCallback.onComposerHalHotplugEvent(translate<Display>(in_display), event);  // :174 虚分发
           return ::ndk::ScopedAStatus::ok();
       }
   private:
       HWC2::ComposerCallback& mCallback;   // 引用：不延长对象生命周期
   };
   ```
   HIDL 路径有对等的 `ComposerCallbackBridge`（`HidlComposerHal.cpp:67-79`）——同一逻辑，两套 HAL 后端。这是 SF 兼容 HIDL/AIDL 双后端的典型手法。

### 6.3 语言机制：虚函数分发与析构策略

**虚函数分发**：`mCallback.onComposerHalHotplugEvent(...)` 中 `mCallback` 的静态类型是 `ComposerCallback&`，动态类型是 `SurfaceFlinger`。编译器为含虚函数的类生成 vtable，调用通过 vptr 间接寻址，运行期解析到 `SurfaceFlinger::onComposerHalHotplugEvent`。回调的本质就是**把调用点与目标实现解耦**——HAL 层不需要知道 SF 的类型。

**三种析构策略对比**：

| 策略             | 代码形态                                 | 适用场景                              | 风险                         |
| -------------- | ------------------------------------ | --------------------------------- | -------------------------- |
| public 虚析构     | `virtual ~I() = default;`            | 接口对象需要多态删除（如工厂返回 `unique_ptr<I>`） | 每个对象多一个 vptr 槽位            |
| protected 非虚析构 | `protected: ~I() = default;`         | 对象生命周期由实现者/框架管理，只传引用              | 不能 delete 基类指针（编译期拦截，正是目的） |
| protected 虚析构  | `protected: virtual ~I() = default;` | 既不对外暴露删除，又允许派生类内部多态析构             | 折中方案，AOSP 中较少见             |

> `IEventThreadCallback`（`EventThread.h:151`）用 public 虚析构，是因为 `EventThread` 作为独立对象存在，其回调接口可能被多继承组合——设计约束不同，策略就不同。

### 6.4 深挖：protected 虚析构为什么存在——引用计数框架的正确删除姿势

第三种策略（protected 虚析构）在 SF 里其实**大量存在**，只是不在回调接口上，而在 `RefBase` 派生体系里：

| 类          | 文件:行                | 声明                                   |
| ---------- | ------------------- | ------------------------------------ |
| `BBinder`  | `Binder.h:106-107`  | `protected: virtual ~BBinder();`     |
| `BnMemory` | `IMemory.h:116-117` | `protected: virtual ~BnMemory();`    |
| `Surface`  | `Surface.h:277-278` | `protected: virtual ~Surface();`     |
| `RefBase`  | `RefBase.h:347`     | `virtual ~RefBase();`（public，计数基类本身） |

**问题的根源**：这些对象由 `sp<>` 引用计数管理，删除动作发生在 `RefBase::decStrong()` 内部：

```cpp
// RefBase.cpp:487-505
void RefBase::decStrong(const void* id) const {
    ...
    refs->mBase->onLastStrongRef(id);
    delete this;        // :505 —— this 的静态类型是 RefBase*（基类指针！）
}
```

这里出现一个 C++ 经典难题：`delete this` 的 `this` 是 `const RefBase*`（基类指针）。如果析构不是虚函数，`delete` 只会调用 `~RefBase()`，**派生类（`BBinder`/`Surface`）的析构被跳过**——资源泄漏且行为未定义。

**protected 虚析构同时解决两个约束**：

1. **`virtual` 保证完整析构链**：`delete this` 经 vtable 分发，先调 `~BBinder()` 再调 `~RefBase()`。这就是 demo `ch02_protected_virtual_demo.cpp` 实测的输出顺序。
2. **`protected` 阻止外部误删**：用户只能写 `sp<BBinder> b = ...`，不能写 `delete rawBBinderPtr`——编译器在访问检查阶段就拦下（`!is_destructible_v<BBinderLike>` 的 `static_assert` 已验证）。生命周期完全交给引用计数。

> 对比记忆口诀：
>
> - **protected 非虚**（`ComposerCallback`）：对象**根本不该被 delete**，生命周期归外部作用域 → 直接禁死，连 virtual 都不需要。
> - **protected 虚**（`BBinder`/`Surface`）：对象**必须被 delete**，但只能通过框架内部的计数机制经基类指针删除 → 用 virtual 保证删除正确，用 protected 保证只有框架能删。

**验证**：`ch02_protected_virtual_demo.cpp`（`-Wall -Wextra` 零告警通过）：

```
framework internal delete via base ptr:
    ~BBinderLike()      ← 派生析构先执行（virtual 生效）
    ~RefBaseLike()      ← 基类析构后执行
full chain destroyed
```

`static_assert(!is_destructible_v<BBinderLike>)` 通过，证明外部 `delete` 在编译期被拦截。

**流程图**（已导出 PNG，可直接贴文档）：

![三种析构策略流程图](destructor_strategies.png)

### 6.5 回调示例的调试验证

示例 `ch02_virtual_callback_demo.cpp` 复刻了 protected 非虚析构 + private 继承 + 桥接引用持有，以及 public 虚析构的多态删除。

**实测输出**（`-Wall -Wextra` 零告警）：

```
=== [1] protected dtor + private inheritance + callback ===
  ImplA(SF) ctor
  ImplA(SF)::onEvent(1)     ← 虚函数分发到派生实现
  ImplA(SF)::onEvent(2)
  scope end -> ImplA destroyed, Wrapper holds dangling ref (but unused)
=== [2] public virtual dtor + polymorphic delete ===
  ImplB ctor
  ImplB::onEvent(9)
  ImplB dtor                 ← delete 基类指针，派生析构先执行
=== done ===
  ImplA(SF) dtor             ← 注意：在 done 之后，局部变量逆序析构
```

**两个验证点**：

1. **`static_assert` 编译期验证**：`!std::is_destructible_v<ICallbackA>` 与 `std::is_destructible_v<ICallbackB>` 均通过——protected 析构在编译期就阻止了外部删除，这是比注释更强的约束。
2. **生命周期归属**：`ImplA dtor` 打印在 `=== done ===` **之后**——证明 `Wrapper` 持有引用并不延长被引用对象的生命。`ImplA` 的析构由它的声明位置和作用域决定，与 `Wrapper` 无关。这正是 SF 中 `ComposerCallback` 用引用持有、生命周期归 `SurfaceFlinger` 的语义。

### 6.6 本章速查表

| 概念             | SF 源码位置                                            | 核心机制                              |
| -------------- | -------------------------------------------------- | --------------------------------- |
| 纯虚接口           | `HWC2.h:81-93`                                     | `virtual f() = 0` 定义契约            |
| protected 非虚析构 | `HWC2.h:94`、`ISchedulerCallback.h:38`              | 编译期禁止基类指针删除                       |
| public 虚析构     | `EventThread.h:151`                                | 允许多态删除                            |
| protected 虚析构  | `Binder.h:107`、`Surface.h:278`                     | 禁止外部删除，框架内部经基类虚析构删除完整派生链          |
| 引用计数删除         | `RefBase.cpp:505`                                  | `decStrong` 内 `delete this`（基类指针） |
| private 继承     | `SurfaceFlinger.h:213,215`                         | is-implemented-in-terms-of，不暴露接口  |
| 引用持有回调         | `AidlComposerHal.cpp:171,188`                      | 非所有权，不延长生命周期                      |
| 桥接适配           | `AidlComposerHal.cpp:169`、`HidlComposerHal.cpp:67` | 一套接口两套 HAL 后端                     |
| 虚函数分发          | `AidlComposerHal.cpp:174`                          | vptr 间接寻址，运行期解析                   |
| `override`     | `AidlComposerHal.cpp:173`                          | 编译期校验签名匹配                         |

### 6.7 踩坑清单（Ch2 增量）

1. **protected 析构的编译期效果**：`std::is_destructible_v<ICallbackA>` 为 `false` 不是缺陷而是设计目标。若你写 `delete basePtr;`，编译器直接报错——这正是防止非虚析构 UB 的正确做法。
2. **private 继承后无法向上转型**：`SurfaceFlinger` 私有继承 `ComposerCallback`，因此 `HWComposer::registerCallback` 收到的 `callback` 参数必须在 SF 内部显式转换（框架内部可见）。外部代码无法做这个转换。
3. **引用持有 = 悬垂风险**：demo 中 `Wrapper` 在 `ImplA` 之后声明、之前析构（逆序），所以安全。若调整声明顺序使 `Wrapper` 活过 `ImplA`，其 `mCallback` 就成了悬垂引用。SF 靠严格的生命周期管理规避，而非引用计数。
4. **`override` 必须写**：`AidlComposerHal.cpp:173` 等处的 `override` 让编译器在签名不匹配时报错。C++ 中漏写 `override` 会导致"看似重写、实则新增函数"的静默 bug——虚分发完全失效且不告警。
5. **`= default` 与虚析构**：`virtual ~I() = default;` 保留虚析构语义且让编译器生成默认实现。不要手写空析构函数体而不标 `virtual`——那会丢失多态能力。
6. **protected 虚析构的类不能直接栈分配**：`BBinder`/`Surface` 的析构是 protected，你无法写 `BBinder b;`（栈对象退出作用域时需调用析构，被访问检查拦截）。它们必须通过 `sp<T>::make()` 或工厂在堆上创建，由引用计数负责删除。这是 `sp<Foo> foo = sp<Foo>::make(...)` 而非 `new Foo` 的深层原因之一。
7. **`delete this` 要求虚析构**：`RefBase.cpp:505` 的 `delete this` 若配上非虚析构，派生部分不会被析构。任何在基类内部删除自身的框架模式，基类析构必须是 `virtual`——这是 protected 虚析构在 AOSP 中大量存在的根本原因。

> 记忆口诀：ComposerCallback 的 protected 非虚析构 = "对象根本不该被删"；BBinder 的 protected 虚析构 = "必须被删，但只能由框架经基类指针删"。前者连 virtual 都不给，后者用 virtual 保证删除正确、用 protected 保证只有框架能删。
>
> 验证产物 ch02_protected_virtual_demo.cpp（-Wall -Wextra 零告警通过），实测输出：~BBinderLike() → ~RefBaseLike()，且 static_assert(!is_destructible_v<BBinderLike>) 证明外部删除在编译期被拦截。文档已同步补充该节的字段表、PNG 引用和两条新踩坑（栈分配限制、delete this 必须配虚析构）。

---

## 七、Ch3：`sp`/`wp`/`RefBase` 完整计数模型

### 7.1 结论前置

`sp<>`（强引用）决定对象生死，`wp<>`（弱引用）只观察不延长生命，`promote()` 是弱转强的唯一安全通道——三者构成 Android 侵入式智能指针的完整模型。与 `std::shared_ptr` 的控制块模型不同，**计数存在对象内部**（`RefBase`），因此对象能感知"是否首次被引用""是否最后一个强引用"，这是 Binder / Layer 生命周期管理的基石。

### 7.2 真实源码结构

| 元素 | 位置 | 说明 |
|---|---|---|
| `RefBase` 类 | `RefBase.h:282` | 计数基类，虚析构在 `:347` |
| 生命周期钩子 | `RefBase.h:364,372` | `onFirstRef()`、`onIncStrongAttempted()` |
| `wp` 类 | `RefBase.h:402` | 弱引用，定义在 RefBase.h（非 StrongPointer.h） |
| `promote()` | `RefBase.h:683-692` | 调 `attemptIncStrong()`，成功返回 `sp<T>` |
| `incStrong()` | `RefBase.cpp:450` | 强引用 +1，首次触发 `onFirstRef` |
| `decStrong()` | `RefBase.cpp:487-505` | 强引用 -1，归零触发 `onLastStrongRef` + `delete this` |
| `attemptIncStrong()` | `RefBase.cpp:678` | promote 的核心：对象已死则返回 false |

### 7.3 核心机制：强引用、弱引用与 promote

**为什么需要弱引用**：两个对象互相持有 `sp<>` 会形成循环引用，永远无法释放。`wp<>` 不增加强计数，打破循环——典型场景是 Layer 持有父容器的 `wp<>`。

**`promote()` 的原子性**（`RefBase.h:683-692`）：

```cpp
template <typename T>
sp<T> wp<T>::promote() const {
    sp<T> result;
    if (m_ptr && m_refs->attemptIncStrong(&result)) {   // 原子检查+增计数
        result.m_ptr = m_ptr;                            // 成功才接管强引用
    }
    return result;                                       // 失败返回空 sp<>
}
```

关键：`attemptIncStrong` 把"检查对象是否存活"和"增加强计数"合成一个原子操作。若拆成两步（先检查再增加），对象可能在两步之间被销毁——这是 promote 必须走它而非裸判断的原因。

### 7.4 调试验证

示例 `ch03_refcount_demo.cpp`（-Wall -Wextra 零告警通过）：

```
=== [1] strong alive -> promote OK ===
    incStrong -> 1
    attemptIncStrong -> 2      ← promote 成功，强计数 1→2
    promote OK
    decStrong -> 1             ← promote 得到的 sp 析构
  strong still valid here
    decStrong -> 0             ← 最后一个强引用释放
    onLastStrongRef hook
    weak=0, DELETE             ← 弱引用也归零才真正 delete

=== [2] strong gone -> promote FAILS ===
    decStrong -> 0
    onLastStrongRef hook
    promote FAILED (object dead)   ← 强引用归零后 promote 失败
  p.mPtr=0000000000000000           ← 返回空指针
```

**三个验证点**：强引用存活时 promote 成功且计数原子递增；强引用归零后 promote 返回空指针（不会访问已死对象）；对象在**强引用和弱引用都归零**时才真正删除。

### 7.5 本章速查表与踩坑

| 概念 | 源码位置 | 机制 |
|---|---|---|
| 侵入式计数 | `RefBase.h:282,347` | 计数在对象内，虚析构 |
| 强引用 | `RefBase.cpp:450,487` | `incStrong`/`decStrong` |
| 弱引用 | `RefBase.h:402` | 不延长生命，打破循环 |
| promote | `RefBase.h:683`、`RefBase.cpp:678` | `attemptIncStrong` 原子检查+增计数 |
| 生命周期钩子 | `RefBase.h:364,372` | `onFirstRef`/`onIncStrongAttempted` |

**踩坑**：① `wp<>` 不能直接 `->` 解引用，必须 `promote()` 成 `sp<>` 后使用——对象可能已死；② 循环引用必须用 `wp<>` 打破，双向 `sp<>` 必然泄漏；③ 在构造函数里创建指向 `this` 的 `sp<>` 是危险的（对象未构造完，计数未初始化），这正是 `sp<T>::make()` 存在的原因之一（Ch5 展开）。

---

## 八、Ch4：移动语义与 `noexcept`

### 8.1 结论前置

`noexcept` 不是装饰，而是**容器选择移动还是拷贝的判据**。`std::vector` 扩容时，只有当元素移动构造不抛异常才用移动（满足强异常保证），否则回退到拷贝。`sp<>` 的移动构造标记 `noexcept`（`StrongPointer.h:73,261-263`），保证 `vector<sp<T>>`、`LayerVector` 扩容时走零成本的指针窃取。

### 8.2 真实源码

```cpp
sp(sp<T>&& other) noexcept;                    // StrongPointer.h:73 声明

template <typename T>
sp<T>::sp(sp<T>&& other) noexcept : m_ptr(other.m_ptr) {
    other.m_ptr = nullptr;                      // :261-263 窃取指针、源置空、计数不变
}
```

对比拷贝构造（`:254-257`）：`m_ptr->incStrong(this)`——拷贝要动原子计数，移动只搬指针。高频容器操作中这个差异显著。

### 8.3 调试验证

示例 `ch04_noexcept_move_demo.cpp`（-Wall -Wextra 零告警通过），对比两个仅 `noexcept` 不同的类在 `vector` 扩容 8 次时的行为：

```
[noexcept move] vector push_back 8 elements
    MOVE noexcept 0 / 1 / 0 / 2 ... （全部 MOVE，零 COPY）

[throwing move] vector push_back 8 elements
    MOVE throwing 0 / 1
    COPY 0                    ← 扩容时回退到拷贝！
    MOVE throwing 2
    COPY 0 / COPY 1           ← 拷贝越来越多
    ...
```

**验证点**：`noexcept` 版本扩容全程 `MOVE`，throwing 版本出现大量 `COPY`。原因：`vector` 必须保证扩容失败时可回滚到原状态（强异常保证），若移动可能抛异常，回滚时原对象已被移动破坏，只能改用拷贝。**这解释了为什么 SF 的移动构造普遍标 `noexcept`**——不是风格，是性能刚需。

### 8.4 踩坑

① 移动构造漏标 `noexcept` 会让容器静默退化到拷贝，性能损失不易察觉；② `sp<>` 移动后源对象为空（`m_ptr = nullptr`），不能再使用；③ `std::move` 只是类型转换（转成右值引用），真正决定是否移动的是接收方的构造函数重载。

---

## 九、Ch5：模板与可变参数 `sp<T>::make`

### 9.1 结论前置

`sp<T>::make()`（`StrongPointer.h:51,204-210`）是可变参数模板 + 完美转发的典型应用：它把任意数量和类型的构造参数原样转发给 `T` 的构造函数，在**一个表达式内**完成对象创建和强引用建立，规避"构造函数里生成 `sp<this>`"的危险窗口。

### 9.2 真实源码

```cpp
template <typename... Args>
static inline sp<T> make(Args&&... args);        // :51 声明

template <typename T>
template <typename... Args>
sp<T> sp<T>::make(Args&&... args) {              // :204-210 实现
    T* t = new T(std::forward<Args>(args)...);   // 完美转发
    sp<T> result;
    result.m_ptr = t;
    t->incStrong(t);                              // 一步建立强引用
    return result;
}
```

**三个语言点**：① `typename... Args` 是可变参数模板，接受任意数量类型参数；② `Args&&` 是转发引用（不是右值引用），保留实参的左/右值性；③ `std::forward<Args>(args)...` 完美转发，左值传左值、右值传右值，避免不必要的拷贝。

源码中的 TODO（`:200-201`）明确指出：理想情况是在运行构造函数**之前**递增引用计数，这样在构造函数中创建 `sp<this>` 才安全——这是当前实现的已知局限。

### 9.3 调试验证

示例 `ch05_make_variadic_demo.cpp`（-Wall -Wextra 零告警通过）：

```
sp<T>::make with 2 args
  Widget(42, "layer") ctor
 -- perfect forwarding --
  takeByValue: lvalue       ← 左值实参
  takeByValue: rv           ← 右值实参（走移动）
```

验证点：可变参数正确转发两个不同类型的参数；`std::forward` 保留值类别，左值走拷贝路径、右值走移动路径。

### 9.4 踩坑

① `Args&&` 只有在模板推导上下文才是转发引用，写成具体类型 `T&&` 就是右值引用；② 漏写 `std::forward` 会导致所有参数退化成左值，右值语义丢失；③ A15 已用宏 `ANDROID_UTILS_REF_BASE_DISABLE_IMPLICIT_CONSTRUCTION` 约束 `sp<T> = new T` 的隐式构造，新代码应统一用 `sp<T>::make()`。

---

## 十、Ch6：编译期线程安全注解

### 10.1 结论前置

SF 用 Clang 的线程安全注解（`GUARDED_BY`/`REQUIRES`/`EXCLUDES`）把"这把锁保护哪些数据""调用此函数必须持有什么锁"写进类型系统，让编译器在**编译期**发现数据竞争——这是比运行时 assert 更强的安全性。GCC/MSVC 下注解被擦除为 no-op（`Mutex.h:32-35`），不影响编译但失去检查能力。

### 10.2 真实源码

注解宏定义在 `Mutex.h:30-60`：

| 宏 | 行号 | 语义 |
|---|---|---|
| `CAPABILITY(x)` | `:38` | 声明类型可作为锁能力 |
| `GUARDED_BY(x)` | `:43` | 成员变量受锁 x 保护 |
| `REQUIRES(x)` | `:50` | 调用函数必须持有锁 x |
| `EXCLUDES(x)` | `:52` | 调用函数时不得持有锁 x |
| `ACQUIRE/RELEASE` | `:57,59` | 获取/释放锁能力 |

**SF 中的真实应用**——`Scheduler.h:97-98`：

```cpp
void setPacesetterDisplay(PhysicalDisplayId) REQUIRES(kMainThreadContext)
        EXCLUDES(mDisplayLock);
```

一个函数同时声明"必须持有主线程上下文""不得持有 display 锁"，编译器的检查精确到锁的组合。

### 10.3 调试验证与局限

示例 `ch06_thread_annotation_demo.cpp` 用条件编译模拟注解宏，GCC 下编译运行通过（注解为 no-op）：

```
lock / unlock
unsafeSet without lock: 9
offset=7
```

**诚实标注局限**：本机无 Clang，无法实测 `-Wthread-safety` 的诊断效果（取消 demo 中 `ft.mOffset = 99;` 注释应报错，但 GCC 下不会）。注解的实际防护能力需在 Clang 环境验证——AOSP 本身用 Clang 构建，这些注解在真实编译中是生效的。

### 10.4 踩坑

① 注解在 GCC/MSVC 下静默失效，不要误以为"编译通过=线程安全"；② 注解只做静态分析，无法检测运行时的锁顺序死锁；③ `NO_THREAD_SAFETY_ANALYSIS`（`Mutex.h:79`）是逃生舱——`RegionSamplingThread.cpp:390` 因 `std::unique_lock` 无注解而被迫使用，会放弃该函数的所有检查。

### 10.5 编译环境：MSVC 的 C1010 预编译头错误

本系列 demo 用 `g++ -std=c++17` 验证。若改用 MSVC（Visual Studio），可能遇到：

```
fatal error C1010: unexpected end of file while looking for precompiled header directive
```

**根因不在代码**：项目属性启用了预编译头（`/Yu pch.h` 或 `/Yu stdafx.h`），编译器要求每个 `.cpp` 首行必须有对应的 `#include`，而独立 demo 没有。三种解法：

| 方案 | 操作 | 适用场景 |
|---|---|---|
| 关闭预编译头（推荐） | 右键源文件 → 属性 → C/C++ → 预编译头 → "不使用预编译头"；或命令行加 `/Y-` | 独立 demo，无项目依赖 |
| 命令行直接编译 | `cl /std:c++17 /EHsc ch02_virtual_callback_demo.cpp`（不带 `/Yu`） | 快速验证 |
| 添加 PCH 头 | 文件首行加 `#include "pch.h"`（名字须与项目设置一致） | 已融入现有 VS 工程 |

代码本身在 MSVC 下无兼容问题：`static_assert`、`std::is_destructible_v`、`noexcept` 移动、`[[nodiscard]]` 均为标准 C++17。Ch6 的注解宏已用 `#if defined(__clang__)` 做条件编译，MSVC 下走 no-op 分支（与 GCC 相同）——不会因注解语法报错，只是失去编译期检查。

---

## 十一、Ch7：SF 关键类拆解——C++ 特性如何协作

### 11.1 FrameTracker：RAII + 智能指针 + 注解的综合体

`FrameTracker.h:37-148` 是前面所有特性的集中展示：

| 成员 | 位置 | 用到的 C++ 特性 |
|---|---|---|
| `FrameRecord` | `:91-97` | 聚合结构，含两个 `std::shared_ptr<FenceTime>` |
| `setFrameReadyFence(shared_ptr&&)` | `:59` | 右值引用 + `std::move`（Ch4） |
| `mFrameRecords[NUM_FRAME_RECORDS]` | `:129` | 定长环形缓冲，`mutable Mutex` 保护 |
| `mMutex` | `:148` | `mutable` 允许 const 函数中加锁（Ch1） |
| 各 `*Locked()` 方法 | `:100-125` | 命名约定表明需持锁，配合注解（Ch6） |

**设计要点**：`mutable Mutex mMutex` 让 `processFencesLocked() const` 能在 const 成员函数中修改受保护数据（加锁需要非 const mutex）——这是 `mutable` 关键字的经典用途。

### 11.2 Layer：继承体系与引用计数

`Layer.h:80`：`class Layer : public virtual RefBase`——**虚继承** `RefBase`。虚继承在这里是必要的：Layer 的多重继承体系中多条路径都可能指向 `RefBase`，虚继承保证只有一份计数基类子对象，避免引用计数分裂。

`sp<LayerFE> getCompositionEngineLayerFE(...)`（`:195`）——通过强引用在 Layer 与 CompositionEngine 的 LayerFE 之间建立生命周期关联，体现 Ch3 的强引用模型在架构层的应用。

### 11.3 Scheduler：多接口继承 + 注解 + 智能指针

`Scheduler.h:86`：`class Scheduler : public IEventThreadCallback, android::impl::MessageQueue`

- 继承 `IEventThreadCallback`（Ch2 的 public 虚析构接口）——作为事件回调接收者；
- 继承 `MessageQueue`——作为消息处理者；
- 持有 `std::shared_ptr<RefreshRateSelector>` 等（`:98-101`）——标准库智能指针与 AOSP `sp<>` 并存。

`MessageQueue.h:74-75` 的 `postMessage(sp<MessageHandler>&&)` 用右值引用 + `sp<>` 传递消息处理器——Ch1、Ch3、Ch4 的组合应用。

### 11.4 CompositionEngine：工厂方法 + unique_ptr

`CompositionEngine.h:51`：`virtual std::shared_ptr<Display> createDisplay(...) = 0`——纯虚工厂方法，返回 `shared_ptr`。`impl/Display.h:95` 的 `createOutputLayer()` 返回 `std::unique_ptr<compositionengine::OutputLayer>`——**所有权语义的精确表达**：Display 独占 OutputLayer，用 `unique_ptr`；而 Display 本身被多方共享，用 `shared_ptr`。这是现代 C++ 智能指针选型的最佳范例。

### 11.5 全章特性映射总表

| C++ 特性 | 章节 | SF 中的落点 |
|---|---|---|
| RAII / 作用域锁 | Ch1 | `Mutex::Autolock`、`MutexUtils.h` |
| 纯虚接口 / 回调 | Ch2 | `ComposerCallback`、`ISchedulerCallback` |
| protected 虚析构 | Ch2 | `BBinder`、`Surface`、`RefBase::delete this` |
| 强/弱引用 / promote | Ch3 | `sp<>`/`wp<>`/`RefBase` |
| `noexcept` 移动 | Ch4 | `sp(sp&&)`、`vector<sp<T>>` 扩容 |
| 可变参数模板 | Ch5 | `sp<T>::make`、`std::forward` |
| 线程安全注解 | Ch6 | `GUARDED_BY`、`REQUIRES`、`Scheduler.h:97` |
| 虚继承 / 多重继承 | Ch7 | `Layer : virtual RefBase`、`Scheduler` 多接口 |
| 智能指针选型 | Ch7 | `shared_ptr` vs `unique_ptr` 在 CompositionEngine |

---

## 十二、完整路线图（全部完成）

| 章节 | 主题 | 核心源码 | 状态 |
|---|---|---|---|
| Ch1 | RAII 与锁 | `Mutex.h`、`MutexUtils.h`、`StrongPointer.h` | ✅ |
| Ch2 | 虚函数与回调 | `HWC2.h`、`ISchedulerCallback.h`、`AidlComposerHal.cpp` | ✅ |
| Ch3 | `sp`/`wp`/`RefBase` 计数模型 | `RefBase.h:282-692`、`RefBase.cpp:450-505` | ✅ |
| Ch4 | 移动语义与 `noexcept` | `StrongPointer.h:73,261` | ✅ |
| Ch5 | 模板与 `sp<T>::make` | `StrongPointer.h:51,204-210` | ✅ |
| Ch6 | 线程安全注解 | `Mutex.h:30-60`、`Scheduler.h:97` | ✅ |
| Ch7 | SF 关键类拆解 | `FrameTracker.h`、`Layer.h`、`Scheduler.h`、`CompositionEngine.h` | ✅ |

**配套可编译示例**（均在 `doc/sf_cpp_learning/`，`-std=c++17 -Wall -Wextra` 零告警）：

| 文件 | 覆盖章节 |
|---|---|
| `ch01_raii_demo.cpp` | Ch1 |
| `ch01_unique_lock_demo.cpp` / `ch01_unique_lock_min.cpp` | Ch1 补充 |
| `ch02_virtual_callback_demo.cpp` / `ch02_protected_virtual_demo.cpp` | Ch2 |
| `ch03_refcount_demo.cpp` | Ch3 |
| `ch04_noexcept_move_demo.cpp` | Ch4 |
| `ch05_make_variadic_demo.cpp` | Ch5 |
| `ch06_thread_annotation_demo.cpp` | Ch6（GCC 下注解 no-op，Clang 未实测） |
| `destructor_strategies.png` | Ch2 流程图 |

> 全部章节已补齐。每章遵循同一闭环：真实源码 → 语言机制 → 独立可编译示例 → 回到 SF 验证。
