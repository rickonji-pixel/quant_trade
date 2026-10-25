# `explicit` 到底防住了什么

一句话：**防的是编译器"悄悄帮你做类型转换"**。加了 `explicit` 的构造函数（或转换运算符），
只能被"明确看得出在构造"的写法调用，不能被"看起来像赋值/传参"的写法悄悄触发。

---

## 1. 先看它防住的"事故"

```cpp
struct OrderHandle {
  OrderHandle(std::int64_t index) : index(index) {}  // 没加 explicit
  std::int64_t index;
};

void cancel(OrderHandle handle);

cancel(3);  // 竟然编译通过了！
```

`cancel` 明明要的是 `OrderHandle`，你给的却是 `int` 字面量 `3`。
编译器发现 `OrderHandle` 有个单参数构造函数，就**自动**拿 `3` 造了个临时
`OrderHandle` 塞进去。这叫**隐式转换**（implicit conversion）。

危险在于：

- 意图不明：读代码的人以为在传数字，实际传了个订单句柄；
- 接口裸奔：任何 `int` 都能冒充 `OrderHandle`，类型系统形同虚设；
- 一不留神就匹配到错误的重载。

加 `explicit`：

```cpp
struct OrderHandle {
  explicit OrderHandle(std::int64_t index) : index(index) {}
  std::int64_t index;
};

cancel(3);            // ❌ 编译错误：不能隐式转换
cancel(OrderHandle{3});  // ✅ 明确说了"我在构造"，允许
```

Go 对比：Go 里 `int(x)` 这种转换必须显式写出来，压根不存在隐式数值/类型互转。
C++ 默认允许编译器悄悄转，`explicit` 就是给某个转换"上锁"的开关。

---

## 2. 核心规则：它只挡"隐式"，不挡"显式"

初始化分两种，`explicit` 的分界线正好在中间：

| 写法 | 学名 | explicit 构造函数 |
|---|---|---|
| `T x = value;` | 拷贝初始化（copy-init） | ❌ 禁止 |
| `T x = {value};` | 拷贝列表初始化（copy-list-init） | ❌ 禁止 |
| `f(value)` 把 value 传给 T 形参 | 隐式转换 | ❌ 禁止 |
| `return value;`（返回类型是 T） | 隐式转换 | ❌ 禁止 |
| `T x(value);` | 直接初始化（direct-init） | ✅ 允许 |
| `T x{value};` | 直接列表初始化（direct-list-init） | ✅ 允许 |
| `static_cast<T>(value)` | 显式转换 | ✅ 允许 |
| `T(value)`、`T{value}` 临时对象 | 显式构造 | ✅ 允许 |

记忆法：**左边有 `=` 或者"编译器要自动补一个对象"的地方被挡；
你亲手写出了 `T(...)` / `T{...}` 的地方不挡。**

```cpp
struct MyInt {
  explicit MyInt(int v) : v(v) {}
  int v;
};

MyInt a = 3;      // ❌ 拷贝初始化
MyInt b = {3};    // ❌ 拷贝列表初始化
MyInt c(3);       // ✅ 直接初始化
MyInt d{3};       // ✅ 直接列表初始化
MyInt e = MyInt(3);  // ✅ 右边是显式构造，这一步只是拷贝
```

---

## 3. 为什么 `optional` 有的转有的不转

`std::optional<T>` 的转换构造函数是**有条件的 explicit**（C++17 起）：

```cpp
template <class U>
constexpr optional(U&& value);  // 当 U 不能隐式转成 T 时，这个构造函数是 explicit 的
```

所以：

```cpp
std::optional<OrderHandle> a = handle;  // OrderHandle → OrderHandle 本就是隐式转换
                                        // 构造函数非 explicit，✅ 编译通过

std::optional<int> b = 3.5;             // double → int 不是隐式转换（会窄化）
                                        // 构造函数是 explicit，❌ 编译错误

std::optional<int> c{3.5};              // 直接列表初始化，✅ 但花括号禁止窄化，❌
std::optional<int> d(3.5);              // 直接初始化调 explicit 构造函数，✅ 编译通过
```

也就是说 `optional` 帮你把"意外的类型转换"挡在了 `=` 形式之外，
但你明确写 `optional<T>(...)` / `optional<T>{...}` 时它就放行。

回到 [order_index.h](../include/order_index.h#L55-L56) 那行：

```cpp
return bucket ? std::optional<OrderHandle>{ entries_[*bucket].handle }
              : std::nullopt;
```

这里用 `{ }` 是**直接初始化**，跟 explicit 无关（这里本来也没被挡），
它真正的作用是：把左分支包装成 `optional`，让三目两分支有共同类型。
`{}` 还是 `()` 在这里纯粹是风格。

---

## 4. 多参数构造函数也用得上

`explicit` 不只防单参数隐式转换，也防**拷贝列表初始化**的多参数版本：

```cpp
struct EngineOptions {
  explicit EngineOptions(int cap, int timeout) : cap(cap), timeout(timeout) {}
  int cap;
  int timeout;
};

EngineOptions a = {16, 100};   // ❌ 拷贝列表初始化，被 explicit 挡
EngineOptions b{16, 100};      // ✅ 直接列表初始化
EngineOptions c(16, 100);      // ✅ 直接初始化
```

注意 C++ 一个历史坑：单参数加不加 `explicit` 结论如上；但**多参数**如果不加
`explicit`，`T x = {a, b};` 会静默走构造函数，这通常正是你想要的（聚合初始化
风格），所以多参数构造加 `explicit` 属于"收紧接口"的口味选择。

---

## 5. 实践约定

1. **单参数构造函数几乎一律加 `explicit`**（Google C++ Style 同款规定）。
   例外：本来就是设计成可隐式转换的类型（如 `std::string` 从字符串字面量、
   智能指针从 `nullptr`），且转换无歧义无副作用。
2. 多参数构造函数看接口口味：想禁止 `= {…}` 写法就加。
3. 转换运算符同理：`operator bool()` 之类不加 explicit 会到处被隐式当布尔用，
   C++11 起推荐 `explicit operator bool() const;`（`std::optional`、智能指针就是
   这么做的）。
4. C++20 还能写条件式：`explicit(sizeof(int) > 4) MyInt(int v);`，
   编译期决定要不要挡。

---

## 6. 一图总结

```
          值 (int / 其他类型)
               │
     ┌─────────┴──────────┐
     │ 隐式（编译器自动）   │ 显式（你亲手写构造）
     │ T x = v;           │ T x(v);  T x{v};
     │ f(v);  return v;   │ T(v);  static_cast<T>(v)
     └─────────┬──────────┘
               │
        explicit 构造函数 ── 只挡左边这条路，右边照常放行
```

`explicit` 不是禁止转换，而是把转换的**决定权从编译器手里拿回来交给程序员**。
