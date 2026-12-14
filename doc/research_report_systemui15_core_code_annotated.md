# SystemUI（Android 15）核心源码逐段注释解析

> 分析对象：`C:/D/android_project/aosps/frameworks_base_15/framework15/packages/SystemUI`
> 对照基准：Android 14 独立仓 `C:/D/android_project/Systemui`（分支 android-14）
> 分析方式：本机源码 grep/sed 逐项核验，全部行号为真实文件锚点
> 姊妹篇：`research_report_systemui15_core_analysis.md`（行号级架构总览）；本篇专做核心代码逐段注释
> 日期：2026-12-14

---

## 一、结论前置

1. **SystemUI 是"启动器 + CoreStartable 容器"**——`SystemUIApplication` 自身不承载业务，只做三件事：创建 Dagger 组件、按拓扑序启动 122 个 `CoreStartable`、广播 `onBootCompleted`。
2. **启动顺序不是硬编码数组，而是依赖图驱动**：`startServicesIfNeeded` 用多轮队列做"拓扑排序"——依赖未满足的入下一轮，全部轮次结束仍有未启动项则抛 `RuntimeException`（`SystemUIApplication.java:346`）。
3. **DI 处于迁移收尾期**：`Dependency.get()` 已 `@Deprecated`（`Dependency.java:282/:289`，注释指向 `docs/dagger.md`），但全树仍有 63 处调用；新逻辑必须走 Dagger 注入。
4. **双路径注入不对称**：Application 走构造器后成员注入（`:72`），ContentProvider 走反射 `getMethod("inject", ...)`（`:103`）——重构注入方法签名必须两处同步。

---

## 二、总览：核心流程（带行号）

```
SystemUIAppComponentFactoryBase.kt
  ├─ createSystemUIInitializerInternal()          :62
  │    ├─ initializer.init(false)                  :66
  │    └─ sysUIComponent.inject(this@Factory)       :72   ← Application 注入
  └─ instantiateProviderCompat()                   :95
       └─ getMethod("inject", ...).invoke(...)      :103  ← ContentProvider 反射注入
SystemUIApplication.onCreate()                     :102
  └─ startServicesIfNeeded(...)                    :218/:236/:248
       ├─ 补齐 BootCompleteCache（sys.boot_completed=1）:259
       ├─ mSysUIComponent.createDumpManager()      :268
       ├─ 拓扑排序多轮启动循环                     :301-337
       │    ├─ deps 满足 → startStartable()         :315
       │    └─ deps 未满足 → nextQueue.add(entry)   :321
       └─ provider.get() → startable.start()        :432/:443
```

```mermaid
flowchart TD
    A["Zygote fork SystemUI 进程"] --> B["SystemUIAppComponentFactoryBase<br/>createSystemUIInitializerInternal():62"]
    B --> C["initializer.init(false):66<br/>构建 Dagger RootComponent"]
    C --> D["sysUIComponent.inject(application):72<br/>Application 成员注入"]
    D --> E["SystemUIApplication.onCreate():102"]
    E --> F["startServicesIfNeeded():248"]
    F --> G{"sys.boot_completed=1?<br/>:259"}
    G -- 否 --> H["等 BOOT_COMPLETED<br/>补齐 BootCompleteCache"]
    G -- 是 --> I["createDumpManager():268"]
    I --> J["拓扑排序多轮启动<br/>:301-337 do-while"]
    J --> K{"deps 全部已启动?<br/>startedStartables.containsAll"}
    K -- 是 --> L["startStartable():315<br/>provider.get() → start()"]
    K -- 否 --> M["nextQueue.add(entry):321<br/>下一轮重试"]
    L --> N["onBootCompleted() 广播<br/>:384 之后"]
    J --> O{"仍有未启动项?"}
    O -- 是 --> P["抛 RuntimeException:346<br/>Failed to start all CoreStartables"]
    O -- 否 --> Q["122 个 startable 就绪"]
```

