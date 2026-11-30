#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <type_traits>

// ============================================================
// 多生产者 · 单消费者（MPSC）有界环形队列
// —— SpscQueue 的直接推广：存储形态一模一样（定长 std::array 连续槽位、
//    单调票号 & slot_mask 进槽、零链式节点、运行期零分配），
//    唯一多出来的难题是：write_index_ 的"单写者"假设没了。
//
// 两个生产者同时 push 会抢同一个槽位。解法：把"抢槽位"和"写数据"
// 拆成两步——
//   ① 抢票（claim）：CAS 从 claim_index_ 领票 t，票号即槽位 t&mask 的
//      独占权，一票只归一人；
//   ② 写数据 + 挂牌：items_[t&mask] = msg; 然后 ready_[t&mask] = true。
// 消费者严格按票号顺序消费：ready 为真 = 到货，拷走后清牌、推进票号。
//
// 三条不变量（正确性全部由它们托底）：
//   I1 满员判定在抢票【之前】：ticket - consumed < SlotCount 成立才抢。
//      这保证两件事：slot t&mask 上一圈的数据已被消费拷走（可覆写）；
//      满则不发号（绝不留洞，见 push 里的注释）。
//   I2 票号独占：票 t 被消费之前，槽位归领到它的生产者独占，
//      任何别的生产者的写都踩不进来。
//   I3 复用顺序：消费者按票号推进，槽位只在"上一圈同位票被消费后"
//      才进入下一圈复用。
//
// 与 SpscQueue 的语义差异（调用方须知）：
//   push 返回 false = 严格满：没发号、无任何副作用，重试即可；
//   pop  返回 false = "此刻没有【完整】消息"：可能真没消息，也可能是
//   头票的生产者还在写（已领票未挂牌）。消费必须按票号顺序（否则 I3
//   被乱序破坏），所以"队头阻塞"是环形复用的固有代价。把 false 当
//   "稍后重试"即可——消息不会丢、不会重、也不会乱序。
// ============================================================

// ---- 内存序一览（为什么是这几个序）----
//   抢票 CAS .............. acq_rel（必须含 acquire，见 push 内注释）
//   写 items_ 后 ready=true  release（数据发布，与消费端 acquire 配对）
//   消费端 ready.load ....... acquire（看到 true 才读 items_）
//   消费端 ready=false ...... relaxed（只有消费端自己读它）
//   消费端 consume_index_++  release（"槽位可以让给下一圈"的许可）
//   抢票前 consume_index_ 读  acquire（看见"已消费"才敢覆写）
// 两条 release/acquire 链首尾相接成环：写→读→覆写，见文件尾的论证。
template <class Message, std::size_t SlotCount>
class MpscQueue {
    static_assert(SlotCount > 1);
    static_assert(std::is_trivially_copyable_v<Message>);
    static_assert(std::atomic<std::size_t>::is_always_lock_free);
    static_assert(std::atomic<bool>::is_always_lock_free);
    static_assert((SlotCount & (SlotCount - 1)) == 0, "slot cnt must be power of two");

    static constexpr std::size_t cache_line_size = 128;
    static constexpr std::size_t slot_mask = SlotCount - 1;

    std::array<Message, SlotCount> items_{};
    // 每票一张"到货牌"：true = 该槽位有【完整】消息待消费。
    // 和 items_ 分成两个数组：数据与标志各聚一块，少互相弹射缓存行。
    std::array<std::atomic<bool>, SlotCount> ready_{};
    // 下一张待发票号。所有生产者都在这一个变量上 CAS——热点缓存行。
    alignas(cache_line_size) std::atomic<std::size_t> claim_index_{0};
    // 已消费票号。只有消费者写（无需 CAS），生产者只读。
    alignas(cache_line_size) std::atomic<std::size_t> consume_index_{0};

   public:
    MpscQueue() = default;
    MpscQueue(const MpscQueue&) = delete;
    MpscQueue& operator=(const MpscQueue&) = delete;

