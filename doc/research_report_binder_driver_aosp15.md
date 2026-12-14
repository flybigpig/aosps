# Binder 内核驱动：AOSP 10 vs 15 差异对比 + 用户态线程池衔接

> 分析日期：2026-12-14
> 版本坐标：
> - **AOSP 10**：`cells-android10/kernel/drivers/android/`，Linux **4.9.200**（`kernel/Makefile`: VERSION=4/PATCHLEVEL=9/SUBLEVEL=200，`Roaring Lionus`），`binder.c` 6569 行、`binder_alloc.c` 1258 行。
> - **AOSP 15 工作区**：`kernel_common/kernels/drivers/android/`，Linux **6.15.0**（`Makefile`: VERSION=6/PATCHLEVEL=15/SUBLEVEL=0，`Baby Opossum Posse`），`binder.c` 7241 行、`binder_alloc.c` 1401 行。
> **重要**：本工作区内核是 GKI 主线 6.15，**不是** AOSP 15 官方典型的 android15-6.6 分支。下文 15 侧行号对本机有效，不可直接套用到官方 AOSP 15。
> 取证方式：两棵源码树逐行核对，所有行号锚点均来自真实文件。

---

## 一、结论先行

1. **核心机制 15 年未变**：一次拷贝、`binder_proc/thread/node/ref` 四对象模型、BC/BR 协议、mmap 接收缓冲区——AOSP 10 与 15 完全一致，变化集中在**结构组织、安全钩子签名、并发/调试设施**。
2. **最大的结构性差异**：`binder_proc` 从 `binder.c:641`（10）抽离到独立的 `binder_all_structs.h:984`（15）；15 侧新增 `binderfs.c`、`dbitmap.h`、`debug_kinfo.c`、`vendor_hooks.c` 四个文件。
3. **最易踩坑的差异**：SELinux 钩子第一参数从 `struct task_struct *` 改为 `struct cred *`——AOSP 10 是 `security_binder_transaction(proc->tsk, ...)`（`:3365`），AOSP 15 是 `security_binder_transaction(proc->cred, ...)`（`:3337`）。照旧版写 patch 会编译失败。
4. **线程池衔接是"用户态发 BC、内核态投递 BR"的闭环**：用户态 `startThreadPool()` → `BC_ENTER_LOOPER`；内核 `binder_thread_read` 发现线程不足 → `BR_SPAWN_LOOPER` → 用户态 `spawnPooledThread(false)` → `BC_REGISTER_LOOPER`。这不是用户态自行决定扩容，而是**内核驱动的反馈控制**。

---

## 二、总览：两版差异全景

### 2.1 文件结构对比

| 维度 | AOSP 10（4.9.200） | AOSP 15 工作区（6.15.0） | 影响 |
|---|---|---|---|
| `binder.c` | 6569 行 | 7241 行（+672） | 主体逻辑增长有限 |
| `binder_alloc.c` | 1258 行 | 1401 行 | 分配器增强 |
| `binder_all_structs.h` | **不存在** | 1205 行（新增） | 结构体集中抽取 |
| `binderfs.c` | **不存在** | 837 行（新增） | 多实例 binderfs 设备 |
| `dbitmap.h` | **不存在** | 168 行（新增） | 密集位图管理 desc |
| `debug_kinfo.c/.h` | **不存在** | 185/69 行（新增） | 内核侧调试信息 |
| `vendor_hooks.c` | **不存在** | 90 行（新增） | 厂商钩子 |
| `binder_internal.h` | 存在 | 631 行 | 10 侧含结构体定义，15 侧只剩辅助声明 |
| `struct binder_proc` 位置 | `binder.c:641` | `binder_all_structs.h:984` | **grep 路径必改** |

### 2.2 核心方法行号对照

| 方法 | AOSP 10 | AOSP 15 工作区 | 变化 |
|---|---:|---:|---|
| `binder_transaction()` | `:3201` | `:3168` | 基本持平 |
| `binder_thread_write()` | `:3912` | `:4237` | +325（SG 等新命令） |
| `binder_thread_read()` | `:4490` | `:4848` | +358 |
| `binder_ioctl()` | `:5291` | `:5906` | +615 |
| `binder_mmap()` | `:5488` | `:6164` | +676 |
| `binder_open()` | `:5536` | `:6190` | +654 |
| `binder_init()` | `~:6530` | `:7165` | — |
| 一次拷贝调用点 | `:3530/:3545` | `:3551/:3846` | 位置后移，机制不变 |
| `copy_to_user(ptr, &tr, trsize)` | `:4809` | `:5229` | 头部回传不变 |
| `BC_TRANSACTION` 分派 | `:4161` | `:4450` | — |
| `BC_REGISTER_LOOPER` | `:4173` | `:4462` | — |
| `BC_ENTER_LOOPER` | `:4193` | `:4482` | — |

