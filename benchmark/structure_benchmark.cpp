#include "order_pool.h"
#include "spsc_queue.h"
#include "platform.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <latch>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

OrderEntry* benchmark_heap_acquire(const Order&);
void benchmark_heap_release(OrderEntry*);
using Clock = std::chrono::steady_clock;
namespace {
void require(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}
std::int64_t ns_now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}
using benchmark_platform::cpu_seconds;
// Compiler barrier, not a CPU fence. Expose state so -O2 cannot remove the work.
void escape(const void* pointer) { asm volatile("" : : "r"(pointer) : "memory"); }
void keep(std::uint64_t value) { asm volatile("" : : "r"(value) : "memory"); }
std::uint64_t number(std::string_view value) {
    std::uint64_t n{};
    const auto r = std::from_chars(value.data(), value.data()+value.size(), n);
    require(r.ec == std::errc{} && r.ptr == value.data()+value.size(), "invalid integer");
    return n;
}
struct Options {
    std::string name{"spsc"};
    std::uint64_t count{10'000'000}, warmup{100'000};
    std::size_t capacity{16}, sample_every{0};
    int producer_cpu{-1}, consumer_cpu{-1};
};
struct Message {
    std::uint64_t sequence{}, inverse{}, stamp{};
    std::array<std::uint64_t, 5> payload{};
};
static_assert(sizeof(Message) == 64);
// Same bounded preallocated ring and 64-byte copies, with mutual exclusion.
// Full/empty returns false. This baseline deliberately uses no condition variable.
template<std::size_t Capacity> class MutexQueue {
    std::array<Message, Capacity> items_{};
    std::size_t write_{}, read_{};
    std::mutex mutex_;
public:
    bool push(const Message& m) {
        std::lock_guard lock(mutex_);
        if (write_ - read_ == Capacity) return false;
        items_[write_++ & (Capacity - 1)] = m;
        return true;
    }
    bool pop(Message& m) {
        std::lock_guard lock(mutex_);
        if (write_ == read_) return false;
        m = items_[read_++ & (Capacity - 1)];
        return true;
    }
};
struct Result {
    double seconds{}, cpu{};
    std::uint64_t checksum{}, full_retries{}, empty_retries{};
    std::vector<std::int64_t> latency;
};
// One sample per block, with a deterministic varying offset to reduce fixed-phase aliasing.
bool sample(std::uint64_t sequence, std::size_t every) {
    const auto block = sequence / every;
    auto hash = block * 0x9e3779b97f4a7c15ULL;
    hash ^= hash >> 29;
    return sequence % every == hash % every;
}
template<class Queue, bool Sampled> Result queue_run(const Options& o, std::uint64_t count) {
    Queue queue;
    Result r;
    if constexpr (Sampled) r.latency.reserve(count / o.sample_every + 2);
    std::latch ready(2), go(1), done(2);
    std::atomic<bool> failed{false};
    // Thread-owned counters/results: no shared per-message measurement atomics.
    std::thread producer([&] {
        if (!benchmark_platform::pin_current_thread(o.producer_cpu)) failed.store(true, std::memory_order_relaxed);
        ready.count_down(); go.wait();
        std::uint64_t full_retries = 0;
        for (std::uint64_t i=0; i<count && !failed.load(std::memory_order_relaxed); ++i) {
            Message m{i, ~i, 0, {i+1, i+2, i+3, i+4, i+5}};
            if constexpr (Sampled) if (sample(i, o.sample_every)) m.stamp = ns_now();
            while (!queue.push(m)) {
                ++full_retries;
                if (failed.load(std::memory_order_relaxed)) break;
            }
        }
        r.full_retries = full_retries;
        done.count_down();
    });
    std::thread consumer([&] {
        if (!benchmark_platform::pin_current_thread(o.consumer_cpu)) failed.store(true, std::memory_order_relaxed);
        ready.count_down(); go.wait();
        std::uint64_t empty_retries = 0, checksum = 0;
        for (std::uint64_t i=0; i<count; ++i) {
            Message m;
            bool got = false;
            while (!(got = queue.pop(m))) {
                ++empty_retries;
                if (failed.load(std::memory_order_relaxed)) break;
            }
            if (!got) break;
            if constexpr (Sampled) if (m.stamp) r.latency.push_back(ns_now() - m.stamp);
            if (m.sequence != i || m.inverse != ~i || m.payload != std::array<std::uint64_t,5>{i+1,i+2,i+3,i+4,i+5}) {
                failed.store(true, std::memory_order_relaxed); break;
            }
            checksum += m.sequence;
        }
        r.empty_retries = empty_retries;
        r.checksum = checksum;
        done.count_down();
    });
    ready.wait();
    const auto cpu = cpu_seconds();
    const auto begin = Clock::now();
    go.count_down(); done.wait();
    r.seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    r.cpu = cpu_seconds() - cpu;
    producer.join(); consumer.join();
    require(!failed.load(), "sequence/payload validation or CPU affinity failed");
    require(r.checksum == count * (count-1) / 2, "queue checksum mismatch");
    Message extra;
    require(!queue.pop(extra), "queue not drained");
    return r;
}
template<bool Heap> Result pool_run(std::uint64_t count) {
    BasicOrderPool<64> pool;
    std::array<OrderHandle, 64> handles{};
    std::array<OrderEntry*, 64> pointers{};
    Result r;
    const auto cpu = cpu_seconds();
    const auto begin = Clock::now();
    for (std::uint64_t base=0; base<count; base+=64) {
        const auto size = std::min<std::uint64_t>(64, count-base);
        for (std::size_t j=0; j<size; ++j) {
            const Order order{.id = static_cast<std::int64_t>(base+j+1), .quantity=1, .limit_price=100};
            OrderEntry* entry;
            if constexpr (Heap) entry = pointers[j] = benchmark_heap_acquire(order);
            else {
                const auto h = pool.acquire(order);
                require(h.has_value(), "unexpected pool exhaustion");
                handles[j] = *h;
                entry = pool.get(*h);
                require(entry != nullptr, "new pool handle not valid");
            }
            entry->reserved_cash = order.id ^ 0x5a5a;
            escape(entry);
        }
        for (std::size_t k=0; k<size; ++k) {
            // Permuted release when full, to exercise generation checks and reuse.
            const auto j = size == 64 ? (k * 17) & 63 : k;
            OrderEntry* entry;
            if constexpr (Heap) entry = pointers[j];
            else entry = pool.get(handles[j]);
            require(entry && entry->order.id == static_cast<std::int64_t>(base+j+1) &&
                entry->reserved_cash == (entry->order.id ^ 0x5a5a), "pool/heap data mismatch");
            r.checksum += entry->order.id;
            escape(entry);
            if constexpr (Heap) benchmark_heap_release(entry);
            else require(pool.release(handles[j]), "pool release failed");
        }
    }
    r.seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    r.cpu = cpu_seconds() - cpu;
    require(r.checksum == count * (count+1) / 2, "pool checksum mismatch");
    require(pool.get_size() == 0 && pool.get_free_count() == 64, "pool leaked slots");
    return r;
}
template<bool ReadClock> Result clock_run(std::uint64_t count) {
    Result r;
    const auto cpu = cpu_seconds();
    const auto begin = Clock::now();
    for (std::uint64_t i=0; i<count; ++i) {
        if constexpr (ReadClock) keep(static_cast<std::uint64_t>(ns_now()));
        else keep(i);
    }
    r.seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    r.cpu = cpu_seconds() - cpu;
    return r;
}
template<std::size_t Capacity> Result dispatch_queue(const Options& o, std::uint64_t count) {
    if (o.name == "spsc") {
        if (o.sample_every) return queue_run<SpscQueue<Message, Capacity>, true>(o, count);
        return queue_run<SpscQueue<Message, Capacity>, false>(o, count);
    }
    if (o.sample_every) return queue_run<MutexQueue<Capacity>, true>(o, count);
    return queue_run<MutexQueue<Capacity>, false>(o, count);
}
Result run(const Options& o, std::uint64_t count) {
    if (o.name == "pool") return pool_run<false>(count);
    if (o.name == "heap") return pool_run<true>(count);
    if (o.name == "clock") return clock_run<true>(count);
    if (o.name == "empty") return clock_run<false>(count);
    if (o.capacity == 16) return dispatch_queue<16>(o, count);
    return dispatch_queue<1024>(o, count);
}
void histogram(std::vector<std::int64_t>& samples) {
    if (samples.empty()) { std::cout << "null"; return; }
    std::sort(samples.begin(), samples.end());
    require(samples.front() >= 0, "clock moved backwards");
    auto at = [&](std::uint64_t n, std::uint64_t d) { return samples[(samples.size()*n+d-1)/d-1]; };
    const auto total = std::accumulate(samples.begin(), samples.end(), 0.0L);
    std::cout << "{\"count\":" << samples.size() << ",\"mean_ns\":" << total/samples.size()
              << ",\"p50_ns\":" << at(50,100) << ",\"p99_ns\":" << at(99,100)
              << ",\"p999_ns\":" << at(999,1000) << ",\"max_ns\":" << samples.back() << "}";
}
}
int main(int argc, char** argv) {
    try {
        Options o;
        for (int i=1; i<argc; ++i) {
            const std::string_view arg(argv[i]);
            auto value = [&](std::string_view prefix) { return arg.substr(prefix.size()); };
            if (arg.starts_with("--case=")) o.name = value("--case=");
            else if (arg.starts_with("--count=")) o.count = number(value("--count="));
            else if (arg.starts_with("--warmup=")) o.warmup = number(value("--warmup="));
            else if (arg.starts_with("--capacity=")) o.capacity = number(value("--capacity="));
            else if (arg.starts_with("--sample-every=")) o.sample_every = number(value("--sample-every="));
            else if (arg.starts_with("--producer-cpu=")) { auto n=number(value("--producer-cpu=")); require(n<=65535,"CPU out of range"); o.producer_cpu=static_cast<int>(n); }
            else if (arg.starts_with("--consumer-cpu=")) { auto n=number(value("--consumer-cpu=")); require(n<=65535,"CPU out of range"); o.consumer_cpu=static_cast<int>(n); }
            else throw std::runtime_error("unknown argument");
        }
        require(o.count > 0 && o.count <= 1'000'000'000 && o.warmup <= 10'000'000, "invalid count/warmup");
        const bool queue = o.name == "spsc" || o.name == "mutex";
        require(queue || o.name == "pool" || o.name == "heap" || o.name == "clock" || o.name == "empty", "invalid case");
        require(o.capacity == 16 || o.capacity == 1024, "capacity must be 16 or 1024");
        require(o.sample_every == 0 || (queue && o.sample_every >= 16 && o.count/o.sample_every <= 1'000'000), "invalid sample interval");
        require(queue || (o.producer_cpu < 0 && o.consumer_cpu < 0), "CPU options only apply to queue workers");
        require(benchmark_platform::supports_cpu_affinity || (o.producer_cpu < 0 && o.consumer_cpu < 0),
                "binding to specific CPUs is supported on Linux only");
        if (o.warmup) (void)run(o, o.warmup);
        auto r = run(o, o.count);
        std::cout << std::setprecision(12) << "{\"case\":\"" << o.name << "\",\"count\":" << o.count
                  << ",\"platform\":\"" << benchmark_platform::name << "\""
                  << ",\"warmup\":" << o.warmup << ",\"capacity\":" << (queue ? o.capacity : (o.name == "pool" || o.name == "heap" ? 64 : 0))
                  << ",\"message_bytes\":" << (queue ? sizeof(Message) : 0) << ",\"order_entry_bytes\":" << sizeof(OrderEntry)
                  << ",\"sample_every\":" << o.sample_every << ",\"seconds\":" << r.seconds
                  << ",\"operations_per_second\":" << o.count/r.seconds << ",\"amortized_ns_per_operation\":" << r.seconds*1e9/o.count
                  << ",\"cpu_seconds\":" << r.cpu << ",\"cpu_percent_one_core\":" << r.cpu/r.seconds*100
                  << ",\"full_retries\":" << r.full_retries << ",\"empty_retries\":" << r.empty_retries
                  << ",\"checksum\":" << r.checksum << ",\"producer_cpu\":" << o.producer_cpu << ",\"consumer_cpu\":" << o.consumer_cpu
                  << ",\"correctness\":\"passed\",\"attempt_to_pop_latency\":";
        histogram(r.latency);
        std::cout << "}\n";
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
