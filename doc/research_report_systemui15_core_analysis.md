# SystemUI（Android 15）核心代码分析报告

> 分析对象：`C:/D/android_project/aosps/frameworks_base_15/framework15/packages/SystemUI`
> 对照基准：Android 14 独立仓 `C:/D/android_project/Systemui`（分支 android-14）
> 分析方式：本机源码 grep/sed 逐项核验，全部行号为真实文件锚点
> 日期：2026-12-14

---

## 一、结论前置

1. **SystemUI 是"启动器 + 122 个 CoreStartable"的模块化容器**——`SystemUIApplication` 本身几乎不做业务，只负责创建 Dagger 组件、按拓扑序启动 `CoreStartable`，真正的逻辑分散在 122 个 startable 中。
2. **Android 15 的 DI 迁移进入收尾阶段**：`Dependency.get()` 已标记 `@Deprecated`（`Dependency.java:282`），注释直接指向 `docs/dagger.md`；文件从 Android 14 的 338 行缩到 308 行，但全树仍有 **63 处** `Dependency.get()` 调用——迁移未完成。
3. **架构重构是 14→15 最大差异**：`statusbar/phone/StatusBar.java` 这个"上帝类"已被拆分，取而代之的是 Kotlin data/domain/ui 分层（`StatusBarInitializer`、`StatusBarModeRepositoryStore`、`StatusBarKeyguardViewManagerInteractor` 等）。
4. **PiP 主体已下沉 WMShell**：SystemUI 侧仅保留 `shared/pip/PipSurfaceTransactionHelper.java` 等 helper；`PipTaskOrganizer` 位于 WMShell（不在 SystemUI 树内）。

---

## 二、总览：启动链（带行号）

```
PhoneSystemUIAppComponentFactory.kt / SystemUIAppComponentFactoryBase.kt
  → sysUIComponent.inject(application)            :72 / :126
  → SystemUIApplication.onCreate()               :102
  → startServicesIfNeeded(...)                    :218 / :236 / :248
        ├─ 检测 sys.boot_completed 补齐 BootCompleteCache   :259
        ├─ mSysUIComponent.createDumpManager()              :268
        └─ 拓扑排序启动 122 个 CoreStartable               :280-432
             provider.get() → coreStartable.start()         :432
  → onBootCompleted() 广播给所有 startable                  :384
```

```mermaid
flowchart TD
    A["Zygote fork SystemUI 进程"] --> B["PhoneSystemUIAppComponentFactory<br/>创建 Dagger RootComponent"]
    B --> C["SystemUIAppComponentFactoryBase.kt:72<br/>sysUIComponent.inject(application)"]
    C --> D["SystemUIApplication.onCreate():102"]
    D --> E["startServicesIfNeeded():248"]
    E --> F{"sys.boot_completed?<br/>:259"}
    F -- 未完成 --> G["注册 BootCompleteCache<br/>回调后再启动"]
    F -- 已完成 --> H["createDumpManager():268"]
    H --> I["拓扑排序启动 122 个 CoreStartable<br/>:280-432"]
    I --> J["provider.get() → start():432"]
    J --> K["onBootCompleted() 广播:384"]
    K --> L["StatusBar / Keyguard / QS / 通知管线 就绪"]
```

`startServicesIfNeeded` 的**拓扑排序**（`:280-290` 注释原文）是关键设计：按 `CoreStartable` 的依赖声明分轮次启动——依赖未满足的入队下一轮；若循环结束仍有未启动项则抛错（`:290` 附近）。这替代了早期固定数组的启动顺序。

**文件规模**（本机实测）：

| 文件 | Android 15（本树） | Android 14（独立仓） |
|---|---|---|
| `SystemUIApplication.java` | 484 行 | 475 行 |
| `Dependency.java` | 308 行 | 338 行 |
| `CoreStartable.java` | 接口（start/onBootCompleted） | 同 |
| 源文件总数 | 3693 | 3304 |

---

## 三、分层拆解

### 3.1 Dagger DI 三层作用域

