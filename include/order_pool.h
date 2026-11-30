#pragma once

#include <sys/mman.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <utility>
#include <vector>

#include "order_state.h"

// 句柄由槽位编号和代际编号组成；只能交回产生它的那个订单池。
struct OrderHandle {
    std::size_t index{std::numeric_limits<std::size_t>::max()};
    std::uint64_t generation{0};
    bool operator==(const OrderHandle&) const = default;
};

// 用户手写的固定容量订单池：数组槽位 + 空闲编号栈。
// 要求：固定容量、不覆盖活动订单、复用时旧句柄失效。
// 订单编号是否合法、是否重复及编号查找由 Engine 负责。
// 只由一个交易线程访问；运行中不为每次申请/归还分配堆内存。
// 模板实现需放在这个头文件中，或放在由本文件包含的实现文件中。
template <std::size_t Capacity>
class BasicOrderPool {
    static_assert(Capacity > 0);

    struct Slot {
        OrderEntry entry{};
        std::uint64_t generation{1};
        // 被占用的
        bool occupied{false};
    };

   public:
    static constexpr std::size_t capacity = Capacity;

    BasicOrderPool() noexcept {
        for (std::size_t i = 0; i < Capacity; ++i) {
            free_slots_[i] = Capacity - i - 1;
        }
    };

    BasicOrderPool(const BasicOrderPool&) = delete;
    BasicOrderPool& operator=(const BasicOrderPool&) = delete;
    BasicOrderPool(BasicOrderPool&&) = delete;
    BasicOrderPool& operator=(BasicOrderPool&&) = delete;

    // 容量不足时返回 nullopt；只负责存放订单，不检查业务编号。
    [[nodiscard]] std::optional<OrderHandle> acquire(const Order& order) {
        if (free_count_ == 0) return std::nullopt;
        const auto index = free_slots_[--free_count_];
        auto& slot = slots_[index];

        slot.entry = OrderEntry{.order = order};
        slot.occupied = true;
        ++active_count_;

        return OrderHandle{index, slot.generation};
    }

    // 校验槽位与代际编号；非法、已归还或已复用的句柄返回 nullptr
    [[nodiscard]] OrderEntry* get(OrderHandle handle) {
        if (handle.index >= Capacity) return nullptr;

        auto& slot = slots_[handle.index];
        if (!slot.occupied || slot.generation != handle.generation) {
            return nullptr;
        }

        return &slot.entry;
    }

    [[nodiscard]]
    const OrderEntry* get(OrderHandle handle) const noexcept {
        if (handle.index >= Capacity) return nullptr;

        const auto& slot = slots_[handle.index];
        if (!slot.occupied || slot.generation != handle.generation) {
            return nullptr;
        }

        return &slot.entry;
    }

    // 只归还当前有效句柄；重复归还或旧句柄不能伤及其他订单。
    [[nodiscard]] bool release(OrderHandle handle) {
        if (!get(handle)) return false;

        auto& slot = slots_[handle.index];
        slot.occupied = false;
        --active_count_;

        if (slot.generation == std::numeric_limits<std::uint64_t>::max()) {
            return false;
        }

        ++slot.generation;

        free_slots_[free_count_++] = handle.index;
        return true;
    };

    [[nodiscard]]
    std::size_t get_size() const noexcept {
        return active_count_;
    }

    [[nodiscard]]
    std::size_t get_free_count() const noexcept {
        return free_count_;
    }

   private:
    std::array<Slot, Capacity> slots_{};
    std::array<std::size_t, Capacity> free_slots_{};

    std::size_t free_count_{Capacity};
    std::size_t active_count_{0};
};

using OrderPool = BasicOrderPool<64>;

// ============================================================
// 实现二：std::vector 版（VectorOrderPool）
// 与 BasicOrderPool 的【逻辑逐行相同】，唯一区别是存储介质：
//   BasicOrderPool：std::array<Slot, Capacity> 直接长在对象里，
//     sizeof(池) ≈ Capacity × sizeof(Slot)，容量越大对象越肥；
//   VectorOrderPool：std::vector<Slot> 放在堆上，构造时一次性分配，
//     sizeof(池) 只有几个指针和计数器，与容量无关。
// 选型：池要嵌在大对象里、在栈上传递 → vector 版省空间；
//       追求绝对零间接（少一跳指针）→ array 版。
// 注意：vector 版构造时仍会默认构造 Capacity 个 Slot（OrderEntry 也
// 随之默认构造）——想连这笔开销都省掉，见实现三。
// ============================================================
template <std::size_t Capacity>
class VectorOrderPool {
    static_assert(Capacity > 0);

