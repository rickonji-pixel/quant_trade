#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

// ============================================================
// 无锁哈希表 · 分阶段路线
//   V1（本文件）：并发 insert / find / erase 全部无锁，但【回收拖到析构】。
//   V2（下一步）：epoch/RCU 内存回收，erase 之后内存可安全复用。
//
// 无锁（lock-free）的含义：任何时刻都保证【系统整体】在推进——
// 某个线程的 CAS 失败，意味着别的线程成功了。它不保证单个线程不被反复
// 推迟（那是 wait-free 的领地），但没有"持锁线程被调度走、全系统停摆"。
//
// V1 的三件设计（后文逐个细讲）：
//   1. 定长桶数组（2 的幂），每桶一条【无锁单链表】，新节点头插；
//   2. 删除用【标记位】（Harris 链表）：先逻辑删除，再尽力物理摘除；
//   3. 摘下来的节点【绝不立刻 delete】——读者可能正停在它上面。
//      这是并发容器最深的水区（详见 erase 注释），V2 用 epoch/RCU 解决。
//
// V1 的三个刻意留白（不是漏洞，是分阶段）：
//   a. 内存回收：退休节点挂 graveyard 链，析构时统一释放；
//   b. 并发 insert 同一个 key 可能都成功（查重与插入不是同一个原子步）；
//   c. 不提供 size()——全局计数是竞争热点，需要分段计数。
//
// 使用约束：析构时不得有任何并发访问（与 std::unordered_map 相同）。
// ============================================================

template <class K, class V, std::size_t BucketCount = 64>
class LockFreeHashMap {
    static_assert(
        BucketCount > 0 && (BucketCount & (BucketCount - 1)) == 0,
        "bucket count must be a power of two"
    );

    struct Node {
        K key;
        V value;
        // 主链指针，低位 = 【本节点】的逻辑删除标记。
        // 标记必须和指针合成同一个原子字：若拆成两个变量，
        // "打标记"和"改链"两步之间会被别的线程插进来，链表会错乱。
        //
        // 具体长相（打包规则见下方"打包/解包"注释）：
        //   节点 A 未删、后继是 B：A.next = 0x...0（= B 的地址，低位 0）
        //   节点 A 已逻辑删除、后继仍是 B：A.next = 0x...1（= B 的地址，低位 1）
        // 遍历者看低位就知道"要不要跳过 A"，看高位就知道"下一站去哪"。
        std::atomic<std::uintptr_t> next{0};
        // 退休链指针。不能复用 next 串退休链：读者靠 next 的标记位判断
        // "我已删除、跳过我"，覆盖 next 等于撕掉墓碑，读者会跟进退休链。
        std::uintptr_t grave_next{0};
    };

    static constexpr std::uintptr_t kMark = 1;

    // ---- 打包/解包（tagged pointer，标记指针）----
    // 为什么要来回转：next 一个原子字要同时装两样东西——"后继指针"和
    // "我是否已逻辑删除"。做法：把指针【转成整数】，借用最低位当标记位，
    // 指针本身放在高位。这就是 tagged pointer，Linux 内核里大量使用。
    //
    // 为什么最低位是空闲的：Node 由 new 分配，C++ 保证返回地址至少按
    // alignof(Node) 对齐（≥ 8 字节），二进制末 3 位恒为 0——
    // 借走 1 位不会丢失任何地址信息，还回去时清零即可。
    //
    // 记法：一个"指针字" = [指针高位 | 标记位(0/1)]，下面 X 表示某个节点指针：
    //   pack_node(X)   指针 → 整数字（低位 0）      pack_node(X)   = 0x..0
    //   mark(w)        整数字 → 打上标记（低位 1）  mark(0x..0)    = 0x..1
    //   is_marked(w)   这个字带标记吗？             is_marked(0x..1) = true
    //   to_node(w)     整数字 → 还原节点指针        to_node(0x..1)  = X
    //   to_raw(w)      整数字 → 抹掉标记的纯指针字  to_raw(0x..1)   = 0x..0
    //
    // 这些转换全部是零开销的（编译后就是与/或一条指令，不碰任何对象），
    // 也不是 C++ 里 UB 的"指针乱转"：uintptr_t 是标准保证能存下指针的整数。
    static std::uintptr_t pack_node(Node* node) noexcept {
        // 把地址"当作"整数看待，只为让低位可被标记；数值不变。
        return reinterpret_cast<std::uintptr_t>(node);
    }