> 结论：**行号整体后移 300~700 行，但方法名与调用关系一一对应**。任何基于 AOSP 10 的行号引用都不能直接用于 15。

### 2.3 关键机制差异（逐项）

```mermaid
flowchart TD
    subgraph Common["两版共有（机制不变）"]
        A1["一次拷贝: 发送方用户态 → 接收方 mmap 映射区"]
        A2["四对象模型: proc / thread / node / ref"]
        A3["BC/BR 协议 + binder_work todo 队列"]
        A4["binder_alloc 缓冲区管理"]
    end
    subgraph New15["AOSP 15 新增/变化"]
        B1["结构体抽离 → binder_all_structs.h"]
        B2["binderfs 多实例设备节点"]
        B3["dbitmap 管理 handle desc"]
        B4["security_* 钩子 cred 化"]
        B5["SCHED_FIFO/优先级白名单 binder_supported_policy :686"]
        B6["debug_kinfo + vendor_hooks"]
    end
    Common --> New15
```

---

## 三、分层拆解

### 3.1 结构体大搬迁（影响最大）

AOSP 10 的 `binder_proc` 直接定义在 `binder.c:641`，与实现代码混在一起。AOSP 15 抽出独立头文件 `binder_all_structs.h`（1205 行），`struct binder_proc` 位于 `:984`；`binder_internal.h:446` 保留一处引用/兼容定义。

**实践影响**：
- 查结构体字段：`grep -n "struct binder_proc" binder_all_structs.h binder_internal.h`（两个文件都要查）；
- 写 patch 时若沿用旧版 `#include` 假设，会找不到类型定义；
- `binder_internal.h` 从"结构+辅助"变为纯辅助声明（631 行）。

### 3.2 SELinux 钩子签名变化（编译级差异）

| 钩子 | AOSP 10 | AOSP 15 |
|---|---|---|
| `security_binder_transaction` | `proc->tsk` `:3365` | `proc->cred` `:3337` |
| `security_binder_transfer_binder` | `proc->tsk` `:2814/:2859` | `proc->cred` `:2422/:2468` |
| `security_binder_set_context_mgr` | `proc->tsk` `:5198` | `proc->cred` `:5648` |

Linux 4.9 → 6.15 的 LSM 基础设施把主体从 `task_struct` 收敛到 `cred`。任何在 AOSP 10 上做过的 SELinux binder hook 定制，移植到 15 必须改参数类型，否则 `passing argument 1 ... from incompatible pointer type`。

### 3.3 新增设施

- **binderfs.c**（837 行，15 新增）：`/dev/binderfs` 动态设备实例，支持容器场景；对应 `binder_init()` 里的 `init_binderfs()`（`binder.c:7218`）。AOSP 10 只有 `init_binder_device()` 静态遍历逗号分隔的 `device_names`（`:6432/:6540`），15 保留该逻辑（`:7206`）并追加 binderfs。
- **dbitmap.h**（168 行）：`binder_proc` 新增 `struct dbitmap dmap`（`binder.c:1246` 起使用）。15 侧 handle desc 不再简单自增，改用密集位图 `dbitmap_acquire_next_zero_bit()`（`:1258`）、满时 `dbitmap_grow()`（`:1271`）、释放时 `dbitmap_clear_bit()`（`:1370`）、缩容 `dbitmap_shrink()`（`:1553`）。
- **binder_supported_policy()**（`:686`）：15 侧新增调度策略白名单，`binder_open()` 用它决定是否继承调用线程的调度策略到 `proc->default_priority`（`:6210` 附近）。这与你此前分析的 SF `setThreadPoolMaxThreadCount(4)` + SCHED_FIFO 继承机制直接相关。
- **debug_kinfo.c / vendor_hooks.c**：内核侧调试信息与厂商钩子，AOSP 10 完全没有。

### 3.4 未变的核心：一次拷贝（两版对照）

