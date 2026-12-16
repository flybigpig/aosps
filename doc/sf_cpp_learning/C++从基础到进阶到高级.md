# C++ 从基础到进阶到高级 — 体系化学习主文档

> 定位：独立于《SurfaceFlinger源码学C++.md》的另一条线。那篇是「用 SF 真实源码佐证特定特性」，本篇是「从零建立完整 C++ 知识体系」。两者互补，不覆盖。
> 环境：MinGW g++ 15.2.0，`-std=c++17 -Wall -Wextra -pthread`，零告警验证通过。
> 配套示例：`levels/01_foundation.cpp`、`levels/02_intermediate.cpp`、`levels/03_advanced.cpp`。

---

## 一、结论前置

**C++ 的能力分三级，分水岭不在语法数量，而在「谁掌握对象的生死与类型」：**

| 层级 | 核心问题 | 掌握标志 | 分水岭 |
|---|---|---|---|
| **基础** | 数据如何表示、语句如何组织 | 能读懂类型声明，理解栈对象生命周期 | 能否解释「构造/析构顺序」 |
| **进阶** | 对象如何封装资源、类型如何复用 | 能写正确的 Rule of Five，理解虚分发与模板 | 能否解释「拷贝 vs 移动」 |
| **高级** | 编译期能做什么、并发下如何保证正确 | 能写可变参数模板、CRTP、无锁计数 | 能否解释「编译期决策 vs 运行期开销」 |

一句话贯穿：**基础层学会「用」类型，进阶层学会「管」资源，高级层学会「让编译器替你管」。**

---

## 二、总览

### 2.1 学习路径图

```mermaid
flowchart LR
    A[基础层<br/>类型/作用域/生命周期] --> B[进阶层<br/>OOP/泛型/资源管理]
    B --> C[高级层<br/>模板元/并发/类型擦除]
    A --> A1[const vs constexpr<br/>引用 vs 指针<br/>析构 LIFO]
    B --> B1[Rule of Five<br/>虚析构<br/>模板+STL]
    C --> C1[fold/完美转发<br/>CRTP<br/>atomic 无锁]
    C --> D[能力变现<br/>读 AOSP 现代 C++<br/>写零开销抽象]
```

### 2.2 三级能力矩阵

| 维度 | 基础层 | 进阶层 | 高级层 |
|---|---|---|---|
| 类型 | 内建类型、`auto`、`const` | 类、继承、多态 | 模板元、`decltype`、类型擦除 |
| 资源 | 栈对象、作用域 | 构造析构、RAII、智能指针 | allocator、`unique_ptr` 定制删除器 |
| 抽象 | 函数、结构体 | 虚函数、函数模板 | CRTP、可变参数、concept |
| 并发 | — | — | `atomic`、内存序、线程 |
| 编译期 | `constexpr` 初识 | `static_assert` | fold、`if constexpr`、编译期递归 |

### 2.3 与 SF 篇的关系

- 本篇建立**通用底座**；SF 篇回答「这些特性在真实系统代码里长什么样」。
- 学习顺序建议：先过本篇三级，再回 SF 篇看 `sp<>` / `Autolock` / 回调接口的落地形态。
- 术语对齐：本篇的「引用计数」对应 SF 篇 Ch3，`Rule of Five` 对应 SF 篇的 RAII 讨论。

---

## 三、分层拆解

### 3.1 基础层 — `levels/01_foundation.cpp`

#### 3.1.1 类型系统三件套：`const` / `constexpr` / `auto`

| 关键字 | 求值时机 | 可作数组维度 | 语义 |
|---|---|---|---|
| `const` | 运行期 | ❌ | 初始化后不可改，仅此而已 |
| `constexpr` | 编译期 | ✅ | 编译器必须在编译期算出结果 |
| `auto` | 编译期推导 | — | 从初始化表达式推导类型，不指定则不推导 |

源码实证（`01_foundation.cpp:23-27`）：

```cpp
constexpr int square(int x) { return x * x; }
constexpr int n = square(4);              // 编译期 = 16
std::array<int, square(3)> arr{};         // 9：constexpr 才能作模板参数
```

若把 `square(3)` 换成普通函数，编译直接失败——因为模板参数必须是编译期常量。这就是 `constexpr` 不可替代的场景。

#### 3.1.2 作用域与析构顺序（LIFO）

源码（`01_foundation.cpp:31-38`）用 `Tracer` 打印构造/析构：

```cpp
{
    Tracer t1("outer");
    { Tracer t2("inner-1"); Tracer t3("inner-2"); }
    // t3 → t2 析构
} // t1 析构
```

