#include <algorithm>
#include <charconv>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <sqlite3.h>
#include <string_view>
#include <sys/resource.h>
#include <thread>
#include <vector>

#include "engine.h"
#include "local_queue.h"
#include "process_lock.h"
#include "storage_worker.h"
using Clock = Engine::Clock;
using namespace std::chrono_literals;
namespace {
// 下一轮提供全成回报。没有网络、Python或富途；每单只有一条累计成交回报。
class BenchmarkBroker final : public BrokerGateway {
   public:
    LocalQueue<BrokerOrderReport, 128> reports;
    std::size_t submissions{};
    BrokerSubmitResult try_submit(const Order& order) noexcept override {
        if (!reports.push({order.id, order.quantity, order.quantity * order.limit_price, 0, true}))
            return {BrokerSubmitStatus::RetryLater, 0};
        ++submissions;
        return {BrokerSubmitStatus::Submitted, 0};
    }
};
std::size_t parse(std::string_view text, std::size_t maximum) {
    std::size_t value{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !value ||
        value > maximum)
        throw std::invalid_argument("numeric argument out of range");
    return value;
}
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
// 在Release中也执行检查；正式计时结束后核对账户，避免断言被NDEBUG删除。
void check_account(const AccountState& account, std::int64_t total) {
    require(account.cash == 1'000'000'000 - total * 100 && account.position == total &&
                account.reserved_cash == 0 && account.available_position == 0 &&
                account.reserved_position == 0, "final account differs from expected");
}
double cpu_seconds() {
    rusage usage{};
    require(getrusage(RUSAGE_SELF, &usage) == 0, "getrusage failed");
    return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec +
           (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1'000'000.0;
}
}  // namespace
// core:同线程即时保存回执；sqlite:真实存储线程、每单两次独立事务提交。
// 从成功place调用之前，计到观察到终态保存确认之后；失败重试之前的等待不计入单笔延迟。
// 总吞吐包含测量期的重试与排队。闭环最多64笔在途，不是固定到达率的过载测试。
// 这是独立测试循环，并未调用run_trading_loop；--wait只控制本测试器无进展时的等待。
int main(int argc, char** argv) {
    try {
        require(argc >= 3, "Usage: engine_benchmark core COUNT [OPTIONS] | sqlite COUNT NEW_DB [OPTIONS]");
        const std::string_view mode(argv[1]);
        const auto count = parse(argv[2], 1'000'000);
        require(mode == "core" || mode == "sqlite", "invalid mode");
        require(mode != "sqlite" || argc >= 4, "sqlite requires NEW_DB");
        std::string_view wait_mode = "busy";
        bool scan_always = false;
        std::size_t inflight_limit = OrderPool::capacity;
        for (int i = mode == "sqlite" ? 4 : 3; i < argc; ++i) {
            const std::string_view argument(argv[i]);
            if (argument.starts_with("--wait=")) wait_mode = argument.substr(7);
            else if (argument == "--completion-scan=always") scan_always = true;
            else if (argument == "--completion-scan=progress") scan_always = false;
            else if (argument.starts_with("--inflight="))
                inflight_limit = parse(argument.substr(11), OrderPool::capacity);
            else throw std::invalid_argument("unknown argument");
        }
        require(wait_mode == "busy" || wait_mode == "yield" || wait_mode == "sleep", "invalid wait mode");
        StorageRequestsQueue requests;
        StorageAcksQueue acks;
        BenchmarkBroker broker;
        std::unique_ptr<ProcessLock> lock;
        std::unique_ptr<StorageWorker> storage;
        const StorageSnapshot initial{0, {1'000'000'000, 0, 0, 0, 0}, {}, StoragePurpose::StateUpdate};
        if (mode == "sqlite") {
            // 先拒绝已有文件，再持锁复查，防止覆盖已有账本。
            require(!std::filesystem::exists(argv[3]), "benchmark requires new database");
            lock = std::make_unique<ProcessLock>(argv[3]);
            require(!std::filesystem::exists(argv[3]), "benchmark requires new database");
            storage = std::make_unique<StorageWorker>(requests, acks, argv[3]);
            require(requests.push(initial), "initial enqueue failed");
            const auto deadline = Clock::now() + 5s;
            StorageAck ack{};
            while (!acks.pop(ack)) {
                require(Clock::now() < deadline, "initial save timed out");
                std::this_thread::yield();
            }
            require(ack.sequence == 0 && ack.error_code == 0, "initial save failed");
        }
        EngineOptions options;
        options.storage_ack_timeout = 5s;
        options.max_active_orders = inflight_limit;
        Engine engine(requests, acks, broker, initial, options);
        const OrderLimits limits{1, 2'000'000, 1, 1, 0};
        constexpr std::size_t warmup = 128;
        const auto total = count + warmup;
        // 预分配采样空间；预热订单完全结束后才开始测量。
        std::vector<Clock::time_point> started(total + 1);
        std::vector<std::int64_t> latencies(count);
        std::size_t submitted = 0, completed = 0;
        std::size_t iterations = 0, idle_iterations = 0, place_retries = 0, completion_queries = 0;
        std::size_t observed_peak = 0;
        bool measuring = false;
        auto measured_start = Clock::now();
        double measured_cpu_start = 0;
        const auto deadline = Clock::now() + 120s;
        while (completed < total) {
            const auto now = Clock::now();
            require(now < deadline, "benchmark stalled");
            const auto previous_sequence = engine.get_committed_sequence();
            const auto previous_submitted = submitted;
            bool progress = false;
            if (measuring) ++iterations;
            if (mode == "core") {
                StorageSnapshot snapshot{};
                while (requests.pop(snapshot))
                    require(acks.push({snapshot.sequence, 0}), "benchmark ack queue full");
            }
            for (std::size_t n = 0; n < 16 && !engine.get_has_deferred_broker_report(); ++n) {
                const auto* report = broker.reports.get_front();
                if (!report) break;
                const auto result = engine.on_order_report(*report, now);
                if (result.error == OrderReportError::None ||
                    result.error == OrderReportError::Duplicate ||
                    result.error == OrderReportError::Deferred) {
                    require(broker.reports.pop_front(), "benchmark report queue empty");
                    progress = true;
                } else if (result.error == OrderReportError::RetryLater) break;
                else throw std::runtime_error("benchmark accounting failed");
            }
            progress = engine.poll(now) || progress;
            require(!engine.get_halted(), "benchmark engine halted");
            const bool saved = engine.get_committed_sequence() != previous_sequence;
            progress = saved || progress;
            // 终态缓存只在保存回执推进时改变。没有新确认时不重复扫描64个槽位。
            // always保留原观察方式，供同一二进制下做对照；不改变Engine的状态转换。
            if (scan_always || saved) {
                while (completed < submitted) {
                    if (measuring) ++completion_queries;
                    const auto order = engine.get_completed_order(static_cast<std::int64_t>(completed + 1));
                    if (!order) break;
                    require(order->done && order->quantity == 1 && order->filled_quantity == 1 &&
                                order->filled_amount == 100 && order->fee == 0,
                            "completed order differs from expected");
                    ++completed;
                    if (completed > warmup)
                        latencies[completed - warmup - 1] =
                            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started[completed]).count();
                }
            }
            if (!measuring && completed == warmup && submitted == warmup) {
                measuring = true;
                measured_cpu_start = cpu_seconds();
                measured_start = Clock::now();
            }
            const auto current_target = completed < warmup ? warmup : total;
            for (std::size_t n = 0; n < 16 && submitted < current_target; ++n) {
                const auto begin = Clock::now();
                const auto id = static_cast<std::int64_t>(submitted + 1);
                const auto result = engine.place(limits, id, Side::Buy, 1, 100, begin);
                if (result.error == PlaceError::None) {
                    started[++submitted] = begin;
                    if (measuring) observed_peak = std::max(observed_peak, engine.get_active_order_count());
                } else if (result.error == PlaceError::StorageQueueFull ||
                           result.error == PlaceError::OrderCapacityReached ||
                           result.error == PlaceError::ReportBackpressure) {
                    if (measuring) ++place_retries;
                    break;
                } else throw std::runtime_error("benchmark place failed");
            }
            progress = progress || submitted != previous_submitted;
            if (!progress && completed < total) {
                if (measuring) ++idle_iterations;
                if (wait_mode == "yield") std::this_thread::yield();
                else if (wait_mode == "sleep") std::this_thread::sleep_for(50us);
            }
        }
        const auto elapsed = std::chrono::duration<double>(Clock::now() - measured_start).count();
        const auto cpu = cpu_seconds() - measured_cpu_start;
        // 不把退出、数据库重开检查和统计排序算进成交延迟或吞吐。
        require(engine.get_active_order_count() == 0 && engine.get_pending_storage_count() == 0 &&
                    engine.get_pending_broker_count() == 0 && !engine.get_has_deferred_broker_report() &&
                    !broker.reports.get_front() && broker.submissions == total &&
                    engine.get_pending_buy_quantity() == 0 &&
                    engine.get_committed_sequence() == static_cast<std::int64_t>(2 * total) &&
                    engine.get_last_requested_sequence() == engine.get_committed_sequence(),
                "benchmark did not fully drain");
        check_account(engine.get_account(), static_cast<std::int64_t>(total));
        check_account(engine.get_working_account(), static_cast<std::int64_t>(total));
        if (storage) {
            storage->close_requests();
            const auto exit = storage->join();
            require(exit.reason == StorageWorkerExitReason::Drained, "storage failed");
            SqliteStorage persisted(argv[3]);
            const auto state = persisted.get_current_state(64);
            require(state.has_account && state.max_order_id == static_cast<std::int64_t>(total) &&
                        state.account_snapshot.sequence == engine.get_committed_sequence(), "persisted sequence differs");
            check_account(state.account_snapshot.account, static_cast<std::int64_t>(total));
        }
        std::sort(latencies.begin(), latencies.end());
        // nearest-rank：P99是排序后第ceil(0.99*N)个样本。
        auto percentile = [&](std::size_t percent) { return latencies[(count * percent + 99) / 100 - 1]; };
        std::cout << std::setprecision(10) << "{\"mode\":\"" << mode << "\",\"count\":" << count
                  << ",\"seconds\":" << elapsed << ",\"orders_per_second\":" << count / elapsed
                  << ",\"p50_ns\":" << percentile(50) << ",\"p99_ns\":" << percentile(99)
                  << ",\"max_ns\":" << latencies.back() << ",\"warmup\":" << warmup
                  << ",\"max_inflight\":" << inflight_limit << ",\"observed_peak_inflight\":" << observed_peak
                  << ",\"wait\":\"" << wait_mode << "\",\"completion_scan\":\"" << (scan_always ? "always" : "progress")
                  << "\",\"cpu_seconds\":" << cpu << ",\"cpu_percent_one_core\":" << cpu / elapsed * 100
                  << ",\"iterations\":" << iterations << ",\"idle_iterations\":" << idle_iterations
                  << ",\"place_retries\":" << place_retries << ",\"completion_queries\":" << completion_queries
                  << ",\"correctness_checked\":true,\"sqlite_runtime\":\"" << sqlite3_libversion() << "\"}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
