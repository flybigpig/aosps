// 最小 demo：验证 std::unique_lock 的 unlock() / lock()
#include <cstdio>
#include <mutex>

std::mutex m;

int main() {
    std::unique_lock<std::mutex> lk(m);
    std::printf("构造后 owns_lock=%d\n", lk.owns_lock());  // 1

    lk.unlock();
    std::printf("unlock 后 owns_lock=%d\n", lk.owns_lock());  // 0

    lk.lock();
    std::printf("lock 后 owns_lock=%d\n", lk.owns_lock());  // 1
}  // 析构自动释放，无需手写 unlock()
