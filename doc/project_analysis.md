# AOSPS 工作区项目分析报告

> 分析日期：2026-12-14
> 分析对象：`C:\D\android_project\aosps`
> 分析方式：目录扫描 + 版本取证（`Build.java` / kernel `Makefile`）+ 既有 `doc/` 产出审阅 + git 历史审视

---

## 一、结论先行

**这不是一个可编译的 AOSP 工程，而是一个"以源码为证据库的 Android 系统知识库/研究工作区"。**

判断依据：

1. **只有 5 个源码子树，缺失 repo 清单与构建框架**——没有 `.repo/`、`build/`、`art/`、`frameworks/base/`（Java 层以 `frameworks_base_15/framework15` 平铺形式存在）、没有 `device/`/`vendor/`/`hardware/`（Android 根目录的 hardware 层），也没有 `out/`。
2. **体积不对等**：`frameworks_base_15` 与 `kernel_common` 各约 1.5 GB，而 `platform_frameworks_native` 只有 39 MB、`platform_system_core` 只有 12 MB——说明后者只抽了 Binder/init 相关部分，是**按主题裁剪**的。
3. **实际产出在 `doc/`**：6 篇文档、2786 行，全部是"源码取证型深度分析"（ANR、WMS、ServiceManager、Binder 传数据、SystemUI 启动）。
4. **git 历史完全由文档提交构成**：`kernel` → `native` → `hardware` → `servicemanager` → `binder struct` ×4 → `binder struct` → `ams-anr` → `wms`。

一句话定位：**这一个仓库用来"用真源码逐行佐证 Android IPC / 系统服务 / 窗口 / 崩溃诊断"的学习与研究材料库，而不是用来出包的代码仓。**

---

## 二、仓库构成

### 2.1 顶层目录

| 目录 | 文件数 | 体积 | 实际版本 | 角色 |
|---|---:|---:|---|---|
| `frameworks_base_15/framework15` | 53,256 | 1,566 MB | Android 15（`Build.VERSION_CODES.VANILLA_ICE_CREAM = 35`） | Java 框架层全量：`core`、`services`（AMS/WMS/PMS）、`packages`（SystemUI、Settings 等） |
| `kernel_common/kernels` | 87,702 | 1,471 MB | Linux 6.15.0 | 整棵 Android 通用内核（GKI），重点是 `drivers/android/`（Binder） |
| `android_hardware/android_hardware_interfaces` | 14,168 | 75 MB | AOSP 主分支 HAL 接口集 | 8111 个 `.aidl` + 770 个 `.hal`，`current.txt` 存在 |
| `platform_frameworks_native` | 3,914 | 39 MB | Android 15 的一部分 | 裁剪版：`libs/binder`(91 文件)、`libs/input`、`cmds/`(servicemanager、service、dumpsys、lshal…) |
| `platform_system_core/systemcore` | 1,868 | 12 MB | Android 15 的一部分 | 裁剪版：`init`、`libutils`、`libbase`、`libprocessgroup`、`debuggerd`、`logcatd` 等 |
| `doc/` | 6 | — | — | 研究产出（见第三节） |
| `README.md` | 1 | 11 B | — | 内容仅 `"# aosp"`，无有效说明 |

典型扩展名分布印证了"按主题裁剪"的判断：`platform_frameworks_native` 里 `.h`/`.cpp` 共 2274 个，但 `.aidl` 只有 141 个（完整 AOSP 是数千级）；`android_hardware` 则相反，`.aidl` 占 57%。

### 2.2 版本矩阵（版本并不统一，需要留意）

| 层 | 版本证据 | 结论 |
|---|---|---|
| Java 框架 `frameworks_base_15` | `core/java/android/os/Build.java:1238` `VANILLA_ICE_CREAM = 35` | **Android 15** |
| Native `platform_frameworks_native` | `libs/binder/BackendUnifiedServiceManager.cpp` 存在；`IServiceManagerFFI.cpp` 存在 | Android 15 / main（Unified backend 已落地） |
| HAL 接口 `android_hardware` | `current.txt` + `staging/` + `update-makefiles.sh` | 主分支快照（**可能晚于** Android 15） |
| 内核 `kernel_common/kernels` | `Makefile: VERSION=6 PATCHLEVEL=15 SUBLEVEL=0` | **Linux 6.15**，比 Android 15 官方 GKI（6.6/6.1）更新 |

