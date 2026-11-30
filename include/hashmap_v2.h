#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

// ============================================================
// 无锁哈希表 V2 · epoch/RCU 内存回收版
//   V1（hashmap.h）：并发无锁，但【回收拖到析构】；find 返回内部指针。
//   V2（本文件）：erase 摘下的节点经过"两代宽限"后真正 delete，内存随用随还。
//
// V2 回答的就是 V1 erase 注释里的问题："谁能安全释放？
// 等所有【正在读】的线程都离开链表之后。" 拆成三个部件：
//
//   1. 读者登记（pin/unpin）：每个操作（insert/find/erase）开头声明
//      "我进来了，登记当前的代"，结束时声明"我走了"。
//   2. 全局代 global_epoch_：只增不减的计数器。想推进一代，
//      必须【所有在线读者都已登记在当前代】——这就是宽限期
//      （Linux 内核 synchronize_rcu() 干的是同一件事）。
//   3. 两代宽限：节点在第 R 代退休，等全局代到 R+2 才真正 delete。
//      为什么是两代不是一代，见 try_advance 的注释。
//
// 顺带关掉的坑：V1 说"节点永不复用所以免疫 ABA"。V2 节点会被 delete，
// 理论上 malloc 可能把同一地址还回来——但只要【临界区全程 pin】，
// 任何可能握着旧指针的线程都会被代机制观测到（它没走完，代就推不动），
// 节点不可能在它眼皮底下被释放再复用。ABA 的口子是被"代"堵上的。
//
// API 因回收而变（V1 注释预告过的"回收波及 API 设计"）：
//   V1 find 返回 const V*——节点永不释放所以指针安全；
//   V2 节点会被回收，指针出了函数就可能悬空，所以 find 改为【拷贝返回】。
//   若要持有"引用"跨多次调用，就得提供带 Guard 的访问接口（本文件未做）。
//
// V2 的代价（相比 V1）：
//   每次操作多一次读者登记（两三个原子写）+ 回收时扫描登记表；
//   回收不即时：节点要熬过两代才释放；
//   有线程长期停在临界区里不走，代就推不动，回收整体停摆（EBR 通病）。
//
// 仍然留白：
//   a. 并发 insert 同一个 key 可能都成功（查重与插入不是同一原子步，同 V1）；
//   b. 不提供 size()（全局计数是竞争热点，同 V1）；
//   c. 退休链按线程分桶，某线程退休完就长期不进场，它名下的退休链
//      要等它下次进临界区或表析构才释放；
//   d. 每线程每表占一个登记槽，槽位终身不摘，线程数有上限 kMaxThreads
//      （教学简化；生产代码用 thread_local Participant + 注册表）。
//
// 使用约束：析构时不得有任何并发访问（与 std::unordered_map 相同）。
// ============================================================

template <class K, class V, std::size_t BucketCount = 64>
class LockFreeHashMapV2 {
    static_assert(
        BucketCount > 0 && (BucketCount & (BucketCount - 1)) == 0,
        "bucket count must be a power of two"
    );

    struct Node {
        K key;
        V value;
        // 主链指针，低位 = 本节点的逻辑删除标记（tagged pointer，同 V1）。
        std::atomic<std::uintptr_t> next{0};
        // 退休链指针。V2 里退休链是【本线程私有】的（见 retire），
        // 不参与任何跨线程 CAS，所以用裸指针即可，不需要原子/标记位。
        Node* grave_next{nullptr};
        // 退休时读到的全局代。等"当前代 >= retire_epoch + 2"才允许 delete。
        std::uint64_t retire_epoch{0};
    };

    static constexpr std::uintptr_t kMark = 1;

    // ---- 打包/解包（tagged pointer，同 V1 的速查表）----
    //   pack_node(X)   指针 → 整数字（低位 0）
    //   mark(w)        整数字 → 打上标记（低位 1）
    //   is_marked(w)   这个字带标记吗？
    //   to_node(w)     整数字 → 还原节点指针（顺手抹标记）
    //   to_raw(w)      整数字 → 抹掉标记的纯指针字
    // 指针↔整数往返是标准保证的（uintptr_t 足够装下指针），见 V1 的长注释。
    static std::uintptr_t pack_node(Node* node) noexcept {
        return reinterpret_cast<std::uintptr_t>(node);
    }
    static Node* to_node(std::uintptr_t raw) noexcept {
        return reinterpret_cast<Node*>(raw & ~kMark);
    }
    static bool is_marked(std::uintptr_t raw) noexcept {
        return (raw & kMark) != 0;
    }
    static std::uintptr_t mark(std::uintptr_t raw) noexcept {
        return raw | kMark;
    }
    static std::uintptr_t to_raw(std::uintptr_t raw) noexcept {
        return raw & ~kMark;
    }