AOSP 10（`:3530`）：

```c
if (binder_alloc_copy_user_to_buffer(
            &target_proc->alloc, t->buffer, user_offset,
            user_buffer + user_offset, tr->data_size - user_offset)) { ... }
```

AOSP 15（`:3846`）代码**逐字相同**。接收侧回传同样只拷协议头：10 侧 `copy_to_user(ptr, &tr, trsize)`（`:4809`）、15 侧（`:5229`）。数据体经 `t->buffer->user_data`（15 侧 `:5211` 赋值）由共享映射直接可见。

---

### 3.5 核心源码逐段注释（新增）

> 本节全部代码取自本机真实源码，注释为逐行中文标注。目标：让"用户态发 BC、内核态投递 BR"的闭环可以直接照着代码读下来。

### 3.5.1 用户态 `talkWithDriver()` —— 唯一系统调用出口

> 文件：`platform_frameworks_native/libs/binder/IPCThreadState.cpp:1160-1230`
> 作用：把 `mOut` 里的 BC 命令 + `mIn` 读缓冲打包成 `binder_write_read`，一次 `ioctl(BINDER_WRITE_READ)` 同时完成"发请求 + 收回复"。

```cpp
status_t IPCThreadState::talkWithDriver(bool doReceive)
{
    if (mProcess->mDriverFD < 0) {
        return -EBADF;                        // 驱动未 open，直接失败
    }

    binder_write_read bwr;                    // 内核 ioctl 的标准参数结构

    // 读缓冲是否已空？决定本次是否需要真正读数据
    const bool needRead = mIn.dataPosition() >= mIn.dataSize();

    // 关键决策：若 read buffer 还有未处理数据且调用方要求读，
    // 则本次不写任何 BC 命令（先消化完 mIn 再说）
    const size_t outAvail = (!doReceive || needRead) ? mOut.dataSize() : 0;

    bwr.write_size = outAvail;                // 要发给内核的命令字节数
    bwr.write_buffer = (uintptr_t)mOut.data();// 命令缓冲区（BC_TRANSACTION 等）

    // 只有 doReceive 且 mIn 为空时，才分配读缓冲区给内核回填
    if (doReceive && needRead) {
        bwr.read_size = mIn.dataCapacity();   // 读容量
        bwr.read_buffer = (uintptr_t)mIn.data();
    } else {
        bwr.read_size = 0;                    // 不读：内核本次不投递 BR
        bwr.read_buffer = 0;
    }

    // ...（日志分支略）...

    // 没有任何要做的，直接返回（避免空 ioctl 打扰内核）
    if ((bwr.write_size == 0) && (bwr.read_size == 0)) return NO_ERROR;

    bwr.write_consumed = 0;                   // 内核回写：已消费的写字节数
    bwr.read_consumed = 0;                    // 内核回写：已填充的读字节数
    status_t err;
    // ... 下方即 ioctl(mDriverFD, BINDER_WRITE_READ, &bwr) ...
}
```

### 3.5.2 用户态 `case BR_SPAWN_LOOPER` —— 被动接受内核扩容指令

> 文件：`IPCThreadState.cpp:1580-1584`
> 语义：**内核判定线程不足时下发 BR_SPAWN_LOOPER，用户态只是执行者**。`false` 表示非主线程 → 新线程入池后发 `BC_REGISTER_LOOPER`。

```cpp
case BR_SPAWN_LOOPER:
    mProcess->spawnPooledThread(false);       // 派生一个非主线程的 PoolThread
    break;
```

> 配套实现 `ProcessState::spawnPooledThread(bool isMain)`（`ProcessState.cpp:425-441`）：

```cpp
void ProcessState::spawnPooledThread(bool isMain)
{
    if (mThreadPoolStarted) {                 // 线程池已启动才允许派发
        String8 name = makeBinderThreadName();
        ALOGV("Spawning new pooled thread, name=%s\n", name.c_str());
        sp<Thread> t = sp<PoolThread>::make(isMain);  // PoolThread 封装了线程入口
        t->run(name.c_str());                 // 启动原生线程，进入 loop
        mKernelStartedThreads++;              // 计数：内核请求启动的线程数
    }
    // TODO 注释（源码自带）：若 startThreadPool 由非主线程调用，
    // 内核可能误判已请求线程数，导致额外线程无法派生 → 潜在死锁
}
```

