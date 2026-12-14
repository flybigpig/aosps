# SurfaceFlinger 的 Binder 线程池启动：两行代码的全链路取证

> 分析日期：2026-12-14
> 版本坐标：Native 层为本工作区平铺单仓 `platform_frameworks_native`（Android 15 / main 快照，路径**不带** `frameworks/native/` 前缀）。
> 分析对象：`services/surfaceflinger/main_surfaceflinger.cpp:119-120`
> 取证方式：本机源码逐行核对，所有行号锚点均来自真实文件。

---

## 一、结论先行

**`sp<ProcessState> ps(ProcessState::self()); ps->startThreadPool();` 是 SurfaceFlinger 作为 Binder 服务端把自己接入 Binder 驱动、并使主线程成为 looper 开始接收客户端调用的标准入口。**

需要纠正一个常见直觉：`ProcessState::self()` **不是简单的 getter**——进程首次调用它时会完成 Binder 通信的物理初始化（`open("/dev/binder")` + `mmap`）；`startThreadPool()` 也不是"启动一堆后台线程"，而是至少把**当前调用线程**变成 binder 主 looper（`BC_ENTER_LOOPER`），随后驱动按需补充线程。

另一个 SF 特有细节：这两行之前有一段 `SCHED_FIFO` 优先级设置，目的是让池线程继承实时调度策略，之后主线程恢复原策略——这是渲染合成场景的确定性调度保障。

---

## 二、总览：代码位置与完整链路

### 2.1 代码在 main_surfaceflinger.cpp 中的上下文

```cpp
// services/surfaceflinger/main_surfaceflinger.cpp:90
ProcessState::self()->setThreadPoolMaxThreadCount(4);   // 最多 4 个 binder 线程

// :96-116  临时把当前线程设为 SCHED_FIFO 最低实时优先级
// :119-120
sp<ProcessState> ps(ProcessState::self());
ps->startThreadPool();
// :123-125  恢复主线程原调度策略
```

### 2.2 全链路时序

```mermaid
sequenceDiagram
    participant Main as SF main thread
    participant PS as ProcessState(单例)
    participant Drv as /dev/binder 驱动
    participant Pool as PoolThread
    participant IPC as IPCThreadState

    Main->>PS: self()  [首次调用]
    PS->>Drv: open("/dev/binder", O_RDWR|O_CLOEXEC)
    PS->>Drv: ioctl(BINDER_VERSION) 校验协议
    PS->>Drv: ioctl(BINDER_SET_MAX_THREADS)
    PS->>Drv: mmap(BINDER_VM_SIZE) 接收缓冲区
    PS-->>Main: gProcess 单例

    Main->>PS: startThreadPool()
    PS->>Pool: spawnPooledThread(isMain=true)
    Pool->>IPC: joinThreadPool(true)
    IPC->>Drv: BC_ENTER_LOOPER
    loop 每帧/每次请求
        IPC->>Drv: talkWithDriver() 读写事务
        IPC->>IPC: executeCommand(cmd)
    end
    Note over Main: 主线程恢复原调度策略
    Main->>Main: createSurfaceFlinger() 继续初始化
```

---

## 三、分层拆解

### 3.1 第一层：`ProcessState::self()` —— 进程单例 + 驱动初始化

`libs/binder/ProcessState.cpp:101`：

```cpp
sp<ProcessState> ProcessState::self() {
    return init(kDefaultDriver, false /*requireDefault*/);
}
```

`init()`（`:127`）用 `std::call_once` + `[[clang::no_destroy]] static sp<ProcessState> gProcess`（`:112`）保证进程内只构造一次：

```cpp
[[clang::no_destroy]] static std::once_flag gProcessOnce;
std::call_once(gProcessOnce, [&](){
    if (access(driver, R_OK) == -1) {
        ALOGE("Binder driver %s is unavailable. Using /dev/binder instead.", driver);
        driver = "/dev/binder";
    }
    int ret = pthread_atfork(ProcessState::onFork, ProcessState::parentPostFork,
                             ProcessState::childPostFork);   // fork 安全钩子
    LOG_ALWAYS_FATAL_IF(ret != 0, "pthread_atfork error %s", strerror(ret));
    gProcess = sp<ProcessState>::make(driver);
});
```

> `verifyNotForked()`（`:116`）在后续每次 `self()` 调用时校验："libbinder ProcessState can not be used after fork"——这是zygote 场景下的关键保护。

### 3.2 第二层：构造函数 —— open + mmap

