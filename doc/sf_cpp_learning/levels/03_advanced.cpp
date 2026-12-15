// 高级层示例：可变参数模板 + fold / 完美转发 / CRTP / constexpr / 类型擦除 / atomic 并发
// 编译：g++ -std=c++17 -Wall -Wextra -pthread -o 03_advanced.exe 03_advanced.cpp
#include <cstdio>
#include <utility>
#include <memory>
#include <thread>
#include <atomic>
#include <vector>

// ---- 可变参数模板 + 折叠表达式 (C++17) ----
template <typename... Args>
auto sum_all(Args... args) {
    return (args + ... + 0);   // 一元左折叠，初值 0 支持空包
}

// ---- 完美转发：保持实参的左值/右值属性 ----
struct Sink {
    static void take(int&)  { std::puts("  [take] lvalue"); }
    static void take(int&&) { std::puts("  [take] rvalue"); }
};
template <typename T>
void forward_to(T&& v) { Sink::take(std::forward<T>(v)); }

// ---- CRTP：静态多态（编译期分发，无 vptr 开销） ----
template <typename Derived>
struct Base {
    void interface() {
        std::puts("  [Base::interface]");
        static_cast<Derived*>(this)->impl();   // 编译期决议
    }
};
struct Impl : Base<Impl> {
    void impl() { std::puts("  [Impl::impl]"); }
};

// ---- constexpr 编译期计算 ----
constexpr long long fib(int n) {
    return n <= 1 ? n : fib(n - 1) + fib(n - 2);
}
static_assert(fib(10) == 55, "compile-time check: fib(10)");

// ---- 类型擦除：runtime concept（unique_ptr + 内部虚接口） ----
struct Drawable {
    struct Concept {
        virtual ~Concept() = default;
        virtual void draw() const = 0;
    };
    template <typename T>
    struct Model : Concept {
        T obj;
        explicit Model(T o) : obj(std::move(o)) {}
        void draw() const override { obj.draw(); }
    };
    template <typename T>
    explicit Drawable(T obj) : ptr_(std::make_unique<Model<T>>(std::move(obj))) {}
    void draw() const { ptr_->draw(); }
private:
    std::unique_ptr<Concept> ptr_;
};
struct Circle { void draw() const { std::puts("  [Circle::draw]"); } };
struct Square { void draw() const { std::puts("  [Square::draw]"); } };

int main() {
    std::puts("=== 1. 可变参数模板 + fold ===");
    std::printf("sum()=%d sum(1,2,3)=%d sum(1..5)=%d\n",
                sum_all(), sum_all(1, 2, 3), sum_all(1, 2, 3, 4, 5));

    std::puts("=== 2. 完美转发 ===");
    int lv = 1;
    forward_to(lv);                    // lvalue
    forward_to(2);                     // rvalue
    forward_to(std::move(lv));         // rvalue

    std::puts("=== 3. CRTP 静态多态 ===");
    Impl i;
    i.interface();

    std::puts("=== 4. constexpr 编译期计算 ===");
    constexpr auto f10 = fib(10);
    std::printf("fib(10)=%lld\n", f10);

    std::puts("=== 5. 类型擦除 ===");
    std::vector<Drawable> ds;
    ds.emplace_back(Circle{});
    ds.emplace_back(Square{});
    for (auto& d : ds) d.draw();

    std::puts("=== 6. 并发：atomic 无锁计数 ===");
    std::atomic<int> counter{0};
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t) {
        ts.emplace_back([&counter] {
            for (int k = 0; k < 10000; ++k)
                counter.fetch_add(1, std::memory_order_relaxed);
        });
    }
    for (auto& th : ts) th.join();
    std::printf("counter=%d (expect 40000)\n", counter.load());

    std::puts("=== done ===");
    return 0;
}