    struct Slot {
        OrderEntry entry{};
        std::uint64_t generation{1};
        bool occupied{false};
    };

   public:
    static constexpr std::size_t capacity = Capacity;

    VectorOrderPool() noexcept
        // 一次分配 + 默认构造 Capacity 个 Slot，之后运行期不再碰堆分配。
        : slots_(Capacity) {
        for (std::size_t i = 0; i < Capacity; ++i) {
            free_slots_[i] = Capacity - i - 1;
        }
    }

    VectorOrderPool(const VectorOrderPool&) = delete;
    VectorOrderPool& operator=(const VectorOrderPool&) = delete;
    VectorOrderPool(VectorOrderPool&&) = delete;
    VectorOrderPool& operator=(VectorOrderPool&&) = delete;

    // 容量不足时返回 nullopt；只负责存放订单，不检查业务编号。
    [[nodiscard]] std::optional<OrderHandle> acquire(const Order& order) {
        if (free_count_ == 0) return std::nullopt;
        const auto index = free_slots_[--free_count_];
        auto& slot = slots_[index];

        slot.entry = OrderEntry{.order = order};
        slot.occupied = true;
        ++active_count_;

        return OrderHandle{index, slot.generation};
    }

    // 校验槽位与代际编号；非法、已归还或已复用的句柄返回 nullptr。
    [[nodiscard]] OrderEntry* get(OrderHandle handle) {
        if (handle.index >= Capacity) return nullptr;

        auto& slot = slots_[handle.index];
        if (!slot.occupied || slot.generation != handle.generation) {
            return nullptr;
        }

        return &slot.entry;
    }

    [[nodiscard]]
    const OrderEntry* get(OrderHandle handle) const noexcept {
        if (handle.index >= Capacity) return nullptr;

        const auto& slot = slots_[handle.index];
        if (!slot.occupied || slot.generation != handle.generation) {
            return nullptr;
        }

        return &slot.entry;
    }

    // 只归还当前有效句柄；重复归还或旧句柄不能伤及其他订单。
    [[nodiscard]] bool release(OrderHandle handle) {
        if (!get(handle)) return false;

        auto& slot = slots_[handle.index];
        slot.occupied = false;
        --active_count_;

        // 代际耗尽（用了 2^64 次）就让这个槽位退役，不再回空闲栈，
        // 保证旧句柄永不失而复得（同 BasicOrderPool 的取舍）。
        if (slot.generation == std::numeric_limits<std::uint64_t>::max()) {
            return false;
        }

        ++slot.generation;

        free_slots_[free_count_++] = handle.index;
        return true;
    }

    [[nodiscard]]
    std::size_t get_size() const noexcept {
        return active_count_;
    }

    [[nodiscard]]
    std::size_t get_free_count() const noexcept {
        return free_count_;
    }

   private:
    std::vector<Slot> slots_;                         // 堆上的槽位数组，构造期一次分配
    std::array<std::size_t, Capacity> free_slots_{};  // 空闲编号栈（本来就小，留在对象里）

    std::size_t free_count_{Capacity};
    std::size_t active_count_{0};
};

