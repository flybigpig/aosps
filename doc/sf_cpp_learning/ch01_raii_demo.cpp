// ch01_raii_demo.cpp — 跟着 SurfaceFlinger 源码学 C++ 第一章配套示例
// 复刻 SF 中三处真实 RAII 手法，可用任意 C++17 编译器独立构建：
//   1) Mutex::Autolock        —— systemcore/libutils/include/utils/Mutex.h:132-139
//   2) sp<T> 引用计数智能指针 —— libutils/binder/include/utils/StrongPointer.h:31-84,285-287
//   3) sp<T> 移动构造 noexcept —— StrongPointer.h:73,261-263
//
// 编译：g++ -std=c++17 -Wall -Wextra -o ch01_raii_demo ch01_raii_demo.cpp
// 运行：./ch01_raii_demo

#include <cstdio>
#include <utility>   // std::move
#include <stdexcept> // std::runtime_error

// ---------- 桩：模拟 Mutex 与 RefBase，使示例脱离 AOSP 亦可编译 ----------
class Mutex {
public:
    void lock() { std::printf("    [Mutex] lock()\n"); }
    void unlock() { std::printf("    [Mutex] unlock()\n"); }

    // 对应 Mutex.h:131-141 的 Autolock，仅保留 RAII 骨架
    class Autolock {
    public:
        explicit Autolock(Mutex& mutex) : mLock(mutex) { mLock.lock(); }
        ~Autolock() { mLock.unlock(); }
        Autolock(const Autolock&) = delete;            // AOSP 原码私有声明，此处用 =delete 表达
        Autolock& operator=(const Autolock&) = delete;
    private:
        Mutex& mLock;
    };
};

class RefBase {
public:
    RefBase() = default;
    virtual ~RefBase() = default;                       // 对应 RefBase.h：虚析构保证多态删除安全
    void incStrong(const void* /*id*/) { ++mStrong; std::printf("    [RefBase] incStrong -> %d\n", mStrong); }
    void decStrong(const void* /*id*/) {
        std::printf("    [RefBase] decStrong -> %d\n", mStrong - 1);
        if (--mStrong == 0) { std::printf("    [RefBase] refs==0, DELETE @%p\n", (void*)this); delete this; }
    }
    int strongCount() const { return mStrong; }
private:
    int mStrong = 0;                                    // AOSP 中为 atomic_int，此处简化
};

// ---------- 复刻 sp<T> 的关键构造/析构路径 ----------
template <typename T>
class sp {
public:
    sp() : mPtr(nullptr) {}                                                   // StrongPointer.h:33
    explicit sp(T* other) : mPtr(other) { if (mPtr) mPtr->incStrong(this); }  // :225-228
    sp(const sp<T>& other) : mPtr(other.mPtr) {                               // :254-257 拷贝构造：加引用
        if (mPtr) mPtr->incStrong(this);
        std::printf("    [sp] copy ctor: incStrong\n");
    }
    sp(sp<T>&& other) noexcept : mPtr(other.mPtr) {                           // :261-263 移动构造：转移、不加引用
        other.mPtr = nullptr;
        std::printf("    [sp] move ctor (noexcept): steal pointer, no incStrong\n");
    }
    ~sp() { if (mPtr) mPtr->decStrong(this); }                                // :285-287 析构：减引用
    sp& operator=(const sp<T>&) = delete;
    sp& operator=(sp<T>&&) = delete;
    T* get() const { return mPtr; }
private:
    T* mPtr;
};

// ---------- 演示 1：Autolock 的异常安全 ----------
void demo_autolock(bool throwInside) {
    std::printf("\n[demo1] Mutex::Autolock + exception\n");
    Mutex m;
    try {
        Mutex::Autolock lock(m);   // 栈对象：构造即 lock
        std::printf("    inside critical section (throwInside=%d)\n", throwInside);
        if (throwInside) throw std::runtime_error("simulated failure");
        std::printf("    normal exit\n");
    } catch (const std::exception& e) {
        std::printf("    caught: %s\n", e.what());
    }
    std::printf("    [verify] after block: mutex is unlocked by destructor\n");
}

// ---------- 演示 2：sp<> 拷贝与移动的引用计数差异 ----------
void demo_sp() {
    std::printf("\n[demo2] sp<T>: copy vs move\n");
    std::printf("  -- create a from raw pointer --\n");
    sp<RefBase> a(new RefBase());          // refs -> 1
    std::printf("  -- copy b = a --\n");
    sp<RefBase> b(a);                      // refs -> 2
    std::printf("  -- move c = std::move(a) --\n");
    sp<RefBase> c(std::move(a));           // refs 不变，a 变空
    std::printf("  -- scope exit: destruct c, b (a is empty) --\n");
}

int main() {
    std::printf("=== ch01 RAII demo ===\n");
    demo_autolock(false);
    demo_autolock(true);
    demo_sp();
    std::printf("\n=== done ===\n");
    return 0;
}
