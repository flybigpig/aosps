// 进阶层示例：Rule of Five / 多态与虚析构 / 函数模板 / STL 算法 / 智能指针
// 编译：g++ -std=c++17 -Wall -Wextra -o 02_intermediate.exe 02_intermediate.cpp
#include <cstdio>
#include <vector>
#include <algorithm>
#include <memory>
#include <utility>

// ---- Rule of Five：手动管理资源时必须定义五个特殊成员函数 ----
class Buffer {
    int* data_;
    size_t size_;
public:
    explicit Buffer(size_t n) : data_(new int[n]{}), size_(n) {
        std::printf("  [Buffer ctor] size=%zu\n", size_);
    }
    ~Buffer() {
        std::printf("  [Buffer dtor] size=%zu\n", size_);
        delete[] data_;
    }
    Buffer(const Buffer& other) : data_(new int[other.size_]), size_(other.size_) {
        std::printf("  [Buffer COPY] size=%zu\n", size_);
        std::copy(other.data_, other.data_ + size_, data_);
    }
    Buffer& operator=(const Buffer& other) {      // 拷贝赋值：copy-and-swap 思路
        std::printf("  [Buffer COPY=] size=%zu\n", other.size_);
        if (this != &other) {
            int* tmp = new int[other.size_];
            std::copy(other.data_, other.data_ + other.size_, tmp);
            delete[] data_;
            data_ = tmp;
            size_ = other.size_;
        }
        return *this;
    }
    Buffer(Buffer&& other) noexcept               // 移动构造：窃取资源，源置空
        : data_(other.data_), size_(other.size_) {
        std::printf("  [Buffer MOVE] size=%zu\n", size_);
        other.data_ = nullptr;
        other.size_ = 0;
    }
    Buffer& operator=(Buffer&& other) noexcept {
        std::printf("  [Buffer MOVE=] size=%zu\n", other.size_);
        if (this != &other) {
            delete[] data_;
            data_ = other.data_;
            size_ = other.size_;
            other.data_ = nullptr;
            other.size_ = 0;
        }
        return *this;
    }
    size_t size() const { return size_; }
};

// ---- 多态 + 虚析构 ----
struct Shape {
    virtual ~Shape() { std::puts("  [~Shape]"); }  // 虚析构：多态删除不漏派生部分
    virtual double area() const = 0;               // 纯虚：接口契约
};
struct Circle : Shape {
    explicit Circle(double r) : r_(r) {}
    ~Circle() override { std::puts("  [~Circle]"); }
    double area() const override { return 3.14159 * r_ * r_; }
private:
    double r_;
};

// ---- 函数模板 ----
template <typename T>
T max_of(T a, T b) { return a > b ? a : b; }

int main() {
    std::puts("=== 1. Rule of Five：拷贝 vs 移动 ===");
    Buffer b1(4);
    Buffer b2 = b1;             // COPY
    Buffer b3 = std::move(b1);  // MOVE（b1 被置空）
    std::printf("b1.size=%zu b2.size=%zu b3.size=%zu\n", b1.size(), b2.size(), b3.size());

    std::puts("=== 2. vector 扩容触发移动 ===");
    std::vector<Buffer> vb;
    vb.reserve(1);
    vb.emplace_back(2);
    vb.emplace_back(3);   // 扩容：MOVE 而非 COPY（因移动构造 noexcept）

    std::puts("=== 3. 多态 + 虚析构 ===");
    std::unique_ptr<Shape> s = std::make_unique<Circle>(2.0);
    std::printf("area=%.3f\n", s->area());
    s.reset();   // 经基类指针删除：先 ~Circle 后 ~Shape

    std::puts("=== 4. 模板 + STL 算法 ===");
    std::vector<int> v{5, 3, 9, 1};
    std::sort(v.begin(), v.end());
    std::printf("max=%d sorted=", max_of(3, 7));
    for (int e : v) std::printf("%d ", e);
    std::puts("");

    std::puts("=== done ===");
    return 0;
}