// ============================================================
// 实现三：mmap + placement new 泛型版（PlacementNewOrderPool<T, Capacity>）
//
// 前两个实现的共同代价：槽位是池对象的成员，sizeof(池) 随容量线性膨胀。
// 容量 64 无所谓；容量一百万时池子自己就 80MB+——放栈上爆栈，放堆上也是
// 沉重一整块。而且成员的 {} 值初始化会把整块内存清零，物理页当场被摸一遍，
// 代价一次付清。
//
// 标准做法（对象池/内存池的通行套路）：mmap 一大块【虚拟地址】，物理页
// 由内核按需分页（lazy backing），用到哪页才给哪页；对象用 placement new
// 在其上构造：
//     ::new (mem) T{...};  // 在已备好的内存上构造对象，不分配内存
//     obj->~T();           // 用完亲手析构（等价 std::destroy_at）
//   对比 new T = ① 分配内存 + ② 构造对象；placement new 只做 ②。
//
// 对 T 的要求（不满足时在实例化点报错，无需 static_assert 预检）：
//   - acquire 的实参能构造 T（用到哪个构造函数，T 就得有哪个）；
//   - T 可析构（release 与池析构都会亲手调 ~T()）。
// 不要求 T 可默认构造/可拷贝/可移动——placement new 直接原地构造，
// 这是它对 vector 版的又一优势（vector 版构造期要默认构造 Capacity 个 T）。
//
// 内存布局（单块 mmap 内从低到高，段起点按各自对齐要求向上取整）：
//   [ generations_ | occupied_ | free_slots_ |  对象存储区  ]
//   记账区必须初始化（代际从 1 起、空闲栈填好）；对象存储区保持
//   "未触碰"——惰性分页的收益全在这里，一百万个 T 对象
//   一个都不用真的付物理内存。
//
// 对齐三重保证：mmap 返回页对齐（≥4096）地址；段偏移 align_up 到
// alignof(T)；sizeof(T) 又是 alignof(T) 的倍数，
// 按 sizeof(T) 步进的每个槽位天然对齐。
//
// 三条铁律（越过就是 UB）：
//   1. 对象只能在对齐足够的活存储上构造（上面的布局保证）；
//   2. 用完必须显式析构：obj->~T()；不析构 = 泄漏，析构两次 = UB；
//   3. 绝不能 delete placement new 出来的指针——这块内存归 mmap 管，
//      销毁时 munmap 整块归还，delete 会去找"谁分配的"→ UB。
//
// 取对象指针用 std::launder：明确告诉编译器"这里现在住着一个新对象"。
//
// 对延迟敏感可再进一步：mlock 把页锁进物理内存（或 madvise(MADV_WILLNEED)
// 预触页），把首次缺页挪到启动期。教学版不做。
// ============================================================
template <class T, std::size_t Capacity>
class PlacementNewOrderPool {
    static_assert(Capacity > 0);

   public:
    static constexpr std::size_t capacity = Capacity;

    // 句柄：槽位编号 + 代际编号（成员名同 OrderHandle，两型可一行互换：
    // using Handle = OrderHandle;）。只能交回产生它的那个池。
    struct Handle {
        std::size_t index{std::numeric_limits<std::size_t>::max()};
        std::uint64_t generation{0};
        bool operator==(const Handle&) const = default;
    };