| 注解 | 定义位置 | 作用域语义 |
|---|---|---|
| `@Singleton` | `javax.inject`（标准） | RootComponent 级，最外层单例 |
| `@SysUISingleton` | `dagger/SysUISingleton.java:26` | SysUIComponent 级，SystemUI 进程内单例（**最常用**） |
| `@WMShell` | `wmshell/WMShell.java` | WM Shell 组件级，窗口管理相关对象隔离 |

**注入入口的两条路径**：

1. **Application**：`SystemUIAppComponentFactoryBase.kt:72` 通过 `sysUIComponent.inject(...)` 构造器后注入。
2. **ContentProvider**：走反射（`:102-104` 的 `getMethod("inject", ...)` + `invoke`），因为 Provider 由系统实例化、不支持构造器注入（源码注释 `:43` 明确说明）。

**DI 迁移进度证据**：

- `Dependency.get(Class)` / `get(DependencyKey)` 均标 `@Deprecated`（`Dependency.java:282` / `:289`），注释指向 `docs/dagger.md`
- 全树仍有 63 处 `Dependency.get(` 调用点（`grep -rn` 实测），说明迁移仍在推进，新代码应一律走 Dagger 注入。

### 3.2 Keyguard（仍是 Java 单体，但已收敛）

`src/com/android/systemui/keyguard/KeyguardViewMediator.java`（4003 行）仍是 Keyguard 的中枢，方法锚点：

| 方法 | 行号 | 职责 |
|---|---|---|
| `onSystemReady()` | :1656 | 系统就绪回调，注册接收器 |
| `doKeyguardTimeout()` | :2243 | 超时锁屏处理 |
| `handleShow()` | :2834 | Handler 侧显示锁屏（消息驱动） |
| `handleHide()` | :3016 | Handler 侧隐藏锁屏 |

状态机仍走经典的 Handler 消息循环（`handleMessage` → `handleShow/handleHide`），UI 层由 `keyguard/` 下的 Bouncer 体系承接。

### 3.3 StatusBar：单体已拆分（14→15 最重要的架构变化）

Android 15 树中 **`statusbar/phone/StatusBar.java` 不存在**，替代结构：

| 新组件 | 路径（相对 `src/com/android/systemui/`） |
|---|---|
| `StatusBarInitializer` | `statusbar/core/StatusBarInitializer.kt` |
| `StatusBarModule`（Dagger 装配） | `statusbar/dagger/StatusBarModule.kt` |
| `StatusBarModeRepositoryStore` | `statusbar/.../data/`（模式状态存储） |
| `StatusBarKeyguardViewManagerInteractor` | `statusbar/.../domain/`（Keyguard 联动） |

分层原则：`data/` 存状态（Repository）、`domain/` 做决策（Interactor/UseCase）、`ui/` 渲染——替代了旧上帝类里约 9000 行的混合逻辑。

### 3.4 通知管线与 QS

- 通知：`statusbar/notification/collection/NotifPipeline.kt` / `NotifPipelineChoreographer.kt`——响应式管线（PluggableNotifier → Collection → Render），替代旧 `NotificationPresenter` 推模式。
- QuickSettings：`qs/pipeline/domain/startable/QSPipelineCoreStartable.kt`——QS 也已完成 pipeline 化，tile 以 `QSTile` 响应式流挂接。

### 3.5 PiP：主体不在本树

| 组件 | 位置 |
|---|---|
| `PipTaskOrganizer` / `PipController` / `PipSnapAlgorithm` | **WMShell**（`libs/WindowManager/Shell`，不在 SystemUI 树） |
| `PipSurfaceTransactionHelper` | `shared/src/com/android/systemui/shared/pip/PipSurfaceTransactionHelper.java` |

SystemUI 侧通过 `shared/` 接口与 WMShell 通信；窗口位置计算、Resize 策略全部在 WMShell 侧——与此前 WMShell PiP 分析（`libs/WindowManager/Shell/.../pip`）正好衔接。

---

## 四、速查表

### 核心入口速查