实测输出：

```
[ctor] outer → [ctor] inner-1 → [ctor] inner-2
[dtor] inner-2 → [dtor] inner-1 → [dtor] outer
```

**结论：栈对象析构严格遵循后进先出（LIFO）**，与构造顺序相反。这是 RAII 成立的前提——内层对象先销毁，外层对象析构时内层已不存在，不会悬垂。

#### 3.1.3 引用 vs 指针

| 特性 | 引用 `int&` | 指针 `int*` |
|---|---|---|
| 初始化 | 必须绑定 | 可为空、可后置 |
| 重绑定 | 不可 | 可改指 |
| 空值 | 无 | `nullptr` |
| 语义 | 别名 | 地址 |

源码实证（`01_foundation.cpp:42-51`）：`ref = 20` 与 `*ptr = 30` 修改的是同一个 `x`。分步观测输出：

```
初始 x=10
ref=20 后 x=20      ← 引用赋值生效
*ptr=30 后 x=30     ← 指针解引用赋值覆盖了前值
x=30 ref=30 *ptr=30
```

**易误判点**：只看最后一行 `x=30`，容易误以为 `ref = 20;` 没生效。实际它生效了，只是紧接着被 `*ptr = 30;` 覆盖——两者操作同一个 `x`。引用是「另一个名字」，不占独立存储，所以 `&x == &ref == ptr`（实测三者地址完全相同）。

#### 3.1.4 范围 for 的值/引用陷阱

```cpp
for (int e : v) e *= 2;    // ❌ 拷贝副本，改不到原容器
for (int& e : v) e *= 2;   // ✅ 引用，修改原元素
```

实测：`sum(before)=15 → sum(after double)=30`。值遍历时 `e` 是副本，写操作全部丢失。**默认用 `const auto&`，需要修改才用 `auto&`。**

---

### 3.2 进阶层 — `levels/02_intermediate.cpp`

#### 3.2.1 Rule of Five：资源管理的分水岭

一个类手动管理堆资源时，编译器生成的默认拷贝会「浅拷贝指针 → 双重释放」。必须显式定义五个特殊成员函数：

| 函数 | 作用 | 本例行为 |
|---|---|---|
| `~Buffer()` | 释放 | `delete[] data_` |
| `Buffer(const Buffer&)` | 拷贝构造 | 分配新内存 + 逐元素拷贝 |
| `Buffer& operator=(const Buffer&)` | 拷贝赋值 | copy-and-swap 思路，先分配后释放 |
| `Buffer(Buffer&&) noexcept` | 移动构造 | 窃取指针，源置 `nullptr` |
| `Buffer& operator=(Buffer&&) noexcept` | 移动赋值 | 先释放自身，再窃取 |

源码（`02_intermediate.cpp:13-58`）关键两行：

```cpp
Buffer(Buffer&& other) noexcept
    : data_(other.data_), size_(other.size_) {
    other.data_ = nullptr;   // 关键：置空源，防止双重释放
}
```

实测输出：

```
[Buffer ctor] size=4
[Buffer COPY] size=4      ← Buffer b2 = b1
[Buffer MOVE] size=4      ← Buffer b3 = std::move(b1)
b1.size=0 b2.size=4 b3.size=4
```

**`b1.size=0` 是移动后源的合法状态**——被移动对象处于「有效但未指定」状态，唯一保证是可析构、可重新赋值。

#### 3.2.2 `noexcept` 移动为何是刚需

实测第二段（`02_intermediate.cpp:63-67`）：

```
[Buffer ctor] size=2
[Buffer ctor] size=3
[Buffer MOVE] size=2      ← vector 扩容时移动，而非拷贝
```

`std::vector` 扩容时，若元素移动构造是 `noexcept`，用移动；否则为保持强异常保证，**回退到拷贝**。本例标记了 `noexcept`，所以走 MOVE。这与 SF 篇 Ch4 的结论一致——`noexcept` 是性能判据，不是风格标注。

#### 3.2.3 多态与虚析构

源码（`02_intermediate.cpp:70-82`）：

```cpp
struct Shape {
    virtual ~Shape() { ... }          // 虚析构
    virtual double area() const = 0;  // 纯虚接口
};
struct Circle : Shape {
    ~Circle() override { ... }
};
```

实测：

```
area=12.566
[~Circle] → [~Shape]      ← 经基类指针 unique_ptr<Shape> 删除，完整析构链
```

若 `~Shape()` 非虚，`delete basePtr` 是未定义行为——派生部分析构被跳过。SF 篇 Ch2 的三种析构策略正是此机制的工程化应用。