    bool push(const Message& msg) {
        std::size_t ticket;
        for (;;) {
            ticket = claim_index_.load(std::memory_order_relaxed);

            // ---- 满员判定（I1），必须在抢票之前 ----
            // ticket - consumed 用无符号减法：单调计数器即便回绕也正确
            // （同 SpscQueue 里 write - read 的写法）。
            const auto consumed = consume_index_.load(std::memory_order_acquire);
            if (ticket - consumed >= SlotCount) {
                return false;  // 严格满：没发号、无副作用
            }

            // 抢票。成功后槽位 ticket & slot_mask 归我独占（I2）。
            // 为什么必须有 acquire 半边：items_ 的写绝不能被重排到
            // 这个 CAS 之前。假如提前了：我的 CAS 失败（票被别人抢走），
            // 但我那笔写已经落到同一个槽位里——踩坏了别人的在售消息。
            // acquire 保证后续写老老实实排在抢票成功之后。
            // release 半边这里其实没人消费（消费者不读 claim_index_），
            // 留着只是让"发号"整体有序、推理省事。
            if (claim_index_.compare_exchange_weak(
                    ticket, ticket + 1, std::memory_order_acq_rel, std::memory_order_relaxed
                )) {
                break;
            }
            // CAS 失败：ticket 已被刷新成最新票号，回炉重查满员再抢。
        }

        // 票在手，这个槽位没人跟我抢（I2），放心写。
        items_[ticket & slot_mask] = msg;
        // 挂牌（release）：与消费者的 ready.load(acquire) 配对——
        // 消费者看到 true，就一定看得到上面那笔 msg 写完的版本。
        ready_[ticket & slot_mask].store(true, std::memory_order_release);
        return true;
    }

    bool pop(Message& msg) {
        // 单消费者：consume_index_ 只有我写，读自己的变量 relaxed 即可。
        const std::size_t ticket = consume_index_.load(std::memory_order_relaxed);

        // 到货检查。false 有两种可能：这张票还没人领（真没消息），或
        // 领了还在写（队头阻塞）——统一按"稍后重试"返回，见文件头注释。
        if (!ready_[ticket & slot_mask].load(std::memory_order_acquire)) {
            return false;
        }

        msg = items_[ticket & slot_mask];

        // 清牌（relaxed）：ready 的 false 只有消费者自己会读（生产者
        // 只写 true），同线程顺序足够，不需要额外的序。
        // 清牌必须排在【拷贝之后、推进之前】：下一圈生产者要看到
        // consume_index_++ 才敢覆写这个槽、才敢再挂 true，而 ++ 是
        // release、清牌排在它之前——于是"清牌 happens-before 下一圈
        // true"，新牌子绝不会被这手清牌吞掉。
        ready_[ticket & slot_mask].store(false, std::memory_order_relaxed);

        // 推进（release）：向生产者宣告"ticket 的数据我拷完了，槽位
        // 可以让给下一圈了"。与抢票前的 acquire 读配对（I3）。
        consume_index_.store(ticket + 1, std::memory_order_release);
        return true;
    }
};

// ---- 收尾：为什么这样是正确的 ----
//
// 1. 无数据竞争（happens-before 两条链，首尾相接）：
//    写→读：  items_[i] = msg →(程序序)→ ready[i]=true (release)
//             ready[i](acquire) 读到 true →(同步)→ msg = items_[i]
//    读→覆写：msg = items_[i] →(程序序)→ ready[i]=false
//             →(程序序)→ consume_index_++ (release)
//             抢票前 consume_index_ (acquire) 读到 ++ →(同步)→ 覆写 items_[i]
//    每个环节都有 release/acquire 配对，"写、读、覆写"永不交叠。
//
// 2. 清牌不会吞掉下一圈的 true（ABA 的一个变种）：
//    下一圈的 true 只能在看到 consume_index_++ 之后写入，而 ++ 是
//    release 且排在清牌之后——清牌 happens-before 下一圈 true，顺序铁定。
//
// 3. 恰好一次：票号经 CAS 独占发给唯一生产者（不重）；消费者按票号
//    推进、每票只消费一次（不漏）。丢消息不存在：票没消费，
//    consume_index_ 就不动，槽位不会复用，消息只是"还没到货"。
//
// ---- 代价与替代 ----
// claim_index_ 是全部生产者的热点缓存行（每 push 一次 CAS，生产者越多
// 争用越狠）；items_/ready_ 相邻槽位共享缓存行，并排写会 false sharing。
// 要榨吞吐的进阶方案：每生产者本地攒批再汇入、Vyukov MPMC（每槽一个
// sequence 号取代 ready 数组）、LMAX Disruptor（预分配序号 + 栅栏）。
// 本文件的目标是"正确 + 可读"，接口与 SpscQueue 完全一致，可直接替换。