`ProcessState.cpp:573`：

```cpp
ProcessState::ProcessState(const char* driver)
      : mDriverName(String8(driver)), mDriverFD(-1), mVMStart(MAP_FAILED),
        mMaxThreads(DEFAULT_MAX_BINDER_THREADS), mThreadPoolStarted(false), ... {
    String8 error;
    unique_fd opened = open_driver(driver, &error);
    if (opened.ok()) {
        // mmap the binder, providing a chunk of virtual address space to receive transactions.
        mVMStart = mmap(nullptr, BINDER_VM_SIZE, PROT_READ, MAP_PRIVATE | MAP_NORESERVE,
                        opened.get(), 0);
        if (mVMStart == MAP_FAILED) {
            ALOGE("Using %s failed: unable to mmap transaction memory.", driver);
            opened.reset();
            mDriverName.clear();
        }
    }
```

`open_driver()`（`:539`）完成四件事：

```cpp
static unique_fd open_driver(const char* driver, String8* error) {
    auto fd = unique_fd(open(driver, O_RDWR | O_CLOEXEC));      // ① 打开驱动
    int vers = 0;
    int result = ioctl(fd.get(), BINDER_VERSION, &vers);        // ② 校验协议版本
    if (result != 0 || vers != BINDER_CURRENT_PROTOCOL_VERSION) { ... return {}; }
    size_t maxThreads = DEFAULT_MAX_BINDER_THREADS;
    result = ioctl(fd.get(), BINDER_SET_MAX_THREADS, &maxThreads);  // ③ 默认线程上限
    uint32_t enable = DEFAULT_ENABLE_ONEWAY_SPAM_DETECTION;
    result = ioctl(fd.get(), BINDER_ENABLE_ONEWAY_SPAM_DETECTION, &enable);  // ④ 单向调用滥发检测
    return fd;
}
```

**要点**：`mmap` 只是预留虚拟地址空间（`MAP_NORESERVE`），物理页按需分配。这块内存用于驱动向用户态写入事务数据（如 `BR_TRANSACTION` 的 data buffer），是 Binder "零拷贝"的基础——数据不经过内核态/用户态二次拷贝，而是通过这块共享映射直接可见。

### 3.3 第三层：`startThreadPool()` —— 主线程入池

`ProcessState.cpp:210`：

```cpp
void ProcessState::startThreadPool() {
    std::unique_lock<std::mutex> _l(mLock);
    if (!mThreadPoolStarted) {
        if (mMaxThreads == 0) {
            ALOGW("Extra binder thread started, but 0 threads requested...");
        }
        mThreadPoolStarted = true;
        spawnPooledThread(true);   // isMain = true：当前线程是主 looper
    }
}
```

`spawnPooledThread()`（`:425`）：

```cpp
void ProcessState::spawnPooledThread(bool isMain) {
    if (mThreadPoolStarted) {
        String8 name = makeBinderThreadName();
        sp<Thread> t = sp<PoolThread>::make(isMain);
        t->run(name.c_str());
        mKernelStartedThreads++;
    }
    // TODO: 若进程启动后从其他线程调用 startThreadPool，内核可能认为已请求过线程，
    //       额外的不会启动，可能导致死锁。
}
```

`PoolThread::threadLoop()`（`:92`）：

```cpp
virtual bool threadLoop() {
    IPCThreadState::self()->joinThreadPool(mIsMain);
    return false;
}
```

> 注意 `PoolThread` 的 `threadLoop()` 返回 `false`——线程只跑一次 `joinThreadPool()`，而后者内部是无限循环，所以线程实际上长期驻留在 binder 循环中。

### 3.4 第四层：`joinThreadPool()` —— 注册 looper 并进入循环

`IPCThreadState.cpp:774`：

```cpp
void IPCThreadState::joinThreadPool(bool isMain) {
    mProcess->mCurrentThreads++;
    mOut.writeInt32(isMain ? BC_ENTER_LOOPER : BC_REGISTER_LOOPER);
    mIsLooper = true;
    status_t result;
    do {
        processPendingDerefs();
        result = getAndExecuteCommand();     // 读写驱动 + 分发命令
        if (result < NO_ERROR && result != TIMED_OUT
            && result != -ECONNREFUSED && result != -EBADF) {
            LOG_ALWAYS_FATAL("getAndExecuteCommand(...) returned unexpected error ...");
        }
        if (result == TIMED_OUT && !isMain) break;   // 非主线程超时可退出
    } while (result != -ECONNREFUSED && result != -EBADF);
}
```