    static std::uintptr_t pack_node2(Node* node) noexcept {
        return reinterpret_cast<std::uintptr_t>(node);
    }

    static Node* to_node(std::uintptr_t raw) noexcept {
        // &~kMark：把最低位清零（去掉墓碑标记），还原出合法指针。
        return reinterpret_cast<Node*>(raw & ~kMark);
    }
    static bool is_marked(std::uintptr_t raw) noexcept {
        // 只看最低位：1 = 该节点已被逻辑删除（立了墓碑）。
        return (raw & kMark) != 0;
    }
    static std::uintptr_t mark(std::uintptr_t raw) noexcept {
        // |= kMark：低位写 1，指针部分原封不动。
        return raw | kMark;
    }
    // 从"带标记的字"里取出纯指针部分（等价 to_node 后再 pack_node，
    // 但保留整数形态，方便直接存回 atomic<uintptr_t>）。
    static std::uintptr_t to_raw(std::uintptr_t raw) noexcept { return raw & ~kMark; }

   public:
    LockFreeHashMap() = default;
    LockFreeHashMap(const LockFreeHashMap&) = delete;
    LockFreeHashMap& operator=(const LockFreeHashMap&) = delete;

    // V1 的回收就在这一刻：主链上的节点（含没来得及摘除的墓碑）+ 退休链。
    // 要求析构时无并发访问，否则读到一半的指针会被 delete 掉。
    ~LockFreeHashMap() {
        for (auto& head : heads_) {
            auto* node = to_node(head.load(std::memory_order_relaxed));
            while (node) {
                auto* next = to_node(node->next.load(std::memory_order_relaxed));
                delete node;
                node = next;
            }
        }
        auto* grave = to_node(graveyard_.load(std::memory_order_relaxed));
        while (grave) {
            auto* next = to_node(grave->grave_next);
            delete grave;
            grave = next;
        }
    }

