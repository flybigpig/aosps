// ch01_unique_lock_demo.cpp — std::unique_lock 的手动控制 + RAII 兜底
// 编译：g++ -std=c++17 -Wall -Wextra -pthread -o ch01_unique_lock_demo ch01_unique_lock_demo.cpp
// 运行：./ch01_unique_lock_demo

#include <cstdio>
#include <mutex>
#include <stdexcept>

std::mutex gMtx;   // 全局锁，用于验证异常后是否真正释放

// 1) unique_lock 支持"手动 unlock"——所以"需要中途释放锁"不构成拒绝它的理由
void demo_manual_control() {
    std::unique_lock<std::mutex> lk(gMtx);
    std::printf("  [1] locked, owns_lock=%d\n", (int)lk.owns_lock());
    lk.unlock();                       // 手动释放，做耗时操作
    std::printf("  [1] unlocked, doing slow work ... owns_lock=%d\n", (int)lk.owns_lock());
    lk.lock();                         // 重新获取
    std::printf("  [1] re-locked, owns_lock=%d\n", (int)lk.owns_lock());
}                                      // 析构兜底：若上面忘记 lock 回来，这里也不会误解锁

// 2) 异常安全：throw 后析构自动释放，证明不死锁
void demo_exception_safety() {
    try {
        std::unique_lock<std::mutex> lk(gMtx);
        std::printf("  [2] locked, throwing ...\n");
        throw std::runtime_error("boom");
    } catch (const std::exception& e) {
        std::printf("  [2] caught: %s\n", e.what());
    }
    // 若上一句的锁未释放，这里会死锁；能打印即证明已释放
    std::unique_lock<std::mutex> lk(gMtx);
    std::printf("  [2] re-acquire OK -> no deadlock, destructor released the lock\n");
}

// 3) try_to_lock：失败时对象存在但不持锁，析构不会误解锁
void demo_try_lock() {
    std::unique_lock<std::mutex> lk(gMtx, std::try_to_lock);
    std::printf("  [3] try_to_lock: owns_lock=%d (unlock in destructor is conditional)\n",
                (int)lk.owns_lock());
}

int main() {
    std::printf("=== unique_lock demo ===\n");
    demo_manual_control();
    demo_exception_safety();
    demo_try_lock();
    std::printf("=== done ===\n");
    return 0;
}
