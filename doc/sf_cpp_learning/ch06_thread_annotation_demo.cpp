// ch06_thread_annotation_demo.cpp — Clang 线程安全注解：GUARDED_BY / REQUIRES / EXCLUDES
// 复刻 Mutex.h:30-60 的注解宏机制；注意：需 Clang 编译才生效，GCC 下注解被擦除为 no-op
// 编译（Clang）：clang++ -std=c++17 -Wall -Wextra -Wthread-safety -o ch06_anno ch06_thread_annotation_demo.cpp
// 编译（GCC）：  g++ -std=c++17 -Wall -Wextra -o ch06_anno ch06_thread_annotation_demo.cpp  （注解失效，仅演示语法）
#include <cstdio>

#if defined(__clang__)
#define GUARDED_BY(x) __attribute__((guarded_by(x)))
#define REQUIRES(x) __attribute__((requires_capability(x)))
#define EXCLUDES(x) __attribute__((locks_excluded(x)))
#define CAPABILITY(x) __attribute__((capability(x)))
#else
#define GUARDED_BY(x)
#define REQUIRES(x)
#define EXCLUDES(x)
#define CAPABILITY(x)
#endif

struct CAPABILITY("mutex") Mutex {
    void lock() { std::printf("    lock\n"); }
    void unlock() { std::printf("    unlock\n"); }
};

struct FrameTracker {
    int mOffset GUARDED_BY(mMutex) = 0;   // 受 mMutex 保护，未持锁访问会被 Clang 报错
    Mutex mMutex;

    void setOffsetLocked(int v) REQUIRES(mMutex) {   // 要求调用者已持锁
        mOffset = v;
    }
    void safeSet(int v) {
        mMutex.lock();
        setOffsetLocked(v);   // 正确：已持锁
        mMutex.unlock();
    }
    void unsafeSet(int v) EXCLUDES(mMutex) {   // 声明本函数不得持锁调用
        std::printf("  unsafeSet without lock: %d\n", v);
    }
};

int main() {
    std::printf("=== thread annotation demo ===\n");
    FrameTracker ft;
    ft.safeSet(7);
    ft.unsafeSet(9);
    std::printf("  offset=%d\n", ft.mOffset);
    std::printf("=== done ===\n");
    // 若用 Clang 且取消下一行注释，会因未持锁访问 GUARDED_BY 成员而编译失败：
    // ft.mOffset = 99;
}