    // ============================================================
    // 读者登记（epoch 机制的核心）
    //
    // 不变量（一切正确性从它推出）：
    //   在全局代为 g 的任一时刻，每个【已登记读者】的登记值 >= g-1。
    //   （try_advance 的推进条件正是靠它维持。）
    //
    // 于是"第 R 代退休的节点何时能删"就有了判据：
    //   节点在第 R 代被摘链，任何可能握着它指针的线程，必定在摘链前
    //   就进了临界区，登记值 <= R。等全局代到 R+2 时，由不变量，
    //   在线读者登记值都 >= R+1——登记值 <= R 的读者一个不剩，
    //   没人可能还停在那个节点上，delete 安全。
    // ============================================================
    struct alignas(64) Participant {  // 64 字节对齐：各线程写自己的槽，别互相踩缓存行
        std::atomic<bool> claimed{false};        // 槽位已被哪个线程认领
        std::atomic<std::uint64_t> epoch{kIdle}; // kIdle=未在临界区；否则=进临界区时的全局代
        Node* limbo{nullptr};                    // 本线程的退休链头（只有归属线程摸它）
        std::size_t limbo_count{0};
    };
    static constexpr std::uint64_t kIdle = std::numeric_limits<std::uint64_t>::max();
    static constexpr std::size_t kMaxThreads = 64;
    // 退休满这么多条就试着推进一次代；不满则只在 unpin 时顺手推进/收割。
    static constexpr std::size_t kAdvanceThreshold = 64;

    // 每个表实例一个"代号"。新表即使恰好分配在旧表的同一地址，
    // 代号也不同，线程的 thread_local 缓存不会错认新表（详见 my_slot）。
    static inline std::atomic<std::uint64_t> generation_source{1};

   public:
    LockFreeHashMapV2() = default;
    LockFreeHashMapV2(const LockFreeHashMapV2&) = delete;
    LockFreeHashMapV2& operator=(const LockFreeHashMapV2&) = delete;

    // 全部释放：主链（含没来得及摘的墓碑）+ 每个线程的退休链。
    // 要求析构时无并发访问（同 V1）。
    ~LockFreeHashMapV2() {
        for (auto& head : heads_) {
            auto* node = to_node(head.load(std::memory_order_relaxed));
            while (node) {
                auto* next = to_node(node->next.load(std::memory_order_relaxed));
                delete node;
                node = next;
            }
        }
        for (auto& slot : slots_) {
            Node* node = slot.limbo;
            while (node) {
                Node* next = node->grave_next;
                delete node;
                node = next;
            }
        }
    }

    // 插入键值对；key 已存在（且未被标删）时返回 false，不覆盖旧值。
    // 与 V1 相同：头插 + 只 CAS 桶头。整个操作期间持有读者登记。
    [[nodiscard]] bool insert(const K& key, const V& value) {
        Guard guard(*this);
        auto& head = heads_[get_bucket(key)];

        // 查重（与头插非原子一体，两个线程同时插同 key 可能都成功，留白 a）。
        for (auto raw = head.load(std::memory_order_acquire); raw != 0;) {
            auto* node = to_node(raw);
            const auto next_raw = node->next.load(std::memory_order_acquire);
            if (!is_marked(next_raw) && node->key == key) {
                return false;
            }
            raw = to_raw(next_raw);
        }

        auto* fresh = new Node{key, value};
        auto old = head.load(std::memory_order_relaxed);
        for (;;) {
            fresh->next.store(old, std::memory_order_relaxed);
            // release 发布 key/value（acq/rel 配对，同 V1）。
            if (head.compare_exchange_weak(
                    old, pack_node(fresh), std::memory_order_release, std::memory_order_relaxed
                )) {
                return true;
            }
        }
    }

