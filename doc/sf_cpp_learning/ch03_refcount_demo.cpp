// ch03_refcount_demo.cpp — sp/wp/RefBase 完整计数模型：强引用、弱引用、promote
// 复刻 RefBase.h:282-512 / RefBase.cpp:450-505,683-692 的计数语义
// 编译：g++ -std=c++17 -Wall -Wextra -o ch03_refcount_demo ch03_refcount_demo.cpp
#include <cstdio>
#include <atomic>

struct Adopt {};   // 标记：强引用已由 attemptIncStrong 增加，构造 sp 时不再重复 inc

struct RefBase {
    RefBase() : mStrong(0), mWeak(1) { std::printf("  RefBase ctor\n"); }
    virtual ~RefBase() { std::printf("  RefBase dtor\n"); }
    void incStrong() { ++mStrong; std::printf("    incStrong -> %d\n", mStrong.load()); }
    void decStrong() {
        const int after = --mStrong;
        std::printf("    decStrong -> %d\n", after);
        if (after == 0) { onLastStrongRef(); decWeak(); }
    }
    void incWeak() { ++mWeak; }
    void decWeak() {
        const int after = --mWeak;
        if (after == 0) { std::printf("    weak=0, DELETE\n"); delete this; }
    }
    bool attemptIncStrong() {   // 对应 RefBase.cpp:attemptIncStrong 的 STRONG 分支
        if (mStrong == 0) return false;
        ++mStrong; std::printf("    attemptIncStrong -> %d\n", mStrong.load());
        return true;
    }
    virtual void onLastStrongRef() { std::printf("    onLastStrongRef hook\n"); }
    std::atomic<int> mStrong, mWeak;
};

template<typename T> struct sp {
    sp() : mPtr(nullptr) {}
    explicit sp(T* p) : mPtr(p) { if (p) p->incStrong(); }
    sp(T* p, Adopt) : mPtr(p) {}          // 强引用已计，构造不再 inc
    sp(const sp& o) : mPtr(o.mPtr) { if (mPtr) mPtr->incStrong(); }
    ~sp() { if (mPtr) mPtr->decStrong(); }
    T* operator->() const { return mPtr; }
    void reset() { if (mPtr) { mPtr->decStrong(); mPtr = nullptr; } }
    T* mPtr;
};

template<typename T> struct wp {
    wp() : mPtr(nullptr), mRefs(nullptr) {}
    explicit wp(T* p) : mPtr(p), mRefs(p) { if (p) p->incWeak(); }
    wp(const wp& o) : mPtr(o.mPtr), mRefs(o.mRefs) { if (mRefs) mRefs->incWeak(); }
    ~wp() { if (mRefs) mRefs->decWeak(); }
    sp<T> promote() const {   // 对应 StrongPointer.h:683-692
        if (mPtr && mRefs->attemptIncStrong()) {
            std::printf("    promote OK\n");
            return sp<T>(mPtr, Adopt{});   // RVO：attemptIncStrong 已 inc，构造 adopting
        }
        std::printf("    promote FAILED (object dead)\n");
        return sp<T>();
    }
    T* mPtr; RefBase* mRefs;
};

struct Widget : RefBase { ~Widget() override { std::printf("  Widget dtor\n"); } };

int main() {
    std::printf("=== [1] strong alive -> promote OK ===\n");
    Widget* raw = new Widget();
    {
        sp<Widget> strong(raw);
        wp<Widget> weak(raw);
        { sp<Widget> p = weak.promote(); std::printf("  promoted sp in inner scope\n"); }
        std::printf("  strong still valid here\n");
    }   // strong 与 weak 同在此作用域结束：strong 先析构归零删除，weak 后析构 decWeak

    std::printf("\n=== [2] strong gone -> promote FAILS ===\n");
    Widget* raw2 = new Widget();
    wp<Widget> weak2(raw2);
    { sp<Widget> strong2(raw2); std::printf("  strong2 scoped\n"); }
    { sp<Widget> p = weak2.promote(); std::printf("  p.mPtr=%p\n", (void*)p.mPtr); }
    std::printf("=== done ===\n");
}
