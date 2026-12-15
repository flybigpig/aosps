// ch04_noexcept_move_demo.cpp — noexcept 移动构造为何影响容器扩容策略
// 复刻 StrongPointer.h:73,261-263 的 sp(sp&&) noexcept
// 编译：g++ -std=c++17 -Wall -Wextra -o ch04_noexcept_move_demo ch04_noexcept_move_demo.cpp
#include <cstdio>
#include <utility>
#include <vector>

// A: 移动构造标记 noexcept（如 sp）
struct NoexceptMove {
    int id;
    explicit NoexceptMove(int i) : id(i) {}
    NoexceptMove(const NoexceptMove& o) : id(o.id) { std::printf("    COPY %d\n", id); }
    NoexceptMove(NoexceptMove&& o) noexcept : id(o.id) { std::printf("    MOVE noexcept %d\n", id); }
};

// B: 移动构造未标 noexcept（对比）
struct ThrowMove {
    int id;
    explicit ThrowMove(int i) : id(i) {}
    ThrowMove(const ThrowMove& o) : id(o.id) { std::printf("    COPY %d\n", id); }
    ThrowMove(ThrowMove&& o) : id(o.id) { std::printf("    MOVE throwing %d\n", id); }
};

template<typename T> void testVector(const char* name) {
    std::printf("\n[%s] vector push_back 8 elements\n", name);
    std::vector<T> v;
    v.reserve(1);
    for (int i = 0; i < 8; ++i) v.push_back(T(i));
    std::printf("  capacity=%zu size=%zu\n", v.capacity(), v.size());
}

int main() {
    std::printf("=== noexcept move demo ===\n");
    testVector<NoexceptMove>("noexcept move");
    testVector<ThrowMove>("throwing move");
    std::printf("\n=== done ===\n");
}
