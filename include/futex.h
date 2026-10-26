#pragma once

#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>

// class FutexMutex {
//     static constexpr int FREE = 0;
//     static constexpr int LOCKED = 1;
//     static constexpr int SPINCNT = 100;

//     std::atomic<int> state_{FREE};

//     long futex_call(int op, int val) {
//         // return syscall(SYS_futex, (int*)&state_, op | FUTEX_PRIVATE_FLAG, val, nullptr,
//         nullptr,
//         // 0);
//         return 0;
//     }

//     static void cpu_pause() {
//         //__builtin_ia32_pause();
//     }

//    public:
//     void lock() {
//         int expected = FREE;

//         for (int i = 0; i < SPINCNT; i++) {
//             if (state_.compare_exchange_weak(expected, LOCKED)) {
//                 return;
//             }
//             expected = FREE;
//             cpu_pause();
//         }

//         while (true) {
//             futex_call(FUTEX_WAIT, LOCKED);
//             expected = FREE;
//             if (state_.compare_exchange_weak(expected, LOCKED)) {
//                 return;
//             }
//         }
//     }

//     void unlock() {
//         state_.exchange(FREE, std::memory_order_release);
//         futex_call(FUTEX_WAKE, 1);
//     }
// };

// // ============================================================
// // 改进版（上面的 FutexMutex 保持原样）。
// // 对原版评审问题的修正：
// //   1. FUTEX_WAIT 的等值条件用"仍是锁定态才睡"，修正原版 LOCK 未定义的错误；
// //   2. 处理 EINTR（重新入睡）/ EAGAIN（等值条件已不成立，回去抢锁）；
// //   3. 三状态 0/1/2（Drepper《Futexes Are Tricky》）：无等待者时 unlock
// //      不发 FUTEX_WAKE，无竞争的加/解锁全程 0 次系统调用；
// //   4. 内存序显式化：抢锁 acquire、放锁 release；
// //   5. 禁用拷贝/移动；自旋段用 weak（配合重试），阻塞段用 strong（避免虚假失败多睡一次）。
// // ============================================================
// class FutexMutexV2 {
//    public:
//     // 0=空闲；1=锁定且无人等待；2=锁定且可能有人在睡。
//     static constexpr int kFree = 0;
//     static constexpr int kLockedNoWaiters = 1;
//     static constexpr int kLockedWithWaiters = 2;
//     static constexpr int kSpinCount = 100;

//     FutexMutexV2() = default;
//     FutexMutexV2(const FutexMutexV2&) = delete;
//     FutexMutexV2& operator=(const FutexMutexV2&) = delete;

//     void lock() {
//         // 快路径：无竞争时一次 CAS（0→1）拿到锁，零系统调用。
//         int expected = kFree;
//         if (state_.compare_exchange_strong(expected, kLockedNoWaiters,
//         std::memory_order_acquire)) {
//             return;
//         }
//         // 自旋段：短临界区时等一下就能拿到，先别付系统调用的代价。
//         for (int i = 0; i < kSpinCount; ++i) {
//             expected = kFree;
//             if (state_.compare_exchange_weak(
//                     expected, kLockedNoWaiters, std::memory_order_acquire
//                 )) {
//                 return;
//             }
//             cpu_pause();
//         }
//         // 阻塞段：先把 1 升到 2，告诉 unlock "有人可能在睡，记得叫"，
//         // 再以 2 为等值条件入睡；被唤醒后抢锁（0→2）。
//         while (true) {
//             if (expected == kLockedNoWaiters) {
//                 // 只允许 1→2 的升级；若此处写成 0→2 就等于边持锁边睡，必然死锁。
//                 int desired = kLockedWithWaiters;
//                 (void)state_.compare_exchange_strong(expected, desired,
//                 std::memory_order_relaxed);
//             }
//             wait_locked_with_waiters();
//             // 醒来抢锁必须带 2 标记（0→2 而不是 0→1）：后面可能还有同伴
//             // 睡在 2 上，若这里降成 1，unlock 会以为无人等待而不叫醒它。
//             expected = kFree;
//             if (state_.compare_exchange_strong(
//                     expected, kLockedWithWaiters, std::memory_order_acquire
//                 )) {
//                 return;
//             }
//         }
//     }

