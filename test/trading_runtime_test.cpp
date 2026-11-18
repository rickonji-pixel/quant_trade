#include "trading_runtime.h"

#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "scripted_broker.h"
#include "storage_worker.h"
#include "test_support.h"

namespace {
using namespace std::chrono_literals;
const OrderLimits limits{1000, 2000, 100, 100, 10 * money_scale};
StorageSnapshot initial() {
    return {0, {10000 * money_scale, 0, 1000, 800, 0}, {}, StoragePurpose::StateUpdate};
}
void require(bool ok) {
    if (!ok) throw std::runtime_error("runtime test setup failed");
}
class TemporaryDirectory {
   public:
    TemporaryDirectory() {
        auto name = (std::filesystem::temp_directory_path() / "quant-runtime-test-XXXXXX").string();
        std::vector<char> buffer(name.begin(), name.end());
        buffer.push_back('\0');
        if (!mkdtemp(buffer.data())) throw std::runtime_error("mkdtemp failed");
        path = buffer.data();
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::filesystem::path path;
};
// 测试启动阶段先写初始状态，工作线程启动之后不再从此线程访问SQLite对象。
std::string seed_database(std::string path) {
    SqliteStorage store(path);
    require(store.save(initial()).error_code == 0);
    return path;
}
ScriptedOrder get_script(std::int64_t id = 1, Side side = Side::Buy) {
    ScriptedOrder script;
    script.expected_order = {
        .id = id, .quantity = 100, .limit_price = 20 * money_scale, .side = side
    };
    if (side == Side::Buy) {
        script.reports[0] = {2ms, {id, 40, 780 * money_scale, 2 * money_scale, false}};
        script.reports[1] = {5ms, {id, 100, 1980 * money_scale, 5 * money_scale, true}};
    } else {
        script.reports[0] = {2ms, {id, 40, 820 * money_scale, 2 * money_scale, false}};
        script.reports[1] = {5ms, {id, 40, 820 * money_scale, 2 * money_scale, true}};
    }
    script.report_count = 2;
    return script;
}
struct Fixture {
    TemporaryDirectory directory;
    std::string path{(directory.path / "orders.db").string()};
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    ScriptedBroker broker;
    StorageWorker worker;
    Engine engine;
    TradePlansQueue plans;
    std::atomic<bool> stop{false};
    explicit Fixture(std::span<const ScriptedOrder> scripts, EngineOptions options = {5s, 5s})
        : broker(scripts),
          worker(requests, acks, seed_database(path)),
          engine(requests, acks, broker, *worker.get_startup_snapshot(), options) {}
    ~Fixture() {
        worker.request_abort();
        (void)worker.join();
    }
    void add_plan(const ScriptedOrder& script) {
        const auto& o = script.expected_order;
        require(plans.push({limits, o.id, o.side, o.quantity, o.limit_price}));
    }
    void close_cleanly() {
        worker.close_requests();
        const auto deadline = Engine::Clock::now() + 5s;
        while (!worker.get_finished()) {
            StorageAck extra{};
            require(!acks.pop(extra));
            require(Engine::Clock::now() < deadline);
            std::this_thread::sleep_for(50us);
        }
        require(worker.join().reason == StorageWorkerExitReason::Drained);
    }
};

// 不另起控制线程：在测试器观察到第一单已接管时，触发主循环的停止标志。
class StopAfterAcceptance final : public BrokerReportSource {
   public:
    StopAfterAcceptance(ScriptedBroker& broker, std::atomic<bool>& stop)
        : broker_(broker), stop_(stop) {}
    BrokerSourceError poll_reports(Clock::time_point now) noexcept override {
        auto result = broker_.poll_reports(now);
        if (broker_.get_accepted_count() != 0) stop_.store(true, std::memory_order_relaxed);
        return result;
    }
    const BrokerOrderReport* get_front_broker_report() const noexcept override {
        return broker_.get_front_broker_report();
    }
    bool pop_broker_report() noexcept override { return broker_.pop_broker_report(); }