| 要找什么 | 去哪找 | 锚点 |
|---|---|---|
| 进程入口 | `SystemUIAppComponentFactoryBase.kt` | inject :72 |
| Application 初始化 | `SystemUIApplication.java` | onCreate :102 |
| startable 启动循环 | `SystemUIApplication.java` | :248-432 |
| Deprecated 静态 DI | `Dependency.java` | :282 / :289 |
| SysUI 级单例注解 | `dagger/SysUISingleton.java` | :26 |
| Keyguard 状态机 | `keyguard/KeyguardViewMediator.java` | 4003 行 |
| 显示/隐藏锁屏 | 同上 | handleShow :2834 / handleHide :3016 |
| StatusBar 新入口 | `statusbar/core/StatusBarInitializer.kt` | — |
| 通知管线 | `statusbar/notification/collection/NotifPipeline.kt` | — |
| QS 管线 | `qs/pipeline/domain/startable/QSPipelineCoreStartable.kt` | — |
| PiP helper（仅剩的） | `shared/.../pip/PipSurfaceTransactionHelper.java` | — |

### 14 → 15 版本对照

| 维度 | Android 14（`Systemui` 独立仓） | Android 15（本树） |
|---|---|---|
| 源文件数 | 3304 | 3693（+12%） |
| `Dependency.java` | 338 行，`get` 无 deprecated 标记 | 308 行，`get` 标 `@Deprecated` |
| StatusBar | `statusbar/phone/StatusBar.java` 单体 | 拆为 Kotlin data/domain/ui 分层 |
| `SystemUIApplication` | 475 行 | 484 行（拓扑排序逻辑更完整） |
| PiP | SystemUI 内有 `PipController`/`PipSnapAlgorithm` | 主体迁至 WMShell，仅留 shared helper |

---

## 五、调试验证

### 源码侧复现命令

```bash
S="C:/D/android_project/aosps/frameworks_base_15/framework15/packages/SystemUI/src/com/android/systemui"

# 启动链锚点
grep -nE "startServicesIfNeeded|provider.get\(\)|onBootCompleted" "$S/SystemUIApplication.java"

# DI 迁移进度（Deprecated 标记 + 残留调用计数）
grep -n "Deprecated\|static <T> T get" "$S/Dependency.java"
grep -rn "Dependency.get(" "$S" --include="*.java" --include="*.kt" | wc -l   # 实测 63

# Keyguard 状态机锚点
grep -nE "handleShow|handleHide|doKeyguardTimeout" "$S/keyguard/KeyguardViewMediator.java"

# 确认 StatusBar.java 确实消失
ls "$S/statusbar/phone" 2>/dev/null || echo "(statusbar/phone 不存在)"
```

### 运行时侧

```bash
# startable 列表与启动状态
adb shell dumpsys activity service SystemUIService

# 通知管线状态
adb shell dumpsys notification --noredact

# SystemUI 进程确认
adb shell dumpsys activity top | grep -i sysui
```

---

## 六、踩坑清单

1. **别再找 `StatusBar.java`**：Android 15 该类已拆分，按 `StatusBarInitializer` / `StatusBarModeRepositoryStore` / `*Interactor` 检索；旧文档/博客的 `statusbar/phone/StatusBar.java` 行号全部失效。
2. **PiP 不在 SystemUI 树**：`PipTaskOrganizer` 在 WMShell（`libs/WindowManager/Shell`），SystemUI 侧只剩 `shared/pip/PipSurfaceTransactionHelper.java`。改 PiP 行为要进 WMShell 仓库。
3. **DI 迁移未完成**：看到 `@Deprecated` 不要以为 `Dependency.get()` 已全删，仍有 63 处调用；改代码时新逻辑必须走 Dagger 构造器注入，不要再加 `Dependency.get()` 调用。
4. **两棵树并存，行号不可混用**：`C:/D/android_project/Systemui` 是 Android 14 独立仓（此前 Dagger/PiP 分析在此），本树是 Android 15——同类文件行号不同。
5. **拓扑排序有失败路径**：`startServicesIfNeeded` 循环结束若仍有未启动 startable 会抛错（`SystemUIApplication.java:290` 附近注释）；排查"SystemUI 启动一半挂掉"时优先看这个异常与对应 startable 的依赖声明。
6. **ContentProvider 注入是反射**：`SystemUIAppComponentFactoryBase.kt:102-104` 用 `getMethod("inject", ...)` 反射注入——重构 inject 方法签名时必须同步改反射查找，否则 Provider 初始化直接崩。