### 3.5.3 内核 `binder_thread_write()` —— BC 命令分派（15 侧锚点）

> 文件：`kernel_common/kernels/drivers/android/binder.c:4455-4495`
> 对应：用户态 `joinThreadPool` 写入的 `BC_ENTER_LOOPER` / `BC_REGISTER_LOOPER`。

```c
case BC_REGISTER_LOOPER:                      // 衍生线程注册（非主线程入池）
    binder_debug(BINDER_DEBUG_THREADS,
             "%d:%d BC_REGISTER_LOOPER\n", proc->pid, thread->pid);
    binder_inner_proc_lock(proc);             // 取内锁保护 proc 级线程状态
    if (thread->looper & BINDER_LOOPER_STATE_ENTERED) {
        // 已注册过的线程再次 ENTER：标记 INVALID 并上报用户态错误
        thread->looper |= BINDER_LOOPER_STATE_INVALID;
        binder_user_error("%d:%d ERROR: BC_REGISTER_LOOPER called after BC_ENTER_LOOPER\n", ...);
    } else if (proc->requested_threads == 0) {
        // 内核根本没请求过线程却注册：同样非法
        thread->looper |= BINDER_LOOPER_STATE_INVALID;
        binder_user_error("%d:%d ERROR: BC_REGISTER_LOOPER called without request\n", ...);
    } else {
        proc->requested_threads--;            // 消费一个"请求名额"
        proc->requested_threads_started++;    // 记录已启动线程数
    }
    thread->looper |= BINDER_LOOPER_STATE_REGISTERED;  // 最终置 REGISTERED
    binder_inner_proc_unlock(proc);
    break;

case BC_ENTER_LOOPER:                         // 主线程注册（isMain=true）
    binder_debug(...);
    if (thread->looper & BINDER_LOOPER_STATE_REGISTERED) {
        // 与 REGISTER 互斥：不能先 REGISTER 再 ENTER
        thread->looper |= BINDER_LOOPER_STATE_INVALID;
        binder_user_error("%d:%d ERROR: BC_ENTER_LOOPER called after BC_REGISTER_LOOPER\n", ...);
    }
    thread->looper |= BINDER_LOOPER_STATE_ENTERED;    // 置 ENTERED
    break;
```

> 核心逻辑：**`requested_threads` 计数是内核与用户态的"协议票据"**——内核投递 `BR_SPAWN_LOOPER` 时 `++`，用户态发 `BC_REGISTER_LOOPER` 时 `--`。两边计数必须严格对齐，否则线程池会膨胀或停滞。

### 3.5.4 内核 `binder_thread_read()` —— BR 投递与扩容判定（15 侧锚点）

> 文件：`binder.c:5195-5290`
> 作用：把事务从 `todo` 队列取出，组装 `BR_TRANSACTION` 协议头回传给用户态；并在 `done:` 处判断是否下发 `BR_SPAWN_LOOPER`。

```c
        trd->data_size = t->buffer->data_size;        // 数据体长度
        trd->offsets_size = t->buffer->offsets_size;  // offsets 表长度
        trd->data.ptr.buffer = t->buffer->user_data;  // ★ 数据体直接指向共享映射区
        trd->data.ptr.offsets = trd->data.ptr.buffer + ALIGN(t->buffer->data_size, sizeof(void *));

        tr.secctx = t->security_ctx;                  // 安全上下文（LSM）
        if (t->security_ctx) {
            cmd = BR_TRANSACTION_SEC_CTX;             // 有 secctx 则换命令码
            trsize = sizeof(tr);
        }
        if (put_user(cmd, (uint32_t __user *)ptr)) {  // 写命令码（4 字节）
            ...
            return -EFAULT;
        }
        ptr += sizeof(uint32_t);
        if (copy_to_user(ptr, &tr, trsize)) {         // 只拷协议头，不拷数据体
            ...
            return -EFAULT;
        }
        ...
        t->buffer->allow_user_free = 1;               // 用户态读取后允许释放缓冲
        if (cmd != BR_REPLY && !(t->flags & TF_ONE_WAY)) {
            // 同步调用：把事务压入调用者线程的 transaction_stack（等待 reply）
            binder_inner_proc_lock(thread->proc);
            t->to_parent = thread->transaction_stack;
            t->to_thread = thread;
            thread->transaction_stack = t;
            binder_inner_proc_unlock(thread->proc);
        } else {
            binder_free_transaction(t);               // one-way：读完后直接释放
        }
        break;
    }

done:
    *consumed = ptr - buffer;                         // 回写消费字节数
    binder_inner_proc_lock(proc);
    if (proc->requested_threads == 0 &&               // ① 内核没有未完成的扩容请求
        list_empty(&thread->proc->waiting_threads) && // ② 没有线程在等待工作
        proc->requested_threads_started < proc->max_threads &&  // ③ 未达用户态上限
        (thread->looper & (BINDER_LOOPER_STATE_REGISTERED | BINDER_LOOPER_STATE_ENTERED))) {
        // ④ 当前线程已在池中（否则用户态无法派发新线程）
        proc->requested_threads++;
        binder_inner_proc_unlock(proc);
        binder_debug(BINDER_DEBUG_THREADS, "%d:%d BR_SPAWN_LOOPER\n", ...);
        if (put_user(BR_SPAWN_LOOPER, (uint32_t __user *)buffer))  // 投递扩容指令
            return -EFAULT;
        binder_stat_br(proc, thread, BR_SPAWN_LOOPER);
    } else
        binder_inner_proc_unlock(proc);
    return 0;
```