//     void unlock() {
//         // 旧值 1：无等待者，置 0 即可，省掉一次 FUTEX_WAKE 系统调用；
//         // 旧值 2：可能有人睡着，清零后唤醒一个。
//         if (state_.exchange(kFree, std::memory_order_release) == kLockedWithWaiters) {
//             (void)futex_call(FUTEX_WAKE, 1);
//         }
//     }

//    private:
//     // 睡眠的等值条件是"状态仍是 kLockedWithWaiters"：内核只在 *state_ == 该值
//     // 时才睡。若 unlock 先把状态改成 0，这里立即返回（EAGAIN），
//     // 所以不会丢失唤醒——等值检查由内核原子完成。
//     void wait_locked_with_waiters() {
//         long r;
//         do {
//             r = futex_call(FUTEX_WAIT, kLockedWithWaiters);
//             // EAGAIN：条件已不成立（锁已释放），返回后回循环抢锁；
//             // EINTR：被信号打断，重新入睡。
//         } while (r == -1 && errno == EINTR);
//     }

//     long futex_call(int op, int val) {
//         // 所有现实实现中 std::atomic<int> 与 int 布局一致，故可直接把地址交给内核；
//         // 若要标准写法，C++20 的 state_.wait()/notify_one() 在 Linux 上就是 futex。
//         return syscall(
//             SYS_futex,
//             reinterpret_cast<int*>(&state_),
//             op | FUTEX_PRIVATE_FLAG,
//             val,
//             nullptr,
//             nullptr,
//             0
//         );
//     }

//     static void cpu_pause() {
// #if defined(__x86_64__) || defined(__i386__)
//         __builtin_ia32_pause();
// #elif defined(__aarch64__)
//         __asm__ __volatile__("yield");
// #endif
//     }

//     std::atomic<int> state_{kFree};
// };

// ============================================================
// C++20 标准版：用 std::atomic::wait/notify_one 代替裸 futex 系统调用。
// Linux 上 libstdc++/libc++ 的这两个函数内部就是用 futex 实现的，
// 睡眠/唤醒语义与 FutexMutexV2 完全等价，但可移植、不用手管 errno 和强转。
// 这里回到 0/1 两状态的简单结构，重点演示 wait/notify 的配对与等值语义。
// ============================================================
class AtomicWaitMutex {
   public:
    static constexpr int kFree = 0;
    static constexpr int kLocked = 1;
    static constexpr int kSpinCount = 100;

    AtomicWaitMutex() = default;
    AtomicWaitMutex(const AtomicWaitMutex&) = delete;
    AtomicWaitMutex& operator=(const AtomicWaitMutex&) = delete;

    void lock() {
        // 自旋段：与 V2 相同，短临界区先等一下，别急着睡。
        int expected = kFree;
        for (int i = 0; i < kSpinCount; ++i) {
            if (state_.compare_exchange_weak(expected, kLocked, std::memory_order_acquire)) {
                return;
            }
            expected = kFree;
            cpu_pause();
        }
        // 阻塞段：wait(old) 的语义是"值仍等于 old 才睡"，
        // 与 FUTEX_WAIT 的等值条件完全一致：锁被释放后值变了，立即返回。
        // 唤醒可能是虚假的，用 CAS 重试消化即可。
        while (true) {
            // 锁还被占着（值仍是 kLocked）才睡，等 unlock 的 notify_one。
            state_.wait(kLocked, std::memory_order_acquire);
            expected = kFree;
            if (state_.compare_exchange_strong(expected, kLocked, std::memory_order_acquire)) {
                return;
            }
        }
    }

    void unlock() {
        // 先放锁再通知，顺序与 V2 相同；
        // 与 V2 不同：notify_one 每次都发（C++20 没有便宜的"有无等待者"查询），
        // 但实现内部通常只在真有人睡时才进系统调用，代价可控。
        state_.store(kFree, std::memory_order_release);
        state_.notify_one();
    }

   private:
    static void cpu_pause() {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    }

    std::atomic<int> state_{kFree};
};