    // 查找 key，拷贝返回值；找不到返回空。
    // 为什么不像 V1 那样返回 const V*：V2 的节点会被回收，
    // 指针一旦出了临界区就可能悬空。拷贝是回收版最诚实的 API。
    // 代价：V 须可拷贝；要零拷贝就得引入"带 Guard 的引用"接口（未做）。
    [[nodiscard]] std::optional<V> find(const K& key) const {
        Guard guard(*this);
        for (auto raw = heads_[get_bucket(key)].load(std::memory_order_acquire); raw != 0;) {
            auto* node = to_node(raw);
            const auto next_raw = node->next.load(std::memory_order_acquire);
            if (!is_marked(next_raw) && node->key == key) {
                return node->value;  // 在临界区内拷贝，安全
            }
            raw = to_raw(next_raw);
        }
        return std::nullopt;
    }

    // 删除 key。两步走同 V1（①标记逻辑删除 ②尽力物理摘除 + helping）；
    // 区别只在最后一步：摘下的节点进【本线程的退休链】，由代机制决定何时 delete。
    [[nodiscard]] bool erase(const K& key) {
        Guard guard(*this);
        auto& head = heads_[get_bucket(key)];
        for (;;) {
            // prev_link = "前驱身上那个指向 cur 的指针字段"的地址，从 &head 出发。
            // 桶头本身就是指向第一个节点的指针字段，所以起步即"前驱是桶头"，
            // 第一个节点会作为 cur 进入检查循环——不能从 head->next 起步，
            // 否则第一个节点永远轮不到被删（本文件早期版本犯过这个错）。
            auto* prev_link = &head;
            auto cur_raw = to_raw(head.load(std::memory_order_acquire));
            for (;;) {
                auto* cur = to_node(cur_raw);
                if (!cur) {
                    return false;
                }
                auto next_raw = cur->next.load(std::memory_order_acquire);

                if (is_marked(next_raw)) {
                    // 帮别人拆墓碑；摘除者负责退休，恰被退休一次。
                    if (prev_link->compare_exchange_strong(
                            cur_raw,
                            to_raw(next_raw),
                            std::memory_order_release,
                            std::memory_order_relaxed
                        )) {
                        retire(cur);
                        cur_raw = to_raw(next_raw);
                        continue;
                    }
                    break;
                }

                if (cur->key == key) {
                    // ① 逻辑删除：标记与指针一次 CAS 原子完成。
                    if (!cur->next.compare_exchange_strong(
                            next_raw,
                            mark(next_raw),
                            std::memory_order_acq_rel,
                            std::memory_order_relaxed
                        )) {
                        break;
                    }
                    // ② 物理摘除，尽力而为。
                    if (prev_link->compare_exchange_strong(
                            cur_raw,
                            to_raw(next_raw),
                            std::memory_order_release,
                            std::memory_order_relaxed
                        )) {
                        retire(cur);
                    }
                    return true;
                }

                prev_link = &cur->next;
                cur_raw = next_raw;
            }
        }
    }

   private:
    std::size_t get_bucket(const K& key) const noexcept {
        return std::hash<K>{}(key) & (BucketCount - 1);
    }

    // ---- 读者登记 ----
    // 取本线程在本表的登记槽。快路径一次指针比较；慢路径认领一个空槽。
    // thread_local 缓存带上代号：旧表销毁、新表恰好占同一地址时，
    // 代号不同 → 缓存失效 → 走认领流程，不会两个线程错用同一个槽。
    Participant& my_slot() const {
        struct Cache {
            const void* map;
            std::uint64_t generation;
            std::size_t index;
        };
        thread_local Cache cache{nullptr, 0, 0};
        if (cache.map == this && cache.generation == generation_) {
            return slots_[cache.index];
        }
        for (std::size_t i = 0; i < kMaxThreads; ++i) {
            bool expected = false;
            if (slots_[i].claimed.compare_exchange_strong(
                    expected, true, std::memory_order_acq_rel
                )) {
                cache = {this, generation_, i};
                return slots_[i];
            }
        }
        throw std::runtime_error("lock-free hashmap: too many threads");
    }

    // 进临界区：把当前的代登记进自己的槽。
    // 为什么整套登记机制统一用 seq_cst（而不是 acq/rel）：
    // 正确性证明需要一条跨线程的可见性链——"摘链(前一个线程) → 它的'我走了'
    // 登记 → 推进者的检查 → 我的登记 → 我之后的数据读取"，每一环都要
    // 建立 happens-before。全部 seq_cst 时这些环自动闭合（单一全序）；
    // 换 acq/rel 要逐环手工补 fence 证明，教学版不值得。每次操作就多两三个
    // 原子写，代价可控。
    Participant& pin() const noexcept {
        auto& slot = my_slot();
        slot.epoch.store(
            global_epoch_.load(std::memory_order_seq_cst), std::memory_order_seq_cst
        );
        return slot;
    }