    PlacementNewOrderPool() {
        // 一块 mmap 拿下全部内存（记账区 + 对象存储区）。
        // MAP_ANONYMOUS=匿名页：内核按需分页，没摸过的页不占物理内存。
        region_ = static_cast<std::byte*>(
            ::mmap(nullptr, kTotalBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
        );
        if (region_ == MAP_FAILED) throw std::bad_alloc();

        generations_ = reinterpret_cast<std::uint64_t*>(region_ + kGenOffset);
        occupied_ = reinterpret_cast<bool*>(region_ + kOccOffset);
        free_slots_ = reinterpret_cast<std::size_t*>(region_ + kFreeOffset);
        storage_ = region_ + kStorageOffset;

        for (std::size_t i = 0; i < Capacity; ++i) {
            generations_[i] = 1;  // 从 1 起：0 是 Handle 默认代际，必须错开
            free_slots_[i] = Capacity - i - 1;
        }
    }

    // 池销毁时把还没归还的"住户"全部送走，否则 T 的成员
    // 没机会执行自己的析构；
    // 然后整块 munmap 归还内核——不能 delete 任何指针（铁律 3）。
    ~PlacementNewOrderPool() {
        for (std::size_t i = 0; i < Capacity; ++i) {
            if (occupied_[i]) {
                object_at(i)->~T();
            }
        }
        ::munmap(region_, kTotalBytes);
    }

    PlacementNewOrderPool(const PlacementNewOrderPool&) = delete;
    PlacementNewOrderPool& operator=(const PlacementNewOrderPool&) = delete;
    PlacementNewOrderPool(PlacementNewOrderPool&&) = delete;
    PlacementNewOrderPool& operator=(PlacementNewOrderPool&&) = delete;

    // 容量不足时返回 nullopt；只负责存放对象，不检查业务含义。
    // 实参经【完美转发】直达 T 的构造函数（Args&&... 是转发引用）：
    // 在裸内存上原地构造，不产生临时对象、不要求 T 可拷贝/可移动，
    // move-only 类型（如 std::unique_ptr）也能入池。
    template <class... Args>
    [[nodiscard]] std::optional<Handle> acquire(Args&&... args) {
        if (free_count_ == 0) return std::nullopt;
        const auto index = free_slots_[free_count_ - 1];  // 先看不弹

        // 核心一行：在裸内存上原地构造 T。
        // 顺序刻意：构造成功后才动记账。T 的构造抛异常就地传播，
        // 此时 free_count_ / occupied_ 分毫未动，槽位不会丢。
        auto* mem = storage_ + index * sizeof(T);
        ::new (mem) T(std::forward<Args>(args)...);  // placement new

        --free_count_;
        occupied_[index] = true;
        ++active_count_;

        return Handle{index, generations_[index]};
    }

    // 校验槽位与代际编号；非法、已归还或已复用的句柄返回 nullptr。
    // 只有校验通过才给出对象指针——拿着裸内存地址乱指是这套玩法的
    // 最大风险，把 launder 收在 object_at 一个出口里正是为了堵它。
    [[nodiscard]] T* get(Handle handle) {
        if (handle.index >= Capacity) return nullptr;
        if (!occupied_[handle.index] || generations_[handle.index] != handle.generation) {
            return nullptr;
        }
        return object_at(handle.index);
    }

    [[nodiscard]]
    const T* get(Handle handle) const noexcept {
        if (handle.index >= Capacity) return nullptr;
        if (!occupied_[handle.index] || generations_[handle.index] != handle.generation) {
            return nullptr;
        }
        return object_at(handle.index);
    }

    // 只归还当前有效句柄；重复归还或旧句柄不能伤及其他对象。
    [[nodiscard]] bool release(Handle handle) {
        if (!get(handle)) return false;

        // 亲手送走住户。此后这块内存又变回裸字节，
        // 在下一次 acquire 构造新对象之前，绝不能通过旧指针访问它。
        object_at(handle.index)->~T();

        occupied_[handle.index] = false;
        --active_count_;

        if (generations_[handle.index] == std::numeric_limits<std::uint64_t>::max()) {
            return false;
        }

        ++generations_[handle.index];

        free_slots_[free_count_++] = handle.index;
        return true;
    }

    [[nodiscard]]
    std::size_t get_size() const noexcept {
        return active_count_;
    }

    [[nodiscard]]
    std::size_t get_free_count() const noexcept {
        return free_count_;
    }

   private:
    // ---- 单块 mmap 的分段布局 ----
    // 每段起点按自身对齐要求向上取整（align_up），段间可能插几个填充字节。
    static constexpr std::size_t align_up(std::size_t n, std::size_t a) noexcept {
        return (n + a - 1) / a * a;
    }
    static constexpr std::size_t kGenOffset = 0;
    static constexpr std::size_t kGenBytes = Capacity * sizeof(std::uint64_t);
    static constexpr std::size_t kOccOffset = align_up(kGenOffset + kGenBytes, alignof(bool));
    static constexpr std::size_t kOccBytes = Capacity * sizeof(bool);
    static constexpr std::size_t kFreeOffset =
        align_up(kOccOffset + kOccBytes, alignof(std::size_t));
    static constexpr std::size_t kFreeBytes = Capacity * sizeof(std::size_t);
    static constexpr std::size_t kStorageOffset = align_up(kFreeOffset + kFreeBytes, alignof(T));
    static constexpr std::size_t kStorageBytes = Capacity * sizeof(T);
    static constexpr std::size_t kTotalBytes = kStorageOffset + kStorageBytes;

    // 裸内存 → 活对象指针。launder 一锤定音："这里现在住着一个 T"。
    // 只在"该槽位确有活对象"时才允许调用（get/release/析构都先查了标志）。
    [[nodiscard]] T* object_at(std::size_t index) noexcept {
        return std::launder(reinterpret_cast<T*>(storage_ + index * sizeof(T)));
    }
    [[nodiscard]] const T* object_at(std::size_t index) const noexcept {
        return std::launder(reinterpret_cast<const T*>(storage_ + index * sizeof(T)));
    }

    // mmap 的整块内存起始地址；四个段指针都指向它内部，绝不单独释放。
    std::byte* region_{nullptr};
    // 记账区三兄弟（布局见上）：对象不存在时状态无处安放，只能在外面记。
    std::uint64_t* generations_{nullptr};  // 代际，初始 1（同 Handle 默认代际错开）
    bool* occupied_{nullptr};
    std::size_t* free_slots_{nullptr};
    // 对象存储区：空闲槽位是裸字节，acquire 才 placement new 出对象。
    std::byte* storage_{nullptr};

    std::size_t free_count_{Capacity};
    std::size_t active_count_{0};
};

template <class T, std::size_t Capacity>
class OrderPool2 {
    static_assert(Capacity & (Capacity - 1) == 0, "capacity must be power of 2");

