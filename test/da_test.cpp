#include <cassert>
#include <iostream>
#include <string>

#include "../include/buffer.h"

int main() {
    DynamicBuffer<std::string> a;  // 触发扩容与 move_if_noexcept
    for (int i = 0; i < 1000; ++i) a.push_back(std::string(20, 'x') + std::to_string(i));
    assert(a.size() == 1000);

    DynamicBuffer<std::string> b = a;  // 拷贝构造：深拷贝
    b.push_back("extra");              // b 扩容，a 不受影响
    assert(a.size() == 1000 && b.size() == 1001);

    b = b;  // 自赋值（MSVC 无害；GCC 会警告，可换成 *(&b) 绕过）
    assert(b.size() == 1001);

    DynamicBuffer<std::string> c = std::move(a);  // 移动构造
    assert(a.size() == 0 && c.size() == 1000);

    c = std::move(c);  // 自移动，必须不崩
    assert(c.size() == 1000);
    std::cout << "all ok\n";
}