> 四条件缺一不可：`requested_threads==0`（无在途请求）、无 waiting_threads（队列真忙）、`requested_threads_started < max_threads`（未触顶）、调用者已在池中（有资格派发）。**这四条共同实现了"内核反馈式线程池扩容"**。

### 3.5.5 内核 `binder_transaction()` —— 一次拷贝调用点（15 侧锚点）

> 文件：`binder.c:3544-3560`（offsets 表拷贝，调用点 `:3551`）；数据体本体拷贝在 `:3846`。
> 作用：发送方用户态数据 → 接收方共享映射区（一次拷贝）。offsets 表与数据体分两处拷贝。

```c
    t->buffer->debug_id = t->debug_id;
    t->buffer->transaction = t;                       // 反向指针：buffer → transaction
    t->buffer->target_node = target_node;             // 目标节点引用
    t->buffer->clear_on_free = !!(t->flags & TF_CLEAR_BUF); // one-way 清缓冲标志
    trace_binder_transaction_alloc_buf(t->buffer);

    if (binder_alloc_copy_user_to_buffer(
                &target_proc->alloc,                  // 目标进程的分配器
                t->buffer,
                ALIGN(tr->data_size, sizeof(void *)), // 数据体之后（对齐）放 offsets
                (const void __user *)(uintptr_t)tr->data.ptr.offsets,
                tr->offsets_size)) {                  // 拷贝 offsets 表（小数据）
        binder_user_error("%d:%d got transaction with invalid offsets ptr\n", ...);
        return_error = BR_FAILED_REPLY;
    }
    // ...（下方还有第二处 binder_alloc_copy_user_to_buffer 拷贝数据体本体）...
```

> **"一次拷贝"的精髓**：数据体经 `binder_alloc_copy_user_to_buffer` 从发送方用户态直接拷入接收方 `mmap` 映射区；接收方读取时 `trd->data.ptr.buffer` 直接指向该映射地址（见 3.5.4），**不再发生第二次用户态拷贝**。接收侧只回传协议头（`copy_to_user(ptr, &tr, trsize)`，`binder.c:5229`）。

### 3.5.6 内核 `binder_ioctl()` —— 总入口分派（15 侧锚点）

> 文件：`binder.c:5906-5940`
> 作用：所有用户态 ioctl 的统一入口，先取线程再按命令分派。

```c
static long binder_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    int ret;
    struct binder_proc *proc = filp->private_data;   // file→proc 绑定（open 时设置）
    struct binder_thread *thread;
    void __user *ubuf = (void __user *)arg;

    binder_selftest_alloc(&proc->alloc);             // 分配器自检（调试用）
    trace_binder_ioctl(cmd, arg);                    // ftrace 事件

    ret = wait_event_interruptible(binder_user_error_wait,
            binder_stop_on_user_error < 2);          // 全局错误熔断：超过 2 次挂起
    if (ret) goto err_unlocked;

    thread = binder_get_thread(proc);                // ★ 首次调用时创建 binder_thread
    if (thread == NULL) { ret = -ENOMEM; goto err; }

    switch (cmd) {
    case BINDER_WRITE_READ:                          // 事务读写（BC/BR 全走这里）
        ret = binder_ioctl_write_read(filp, arg, thread);
        ...
    case BINDER_SET_MAX_THREADS: {                   // 设置线程池上限
        u32 max_threads;
        if (copy_from_user(&max_threads, ubuf, sizeof(max_threads))) {
            ...
```