    // 插入键值对；key 已存在（且未被标删）时返回 false，不覆盖旧值。
    // 为什么头插：只需 CAS 桶头一个位置；中间插要维护前驱，
    // 而前驱随时可能被别的线程摘走——前驱失效是无锁链表的经典难题。
    [[nodiscard]] bool insert(const K& key, const V& value) {
        auto& head = heads_[get_bucket(key)];

        // 查重：跳过已标删的墓碑。注意这一步和下面的头插不是原子一体，
        // 两个线程同时插同一个 key 可能都成功（留白 b）。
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
            // release 发布：CAS 成功后，别的线程 acquire 读到 head，
            // 才能看到 fresh 里写好的 key/value（futex 那套 acq/rel 配对）。
            if (head.compare_exchange_weak(
                    old, pack_node(fresh), std::memory_order_release, std::memory_order_relaxed
                )) {
                return true;
            }
            // CAS 失败：old 已被更新成最新表头，重挂 next 再试。
        }
    }

    // 查找 key，返回值的指针；找不到返回 nullptr。
    // V1 里这个指针是安全的——节点永不释放。V2 引入回收后必须改成返回拷贝、
    // 或由 epoch 保护（"引用"必须先声明"我在读"才能拿到）。
    // 这正是内存回收问题会波及 API 设计的证据。
    [[nodiscard]] const V* find(const K& key) const {
        for (auto raw = heads_[get_bucket(key)].load(std::memory_order_acquire); raw != 0;) {
            auto* node = to_node(raw);
            const auto next_raw = node->next.load(std::memory_order_acquire);
            if (!is_marked(next_raw) && node->key == key) {
                return &node->value;
            }
            raw = to_raw(next_raw);
        }
        return nullptr;
    }

    // 删除 key。两步走：
    //   ① 标记（逻辑删除）：在它的 next 低位打标记，遍历从此跳过它；
    //   ② 物理摘除（尽力而为）：把前驱的指针摘过它。失败没关系，
    //      墓碑会被后续遍历跳过，别的线程删除时也会顺手帮摘（helping）。
    // 最重要的一句：摘下来的节点【绝不立刻 delete】。
    //   读者可能正停在它身上（刚从 head 走到它，还没读它的 next），
    //   立刻 delete 就是读者脚下抽板——它读到已释放内存，轻则垃圾数据，
    //   重则 ABA/崩溃。谁能安全释放？等所有【正在读】的线程都离开
    //   链表之后。这就是 V2 的 epoch/RCU 要回答的问题。
    [[nodiscard]] bool erase(const K& key) {
        auto& head = heads_[get_bucket(key)];
        for (;;) {
            // 外层循环 = 整条链重扫。每次重扫都从桶头重新走
            // （前驱可能早已失效，不能跨重试复用）。
            std::uintptr_t prev_raw = head.load(std::memory_order_acquire);
            Node* prev_node = to_node(prev_raw);
            // prev_link = "前驱身上那个指向 cur 的指针字段"的地址：
            //   前驱是桶头时 → &head（桶头本身就是那个指针字段）
            //   前驱是节点时 → &前驱->next
            // 有了它，摘链统一成"改 *prev_link"一条 CAS，
            // 不用为"删的是不是第一个节点"写两套代码。
            auto* prev_link = prev_node ? &prev_node->next : &head;
            auto cur_raw = to_raw(prev_link->load(std::memory_order_acquire));
            // 内层循环 = 沿链找目标，顺手帮别人拆墓碑。
            for (;;) {
                auto* cur = to_node(cur_raw);
                if (!cur) {
                    return false;  // 走到链尾也没找到
                }
                const auto next_raw = cur->next.load(std::memory_order_acquire);

                if (is_marked(next_raw)) {
                    // cur 是别人留下的墓碑：帮忙物理摘除（拆墓碑），
                    // 成功就退休它——摘除者负责退休，保证恰被退休一次。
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
                    break;  // 前驱处有并发变化，回外层重扫
                }

                if (cur->key == key) {
                    // ① 逻辑删除：标记与指针一次 CAS 原子完成。
                    if (!cur->next.compare_exchange_strong(
                            next_raw,
                            mark(next_raw),
                            std::memory_order_acq_rel,
                            std::memory_order_relaxed
                        )) {
                        break;  // next 被并发改动，回外层重扫
                    }
                    // ② 物理摘除，尽力而为。
                    if (prev_link->compare_exchange_strong(
                            cur_raw,
                            to_raw(next_raw),
                            std::memory_order_release,
                            std::memory_order_relaxed
                        )) {
                        retire(cur);  // 只有真正摘下链的那一刻才退休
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

    // 退休：挂到 graveyard 链，析构统一释放（V2 将换成 epoch/RCU 批量回收）。
    // 由物理摘除成功的线程恰好调用一次（见 erase 的两个 retire 调用点）。
    void retire(Node* node) noexcept {
        auto old = graveyard_.load(std::memory_order_relaxed);
        for (;;) {
            node->grave_next = old;
            if (graveyard_.compare_exchange_weak(
                    old, pack_node(node), std::memory_order_release, std::memory_order_relaxed
                )) {
                return;
            }
        }
    }

    // 桶头数组，元素是指针字（格式同 Node::next，但桶头永远不带标记——
    // 标记只打在【节点的 next】上，表示"该节点已删"）。
    // 统一用 uintptr_t 而不是 Node*，是为了和 next 共用同一套打包/解包函数。
    std::array<std::atomic<std::uintptr_t>, BucketCount> heads_{};
    // 退休链头（Treiber 栈）：物理摘下的节点用 grave_next 串成单链，
    // 等 V2 的 epoch/RCU 批量回收（V1 只在析构时统一释放）。
    std::atomic<std::uintptr_t> graveyard_{0};
};
