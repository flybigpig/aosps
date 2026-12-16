// 基础层示例：类型系统 / 作用域与生命周期 / const 与 constexpr / 引用与指针 / 范围 for
// 编译：g++ -std=c++17 -Wall -Wextra -o 01_foundation.exe 01_foundation.cpp
#include <cstdio>
#include <utility>   // std::move
#include <string>
#include <vector>
#include <array>

// 生命周期追踪器：构造/析构打印，用于观察栈对象的析构顺序
struct Tracer {
    std::string tag;
    explicit Tracer(std::string t) : tag(std::move(t)) {
        std::printf("  [ctor] %s\n", tag.c_str());
    }
    ~Tracer() { std::printf("  [dtor] %s\n", tag.c_str()); }
    Tracer(const Tracer&) = delete;             // 禁拷贝：确保观察同一对象
    Tracer& operator=(const Tracer&) = delete;
};

// constexpr：编译期可求值，结果可作模板参数/数组维度
constexpr int square(int x) { return x * x; }

int main() {
    std::puts("=== 1. 基础类型与类型推导 ===");
    int a = 7;                       // 值类型，栈上分配
    const int b = 3;                 // const：初始化后不可改
    auto c = a + b;                  // auto：编译期推导为 int
    constexpr int n = square(4);     // 编译期常量 = 16
    std::array<int, square(3)> arr{}; // constexpr 作模板参数（数组维度 = 9）
    std::printf("a=%d b=%d c=%d n=%d arr.size=%zu\n", a, b, c, n, arr.size());

    std::puts("=== 2. 作用域与析构顺序（后进先出） ===");
    {
        Tracer t1("outer");
        {
            Tracer t2("inner-1");
            Tracer t3("inner-2");
        } // t3 先析构，t2 后析构
        std::puts("  --- 内层作用域结束 ---");
    } // t1 最后析构

    std::puts("=== 3. 引用 vs 指针 ===");
    int x = 10;
    int& ref = x;       // 引用：别名，必须初始化，不可改绑
    int* ptr = &x;      // 指针：地址，可为空、可改指
    std::printf("初始 x=%d\n", x);
    ref = 20;           // 通过引用改原值
    std::printf("ref=20 后 x=%d\n", x);   // 观测点：证明引用赋值生效
    *ptr = 30;          // 通过指针改原值，覆盖前值
    std::printf("*ptr=30 后 x=%d\n", x);  // 观测点：证明覆盖发生
    std::printf("x=%d ref=%d *ptr=%d\n", x, ref, *ptr);

    std::puts("=== 4. 范围 for 与值/引用遍历 ===");
    std::vector<int> v{1, 2, 3, 4, 5};
    int sum1 = 0;
    for (int e : v) sum1 += e;    // 值遍历：拷贝元素，只读
    for (int& e : v) e *= 2;      // 引用遍历：修改原元素
    int sum2 = 0;
    for (int e : v) sum2 += e;
    std::printf("sum(before)=%d sum(after double)=%d\n", sum1, sum2);

    std::puts("=== done ===");
    return 0;
}