    struct Slots {
        T value;
        int64_t generation;
        bool occupied;
    };

    struct Handle {
        size_t idx;
        int64_t generation;
    };

   public:
    OrderPool2() : slots_(Capacity) {
        for (int i = 0; i < Capacity; i++) {
            free_slots_[i] = Capacity - i - 1;
        }
    }

    OrderPool2(const OrderPool2& pool) = delete;
    OrderPool2& operator=(const OrderPool2& other) = delete;

    OrderPool2(OrderPool2&& pool) = delete;
    OrderPool2& operator=(OrderPool2&& other) = delete;

    template <class... Args>
    std::optional<Handle> acquire(Args&&... args) {
        if (freeCnt == 0) {
            return std::nullopt;
        }

        int idx = free_slots_[--freeCnt];
        slots_[idx].occupied = true;
        slots_[idx].generation++;
        slots_[idx].value = T{std::forward<Args>(args)...};

        return Handle{idx, slots_[idx].generation};
    }

    T* get(const Handle& handle) {
        if (handle.idx >= 0 && handle.idx < Capacity) {
            auto& slot = slots_[handle.idx];
            if (slot.occupied == false || handle.generation != slot.generation) {
                return nullptr;
            }
            return &slot.value;
        }

        return nullptr;
    }

    bool release(const Handle& handle) {
        if (!get(handle)) return false;

        auto& slot = slots_[handle.idx];
        slot.occupied = false;

        free_slots_[freeCnt++] = handle.idx;
        return true;
    }

   private:
    std::vector<Slots> slots_;
    std::array<int, Capacity> free_slots_;
    std::size_t freeCnt{Capacity};
};

template <class T, std::size_t Capacity>
class ObjectPool {
    struct Slot {
        T value;
        std::uint64_t sequence;
        bool occupied;
    };

    struct Handle {
        std::size_t idx;
        std::uint64_t sequence;
    };

   public:
    ObjectPool() : slot_(Capacity) {
        for (int i = 0; i < Capacity; i++) {
            free_slots_[i] = Capacity - i - 1;
        }
    }

    ObjectPool(const ObjectPool& other) = delete;
    ObjectPool& operator=(const ObjectPool& other) = delete;
    ObjectPool(ObjectPool&& other) = delete;
    ObjectPool& operator=(ObjectPool&& other) = delete;

   public:
    template <class... Args>
    std::optional<Handle> acquire(Args&&... args) {
        if (free_count_ == 0) {
            return std::nullopt;
        }

        auto idx = free_slots_[--free_count_];
        auto& slot = slot_[idx];
        slot.sequence++;
        slot.value = T{std::forward<Args>(args)...};
        slot.occupied = true;

        return Handle{idx, slot.sequence};
    }

    T* get(const Handle& handle) {
        if (handle.idx < 0 || handle.idx >= slot_.size()) {
            return nullptr;
        }

        auto& slot = slot_[handle.idx];
        if (slot.sequence != handle.sequence || slot.occupied == false) {
            return nullptr;
        }

        return &slot.value;
    }