**核心设计取舍**（源码注释原文 `:283-292`）：*"This 'sort' is not very optimized. We assume that most CoreStartables don't have many dependencies - zero in fact. We assume two or three iterations of this loop will be enough."* ——故意用 O(轮数×N) 的简单实现换可读性，典型迭代 2-3 轮即完成。

---

## 三、分层拆解：核心代码逐段注释

### 3.1 Dagger 组件创建与双路径注入

**Application 路径**（`SystemUIAppComponentFactoryBase.kt:62-77`）：

```kotlin
private fun createSystemUIInitializerInternal(context: Context): SystemUIInitializer {
    return systemUIInitializer ?: run {                    // 单例守卫：已创建则直接复用
        val initializer = createSystemUIInitializer(context.applicationContext)
        try { initializer.init(false) }                     // 初始化 Dagger 图
        catch (e: ExecutionException) {                     // 失败包装成 RuntimeException
            throw RuntimeException("Failed to initialize SysUI", e)
        } catch (e: InterruptedException) {
            throw RuntimeException("Failed to initialize SysUI", e)
        }
        initializer.sysUIComponent.inject(
            this@SystemUIAppComponentFactoryBase)            // :72 Application 成员注入
        systemUIInitializer = initializer
        return initializer
    }
}
```

**ContentProvider 路径**（`:95-104`）：

```kotlin
@UsesReflection(KeepTarget(instanceOfClassConstant = SysUIComponent::class,
                            methodName = "inject"))          // 防 R8 裁掉 inject 方法
override fun instantiateProviderCompat(cl: ClassLoader, className: String): ContentProvider {
    val contentProvider = super.instantiateProviderCompat(cl, className)
    if (contentProvider is ContextInitializer) {
        contentProvider.setContextAvailableCallback { context ->
            val initializer = createSystemUIInitializerInternal(context)
            val rootComponent = initializer.sysUIComponent
            try {
                val injectMethod = rootComponent.javaClass
                    .getMethod("inject", contentProvider.javaClass)   // :103 反射查找
                injectMethod.invoke(rootComponent, contentProvider)
            } catch (e: NoSuchMethodException) { ... }                 // 无对应注入器，静默降级
            ...
```

关键点：Provider 由系统实例化、不走构造器注入，故用反射按具体类找 `inject(contentProvider.javaClass)` 方法。

### 3.2 CoreStartable 契约（`CoreStartable.java:51-71`，源码注释直译）

```java
public interface CoreStartable extends Dumpable {
    /** Main entry point for implementations. Called shortly after SysUI startup. */
    void start();                                   // :55 主入口

    @Override
    default void dump(@NonNull PrintWriter pw, @NonNull String[] args) {}

    /** 决定 dumpable 是否注册为 critical 优先级 */
    default boolean isDumpCritical() { return true; }

    /** 在 ACTION_LOCKED_BOOT_COMPLETED 之后调用；若 sys.boot_completed=1（如副用户 SysUI）
     *  则在启动流程中直接触发。源码保证：onBootCompleted 绝不会早于 start()。 */
    default void onBootCompleted() { }              // :71
}
```

源码注释给出依赖声明范式（这是拓扑排序的输入数据）：

```java
// 1) 把实现绑进 Map<Class<?>, Provider<CoreStartable>>
@Binds @IntoMap @ClassKey(FoobarStartable::class)
abstract fun bind(impl: FoobarStartable): CoreStartable

// 2) 声明它依赖哪些 startable 先启动
@Provides @IntoMap @Dependencies   // 注意是 com.android.systemui.startable.Dependencies
@ClassKey(FoobarStartable::class)
fun providesDeps(): Set<Class<out CoreStartable>> {
    return setOf(OtherStartable::class.java)
}
```

### 3.3 拓扑排序启动循环（`SystemUIApplication.java:301-324`）