> 对应关系：**`BINDER_WRITE_READ` → `binder_ioctl_write_read()` → `binder_thread_write()`（`:5592`） + `binder_thread_read()`（`:5605`）**，一次 ioctl 完成收发。

---

## 四、用户态线程池 ↔ 内核 binder 驱动衔接（核心新增）

这是把此前 `research_report_binder_threadpool_startup.md`（用户态）与本报告（内核态）缝合起来的部分。

### 4.1 衔接全景图

```mermaid
sequenceDiagram
    participant U as 用户态 ProcessState/IPCThreadState
    participant K as 内核 binder 驱动
    participant T as binder_thread / todo 队列

    Note over U,K: 阶段一：进程初始化（self() 首次调用）
    U->>K: open("/dev/binder")
    K->>K: binder_open :6190 → 创建 binder_proc
    U->>K: ioctl(BINDER_SET_MAX_THREADS, 4)
    K->>K: binder_ioctl :5906 分派
    U->>K: mmap(BINDER_VM_SIZE)
    K->>K: binder_mmap :6164 → 建立共享映射

    Note over U,K: 阶段二：线程池启动（startThreadPool）
    U->>K: BC_ENTER_LOOPER (isMain=true) [IPCThreadState.cpp:779]
    K->>K: binder_thread_write :4237 → 设置 LOOPER_STATE_ENTERED :4482
    U->>U: PoolThread::threadLoop → joinThreadPool(true) :774

    Note over U,K: 阶段三：事务循环（getAndExecuteCommand）
    U->>K: ioctl(BINDER_WRITE_READ, write=BC_TRANSACTION, read=...)
    K->>K: binder_ioctl_write_read :5573
    K->>K: binder_thread_write :4237 → binder_transaction :3168
    K->>T: 投递 binder_work 到 target todo
    T-->>K: binder_thread_read :4848 有工作
    K-->>U: BR_TRANSACTION [组装 :5211]
    U->>U: executeCommand :1322 → BBinder::transact

    Note over U,K: 阶段四：线程扩容（反馈控制）
    K-->>U: BR_SPAWN_LOOPER（驱动判定线程不足）
    U->>U: IPCThreadState.cpp:1580 → spawnPooledThread(false) :425
    U->>K: BC_REGISTER_LOOPER [IPCThreadState.cpp:779 isMain=false]
    K->>K: binder_thread_write :4462 → LOOPER_STATE_REGISTERED
```

### 4.2 四个衔接点逐一取证

**衔接点 1：`open` + `mmap` —— 物理通道建立**

用户态（`platform_frameworks_native/libs/binder/ProcessState.cpp`）：

```cpp
#define BINDER_VM_SIZE ((1 * 1024 * 1024) - sysconf(_SC_PAGE_SIZE) * 2)  // :47
...
unique_fd opened = open_driver(driver, &error);       // :587
mVMStart = mmap(nullptr, BINDER_VM_SIZE, PROT_READ,
        MAP_PRIVATE | MAP_NORESERVE, opened.get(), 0); // :591
```

内核态对应：`binder_open()`（`:6190`）创建 `binder_proc`，初始化 `inner_lock/outer_lock`（`:6202-6203`）、`proc->todo`（`:6206`）、`dmap`（`:6205`，15 新增 spin 前一行）、`default_priority`（`:6210`）；`binder_mmap()`（`:6164`）建立接收缓冲区映射。**用户态一次 `mmap`，正是"一次拷贝"的物理基础。**

**衔接点 2：`BC_ENTER_LOOPER` —— 主线程入池**

用户态（`IPCThreadState.cpp:774-780`）：

```cpp
void IPCThreadState::joinThreadPool(bool isMain) {
    mOut.writeInt32(isMain ? BC_ENTER_LOOPER : BC_REGISTER_LOOPER);  // :779
    ...
    status_t result;
    do {
        result = talkWithDriver();                                   // 进入读写循环
        ...
    } while (result != -ECONNREFUSED && result != -EBADF);
}
```

