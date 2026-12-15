// ch02_protected_virtual_demo.cpp — 验证 protected 虚析构：外部禁删，框架内部多态删除
// 复刻 RefBase::decStrong() 的 delete this (RefBase.cpp:505) + BBinder 的 protected 虚析构 (Binder.h:107)
// 编译：g++ -std=c++17 -Wall -Wextra -o ch02_protected_virtual_demo ch02_protected_virtual_demo.cpp
#include <cstdio>
#include <type_traits>

struct RefBaseLike {
    RefBaseLike() = default;
    virtual ~RefBaseLike() { std::printf("    ~RefBaseLike()\n"); }   // virtual: 保证 delete 基类指针走完整析构链
    // 模拟 RefBase::decStrong() 中 refcount 归零后的 delete this (RefBase.cpp:505)
    static void decStrongDeleteThis(RefBaseLike* p) { delete p; }
};

class BBinderLike : public RefBaseLike {
public:
    static BBinderLike* create() { return new BBinderLike(); }
protected:
    ~BBinderLike() override { std::printf("    ~BBinderLike()\n"); }  // 对应 Binder.h:107
};

// 编译期验证：外部无法 delete 派生对象（析构为 protected）
static_assert(!std::is_destructible_v<BBinderLike>,
              "external delete is blocked: protected dtor");
// 但基类是 public 虚析构，is_destructible 为 true
static_assert(std::is_destructible_v<RefBaseLike>, "base is destructible");

int main() {
    std::printf("=== protected virtual dtor demo ===\n");
    std::printf("  framework internal delete via base ptr:\n");
    // 模拟框架（RefBase）持有基类指针并删除 —— 这是引用计数归零时的路径
    RefBaseLike* p = BBinderLike::create();
    RefBaseLike::decStrongDeleteThis(p);   // delete p 经 vtable 调 ~BBinderLike 再 ~RefBaseLike
    std::printf("  full chain destroyed\n");
    // 外部直接 delete 会编译失败：delete p;  —— 由 static_assert 证明
}
