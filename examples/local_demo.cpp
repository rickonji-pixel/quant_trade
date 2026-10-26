#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

#include "process_lock.h"
#include "scripted_broker.h"
#include "storage_worker.h"
#include "trading_runtime.h"

// 演示程序入口（装配层）：只负责"把零件装起来、把结果打印出去"。
// 不实现任何交易逻辑——记账在 Engine、持久化在存储线程、成交回报在
// ScriptedBroker（假券商，不连富途）、调度在 run_trading_loop。
// 装配顺序有讲究：队列先于存储线程构造（线程一启动就消费队列）；
// 初始账户快照确认后才构造 Engine（引擎要求"已对账的空闲检查点"）。
namespace {
using namespace std::chrono_literals;
std::atomic<bool> stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free);

// SIGINT/SIGTERM 处理器只写一个无锁原子标志，不打印、不释放资源、不操作账户。
// 真正的收尾在交易线程的正常执行上下文里进行，避免信号打断任意代码时发生重入。
void request_stop(int) { stop_requested.store(true, std::memory_order_relaxed); }

// 给全新演示数据库建立明确的初始资金/持仓；通过同一存储线程保存，不绕过持久化。
// 此时 Engine 尚未构造，由启动代码临时承担请求生产者与回执消费者。
StorageSnapshot initialize_demo_account(
    StorageRequestsQueue& requests,
    StorageAcksQueue& acks,
    StorageWorker& worker
) {
    if (worker.get_startup_snapshot()) {
        throw std::runtime_error("demo requires a new database; existing state needs recovery");
    }
    const StorageSnapshot initial{
        0, {10'000 * money_scale, 0, 1'000, 800, 0}, {}, StoragePurpose::StateUpdate
    };
    if (!requests.push(initial)) {
        throw std::runtime_error("initial snapshot queue unexpectedly full");
    }
    const auto deadline = Engine::Clock::now() + 5s;
    for (;;) {
        StorageAck ack{};
        if (acks.pop(ack)) {
            if (ack.sequence != 0 || ack.error_code != 0) {
                throw std::runtime_error("initial snapshot could not be confirmed");
            }
            return initial;
        }
        if (worker.get_finished() || Engine::Clock::now() >= deadline) {
            throw std::runtime_error("initial snapshot confirmation timed out");
        }
        std::this_thread::sleep_for(50us);
    }
}

// 演示脚本：买单先成交40股再全成；卖单成交40股后撤掉剩余60股。
// 回报金额使用整数 money_scale，和核心记账一致；这些是测试数据，不连接富途。
std::array<ScriptedOrder, 2> get_demo_scripts() {
    std::array<ScriptedOrder, 2> scripts{};
    scripts[0].expected_order = {.id = 1, .quantity = 100, .limit_price = 20 * money_scale};
    scripts[0].reports[0] = {2ms, {1, 40, 780 * money_scale, 2 * money_scale, false}};
    scripts[0].reports[1] = {5ms, {1, 100, 1980 * money_scale, 5 * money_scale, true}};
    scripts[0].report_count = 2;
    scripts[1].expected_order = {
        .id = 2, .quantity = 100, .limit_price = 20 * money_scale, .side = Side::Sell
    };
    scripts[1].reports[0] = {2ms, {2, 40, 820 * money_scale, 2 * money_scale, false}};
    scripts[1].reports[1] = {5ms, {2, 40, 820 * money_scale, 2 * money_scale, true}};
    scripts[1].report_count = 2;
    return scripts;
}

// 将程序退出原因转成人能读懂的文字，避免用户只看到一个枚举数字。
const char* get_reason_text(TradingRunReason reason) {
    switch (reason) {
        case TradingRunReason::Completed:
            return "全部计划已处理，已接受订单与保存流程完成";
        case TradingRunReason::StoppedAfterDrain:
            return "已停止接新计划，已接受订单完成收尾";
        case TradingRunReason::EngineHalted:
            return "交易核心暂停，需要核对保留现场";
        case TradingRunReason::BrokerFailure:
            return "券商回报通道异常，需要核对";
        case TradingRunReason::RunTimeout:
            return "运行超时，保留未完成状态";
        case TradingRunReason::DrainTimeout:
            return "收尾超时，仍可能存在未结束订单";
        case TradingRunReason::NotImplemented:
            return "请先填写 src/trading_runtime.cpp 中的主循环";
    }
    return "未知退出原因";
}