```java
do {
    startedAny = false;
    queue = nextQueue;                       // 上一轮未满足的，本轮重试
    nextQueue = new ArrayDeque<>(startables.size());
    while (!queue.isEmpty()) {
        Map.Entry<Class<?>, Provider<CoreStartable>> entry = queue.removeFirst();
        Class<?> cls = entry.getKey();
        Set<Class<? extends CoreStartable>> deps =
                mSysUIComponent.getStartableDependencies().get(cls);   // 查依赖声明
        if (deps == null || startedStartables.containsAll(deps)) {
            // 无依赖 或 全部依赖已启动 → 本轮回合启动
            timeInitialization(clsName,
                () -> mServices[i] = startStartable(clsName, entry.getValue()),
                log, metricsPrefix);
            startedStartables.add(cls);      // 标记已启动，供后续轮次判定
            startedAny = true;
            serviceIndex++;
        } else {
            nextQueue.add(entry);             // 依赖未满足 → 入下一轮
        }
    }
    numIterations++;
} while (startedAny && !nextQueue.isEmpty());  // 本轮一个都没启动 → 停止，防死循环
```

失败路径（`:327-346`）：逐项打印缺失依赖名（`Failed to start X. Missing dependencies: [...]`），最后 `throw new RuntimeException("Failed to start all CoreStartables. Check logcat!")`。

### 3.4 实例化与启动（`:426-444`）

```java
private static CoreStartable startStartable(String clsName, Provider<CoreStartable> provider) {
    if (Trace.isEnabled()) {
        Trace.traceBegin(Trace.TRACE_TAG_APP, "Provider<" + clsName + ">.get()");
    }
    CoreStartable startable = provider.get();   // :432 Dagger 懒加载：此刻才真正创建对象
    Trace.endSection();
    return startStartable(startable);           // 落到下面的 start() 包装
}

private static CoreStartable startStartable(CoreStartable startable) {
    if (Trace.isEnabled()) {
        Trace.traceBegin(Trace.TRACE_TAG_APP, startable.getClass().getSimpleName() + ".start()");
    }
    startable.start();                          // :443 业务入口
    Trace.endSection();
    return startable;
}
```

`provider.get()` 是 Dagger `Provider<T>` 的懒加载点——对象在启动那一刻才创建，不是组件构建时全量构造；每步带 `Trace` 段，Perfetto 可按 startable 名精确计时。

### 3.5 DI 迁移标记（`Dependency.java:279-292`）

```java
/**
 * @deprecated see docs/dagger.md
 */
@Deprecated
public static <T> T get(Class<T> cls) {
    return sDependency.getDependency(cls);   // 旧静态单例表查询
}

/** @deprecated see docs/dagger.md */
@Deprecated
public static <T> T get(DependencyKey<T> cls) {
    return sDependency.getDependency(cls);
}
```

### 3.6 作用域注解（`dagger/SysUISingleton.java:21-26`）

```java
/** Scope annotation for singleton items within the SysUIComponent. */
@Documented
@Retention(RUNTIME)
@Scope
public @interface SysUISingleton {
}
```

三层作用域对照：

| 注解 | 作用域语义 | 使用频率 |
|---|---|---|
| `@Singleton`（`javax.inject`） | RootComponent 级，最外层单例 | 少 |
| `@SysUISingleton` | SysUIComponent 级，SystemUI 进程内单例 | **最常用** |
| `@WMShell` | WM Shell 组件级，窗口管理对象隔离 | 按需 |

---

## 四、速查表

### 核心锚点速查

| 要找什么 | 文件 | 锚点 |
|---|---|---|
| Application 注入 | `SystemUIAppComponentFactoryBase.kt` | `sysUIComponent.inject` :72 |
| Provider 反射注入 | 同上 | `getMethod("inject", ...)` :103 |
| 单例守卫 + init | 同上 | `systemUIInitializer ?: run` :62-66 |
| CoreStartable 接口 | `CoreStartable.java` | `start()` :55 / `onBootCompleted()` :71 |
| 依赖声明注解 | 同上（源码注释） | `@Dependencies` / `@ClassKey` |
| 拓扑排序循环 | `SystemUIApplication.java` | do-while :301-337 |
| 启动失败抛错 | 同上 | `RuntimeException` :346 |
| 懒加载创建 | 同上 | `provider.get()` :432 |
| 业务入口 | 同上 | `startable.start()` :443 |
| Deprecated 静态 DI | `Dependency.java` | `get(Class)` :282 / `get(DependencyKey)` :289 |
| SysUI 单例注解 | `dagger/SysUISingleton.java` | `@Scope` :26 |