内核态：`binder_thread_write()` 的 `case BC_ENTER_LOOPER`（`:4482`）设置 `BINDER_LOOPER_STATE_ENTERED`。注意 `isMain` 决定发哪个命令——**主线程 ENTER，衍生线程 REGISTER**，这是两版共有的协议约定（10 侧 `:4193/:4173`）。

**衔接点 3：`talkWithDriver` —— 唯一的系统调用出口**

用户态 `IPCThreadState::talkWithDriver()`（`IPCThreadState.cpp:1160`）把 `mOut` 的 BC 命令与 `mIn` 的读缓冲打包成 `binder_write_read`，一次 `ioctl(BINDER_WRITE_READ)` 完成"发请求 + 收回复"。内核侧入口 `binder_ioctl()`（`:5906`）→ `binder_ioctl_write_read()`（`:5573`）→ `binder_thread_write()`（`:5592`）+ `binder_thread_read()`（`:5605`）。

**这就是为什么 SF 主线程需要 `flushCommands()`**：`MessageQueue::waitMessage()` 在 `pollOnce` 前清空主线程 IPCThreadState 的待发命令——否则这些 BC 命令会一直挂在 `mOut` 里，直到下一次 `talkWithDriver()` 才发出，造成客户端等待（详见 `research_report_scheduler_message_loop.md`）。

**衔接点 4：`BR_SPAWN_LOOPER` —— 内核驱动的反馈扩容**

用户态（`IPCThreadState.cpp:1580`）：

```cpp
case BR_SPAWN_LOOPER:
    mProcess->spawnPooledThread(false);    // 注意 false = 非主线程，发 BC_REGISTER_LOOPER
    break;
```

内核侧：`binder_thread_read()`（`:4848`）在判定线程不足时向用户态写 `BR_SPAWN_LOOPER`。**扩容决策在内核，用户态只是执行者**——这纠正了"线程池大小由用户态自行管理"的常见误解。`setThreadPoolMaxThreadCount(4)`（`ProcessState.cpp:445`）只是给内核设定上限，实际派生由驱动按需触发。

### 4.3 两版线程池衔接差异

| 环节 | AOSP 10 | AOSP 15 工作区 | 差异说明 |
|---|---|---|---|
| `BC_ENTER_LOOPER` | `binder.c:4193` | `binder.c:4482` | 协议不变 |
| `BC_REGISTER_LOOPER` | `:4173` | `:4462` | 协议不变 |
| `binder_thread_read()` | `:4490` | `:4848` | 内部新增 `binder_supported_policy` 优先级处理 |
| `binder_proc` 默认优先级 | `proc->default_priority` 直接继承 current | 15 用 `binder_supported_policy(current->policy)`（`:686`）白名单过滤 | **新增**：非白名单策略不继承 |
| max threads ioctl | `ProcessState.cpp:445` | 同位置（用户态代码几乎未变） | 无差异 |

---

## 五、速查表

| 主题 | 符号 | AOSP 10 | AOSP 15 |
|---|---|---:|---:|
| ioctl 总入口 | `binder_ioctl()` | `binder.c:5291` | `binder.c:5906` |
| 事务核心 | `binder_transaction()` | `:3201` | `:3168` |
| 写线程 | `binder_thread_write()` | `:3912` | `:4237` |
| 读线程 | `binder_thread_read()` | `:4490` | `:4848` |
| 一次拷贝 | `binder_alloc_copy_user_to_buffer` | `:3530` | `:3846` |
| 头部回传 | `copy_to_user(ptr, &tr, trsize)` | `:4809` | `:5229` |
| 主线程入池 | `case BC_ENTER_LOOPER` | `:4193` | `:4482` |
| 衍生线程注册 | `case BC_REGISTER_LOOPER` | `:4173` | `:4462` |
| 结构体 | `struct binder_proc` | `binder.c:641` | `binder_all_structs.h:984` |
| SELinux 事务钩子 | `security_binder_transaction` | `:3365` (tsk) | `:3337` (cred) |
| 驱动初始化 | `binder_init()` / `device_initcall` | `~:6530` / `:6563` | `:7165` / `:7235` |
| 用户态 mmap 大小 | `BINDER_VM_SIZE` | 同左 | `ProcessState.cpp:47`（1MB - 2页） |
| 用户态入池命令 | `BC_ENTER_LOOPER` 写入 | `IPCThreadState.cpp:779` | 同左 |
| 用户态扩容 | `case BR_SPAWN_LOOPER` | `IPCThreadState.cpp:1580` | 同左 |