    // 出临界区：登记 kIdle（比任何代都大，推进检查永远放行空闲线程）。
    // 顺手做两件事：试着推进代、收割自己退休链里熬够两代的节点。
    // 放在这里而不是只放 retire：纯删除后不再进场的线程，
    // 也能在最后一次 unpin 里把大部分退休链清掉（留白 c 是剩下的边角）。
    void unpin(Participant& slot) const noexcept {
        slot.epoch.store(kIdle, std::memory_order_seq_cst);
        if (slot.limbo) {
            try_advance();
            drain(slot);
        }
    }

    // RAII 登记：一个作用域 = 一次临界区。三个公共操作共用。
    struct Guard {
        explicit Guard(const LockFreeHashMapV2& map) noexcept : map_(&map), slot_(&map.pin()) {}
        ~Guard() { map_->unpin(*slot_); }
        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;

       private:
        const LockFreeHashMapV2* map_;
        Participant* slot_;
    };

    // 退休：挂到【本线程自己的】退休链。
    // 为什么不用 V1 那个跨线程共享的 Treiber 墓地栈：
    //   共享栈的 push/pop 都是热点 CAS，而且它的节点复用会带来 ABA（V1 讲过）；
    //   按线程分桶后，push 是纯线程本地写，零竞争、零 CAS。
    //   代价是收割只能由归属线程做（留白 c）。
    // 由物理摘除成功的线程恰好调用一次（erase 的两个 retire 调用点）。
    // 只会在临界区内被调用，所以直接取本线程的槽（快路径一次指针比较）。
    void retire(Node* node) const noexcept {
        auto& slot = my_slot();
        node->retire_epoch = global_epoch_.load(std::memory_order_seq_cst);
        node->grave_next = slot.limbo;
        slot.limbo = node;
        if (++slot.limbo_count >= kAdvanceThreshold) {
            try_advance();
            drain(slot);
        }
    }

    // 试着把全局代推进一代。条件：所有槽的登记值 >= 当前代 e。
    //   ——登记值 < e 的槽，说明有读者停在旧代还没走，它的宽限期没满。
    // 为什么"两代宽限"要这个条件配合：
    //   推进 e→e+1 保证：登记值 <= e-1 的读者全部离开了；
    //   于是节点在第 R 代退休，要到 R+2 才有"登记值 <= R 的读者全走光"，
    //   所以 retire_epoch <= 当前代-2 才可删（drain 的判据）。
    // CAS 失败（别人先推进了）无所谓，下次再说——推进本身就是尽力而为。
    void try_advance() const noexcept {
        const auto e = global_epoch_.load(std::memory_order_seq_cst);
        for (const auto& slot : slots_) {
            if (slot.epoch.load(std::memory_order_seq_cst) < e) {
                return;
            }
        }
        auto expected = e;
        (void)global_epoch_.compare_exchange_strong(
            expected, e + 1, std::memory_order_seq_cst
        );
    }

    // 收割：从自己的退休链头开始，把熬过两代宽限的节点真正 delete。
    // 只扫链头一段就停：同一线程退休的节点代数单调不减，
    // 链头够老就删、遇到不够老的就停，摊还 O(被删数)。
    void drain(Participant& slot) const noexcept {
        const auto g = global_epoch_.load(std::memory_order_seq_cst);
        while (slot.limbo && slot.limbo->retire_epoch + 2 <= g) {
            Node* node = slot.limbo;
            slot.limbo = node->grave_next;
            delete node;
            --slot.limbo_count;
        }
    }

    // 桶头数组（格式同 V1：uintptr_t 指针字，桶头永不带标记）。
    std::array<std::atomic<std::uintptr_t>, BucketCount> heads_{};
    // 读者登记表：每线程一槽，槽位认领后终身不摘（留白 d）。
    mutable std::array<Participant, kMaxThreads> slots_{};
    // 全局代：只增不减。推进它 = 完成一次宽限期。
    mutable std::atomic<std::uint64_t> global_epoch_{0};
    // 本表代号，用于 thread_local 缓存防错认（见 my_slot）。
    const std::uint64_t generation_{generation_source.fetch_add(1, std::memory_order_relaxed)};
};
