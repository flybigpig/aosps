// ch05_make_variadic_demo.cpp — 可变参数模板 + 完美转发：sp<T>::make 的实现原理
// 复刻 StrongPointer.h:51,204-210
// 编译：g++ -std=c++17 -Wall -Wextra -o ch05_make_variadic_demo ch05_make_variadic_demo.cpp
#include <cstdio>
#include <utility>
#include <string>

// 桩：模拟 sp<T>::make 的工厂
template<typename T, typename... Args>
T* make(Args&&... args) {   // Args&&... 是转发引用，保留实参的左/右值性
    std::printf("  sp<T>::make with %zu args\n", sizeof...(args));
    return new T(std::forward<Args>(args)...);   // 完美转发到 T 的构造函数
}

struct Widget {
    Widget(int id, const std::string& name) : id(id), name(name) {
        std::printf("  Widget(%d, \"%s\") ctor\n", id, name.c_str());
    }
    int id; std::string name;
};

void takeByValue(std::string s) { std::printf("  takeByValue: %s\n", s.c_str()); }

template<typename T> void forwardDemo(T&& arg) {
    takeByValue(std::forward<T>(arg));   // 左值→拷贝，右值→移动
}

int main() {
    std::printf("=== variadic + perfect forwarding demo ===\n");
    Widget* w = make<Widget>(42, std::string("layer"));
    delete w;

    std::printf("\n  -- perfect forwarding --\n");
    std::string lv = "lvalue";
    forwardDemo(lv);              // 左值：拷贝
    forwardDemo(std::string("rv")); // 右值：移动
    std::printf("=== done ===\n");
}