---

## 六、调试验证与踩坑清单

### 6.1 核查命令

```bash
K10="C:/D/android_project/cells-android10/kernel/drivers/android"
K15="C:/D/android_project/aosps/kernel_common/kernels/drivers/android"
PS="C:/D/android_project/aosps/platform_frameworks_native/libs/binder"

# 两版核心方法对照
grep -nE "binder_ioctl\(|binder_thread_write|binder_thread_read|binder_transaction\(" "$K10/binder.c" "$K15/binder.c" | head -25

# 结构体位置（15 侧必须查两个文件）
grep -nE "^struct binder_proc \{" "$K10/binder.c" "$K15/binder_all_structs.h" "$K15/binder_internal.h"

# SELinux 参数类型（移植必查）
grep -nE "security_binder_transaction\(" "$K10/binder.c" "$K15/binder.c"

# 线程池衔接
grep -nE "BC_ENTER_LOOPER|BR_SPAWN_LOOPER|talkWithDriver" "$PS/IPCThreadState.cpp" | head -15
```

**运行时验证**：

| 目标 | 命令 | 观察点 |
|---|---|---|
| 事务统计 | `cat /sys/kernel/debug/binder/stats` | transaction 总数、失败数、fd fixup 失败 |
| 单进程状态 | `cat /sys/kernel/debug/binder/proc/<pid>` | thread 数、todo 队列、buffer 占用 |
| 线程池扩容 | `Perfetto binder track` + `trace_binder_wait_for_work` | `BR_SPAWN_LOOPER` 触发时机 |
| 一次拷贝延迟 | tracepoint `binder_transaction` | 从 BC 到 BR 内核侧耗时 |

### 6.2 踩坑清单

1. **版本三重错配**：本机 AOSP 15 工作区内核是 **6.15.0**（GKI 主线），不是 android15-6.6；AOSP 10 是 **4.9.200**。跨版本引用行号必然错——这是 `project_analysis.md` P1/P2 的根因。
2. **结构体路径必改**：`binder_proc` 在 10 侧 `binder.c:641`、15 侧 `binder_all_structs.h:984`；只 grep `binder.c` 会漏。
3. **SELinux 钩子类型不兼容**：`proc->tsk` → `proc->cred`，移植 patch 必改，否则编译失败。
4. **"一次拷贝"不是零拷贝**：发送方用户态 → 接收方共享映射区一次拷贝；接收侧只拷协议头。两版一致，别被 15 侧新增的 `binder_alloc_copy_to_buffer` 调用数量迷惑——那些是 offsets/security context 的小数据。
5. **线程池扩容是内核反馈**：`BR_SPAWN_LOOPER` 由驱动发出，用户态 `spawnPooledThread(false)` 被动执行；`setThreadPoolMaxThreadCount(4)` 只设上限。
6. **15 侧优先级策略有白名单**：`binder_supported_policy()`（`:686`）过滤可继承的调度策略——分析 SF 的 SCHED_FIFO 线程池继承时要考虑这个约束。
7. **`mGlobalLock` 两套体系**：本工作区内核 binder 与用户态 `ProcessState` 之间无锁耦合；但用户态 AMS/ATMS 各有自己的锁（见 `research_report_ams_core.md` 与 `research_report_atms_wms_core.md`），不要混为一谈。

---

## 附：六份报告的完整链路

| 报告 | 覆盖区间 |
|---|---|
| `research_report_binder_driver_aosp15.md`（本文） | 内核 binder 驱动 + 用户态衔接 + 10/15 差异 |
| `research_report_binder_threadpool_startup.md` | 用户态线程池启动（`ProcessState::self()` → `startThreadPool()`） |
| `research_report_ams_core.md` | 进程 fork / adj / ANR / 组件调度 |
| `research_report_atms_wms_core.md` | Activity 启动 → Task 决策 → 窗口挂载 → 布局 |
| `research_report_display_pipeline_wms_sf_hwc.md` | prepareSurfaces → 事务提交 → SF 合成 → HWC present |
| `research_report_scheduler_message_loop.md` | SF 主线程消息循环与 VSync 驱动 |

本文的衔接章节把"用户态 Binder 客户端"与"内核 Binder 驱动"缝合，使六份报告构成从应用启动到像素上屏、从用户态到内核态的完整闭环。
