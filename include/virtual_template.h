#pragma once

// CRTP（奇异递归模板模式）：用编译期多态替代虚函数的运行期多态。
// 虚函数的代价：调用走 vptr→vtable→函数指针的间接跳转，编译器无法内联。
// CRTP 的做法：基类在编译期就知道派生类是谁，直接调用 T 的成员函数，
// 生成直接调用（可内联），没有 vtable，对象也不携带 vptr。
//
// 口诀：基类模板参数是派生类，派生类把自己"递归地"传给基类。

template <class T>
class VirtualBase {
   public:
    // 非虚接口：对外是普通函数，内部在编译期绑定到 T::doSthImpl。
    void doSth() {
        // C++20 约束检查：T 忘了实现 doSthImpl() 时报人话错误。
        static_assert(requires(T& self) { self.doSthImpl(); }, "T 必须提供 doSthImpl() 成员函数");
        // 把 this 下转成派生类指针再调用。安全前提：T 必须真的继承自
        // VirtualBase<T>。这是编译期假定，没有运行时检查，违反即 UB。
        static_cast<T*>(this)->doSthImpl();
    }
};

// 用法：派生类把自己作为模板参数传回去。
class Example : public VirtualBase<Example> {
   public:
    void doSthImpl() {
        // 原来的"虚函数实现体"，现在会被直接调用、可被内联。
    }
};

// 调用方无感知，和虚函数版长得一样：
//   Example ex;
//   ex.doSth();                  // 直接调用 Example::doSthImpl
//   VirtualBase<Example>& b = ex;
//   b.doSth();                   // 仍然是直接调用，没有间接跳转

#include <cstdint>
#include <variant>

// ============================================================
// 三号选手：std::variant + std::visit（C++17）——"封闭集合"多态。
// 适用：类型就这几种、编译期全知道，且不需要用户在外部扩展。
// variant 的前身是 C 的 union，先复习 union，再看它进化掉了哪些毛病。
// ============================================================

// ---------- 复习 C 的 union ----------
//
// union：所有成员【共享同一块内存】，占用大小 = 最大成员的大小。
// 同一时刻只有一个成员是有效的，但编译器【不记录现在装的是谁】——
// 装的是 int 却按 double 读，就是未定义行为，垃圾数据还不报错。
//
//   union Data {
//       long i;      // i 和 d 的起始地址相同，叠在同一块内存上
//       double d;
//   };
//   sizeof(Data) == 8（取两者较大者），&u.i 和 &u.d 是同一个地址。
//
// 所以 C 的经典用法是 tagged union：自己加个标签记录当前装的是谁：
//
//   struct Value {
//       enum { TAG_INT, TAG_DOUBLE } tag;   // 自己维护的"当前类型"标签
//       union {
//           long i;
//           double d;
//       } data;
//   };
//
// C++ 里 std::variant<Value...> 就是把 "tag + union" 打包成标准类型：
//   1. 自动记住 index()（当前是第几种类型），用 std::get 拿错类型
//      抛 std::bad_variant_access，不再静默吐垃圾；
//   2. 支持带构造/析构函数的类型（C 的 union 不行，会自动调对构造/析构）；
//   3. std::visit 按 index 分发处理，编译器强制你穷尽所有类型。
//
// -------------------------------------

namespace variant_demo {

// 封闭的消息集合：交易系统里典型的"报单 / 撤单"二选一。
struct PlaceOrder {
    std::int64_t id;
    std::int64_t limit_price;
};

struct CancelOrder {
    std::int64_t id;
};

// variant 本体：值语义、无虚表、无堆分配，大小 = 最大成员 + 一个 tag。
// PlaceOrder 排第 0 种，CancelOrder 排第 1 种。
using OrderMessage = std::variant<PlaceOrder, CancelOrder>;

// 写法一：函数对象（每种类型一个 operator() 重载）。
// 少写一个重载 = 编译报错——强制"穷尽处理所有情况"，这是虚函数给不了的。
struct Describe {
    void operator()(const PlaceOrder& p) const {
        // 报单：价格字段只在 PlaceOrder 上存在
        (void)p.limit_price;
    }
    void operator()(const CancelOrder& c) const {
        // 撤单：没有价格字段
        (void)c.id;
    }
};

inline void demo() {
    OrderMessage msg = PlaceOrder{1001, 5000};  // 现在活着的是 PlaceOrder

    // 问"装的是谁"：index() == 0（第 0 种），holds_alternative 直问直答。
    if (std::holds_alternative<PlaceOrder>(msg)) {
        const auto& p = std::get<PlaceOrder>(msg);  // 拿错类型会抛异常
        (void)p.id;
    }
    // std::get_if<PlaceOrder>(&msg) 拿指针版本：类型不符返回 nullptr，
    // 适合"不像抛异常"的高性能热路径（等价于 union 的 tag 判断）。

    // 写法二：泛型 lambda。auto& 在编译期匹配当前活着的类型，
    // 整个 visit 编译成 switch(msg.index()) 的跳转表，每支可内联。
    std::visit(
        [](const auto& m) {
            (void)m.id;  // 两种消息都有 id，泛型代码直接用
        },
        msg
    );

    std::visit(Describe{}, msg);  // 写法一的用法
}

}  // namespace variant_demo

// ---------- 三条路怎么选 ----------
//
//   virtual：      开放集合（外部可扩展）+ 运行期分发；vtable 间接跳转，不内联。
//   CRTP：         编译期分发，最快；但每个类型是独立类，装不进同一个容器。
//   variant+visit：封闭集合 + 编译期分发；同一个容器装得下（值语义），
//                  visit = switch(index) 跳转表，分支可内联；
//                  加新类型时所有漏写重载的 visitor 集体编译报错（穷尽检查）。
//
// 代价：
//   1. 集合必须编译期封闭：插件式/用户自定义扩展还是得 virtual 或类型擦除；
//   2. variant 大小 = 最大成员 + tag，大对象复制贵（成员可放智能指针瘦身）；
//   3. visit 分支随类型数膨胀，类型多了就拆小 variant 或换回虚函数。
//
// 一句话选型：
//   类型封闭、要穷尽检查、值语义  -> variant + visit
//   类型开放、异构容器、接口演进  -> virtual
//   类型已知、极致热点小函数      -> CRTP