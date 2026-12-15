// ch02_virtual_callback_demo.cpp — 虚函数与回调：复刻 SF 的三种接口设计
// 编译：g++ -std=c++17 -Wall -Wextra -o ch02_virtual_callback_demo ch02_virtual_callback_demo.cpp
#include <cstdio>
#include <type_traits>

// 接口 A：仿 HWC2::ComposerCallback / ISchedulerCallback —— protected 非虚析构
struct ICallbackA {
    virtual void onEvent(int) = 0;
protected:
    ~ICallbackA() = default;   // 禁止 delete 基类指针；接口对象生命周期归实现者
};

// 接口 B：仿 IEventThreadCallback —— public 虚析构
struct ICallbackB {
    virtual ~ICallbackB() = default;   // 允许 delete 基类指针，多态析构
    virtual void onEvent(int) = 0;
};

// 编译期验证两种析构策略的差异
static_assert(!std::is_destructible_v<ICallbackA>, "A: protected dtor -> cannot delete via base ptr");
static_assert(std::is_destructible_v<ICallbackB>, "B: public virtual dtor -> can delete via base ptr");

// 实现者 A：仿 SurfaceFlinger 的 private 继承 + 引用持有回调
class ImplA final : private ICallbackA {
public:
    explicit ImplA(const char* name) : mName(name) { std::printf("  ImplA(%s) ctor\n", mName); }
    ~ImplA() { std::printf("  ImplA(%s) dtor\n", mName); }
    ICallbackA& asCallback() { return *this; }   // 内部显式向上转型，对外不暴露继承关系
private:
    void onEvent(int v) override { std::printf("  ImplA(%s)::onEvent(%d)\n", mName, v); }
    const char* mName;
};

// 桥接者：仿 AidlIComposerCallbackWrapper —— 持有引用，不拥有对象
class Wrapper {
public:
    explicit Wrapper(ICallbackA& cb) : mCallback(cb) {}
    void fire(int v) { mCallback.onEvent(v); }   // 虚函数分发到 ImplA::onEvent
private:
    ICallbackA& mCallback;                        // 引用：非所有权，生命周期由 ImplA 保证
};

// 实现者 B：演示虚析构的多态删除顺序
class ImplB final : public ICallbackB {
public:
    ImplB() { std::printf("  ImplB ctor\n"); }
    ~ImplB() override { std::printf("  ImplB dtor\n"); }
    void onEvent(int v) override { std::printf("  ImplB::onEvent(%d)\n", v); }
};

int main() {
    std::printf("=== [1] protected dtor + private inheritance + callback ===\n");
    ImplA impl("SF");
    Wrapper w(impl.asCallback());
    w.fire(1);
    w.fire(2);
    std::printf("  scope end -> ImplA destroyed, Wrapper holds dangling ref (but unused)\n");

    std::printf("\n=== [2] public virtual dtor + polymorphic delete ===\n");
    ICallbackB* p = new ImplB();   // 基类指针指向派生对象
    p->onEvent(9);                 // 虚函数分发到 ImplB
    delete p;                      // 虚析构：ImplB dtor -> ~ICallbackB
    std::printf("  delete via base ptr: derived dtor ran first (no leak)\n");

    std::printf("\n=== done ===\n");
}