### 关键解读

| 问题 | 答案 |
|---|---|
| 为什么不用固定数组启动？ | 122 个 startable 由 Dagger multi-binding 装配，依赖关系由 `@Dependencies` 声明，数组顺序无法表达依赖 |
| 为什么 Provider 用反射注入？ | Provider 生命周期由系统掌控（非 `new`），无法构造器注入；按具体类查找，签名变动必须同步 |
| `onBootCompleted` 何时触发？ | `ACTION_LOCKED_BOOT_COMPLETED` 后；若 `sys.boot_completed=1`（如副用户 SysUI）在启动流程中直接补齐；源码保证不早于 `start()` |
| 拓扑排序为什么快？ | 大部分 startable 零依赖，2-3 轮内全部启动；源码注释明确承认"not very optimized"是有意取舍 |
| 迁移 Dagger 的收益 | 编译期依赖检查、作用域隔离（`@SysUISingleton`/`@WMShell`）、依赖可声明化、启动时序显式化 |

---

## 五、调试验证

### 源码侧复现命令

```bash
S="C:/D/android_project/aosps/frameworks_base_15/framework15/packages/SystemUI/src/com/android/systemui"

# 启动链锚点
grep -nE "startServicesIfNeeded|provider.get\(\)|startable.start\(\)" "$S/SystemUIApplication.java"
#   :248 / :432 / :443

# 拓扑排序循环
sed -n '301,346p' "$S/SystemUIApplication.java"

# DI 迁移进度
grep -n "@Deprecated\|docs/dagger.md" "$S/Dependency.java"
grep -rn "Dependency.get(" "$S" --include="*.java" --include="*.kt" | wc -l   # 实测 63

# 双路径注入
grep -n "sysUIComponent.inject\|getMethod(\"inject\"" "$S/SystemUIAppComponentFactoryBase.kt"
#   :72 / :103

# CoreStartable 实现数量
grep -rl "implements CoreStartable\|: CoreStartable" "$S" | wc -l             # 实测 122
```

### 运行时侧

```bash
# startable 列表与启动状态（含各 startable dump）
adb shell dumpsys activity service SystemUIService

# 启动耗时归因（Perfetto 里搜 SystemUIBootTiming 与 Provider<*>.get()）
adb shell am trace-start systemui-boot
```

---

## 六、踩坑清单

1. **改 `inject` 方法签名必须两处同步**：Application 走 `:72` 成员注入、ContentProvider 走 `:103` 反射 `getMethod("inject", ...)`——只改 Dagger 侧会导致 Provider 初始化 NoSuchMethodException 静默降级、行为丢失。
2. **`Dependency.get()` 是 Deprecated 但不是不可用**：仍有 63 处调用；新代码一律走 Dagger 构造器注入，不要新增 `Dependency.get()` 调用点。
3. **拓扑排序失败 ≠ 编译错**：`RuntimeException("Failed to start all CoreStartables")` 只会在运行时抛，排查时先看 logcat 里 `Failed to start X. Missing dependencies: [...]` 的具体缺失项，通常是 `@Dependencies` 声明了循环依赖或拼错 ClassKey。
4. **`onBootCompleted` 不会早于 `start()`**：源码注释明文保证；在 `onBootCompleted` 里依赖 `start()` 初始化完的成员是安全的，反之不行。
5. **行号不可跨树混用**：`C:/D/android_project/Systemui` 是 Android 14（338 行 Dependency、`statusbar/phone/StatusBar.java` 存在），本树是 Android 15（308 行 Dependency、StatusBar 已拆分）——旧文档锚点直接失效。
6. **Trace 段按 startable 可见**：启动卡顿定位用 Perfetto 搜 `Provider<*.get()` / `*.start()` 段；单 startable 初始化 >1000ms 会有 `Initialization of X took Y ms` 警告（`SystemUIApplication.java:396` 附近）。