**`BC_ENTER_LOOPER` vs `BC_REGISTER_LOOPER`**：

| 命令 | 线程类型 | 谁创建 | 退出行为 |
|---|---|---|---|
| `BC_ENTER_LOOPER` | 主线程（isMain=true） | 应用主动调用 `startThreadPool()` 创建 | `TIMED_OUT` 不退出，长期驻留 |
| `BC_REGISTER_LOOPER` | 普通池线程 | 驱动按需请求（`BR_SPAWN_LOOPER`）创建 | `TIMED_OUT` 可退出 |

### 3.5 第五层：`getAndExecuteCommand()` —— 事务处理与饥饿检测

`IPCThreadState.cpp:673`：

```cpp
status_t IPCThreadState::getAndExecuteCommand() {
    result = talkWithDriver();                      // 与驱动读写事务
    if (result >= NO_ERROR) {
        cmd = mIn.readInt32();                      // 取 BR_* 命令
        size_t newThreadsCount = mProcess->mExecutingThreadsCount.fetch_add(1) + 1;
        if (newThreadsCount >= mProcess->mMaxThreads) {
            mProcess->mStarvationStartTime.compare_exchange_strong(...);  // 饥饿起点
        }
        result = executeCommand(cmd);               // 分发：BR_TRANSACTION → BBinder::transact
        newThreadsCount = mProcess->mExecutingThreadsCount.fetch_sub(1) - 1;
        if (newThreadsCount < maxThreads) {
            auto starvationTime = now - starvationStartTime;
            if (starvationTime > 100ms) {
                ALOGE("binder thread pool (%zu threads) starved for %" PRId64 " ms", ...);
            }
        }
        ...
    }
}
```

**调试价值**：当 SF 收到大量并发 Binder 调用（如多屏多 layer 事务）而 4 个线程全部繁忙时，日志会出现 `binder thread pool (4 threads) starved for XXX ms`——这是主线程等待 binder 线程的重要指标，可与掉帧归因联动。

### 3.6 第六层：SF 的调度策略细节

`main_surfaceflinger.cpp:90`：

```cpp
ProcessState::self()->setThreadPoolMaxThreadCount(4);   // ioctl(BINDER_SET_MAX_THREADS, 4)
```

`ProcessState.cpp:445`：

```cpp
status_t ProcessState::setThreadPoolMaxThreadCount(size_t maxThreads) {
    LOG_ALWAYS_FATAL_IF(mThreadPoolStarted && maxThreads < mMaxThreads,
           "Binder threadpool cannot be shrunk after starting");
    status_t result = NO_ERROR;
    if (ioctl(mDriverFD, BINDER_SET_MAX_THREADS, &maxThreads) != -1) {
        mMaxThreads = maxThreads;
    }
    ...
}
```

`main_surfaceflinger.cpp:96-116` 的顺序：

```cpp
int origPolicy = sched_getscheduler(0);
struct sched_param origSchedParam;
sched_getparam(0, &origSchedParam);

int policy = SCHED_FIFO;
newPriority = sched_get_priority_min(policy);      // 最低实时优先级 (=1)
param.sched_priority = newPriority;
sched_setscheduler(0, policy, &param);             // 临时设为 FIFO

ps->startThreadPool();                             // ← 池线程继承 FIFO 策略

sched_setscheduler(0, origPolicy, &origSchedParam); // 主线程恢复
```

源码注释原文："The binder threadpool we start will inherit sched policy and priority of (this) creating thread. We want the binder thread pool to have SCHED_FIFO policy and priority 1 (lowest RT priority)"。

**为什么重要**：Binder 线程处理 SF 的 `setTransactionState`、`createLayer` 等关键调用；赋予实时调度优先级可避免合成链路被普通线程抢占，降低帧抖动。若 `sched_setscheduler` 失败，日志输出 `Failed to set SurfaceFlinger binder threadpool priority to SCHED_FIFO`。

---

## 四、速查表

### 4.1 核心方法索引