// 主循环结束后才关闭存储输入。正常退出要求排空；异常退出请求中止并保留数据库。
// 即使已经请求中止，当前正在执行的 SQLite 调用也只能等它返回，不能强行杀线程。
StorageWorkerExit finish_storage(StorageWorker& worker, StorageAcksQueue& acks, bool clean) {
    if (clean) {
        worker.close_requests();
        const auto deadline = Engine::Clock::now() + 5s;
        while (!worker.get_finished() && Engine::Clock::now() < deadline) {
            // 正常收尾时 Engine 已确认全部保存；额外回执意味着装配/状态出现不一致。
            StorageAck unexpected{};
            if (acks.pop(unexpected)) {
                worker.request_abort();
                throw std::runtime_error("unexpected storage acknowledgement after clean drain");
            }
            std::this_thread::sleep_for(50us);
        }
        if (!worker.get_finished()) {
            worker.request_abort();
        }
    } else {
        worker.request_abort();
    }
    return worker.join();
}
}  // namespace

// main 的流程：解析参数 → 文件锁防双开 → 拒绝已有数据库 → 装信号处理器
// → 装配存储线程/初始账户/假券商/引擎/计划 → 跑主循环 → 按退出方式收尾存储
// → 打印账户与运行统计。任何异常都走 catch，退出前保留数据库现场不覆盖。
// 退出码：2=参数错；0=干净完成且存储线程排空；1=其余（异常/暂停/超时）。
int main(int argc, char** argv) {
    if (argc != 3 || std::string_view(argv[1]) != "--database") {
        std::cerr << "用法：cpp_trader --database <新的演示数据库路径>\n";
        return 2;
    }
    try {
        // 先拿数据库文件锁，防止两个演示进程同时打开同一个库；
        // 必须在 exists 检查之前，否则两个进程会同时通过"文件不存在"的判断。
        ProcessLock process_lock(argv[2]);
        // 该演示显式初始化测试资金，因此禁止把已有数据库当成全新账户覆盖。
        if (std::filesystem::exists(argv[2])) {
            throw std::runtime_error("database already exists; use a fresh demo path");
        }
        // 信号处理器只置停止标志（见 request_stop）；收尾在主循环退出后进行。
        if (std::signal(SIGINT, request_stop) == SIG_ERR ||
            std::signal(SIGTERM, request_stop) == SIG_ERR) {
            throw std::runtime_error("cannot install shutdown handlers");
        }
        // 装配顺序即依赖顺序：队列 → 存储线程（消费队列）→ 初始账户确认
        // → 假券商 → 引擎（要求已对账快照）→ 计划队列。谁先谁后不能换。
        StorageRequestsQueue requests;
        StorageAcksQueue acks;
        StorageWorker storage(requests, acks, argv[2]);

        const auto initial = initialize_demo_account(requests, acks, storage);
        const auto scripts = get_demo_scripts();
        ScriptedBroker broker(scripts);

        Engine engine(requests, acks, broker, initial);
        TradePlansQueue plans;

        const OrderLimits limits{1'000, 2'000, 100, 100, 10 * money_scale};
        for (const auto& script : scripts) {
            const auto& order = script.expected_order;
            if (!plans.push({limits, order.id, order.side, order.quantity, order.limit_price})) {
                throw std::runtime_error("demo plans queue unexpectedly full");
            }
        }

        // 跑主循环（阻塞直到完成/停止/暂停/超时）；返回后引擎已停止，不再收发。
        const auto result = run_trading_loop(engine, broker, plans, stop_requested);
        // 只有"全部处理完"或"正常收尾完成"才算干净退出，才允许存储线程排空；
        // 暂停/超时属于留现场的退出，必须让存储线程尽快中止并保留数据库。
        const bool clean = result.reason == TradingRunReason::Completed ||
                           result.reason == TradingRunReason::StoppedAfterDrain;

        const auto storage_exit = finish_storage(storage, acks, clean);
        const auto& account = engine.get_account();
        std::cout << get_reason_text(result.reason) << '\n'
                  << "接受计划=" << result.stats.accepted_plans
                  << " 拒绝计划=" << result.stats.rejected_plans
                  << " 消费回报=" << result.stats.consumed_reports << '\n'
                  << "已确认现金=" << account.cash << "（单位=1/" << money_scale << "元）"
                  << " 持仓=" << account.position << " 可卖=" << account.available_position << '\n'
                  << "活动订单=" << result.active_orders << " 待保存=" << result.pending_saves
                  << " 保存序号=" << engine.get_committed_sequence() << '\n'
                  << "数据库保留在：" << argv[2] << '\n';
        return clean && storage_exit.reason == StorageWorkerExitReason::Drained ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << "运行失败：" << error.what() << "；已有数据库保留，不能当成空账户重跑。\n";
        return 1;
    }
}