> **重要提醒**：`doc/Binder数据传输示例流程分析.md` 的标题写的是"android14-6.1"，但当前内核实际是 **6.15.0**。该文引用的行号基于 6.1，与当前 `kernel_common/kernels/drivers/android/binder.c`（7241 行）**并非同一文件**。文档里"基于当前工作区全链路整理"这句表述与事实不符——详见第四节问题清单。

### 2.3 git 状态

- 分支 `main`，14 次提交，提交信息全部是研究主题名（`kernel`、`native`、`hardware`、`servicemanager`、`binder struct`、`ams-anr`、`wms`）。
- 工作区有两处未提交改动：
  - `aidl/android/hardware/display/IDeviceProductInfoConstants.aidl`——**纯行尾符变更**（LF→CRLF），`git diff --ignore-cr-at-eol` 显示无实质差异；
  - `cmds/servicemanager/ServiceManager.cpp`——CRLF 变更 + **66 行新增中文注释**（Perfetto 宏三变体、isolated UID 判定、VINTF manifest 查询基础设施等）。
- 风险：Windows 环境下编辑器会持续把 AOSP 源文件的 LF 改成 CRLF。若将来做 `git diff` 审查，**必须先加 `--ignore-cr-at-eol`**，否则 2000+ 行的假差异会淹没真正的改动。

---

## 三、`doc/` 产出盘点

| 文档 | 行数 | 主题 | 取证基础 | 状态 |
|---|---:|---|---|---|
| `research_report_ams_anr.md` | 1026 | Android 15 ANR 全链路：`AnrTimer` → `AnrHelper` → `ProcessErrorStateRecord` → 抓栈 → DropBox/StatsLog | `frameworks_base_15` 逐行 | 最完整的一份 |
| `Binder数据传输示例流程分析.md` | 812 | 固定示例贯穿 Binder 写/读/回程，内核每一处参数 | 声称基于 `kernel_common/android14-6.1` | **版本与工作区不符** |
| `research_report_wms_window_control.md` | 398 | WMS 控制力四机制：容器树 Z 序 / 类型 36 级映射 / `computeFrames` / `SurfaceControl.Transaction` | `frameworks_base_15` 逐行 | 完整，含 36 级映射表 |
| `systemui_SystemUIApplication.md` | 368 | SystemUI `onCreate` 三行代码的 Dagger 依赖图全链路 | `frameworks_base_15/packages/SystemUI` | 偏"即时答疑留档"，格式较自由 |
| `research_report_native_servicemanager.md` | 125 | native servicemanager 守护进程 + libbinder 客户端 | `platform_frameworks_native` | 内容密度高但明显被截断 |
| `research_plan_native_servicemanager.md` | 57 | 同一主题的研究计划（4 个并行子代理分工） | — | 计划与报告并存 |

**文档风格识别**：这批文档遵循一套稳定范式——"执行摘要 → 版本与代码坐标 → 逐层源码片段（带 `路径:行号`）→ 排障校验点 → 演进对照表 → 源码位置索引"。文档中大量使用形如 ```` ```4450:4460:path/file.c ```` 的**行号锚定代码块**，这是给可跳转渲染器（IDE 插件/文档工具）用的，而非纯 Markdown。

**现存缺口**：

1. `research_report_native_servicemanager.md` 只到第四节就结束，计划里的 S3（架构/权限/调试/演进）与 S4（中文资料交叉验证）**未落盘**。
2. `doc/` 里没有总目录/索引，6 篇文件之间除了 Binder 一篇提到"姊妹篇"外无互相引用。
3. ANR、WMS、SystemUI 三篇指向的是 Android 15 Java 层；Binder 一篇指向内核。**中间隔着 libbinder（`platform_frameworks_native/libs/binder`）与 servicemanager**，而这层恰好是覆盖最薄的一篇。

---

## 四、发现的问题与风险

| # | 问题 | 位置 | 影响 | 建议 |
|---|---|---|---|---|
| P1 | 文档标题/正文写"android14-6.1"，实际内核是 6.15.0 | `doc/Binder数据传输示例流程分析.md:1,3` | 读者按文中行号在本地检索必然对不上，形成错误信任 | 二选一：① 换成真正的 6.1 内核树；② 保留 6.15 内核，重跑行号并改标题 |
| P2 | "基于当前工作区整理"与事实冲突 | 同上 | 同上 | 同上 |
| P3 | native ServiceManager 报告被截断 | `doc/research_report_native_servicemanager.md` | 计划中 4/4 子任务的 2 个未完成 | 补 S3、S4 章节 |
| P4 | 行尾符污染 | 2 个被修改的源文件 | `git diff` 中出现 2400+ 行伪差异 | 设置 `.gitattributes`（`*.aidl text eol=lf`、`*.cpp text eol=lf`），或配置编辑器保留 LF |
| P5 | `README.md` 无内容 | 根目录 | 新人无法理解仓库用途 | 重写 README：说明这是研究库、版本矩阵、doc 索引、取证方法 |
| P6 | `doc/` 无索引 | — | 知识无法被检索串联 | 增加 `doc/README.md` 或 `INDEX.md` |
| P7 | 版本坐标混杂（15 / main / 6.15） | 全局 | 跨文档结论可能互相矛盾（如 Binder 驱动比 Java 层新两个大版本） | 在每篇文档头部固定"版本与代码坐标"小节（现有 3 篇已有，其余补齐） |

---

## 五、当前文档覆盖的知识图谱

```
内核层        kernel_common/kernels/drivers/android/
                 binder.c (7241) · binder_alloc.c (1401) · binderfs.c (837) · dbitmap.h
                 ├─ 已覆盖：binder.c + binder_alloc.c 的数据传输路径  ← [Binder数据传输示例流程分析]
                 └─ 未覆盖：binderfs、freeze 完整语义、Binder 内存分配器 LRU/shrinker 细节