| 方法 | 文件（工作区相对路径） | 行号 | 作用 |
|---|---|---|---|
| `self()` | `platform_frameworks_native/libs/binder/ProcessState.cpp` | 101 | 进程单例入口 |
| `init()` | 同上 | 127 | call_once 构造 gProcess |
| `open_driver()` | 同上 | 539 | open + 3 次 ioctl |
| 构造函数 | 同上 | 573 | open + mmap |
| `startThreadPool()` | 同上 | 210 | 启动池，主线程入池 |
| `spawnPooledThread()` | 同上 | 425 | 创建 PoolThread |
| `PoolThread::threadLoop()` | 同上 | 92 | 调用 joinThreadPool |
| `setThreadPoolMaxThreadCount()` | 同上 | 444 | ioctl BINDER_SET_MAX_THREADS |
| `joinThreadPool()` | `libs/binder/IPCThreadState.cpp` | 774 | BC_ENTER_LOOPER + 循环 |
| `getAndExecuteCommand()` | 同上 | 673 | talkWithDriver + 分发 + 饥饿检测 |
| SF 调用点 | `services/surfaceflinger/main_surfaceflinger.cpp` | 90 / 119-120 | 设置 4 线程 + 启动 |

### 4.2 常见误解对照

| 误解 | 事实 |
|---|---|
| `self()` 只是拿指针 | 首次调用会 open 驱动 + mmap |
| `startThreadPool()` 创建一堆线程 | 至少把**当前线程**变成主 looper（BC_ENTER_LOOPER），其余由驱动按需请求 |
| Binder 数据要拷贝两次 | mmap 共享映射，事务数据直接写入用户态可见缓冲区 |
| 线程池越大越好 | SF 显式限制 4 个；过多线程可通过 starvation 日志反向观察 |

---

## 五、调试验证

| 目的 | 命令 / 工具 | 观察点 |
|---|---|---|
| 线程数量与名称 | `ps -T -p $(pidof surfaceflinger)` | `binder:xxx_1` ~ `_4` |
| 线程池状态 | `dumpsys binder -p surfaceflinger` | 线程数、请求数、starvation |
| 驱动线程注册 | `debugfs binder:/proc/binder/stats` | `threads`、`requested threads` |
| 饥饿日志 | `logcat -s IPCThreadState` | `binder thread pool (4 threads) starved for ...` |
| 调度策略 | `ps -T -o pid,tid,cls,rtprio,comm -p $(pidof surfaceflinger)` | binder 线程应为 `FF`，prio 1 |
| 版本/协议校验失败 | `logcat -s ProcessState` | `Binder driver protocol does not match` |

---

## 六、踩坑清单

1. **路径前缀**：本工作区 native 是平铺单仓，写脚本用 `platform_frameworks_native/libs/binder/ProcessState.cpp`，不要带 `frameworks/native/`。
2. **`self()` 不是懒加载 getter**：任何需要 Binder 的 native 服务，第一次 `self()` 就会 open 驱动；无驱动设备（如纯 host 单元测试）会失败。
3. **fork 后不可用**：`verifyNotForked()` 会在 fork 后的进程里触发 `LOG_ALWAYS_FATAL`；zygote 场景需走 `initWithDriver` + 特殊处理。
4. **线程数只能增不能减**：`setThreadPoolMaxThreadCount` 在线程池启动后若调小会 `LOG_ALWAYS_FATAL`（`ProcessState.cpp:444`）。SF 的 4 线程设置在 `startThreadPool` 之前，顺序不能颠倒。
5. **SCHED_FIFO 权限**：若进程无 `CAP_SYS_NICE`，`sched_setscheduler` 会失败，日志出现 `Failed to set SurfaceFlinger binder threadpool priority to SCHED_FIFO`——此时 binder 线程退回普通调度策略，可能增加合成抖动。
6. ** starving 阈值 100ms**：`getAndExecuteCommand` 里超过 100ms 才打 error；低于此的短暂饥饿不会留痕，需结合 Perfetto 的 binder track 分析。
7. **CRLF 污染**：改动这些源码前先 `git config core.autocrlf false`，否则 `git diff` 会被伪差异淹没。

---

## 附：核查命令清单

```bash
BINDER="C:/D/android_project/aosps/platform_frameworks_native/libs/binder"
SF="C:/D/android_project/aosps/platform_frameworks_native/services/surfaceflinger"

# 调用点
grep -nE "ProcessState|startThreadPool|setThreadPoolMaxThreadCount" "$SF/main_surfaceflinger.cpp"

# 核心方法边界
grep -nE "ProcessState::(self|init|startThreadPool|spawnPooledThread|setThreadPoolMaxThreadCount)|open_driver" "$BINDER/ProcessState.cpp"

# IPC 循环
grep -nE "IPCThreadState::(joinThreadPool|getAndExecuteCommand)" "$BINDER/IPCThreadState.cpp"
```