#### 3.2.4 函数模板与 STL 算法

```cpp
template <typename T>
T max_of(T a, T b) { return a > b ? a : b; }
```

模板是「编译期代码生成」：`max_of<int>` 与 `max_of<double>` 生成两份不同机器码。配合 `std::sort(v.begin(), v.end())` 体现 STL 的核心设计——**算法与容器通过迭代器解耦**。

---

### 3.3 高级层 — `levels/03_advanced.cpp`

#### 3.3.1 可变参数模板 + 折叠表达式

源码（`03_advanced.cpp:9-12`）：

```cpp
template <typename... Args>
auto sum_all(Args... args) {
    return (args + ... + 0);   // 一元左折叠
}
```

`(args + ... + 0)` 展开为 `((0 + a) + b) + c`。初值 `0` 让空参数包也能合法求值。实测：

```
sum()=0 sum(1,2,3)=6 sum(1..5)=15
```

#### 3.3.2 完美转发

```cpp
template <typename T>
void forward_to(T&& v) { Sink::take(std::forward<T>(v)); }
```

`T&&` 是**转发引用**（非右值引用），能同时绑定左值和右值；`std::forward<T>` 保留原始值类别。实测：

```
forward_to(lv)        → [take] lvalue
forward_to(2)         → [take] rvalue
forward_to(std::move(lv)) → [take] rvalue
```

若去掉 `std::forward`，`v` 作为具名变量恒为左值，三种调用都会走 `lvalue` 重载——这是转发最典型的 bug。

#### 3.3.3 CRTP：静态多态

```cpp
template <typename Derived>
struct Base {
    void interface() { static_cast<Derived*>(this)->impl(); }
};
struct Impl : Base<Impl> { void impl() { ... } };
```

CRTP（Curiously Recurring Template Pattern）把虚函数的运行期 vtable 查找换成编译期静态决议：零 vptr 开销、可内联，代价是类型在编译期固定、不能异质容器存储。实测 `[Base::interface] → [Impl::impl]`。

| 对比 | 虚函数多态 | CRTP 静态多态 |
|---|---|---|
| 决议时机 | 运行期（vtable） | 编译期 |
| 开销 | vptr + 间接跳转 | 零，可内联 |
| 异质容器 | ✅ | ❌ |
| 适用 | 接口契约、插件 | 性能敏感的策略类 |

#### 3.3.4 `constexpr` 与 `static_assert`

```cpp
constexpr long long fib(int n) {
    return n <= 1 ? n : fib(n - 1) + fib(n - 2);
}
static_assert(fib(10) == 55, "compile-time check");
```

`static_assert` 在编译期验证，`fib(10)` 不产生任何运行时指令。这是把运行期断言前移到编译期的标准手法。

#### 3.3.5 类型擦除

`Drawable` 用 `unique_ptr<Concept>` 持有任意可 `draw()` 的类型，调用方无需知道具体类型——标准库 `std::function` 的同款手法。实测 `[Circle::draw] → [Square::draw]`，两者被装进同一个 `vector<Drawable>`。

#### 3.3.6 并发：`atomic` 无锁计数

```cpp
std::atomic<int> counter{0};
// 4 线程 × 10000 次 fetch_add
counter.fetch_add(1, std::memory_order_relaxed);
```

实测 `counter=40000 (expect 40000)`。`relaxed` 序只保证原子性、不保证顺序，对纯计数足够且最快。若换成普通 `int++`，4 线程竞争必然丢更新，结果小于 40000。

---

## 四、速查表

### 4.1 全特性映射总表

| 特性 | 层级 | 解决什么问题 | 配套源码 |
|---|---|---|---|
| `constexpr` | 基础 | 编译期常量/模板参数 | `01:23-27` |
| 引用 vs 指针 | 基础 | 别名 vs 地址 | `01:42-51` |
| 析构 LIFO | 基础 | RAII 正确性前提 | `01:31-38` |
| 范围 for `&` | 基础 | 避免拷贝副本 | `01:50-54` |
| Rule of Five | 进阶 | 防止浅拷贝/双重释放 | `02:13-58` |
| `noexcept` 移动 | 进阶 | 容器扩容走移动而非拷贝 | `02:47-51` |
| 虚析构 | 进阶 | 多态删除完整析构链 | `02:70-82` |
| 函数模板 | 进阶 | 类型无关的复用 | `02:85-86` |
| 可变参数 + fold | 高级 | 任意数量参数 | `03:9-12` |
| 完美转发 | 高级 | 保持值类别 | `03:18-22` |
| CRTP | 高级 | 零开销静态多态 | `03:25-35` |
| 类型擦除 | 高级 | 异质类型统一接口 | `03:43-60` |
| `atomic` | 高级 | 无锁线程安全计数 | `03:76-88` |