   private:
    ScriptedBroker& broker_;
    std::atomic<bool>& stop_;
};
class DisconnectedSource final : public BrokerReportSource {
   public:
    BrokerSourceError poll_reports(Clock::time_point) noexcept override {
        return BrokerSourceError::Disconnected;
    }
    const BrokerOrderReport* get_front_broker_report() const noexcept override { return nullptr; }
    bool pop_broker_report() noexcept override { return false; }
};

void test_complete_and_capacity(TestChecks& checks) {
    const std::array scripts{get_script(1), get_script(2, Side::Sell)};
    for (std::size_t capacity : {1u, 64u}) {
        Fixture f(scripts, {5s, 5s, capacity});
        for (const auto& s : scripts) f.add_plan(s);
        auto options = TradingRunOptions{};
        options.broker_report_budget = 1;
        options.plan_budget = 1;
        const auto result = run_trading_loop(f.engine, f.broker, f.plans, f.stop, options);
        const auto& a = f.engine.get_account();
        checks.check(
            result.reason == TradingRunReason::Completed && result.stats.accepted_plans == 2 &&
                result.stats.consumed_reports == 4 && result.active_orders == 0 &&
                result.pending_saves == 0 && a.cash == 8833 * money_scale && a.position == 1060 &&
                a.available_position == 760 && a.reserved_cash == 0 && a.reserved_position == 0 &&
                f.engine.get_committed_sequence() == 6,
            "主循环完成真实存储+买入全成+卖出部分撤单；容量仅1时后续计划也不会丢失"
        );
        f.close_cleanly();
        SqliteStorage disk(f.path);
        checks.check(
            disk.get_latest()->account.cash == a.cash && disk.get_latest()->sequence == 6,
            "退出后重读数据库，最后快照与已确认账户一致"
        );
    }
}
void test_retry_duplicate_rejection(TestChecks& checks) {
    auto script = get_script();
    script.retries_before_accept = 2;
    script.reports[2] = script.reports[1];
    script.reports[1] = script.reports[0];
    script.report_count = 3;
    Fixture f(std::span(&script, 1));
    require(
        f.plans.push({limits, 99, Side::Buy, 0, 20 * money_scale})
    );  // 无效计划不占用订单编号。
    f.add_plan(script);
    const auto result = run_trading_loop(f.engine, f.broker, f.plans, f.stop);
    checks.check(
        result.reason == TradingRunReason::Completed && result.stats.rejected_plans == 1 &&
            result.stats.last_rejected_plan_id == 99 && result.stats.accepted_plans == 1 &&
            result.stats.consumed_reports == 3 && f.broker.get_submit_attempt_count() == 3 &&
            f.broker.get_accepted_count() == 1 && f.engine.get_committed_sequence() == 3,
        "明确拒绝记录原因；暂忙重试不重复接管；重复回报被消费但不重复落库"
    );
    f.close_cleanly();
}
void test_shutdown(TestChecks& checks) {
    const std::array scripts{get_script(1), get_script(2)};
    {
        Fixture f(scripts);
        f.add_plan(scripts[0]);
        TradingRunOptions options;
        options.refresh_at = std::chrono::system_clock::now();
        const auto result = run_trading_loop(f.engine, f.broker, f.plans, f.stop, options);
        checks.check(result.reason == TradingRunReason::StoppedAfterDrain &&
                     result.stats.accepted_plans == 0 && !f.stop.load(),
                     "到达同步时刻，自动排空并停止用昨日账户接新单");
        f.close_cleanly();
    }
    {
        Fixture f(scripts);
        f.add_plan(scripts[0]);
        f.stop.store(true);
        const auto result = run_trading_loop(f.engine, f.broker, f.plans, f.stop);
        checks.check(
            result.reason == TradingRunReason::StoppedAfterDrain &&
                result.stats.accepted_plans == 0 && f.plans.get_size() == 1 &&
                f.broker.get_accepted_count() == 0,
            "启动前停止：输入计划保留，不发新单"
        );
        f.close_cleanly();
    }
    {
        Fixture f(scripts, {5s, 5s, 1});
        for (const auto& s : scripts) f.add_plan(s);
        StopAfterAcceptance source(f.broker, f.stop);
        const auto result = run_trading_loop(f.engine, source, f.plans, f.stop);
        checks.check(
            result.reason == TradingRunReason::StoppedAfterDrain &&
                result.stats.accepted_plans == 1 && result.stats.consumed_reports == 2 &&
                f.plans.get_size() == 1 && result.active_orders == 0,
            "停止后等待第一单成交和保存完成，第二条未接管计划保留"
        );
        f.close_cleanly();
    }
    {
        auto script = get_script();
        script.report_count = 0;
        Fixture f(std::span(&script, 1));
        f.add_plan(script);
        StopAfterAcceptance source(f.broker, f.stop);
        auto options = TradingRunOptions{};
        options.drain_timeout = 10ms;
        const auto result = run_trading_loop(f.engine, source, f.plans, f.stop, options);
        checks.check(
            result.reason == TradingRunReason::DrainTimeout && result.active_orders == 1 &&
                f.engine.get_order(1) &&
                f.engine.get_working_account().reserved_cash == 2010 * money_scale,
            "停止后一直无回报：按收尾期限退出，仍保留订单和预留，不假装成功"
        );
    }
}
void test_errors(TestChecks& checks) {
    auto script = get_script();
    {
        Fixture f(std::span(&script, 1));
        f.add_plan(script);
        DisconnectedSource source;
        const auto result = run_trading_loop(f.engine, source, f.plans, f.stop);
        checks.check(
            result.reason == TradingRunReason::BrokerFailure &&
                result.stats.broker_error == BrokerSourceError::Disconnected &&
                f.plans.get_size() == 1,
            "通道断开立即停止，不继续接受计划"
        );
    }
    {
        auto invalid = script;
        invalid.reports[0].broker_report.order_id = 999;
        Fixture f(std::span(&invalid, 1));
        f.add_plan(invalid);
        const auto result = run_trading_loop(f.engine, f.broker, f.plans, f.stop);
        checks.check(
            result.reason == TradingRunReason::EngineHalted && result.active_orders == 1 &&
                f.broker.get_front_broker_report() &&
                f.broker.get_front_broker_report()->order_id == 999 &&
                f.engine.get_last_unapplied_broker_report()->order_id == 999,
            "非法回报让Engine暂停，来源队首与Engine诊断都保留，不消费掉证据"
        );
    }
    {
        Fixture f(std::span(&script, 1));
        auto options = TradingRunOptions{};
        options.finish_when_idle = false;
        options.max_run_time = 10ms;
        const auto result = run_trading_loop(f.engine, f.broker, f.plans, f.stop, options);
        checks.check(
            result.reason == TradingRunReason::RunTimeout, "持续运行模式即使无输入也有明确运行期限"
        );
    }
    {
        Fixture f(std::span(&script, 1));
        auto options = TradingRunOptions{};
        options.plan_budget = 0;
        checks.rejects_invalid_argument(
            [&] { (void)run_trading_loop(f.engine, f.broker, f.plans, f.stop, options); },
            "零处理预算在启动前拒绝，不能挂成死循环"
        );
    }
}
void test_burst_backpressure(TestChecks& checks) {
    std::array<ScriptedOrder, 8> scripts{};
    const OrderLimits cheap{100, 2000, 1, 1, 0};
    for (std::size_t i = 0; i < scripts.size(); ++i) {
        const auto id = static_cast<std::int64_t>(i + 1);
        scripts[i].expected_order = {.id = id, .quantity = 4, .limit_price = money_scale};
        scripts[i].report_count = 4;
        for (int j = 0; j < 4; ++j)
            scripts[i].reports[j] = {0ms, {id, j + 1, (j + 1) * money_scale, 0, j == 3}};
    }
    Fixture f(scripts);
    for (const auto& s : scripts)
        require(f.plans.push({cheap, s.expected_order.id, Side::Buy, 4, money_scale}));
    const auto result = run_trading_loop(f.engine, f.broker, f.plans, f.stop);
    checks.check(
        result.reason == TradingRunReason::Completed && result.stats.accepted_plans == 8 &&
            result.stats.consumed_reports == 32 && f.engine.get_committed_sequence() == 40 &&
            f.engine.get_account().position == 1032 &&
            f.engine.get_account().cash == 9968 * money_scale && result.pending_saves == 0 &&
            result.active_orders == 0,
        "突发32条累计回报经过16容量通道与真实SQLite，背压后仍全部完成，无丢失和重复记账"
    );
    f.close_cleanly();
}
}  // namespace
int main() {
    TestChecks checks;
    try {
        test_complete_and_capacity(checks);
        test_retry_duplicate_rejection(checks);
        test_shutdown(checks);
        test_errors(checks);
        test_burst_backpressure(checks);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        checks.check(false, "测试正常完成");
    }
    return checks.finish();
}
