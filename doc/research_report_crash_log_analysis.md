# 设备崩溃日志获取与分析报告

> 分析方式：K3S 工控板（4031644，Android 11 RP1A.200720.011）实战验证 + 方法论固化
> 实战案例：com.android.nfc 3 次确定性 SIGSEGV（12-11/12-14 实测）
> 日期：2026-12-14

---

## 一、结论前置

1. **崩溃日志分五类，第一判断是"崩在哪一层"**：Java 崩溃看 logcat/dropbox，Native 崩溃看 tombstone，ANR 看 `/data/anr`，system_server 死锁看 watchdog，内核崩溃看 pstore。拿到日志先定层，再读 backtrace。
2. **K3S 实战结论**：`com.android.nfc` 在关闭 RF 发现（disableDiscovery）时，`transactionController::transactionAttempt` 对无效信号量调用 `sem_getvalue` 触发空指针解引用（SIGSEGV @ 0x0）。3 次崩溃栈帧逐字节一致——**确定性缺陷，非随机**。
3. **工程板无 root 时 tombstone 读不了**，logcat + dropbox 是唯一来源——K3S 正是这种（`/data/tombstones` 为空，但 logcat 有完整 F DEBUG 段）。

---

## 二、总览：崩溃日志体系全景

| 日志类型 | 存储位置 | 触发条件 | 核心内容 |
|---|---|---|---|
| logcat | 内存 buffer | 一切事件 | FATAL EXCEPTION / F DEBUG / ANR 提示 |
| logcat -b crash | crash buffer（独立） | Java/系统崩溃 | 比主 buffer 保留更久 |
| dropbox | `/data/system/dropbox/` | 框架级崩溃 | `system_server_crash` / `system_crash` / `data_app_crash` 条目 |
| tombstone | `/data/tombstones/tombstone_XX` | Native SIGSEGV 等 | **完整 backtrace + 寄存器 + 内存映像** |
| ANR trace | `/data/anr/` | 主线程阻塞 | 各线程栈 + 持锁信息 |
| watchdog | logcat | system_server 服务死锁 60s | `WATCHDOG KILLING SYSTEM PROCESS` |
| pstore | `/sys/fs/pstore/` | kernel panic | `console-ramoops`（内核日志） |

```mermaid
flowchart TD
    A["发现崩溃/异常"] --> B{"崩在哪一层?"}
    B -->|"Java / 框架"| C["logcat FATAL EXCEPTION<br/>dropbox system_crash"]
    B -->|"Native"| D["tombstone_XX<br/>F DEBUG backtrace"]
    B -->|"ANR"| E["/data/anr/ANR-xxxx"]
    B -->|"服务死锁"| F["watchdog<br/>WATCHDOG KILLING"]
    B -->|"内核"| G["pstore console-ramoops"]
    C --> H["异常类型 + 首栈帧"]
    D --> I["#00 崩溃点 + signal/cause"]
    E --> J["主线程栈 + wait 原因"]
    F --> K["哪个服务 60s 超时"]
    G --> L["panic 行 + 调用链"]
```

---

## 三、分层拆解

### 3.1 获取方法（标准流程）

```bash
# 1. 实时抓取（崩溃发生时）
adb logcat -b all -v threadtime > crash.log

# 2. 崩溃发生后抓 dropbox（系统/应用崩溃，带时间戳）
adb shell dumpsys dropbox --print | grep -A 30 "system_server_crash\|system_crash\|data_app_crash"

# 3. Native 崩溃抓 tombstone（最完整）
adb shell ls -lt /data/tombstones/          # 看最近哪个
adb pull /data/tombstones/tombstone_XX ./

# 4. ANR 抓取
adb shell ls -lt /data/anr/
adb pull /data/anr/ANR-xxxx .

# 5. 内核崩溃抓 pstore
adb pull /sys/fs/pstore/ ./pstore/

# 6. crash buffer 独立抓取（比主 buffer 保留更久）
adb logcat -b crash -d > crash_buffer.log
```

### 3.2 分析路径（四步）

**第 1 步：定层**

| 特征 | 层 | 分析入口 |
|---|---|---|
| `FATAL EXCEPTION` + Java 栈 | Java 崩溃 | 看异常类型 + 首个栈帧 |
| `F DEBUG` + `backtrace` | Native 崩溃 | 看 #00 崩溃点 |
| `ANR in ...` | ANR | 看主线程栈 + wait 原因 |
| `WATCHDOG KILLING` | 服务死锁 | 看哪个服务超时 |
| `Kernel panic` | 内核 | 看 panic 行 + 调用链 |

**第 2 步：读 backtrace（Native 崩溃核心）**

```
#00 pc ... libc.so (sem_getvalue)               ← 崩溃点（空指针解引用发生处）
#01 pc ... libnfc_nci_jni.so (transactionController::transactionAttempt+72)  ← 直接调用者
#02 pc ... libnfc_nci_jni.so (nfcManager_disableDiscovery+60)  ← 业务入口
#03 pc ... NfcNci.apk@classes.dex (art_jni_trampoline)          ← JNI 跳板
#04 pc ... NfcService$NfcServiceHandler.handleMessage+4104      ← Java 触发点
```

三个必读字段：
- `signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0x0` → 空指针解引用
- `Cause: null pointer dereference` → 直接结论
- `#00` 所在 so → 归属层（libc=系统调用出错、厂商 so=JNI 缺陷、app 代码=业务 bug）

**第 3 步：三要素归因**

1. 崩溃点：#00 符号（如 `sem_getvalue`）
2. 调用来源：#01/#02 栈（如 `disableDiscovery → transactionAttempt`）
3. 触发场景：Java 侧哪个消息（如 `handleMessage`），结合 logcat 上下文日志

**第 4 步：可复现性判断**

