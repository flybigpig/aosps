# target-developer · 车载 Android 系统开发知识库

> 目标岗位：Android 系统开发 / 车载系统（AAOS）/ 系统性能优化工程师
> 覆盖范围：安全、存储、System OS、虚拟化、Display（SF 与 Weston）、Input、Connectivity、TBOX、HWC/GPU、Camera Driver、Audio Driver、EVS、系统性能优化、内存、Power、Android Framework、AMS
> 源码基线：Android 14 (U) + GKI android14-6.1；关键机制标注 8~15 的版本差异

## 一、组织方式

每章一个独立文件夹，固定四件套，按顺序阅读：

| 文件 | 作用 | 读法 |
|------|------|------|
| `00-知识地图.md` | 本章全景、概念表、依赖关系、源码入口 | 先建框架，知道“有什么” |
| `01-逐节教程.md` | 按编号小节讲机制，含流程、代码节选、命令 | 逐节精读，动手验证 |
| `02-源码拆解.md` | 调用链、关键类、阅读顺序、代码定位 | 对照 AOSP 源码走读 |
| `03-面试题.md` | 分层题库（基础/进阶/场景/开放） | 自测 + 口述复述 |

## 二、章节索引

| 编号 | 目录 | 核心内容 | 与其他章的连接 |
|------|------|----------|----------------|
| 01 | `01-安全-TrustChain` | AVB、dm-verity、FBE、Keystore2/KeyMint、Gatekeeper、SELinux 精要 | 02 存储加密、03 init 启动校验、16 权限 |
| 02 | `02-存储-Storage` | 动态分区、vold、FUSE/MediaProvider、Scoped Storage、FBE | 01 密钥、13 I/O 性能 |
| 03 | `03-SystemOS` | init、属性、Zygote、system_server、Binder、APEX、logd、debuggerd | 全部章节的底座 |
| 04 | `04-虚拟化-Virtualization` | pKVM、AVF、crosvm、microdroid、virtio/vsock | 01 隔离、13 性能 |
| 05 | `05-Display-SF与Weston` | SurfaceFlinger、BLAST、Vsync、Weston/Wayland、DRM/KMS | 09 HWC/GPU、13 jank |
| 06 | `06-Input` | InputManager、InputReader/Dispatcher、BBQ、InputFlinger Rust FFI | 05 Display、16 Framework |
| 07 | `07-Connectivity` | ConnectivityService、netd/eBPF、Wi-Fi、BT、RIL、VPN | 08 TBOX、15 Power |
| 08 | `08-TBOX-车联网` | CarService/VHAL、SocketCAN、UDS、OTA、eCall/GNSS | 07 网络、12 EVS |
| 09 | `09-HWC与GPU` | Composer HAL、gralloc/DMA-BUF、GPU 驱动栈、HWUI | 05 Display、14 内存 |
| 10 | `10-Camera-Driver` | Camera HAL3、V4L2/media controller、Sensor、ISP/3A | 12 EVS、14 DMA-BUF |
| 11 | `11-Audio-Driver` | AudioFlinger/Policy、Audio HAL、ASoC/DAPM、车载多区 | 08 TBOX、15 Power |
| 12 | `12-EVS` | EVS HAL、evs_app、倒车低延迟链路 | 10 Camera、05 Display |
| 13 | `13-Performance-系统性能` | 开机、启动、调度、jank、I/O、Perfetto | 05/09/14/15 |
| 14 | `14-Memory-内存` | LMKD/PSI、zram、MGLRU、DMA-BUF、泄漏排查 | 09/10/13 |
| 15 | `15-Power` | Wakelock/autosleep、Doze、Thermal、Power HAL、DVFS | 07/13/16 |
| 16 | `16-Android-Framework` | ActivityThread/ATMS、Handler、Binder 代理、PMS、ART | 03 底座、13 启动优化 |
| 17 | `17-AMS` | AMS/ATMS 双锁、Activity 启动链、进程/OomAdj、ANR、Broadcast 调度 | 03 底座、06 Input(ANR)、16 Framework |

## 三、推荐使用路径

```
第一轮（2 周）：00-总览 → 03 SystemOS → 05 Display → 09 HWC/GPU
第二轮（3 周）：01 安全 → 02 存储 → 14 内存 → 15 Power → 13 性能
第三轮（2 周）：10 Camera → 11 Audio → 12 EVS → 07 Connectivity → 08 TBOX
第四轮（1 周）：04 虚拟化 + 16 Android FW，补齐交叉问题
第五轮（2 周）：06 Input → 16 Android FW（InputManager 与 Framework 输入链路对照）
第六轮（2 周）：17 AMS → 16 Android FW（启动链与 ANR 交叉对照）
第七轮（持续）：每章 03-面试题.md 口述复述，按“场景题”串章节
```

## 四、约定

- 所有源码路径均为 AOSP 仓库根相对路径；标注 `节选整理` 的代码为讲解用途，非逐字原文。
- 命令默认设备已 `adb root` 或为 userdebug/eng 版本；量产 user 版本需替换为可用替代手段。
- Mermaid 图需要支持 Mermaid 的 Markdown 预览器（VS Code / Obsidian 均可）。
- 术语首次出现给英文原词，附录有统一术语表。
- 版本差异一律以“特性 + 起始版本”表述，避免把新机制套到旧版本上。

## 五、面试准备建议

1. 每个领域准备“一条主线 + 三个卡点”：一条端到端链路，三个最容易出问题的环节。
2. 所有回答尽量落到“源码路径 + 关键函数 + 调试命令”三件套，这是系统岗与 App 岗的分水岭。
3. 场景题按“现象 → 分层定位 → 证据（trace/log/dumpsys）→ 根因 → 修复 → 回归”六步作答。
4. 性能与功耗题必须带量化：帧率、掉帧率、启动耗时、CPU 占用、唤醒次数、内存水位。