    const T* get(const Handle& handle) const noexcept {
        if (handle.idx < 0 || handle.idx >= slot_.size()) {
            return nullptr;
        }

        auto& slot = slot_[handle.idx];
        if (slot.sequence != handle.sequence || slot.occupied == false) {
            return nullptr;
        }

        return &slot.value;
    }

    bool release(const Handle& handle) {
        if (!get(handle)) {
            return false;
        }

        auto& slot = slot_[handle.idx];
        slot.occupied = false;
        free_slots_[free_count_++] = handle.idx;
        return true;
    }

    // template <class... Args>
    // std::optional<Handle> acquire2(Args&&... args) {
    //     if (free_count_ == 0) {
    //         return std::nullopt;
    //     }
    //     auto idx = free_slots_[--free_count_];
    //     auto& slot = slot_[free_slots_[--free_count_]];
    //     slot.value = T{std::forward<Args>(args)...};
    //     return Handle{idx, slot.sequence};
    // }

   private:
    std::vector<Slot> slot_;
    std::array<std::size_t, Capacity> free_slots_;
    std::size_t free_count_{Capacity};
};

template <class T, std::size_t Capacity>
class ObjectPool2 {
    struct Slot {
        T value;
        bool occupied{false};
        std::size_t seq{0};
    };

    struct Handle {
        std::size_t idx;
        std::size_t seq;
    };

    std::vector<Slot> slots_;
    std::array<size_t, Capacity> free_slot;
    std::size_t free_cnt{Capacity};

   public:
    ObjectPool2() : slots_(Capacity) {
        for (auto i = 0; i < Capacity; i++) {
            free_slot[i] = Capacity - i - 1;
        }
    }

    template <class... Args>
    std::optional<Handle> acquire(Args&&... args) {
        if (free_cnt == 0) {
            return std::nullopt;
        }

        auto idx = free_slot[--free_cnt];
        auto& slot = free_slot[idx];
        slot.seq++;
        slot.value = T(std::forward<Args>(args)...);
        slot.occupied = true;

        return Handle{idx, slot.seq};
    }

    T* get(const Handle& handle) {
        if (handle.idx < 0 || handle.idx >= Capacity) {
            return nullptr;
        }

        auto& slot = free_slot[handle.idx];

        if (slot.seq != handle.seq || slot.occupied == false) {
            return nullptr;
        }

        return &slot.value;
    }

    bool release(const Handle& handle) {
        if (!get(handle)) {
            return false;
        }

        auto& slot = free_slot[handle.idx];
        free_slot[free_cnt++] = handle.idx;
        slot.occupied = false;

        return true;
    }
};

template <class T, size_t Capacity>
class ObjectPool3 {
    struct Slot {
        T value;
        size_t seq;
        bool occupied;
    };

    struct Handle {
        size_t idx;
        size_t seq;
    };

   private:
    std::vector<Slot> slots_;
    std::array<size_t, Capacity> free_slot_;
    std::size_t free_cnt{Capacity};

   public:
    ObjectPool3() : slots_(Capacity) {
        for (auto i = 0; i < free_cnt; i++) {
            free_slot_[i] = Capacity - i - 1;
        }
    }

    ObjectPool3(const ObjectPool3& o) = delete;
    ObjectPool3& operator=(const ObjectPool3& o) = delete;

    template <class... Args>
    std::optional<Handle> acquire(Args&&... args) {
        if (free_cnt == 0) {
            return std::nullopt;
        }

        auto idx = free_slot_[--free_cnt];
        auto& slot = slots_[idx];

        slot.value = T(std::forward<Args>(args)...);
        slot.occupied = true;
        slot.seq++;

        return Handle{idx, slot.seq};
    }

    const T* get(const Handle& handle) const {
        if (handle.idx >= Capacity) {
            return nullptr;
        }

        auto& slot = slots_[handle.idx];
        if (slot.occupied == false || slot.seq != handle.seq) {
            return nullptr;
        }

        return &slot.value;
    }

    bool release(const Handle& handle) {
        if (!get(handle)) {
            return false;
        }

        auto& slot = slots_[handle.idx];
        slot.occupied = false;

        free_slot_[free_cnt] = handle.idx;
        free_slot_++;
        return true;
    }
};