- 多份日志栈帧**逐字节一致** → 确定性缺陷，必有稳定触发路径
- 栈帧随机 → 内存破坏/并发竞争，需结合寄存器与内存段分析

### 3.3 符号化（栈帧解析）

logcat/tombstone 里的 `+72`、`+4104` 是**指令偏移**，非源码行号。要精确到行需：

```bash
# NDK 自带工具
ndk-stack -sym <so符号目录> -dump crash.log        # 批量解析 logcat

# addr2line 单帧解析（需对应版本带符号的 so）
addr2line -f -C -e libnfc_nci_jni.so 0x56ff0

# 关键：so 的 BuildId 必须与设备一致（崩溃日志里有 BuildId 字段可对照）
# BuildId: 13683dd2530debf32cb98b2edbda9d12 ← 用这个匹配符号文件
```

### 3.4 实战案例：K3S com.android.nfc 崩溃

**崩溃统计**（logcat 实测）：

| 项 | 值 |
|---|---|
| 崩溃进程 | `com.android.nfc`（NFC 服务，uid 1027） |
| 崩溃信号 | `SIGSEGV`，`code 1 (SEGV_MAPERR)`，`fault addr 0x0` |
| 根因标识 | `Cause: null pointer dereference` |
| 触发函数 | `libnfc_nci_jni.so::transactionController::transactionAttempt(transactionId)+72` |
| 3 次时间 | 12-11 17:31:19 / 12-14 08:48:59 / 12-14 08:49:00（连崩 2 次） |
| 相同栈帧 | `transactionAttempt` + `nfcManager_disableDiscovery` 各 3/3 完全一致 |

**调用链**（backtrace 关键帧）：

```
#04 NfcService$NfcServiceHandler.handleMessage    ← Java 侧消息处理（NFC 开关/发现控制）
#03 art_jni_trampoline                           ← JNI 跳板
#02 nfcManager_disableDiscovery(JNIEnv*, jobject*)+60  ← JNI 入口：关闭 RF 发现
#01 transactionController::transactionAttempt(transactionId)+72  ← 交易尝试：sem_getvalue 参数无效
#00 libc.so::sem_getvalue                        ← 空指针解引用点（fault addr 0x0）
```

**根因判定**：`transactionAttempt` 未判空就调 `sem_getvalue`（信号量指针为 null）。每次 disableDiscovery 走同一路径 → 确定性崩溃。**修复方向**：`transactionAttempt` 入口校验 transactionId/sem 有效性；或 disableDiscovery 前检查事务控制器状态。

**获取路径回顾**：`/data/tombstones` 为空（shell 无权限）→ dropbox 无条目 → 最终从 `logcat -d` 的 `F DEBUG` 段取得完整 backtrace（3 次时间 + 栈帧全部可追溯）。

---

## 四、速查表

### 常见崩溃分类

| 崩溃 | 信号/异常 | 常见根因 |
|---|---|---|
| Java NPE | `NullPointerException` | 空引用未判空 |
| Native 空指针 | `SIGSEGV/SEGV_MAPERR` | 解引用 0x0（如 K3S NFC 案例） |
| Native 断言 | `SIGABRT` | assert 失败、重复 delete、堆破坏 |
| Native 越界 | `SIGSEGV/SEGV_ACCERR` | 非法地址访问（fault addr 非 0） |
| ANR | `ANR in pkg` | 主线程 >5s 未响应：死锁/Binder 阻塞/IO |
| Watchdog | `WATCHDOG KILLING` | system_server 服务 60s 无响应 |
| Kernel panic | `Unable to handle kernel NULL` | 内核驱动空指针（工控板常见） |

### 日志类型速查

| 要找什么 | 去哪找 | 命令 |
|---|---|---|
| 最近崩溃进程统计 | logcat | `logcat -d \| grep 'F libc' \| sed ... \| sort \| uniq -c` |
| 完整 Native 栈 | logcat F DEBUG | `logcat -d \| awk '/pid: X, tid: X/,/^$/'` |
| 系统崩溃明细 | dropbox | `dumpsys dropbox --print` |
| Java 崩溃独立缓冲 | crash buffer | `logcat -b crash -d` |
| 内核日志 | pstore | `pull /sys/fs/pstore/` |

---

## 五、调试验证

```bash
# K3S 实战复现命令
adb devices -l                                   # 确认设备在线
adb shell logcat -d | grep "F libc" | grep -oE "SIG[A-Z]+" | sort | uniq -c   # 崩溃信号统计
adb shell logcat -d | grep "F libc" | sed 's/.*in tid [0-9]* (//;s/), pid.*//' | sort | uniq -c  # 崩溃进程统计
adb shell logcat -d | awk '/pid: 10881, tid: 10881/,/^$/' | grep -E 'Cause|signal|#0[0-9]|#1[0-9]'  # 单次崩溃 backtrace
```

---

## 六、踩坑清单

1. **tombstone 不等于 logcat**：tombstone 有寄存器+内存段（分析 use-after-free 必需），logcat 只有栈——能 pull 一定要 pull。
2. **BuildId 必须匹配**：符号化时 so 的 BuildId 与崩溃日志不一致，解析出的行号全是错的。
3. **工程板无 root 读不了 /data**：用 `dumpsys dropbox --print` + `logcat -b crash -d` 兜底（K3S 实战路径）。
4. **logcat 会滚**：崩溃后尽快抓，或预先开 logcat 重定向；`-b crash` buffer 保留更久。
5. **同栈多例 ≠ 同因**：栈相同但寄存器/内存不同可能是不同触发路径，先看场景日志区分。
6. **offset 不是行号**：`+72` 是函数内偏移，精确行号必须符号化；厂商闭源 so（如 libGLES_*）只能定位到函数级。