### 4.2 现代 C++ 版本时间线（关键特性）

| 版本 | 关键特性 | 本篇涉及 |
|---|---|---|
| C++11 | 移动语义、`auto`、`nullptr`、`constexpr` 初版、`std::thread` | ✅ 大量 |
| C++14 | 泛型 lambda、`constexpr` 增强 | — |
| C++17 | 折叠表达式、`if constexpr`、保证拷贝消除 | ✅ fold |
| C++20 | concept、协程、范围库、`constexpr` 容器 | 后续篇 |

---

## 五、调试验证

### 5.1 编译命令

```bash
cd doc/sf_cpp_learning/levels
g++ -std=c++17 -Wall -Wextra -pthread -o 01_foundation.exe 01_foundation.cpp
g++ -std=c++17 -Wall -Wextra -pthread -o 02_intermediate.exe 02_intermediate.cpp
g++ -std=c++17 -Wall -Wextra -pthread -o 03_advanced.exe 03_advanced.cpp
```

三者均零告警编译通过。

### 5.2 真实运行输出（可追溯点标注）

**基础层** — 观测析构 LIFO：

```
=== 2. 作用域与析构顺序（后进先出） ===
  [ctor] outer
  [ctor] inner-1
  [ctor] inner-2
  [dtor] inner-2     ← 内层先销毁
  [dtor] inner-1
  --- 内层作用域结束 ---
  [dtor] outer       ← 外层最后
```

**进阶层** — 观测 COPY/MOVE 与虚析构链：

```
[Buffer COPY] size=4       ← b2 = b1
[Buffer MOVE] size=4       ← b3 = std::move(b1)
b1.size=0 b2.size=4 b3.size=4
area=12.566
[~Circle]                  ← 派生先析构
[~Shape]                   ← 基类后析构
```

**高级层** — 观测完美转发的类别保持与原子计数：

```
  [take] lvalue
  [take] rvalue
  [take] rvalue
counter=40000 (expect 40000)   ← 4 线程无锁累加精确
```

---

## 六、踩坑清单

### 基础层

1. **`const` 不等于编译期常量**：`const int n = f();` 若 `f()` 非 `constexpr`，`n` 不能作数组维度。
2. **范围 for 值遍历改不到元素**：必须 `for (auto& e : v)`；只读场景用 `const auto&` 避免拷贝。
3. **引用必须初始化**：`int& r;` 编译失败；引用不是「更安全的指针」，而是别名，无独立存储。

### 进阶层

4. ** Rule of Three/Five**：定义了析构就必须定义拷贝构造+拷贝赋值；涉及移动则补全五个。只写析构不写拷贝 = 双重释放定时炸弹。
5. **移动后源对象不可用（除析构和赋值）**：`b1.size=0` 是合法的，但读取其内容是未指定的。
6. **虚函数析构漏 `virtual`**：经基类指针删除派生对象，派生析构被跳过，资源泄漏。
7. **移动构造漏 `noexcept`**：`vector` 扩容回退到拷贝，性能损失可达数倍。

### 高级层

8. **转发引用 + `std::forward` 必须成对**：只用 `T&&` 不用 `std::forward`，值类别全部退化为左值。
9. **`memory_order_relaxed` 只保证原子性**：不建立线程间同步关系，计数可用，发布-消费场景必须换 `acquire/release`。
10. **CRTP 不能装进异质容器**：编译期类型固定，与虚多态是互补而非替代关系。

### 工程实践（MSVC 环境）

11. **C1010 预编译头错误**：独立 demo 在 VS 中若启用 `/Yu pch.h` 会报 `unexpected end of file`。解法：项目属性关闭预编译头（`/Y-`），或命令行 `cl /std:c++17 /EHsc file.cpp` 不带 `/Yu`。本机用 MinGW g++，无此问题。

---

## 七、后续深化路线

| 方向 | 主题 | 状态 |
|---|---|---|
| C++20 | concept、范围库、`constexpr` 容器 | 待写 |
| 对象模型 | vtable 布局、`this` 调整、空基类优化 | 待写 |
| 内存模型 | happen-before、release/acquire、伪共享 | 待写 |
| 工程化 | allocator、PMR、定制删除器 | 待写 |
| 与 AOSP 结合 | 本篇底座 → SF 篇的 `sp<>`/`Autolock` 落地 | 见 SF 篇 |

> 三级示例已全部验证。说「继续」可推进 C++20 或任一深化方向。