Native 层     platform_frameworks_native/
                 cmds/servicemanager/  ← [research_report_native_servicemanager 前 4 节]
                 libs/binder/ (91 文件) ← 仅 IServiceManager/BackendUnified 被提及
                 ├─ 未覆盖：IPCThreadState、Parcel 序列化细节、RpcSession/FFI、LazyServiceRegistrar
                 libs/input/InputTransport.cpp  ← 与 ANR 报告衔接（共享内存通道，未写）

Java 框架层   frameworks_base_15/framework15/
                 services/core/.../am/       ← [research_report_ams_anr]
                 services/core/.../wm/       ← [research_report_wms_window_control]
                 packages/SystemUI/          ← [systemui_SystemUIApplication]
                 ├─ 未覆盖：PMS、SystemServer 启动时序（文中提及但无专篇）
                 └─ 未覆盖：InputDispatcher/InputManager 在 Java↔native 之间如何贯通

HAL 层        android_hardware/android_hardware_interfaces/  ← 完全未覆盖（8111 个 aidl）
```

**衔接点已存在但未成文**：ANR 报告中 `InputMonitor.populateInputWindowHandle` 写入的 `dispatchingTimeoutMillis` 正是投递给 native `InputDispatcher` 的超时；WMS 报告已指出这条链条。这条"InputDispatcher → ANR → StackTracesDumpHelper"跨层链路是当前最有价值但尚未写成一篇文章的主题。

---

## 六、建议的推进路线

按"投入产出比"排序：

1. **修 P1/P2（低投入，防误导）**——Binder 文档是仓库里唯一跨内核的文档，行号错位会直接毁掉可信度。最省事的做法：把版本声明改成 6.15.0，再用脚本批量校验文中引用的每个行号锚点是否仍指向对应语句。
2. **建 `doc/INDEX.md`（低投入）**——按"内核 / Native / Java 框架 / HAL"四层组织，标注每篇的版本坐标与完成度。
3. **补完 native ServiceManager（中投入）**——现有 125 行报告的 S3/S4 缺口是计划里已经定义好的内容，直接续写即可，成本最低。
4. **写 `InputDispatcher 与 ANR 的跨层链路`（高投入高回报）**——把已有 ANR 与 WMS 两篇的成果串起来，是当前知识库最大的价值缺口。
5. **写 `Binder Parcel 序列化与 IPCThreadState`（中投入）**——补上内核 Binder 与 Java 框架之间缺失的 native 中间层。

**不建议做的**：尝试补全 `frameworks_base_15` 中缺失的模块去做 AOSP 编译——这项工作与仓库"研究取证"的定位冲突，且缺失 `build/`、`.repo`、`device/`，补齐成本远超收益。

---

## 附：核查命令清单

```bash
# 版本取证
grep -n "VANILLA_ICE_CREAM" frameworks_base_15/framework15/core/java/android/os/Build.java
head -6 kernel_common/kernels/Makefile

# 忽略行尾符看真实改动
git diff --ignore-cr-at-eol --stat

# 各树规模
# 见第二节表格（Python os.walk 统计，排除 .git/.idea/.settings）
```
