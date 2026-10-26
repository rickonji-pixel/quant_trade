#include "trading_runtime.h"

#include <stdexcept>
#include <thread>

namespace {
using Clock = Engine::Clock;

// 一轮某个阶段的结果：progress 告诉主循环是否值得继续忙轮询；failed 要立即停止交易。
struct StepResult {
    bool progress{false};
    bool failed{false};
};

// 启动前检查循环配置，防止零预算导致永远不处理消息，或错误期限让测试挂死。
void validate_options(const TradingRunOptions& options) {
    if (options.broker_report_budget == 0 || options.broker_report_budget > 1024 ||
        options.plan_budget == 0 || options.plan_budget > 1024 || options.idle_pause.count() < 0 ||
        options.idle_pause > std::chrono::seconds(1) || options.max_run_time.count() < 0 ||
        options.max_run_time > std::chrono::hours(24) || options.drain_timeout.count() <= 0 ||
        options.drain_timeout > std::chrono::hours(24)) {
        throw std::invalid_argument("invalid trading loop budget or timeout");
    }
}

// 主循环的第一阶段：让适配器收消息，再把有限条队首回报交给 Engine。
// 输出 failed=true 时回报仍保留在适配器/Engine 中，不会静默丢弃成交事实。
[[maybe_unused]] StepResult process_broker_reports(
    Engine& engine,
    BrokerReportSource& source,
    std::size_t budget,
    Clock::time_point now,
    TradingRunStats& stats
) noexcept {
    stats.broker_error = source.poll_reports(now);
    if (stats.broker_error != BrokerSourceError::None) {
        engine.stop();
        return {false, true};
    }
    StepResult step;
    for (std::size_t count = 0; count < budget; ++count) {
        // Engine 已保留上一条等待保存的回报时，先让它腾出位置，不再取新的一条。
        if (engine.get_has_deferred_broker_report()) {
            break;
        }
        const auto* broker_report = source.get_front_broker_report();
        if (!broker_report) {
            break;
        }
        const auto result = engine.on_order_report(*broker_report, now);
        switch (result.error) {
            case OrderReportError::None:
            case OrderReportError::Duplicate:
            case OrderReportError::Deferred:
                // Deferred 也算“已接管”：Engine 留有副本，会在 poll 中自行重试保存。
                if (!source.pop_broker_report()) {
                    stats.broker_error = BrokerSourceError::InvalidMessage;
                    engine.stop();
                    return {step.progress, true};
                }
                ++stats.consumed_reports;
                step.progress = true;
                break;
            case OrderReportError::RetryLater:
                return step;  // 没接管，队首保留，下一轮再尝试。
            default:
                // 包括未知订单、非法回报、已暂停；不弹出队首，交给退出后的核对。
                return {step.progress, true};
        }
    }
    return step;
}

// 主循环的计划阶段：把计划逐笔交给 Engine::place，不直接调用券商。
// 暂时没容量时保留队首；风控/参数明确拒绝时记录拒绝并消费该计划；异常暂停时保留。
[[maybe_unused]] StepResult process_trade_plans(
    Engine& engine,
    TradePlansQueue& plans,
    std::size_t budget,
    Clock::time_point now,
    TradingRunStats& stats,
    TradePlanSource* source
) noexcept {
    StepResult step;
    for (std::size_t count = 0; count < budget; ++count) {
        const auto* plan = plans.get_front();
        if (!plan) {
            break;
        }
        const auto result = engine.place(
            plan->limits, plan->order_id, plan->side, plan->quantity, plan->limit_price, now
        );
        switch (result.error) {
            case PlaceError::None:
                ++stats.accepted_plans;
                break;
            case PlaceError::InvalidOrderId:
            case PlaceError::PreparationRejected:
                ++stats.rejected_plans;
                stats.last_rejected_plan_id = plan->order_id;
                stats.last_rejected_plan = result;
                break;
            case PlaceError::OrderCapacityReached:
            case PlaceError::StorageQueueFull:
            case PlaceError::ReportBackpressure:
                return step;  // 先处理已有订单，稍后再尝试同一条计划。
            default:
                return {step.progress, true};
        }
        // 成功 place 只表示准备保存已排队。接入层必须等此序号的落盘确认后才能答复上游。
        if (source) source->on_plan_processed(*plan, result, engine.get_last_requested_sequence());
        (void)plans.pop_front();
        step.progress = true;
    }
    return step;
}

// 判断已接受工作是否真正结束。队列空不等于没有在途订单，必须同时检查 Engine。
// 这只是当前接入缓冲区与本地状态的收尾条件，不等于启动/重连后的券商对账。
[[maybe_unused]] bool
get_all_accepted_work_finished(const Engine& engine, const BrokerReportSource& source) noexcept {
    return engine.get_active_order_count() == 0 && engine.get_pending_storage_count() == 0 &&
           engine.get_pending_broker_count() == 0 && !engine.get_has_deferred_broker_report() &&
           source.get_front_broker_report() == nullptr;
}

// 检查暂停和两种期限；这里只返回判断结果，不修改账务，也不延长原有期限。
[[maybe_unused]] std::optional<TradingRunReason> get_run_failure(
    const Engine& engine,
    const TradingRunOptions& options,
    Clock::time_point started_at,
    const std::optional<Clock::time_point>& draining_since,
    Clock::time_point now
) noexcept {
    if (engine.get_halted()) {
        return TradingRunReason::EngineHalted;
    }
    if (draining_since && now - *draining_since >= options.drain_timeout) {
        return TradingRunReason::DrainTimeout;
    }
    if (options.max_run_time.count() > 0 && now - started_at >= options.max_run_time) {
        return TradingRunReason::RunTimeout;
    }
    return std::nullopt;
}

// 构造退出报告。退出后禁止继续 place/poll，避免调用者误用“已结束”的运行实例。
// 停止只锁住 Engine，不清空活动订单和等待项；异常时还需要保存这些现场做恢复。
[[maybe_unused]] TradingRunResult finish_run(
    TradingRunReason reason,
    Engine& engine,
    const TradingRunStats& stats,
    Clock::time_point started_at,
    Clock::time_point now
) noexcept {
    engine.stop();
    return {
        reason,
        stats,
        now - started_at,
        engine.get_active_order_count(),
        engine.get_pending_storage_count()
    };
}

// 一整轮没有进展时短暂让出CPU；这不是“等待成交”，下一轮仍处理所有事件来源。
// sleep_for 的恢复时间受调度影响；idle_pause 是可调参数，不能当作已测出的最优延迟。
[[maybe_unused]] void wait_when_idle(std::chrono::microseconds idle_pause) {
    if (idle_pause.count() == 0) {
        std::this_thread::yield();
    } else {
        std::this_thread::sleep_for(idle_pause);
    }
}
}  // namespace

TradingRunResult run_trading_loop(
    Engine& engine,
    BrokerReportSource& broker_reports,
    TradePlansQueue& plans,
    const std::atomic<bool>& stop_requested,
    TradingRunOptions options,
    TradePlanSource* plan_source
) {
    validate_options(options);
    const auto started_at = Clock::now();
    std::optional<Clock::time_point> draining_since;
    TradingRunStats stats;

    for (;;) {
        const auto now = Clock::now();
        ++stats.iterations;

        // 停止请求只切换为“收尾”，不能立刻把循环退出，否则会漏成交和保存确认。
        if (stop_requested.load(std::memory_order_relaxed) && !draining_since) {
            draining_since = now;
        }
        if (const auto failure =
                get_run_failure(engine, options, started_at, draining_since, now)) {
            return finish_run(*failure, engine, stats, started_at, now);
        }

        // 先处理已经发生的券商回报；配套函数遇到暂忙会保留队首，避免丢消息。
        const auto report_step = process_broker_reports(
            engine, broker_reports, options.broker_report_budget, now, stats
        );
        if (report_step.failed) {
            const auto reason = stats.broker_error == BrokerSourceError::None
                                    ? TradingRunReason::EngineHalted
                                    : TradingRunReason::BrokerFailure;
            return finish_run(reason, engine, stats, started_at, now);
        }
        bool made_progress = report_step.progress;

        // 复用已有调度：处理存储确认、重试积压回报、提交已保存的订单。
        // poll 返回值只表示是否有订单提交成功；保存序号变化也算本轮取得进展。
        const auto previous_sequence = engine.get_committed_sequence();
        made_progress = engine.poll(now) || made_progress;
        made_progress = (engine.get_committed_sequence() != previous_sequence) || made_progress;
        if (engine.get_halted()) {
            return finish_run(TradingRunReason::EngineHalted, engine, stats, started_at, now);
        }

        // 决策连接断开仅表示没有新输入；已有订单的券商回报和保存仍照常推进。
        // 收尾阶段仍调用它，以发送已经落盘的接单回执，但不再接受新计划。
        if (plan_source) {
            made_progress =
                plan_source->poll_plans(plans, engine, !draining_since) || made_progress;
        }

        // 只有正常运行阶段才接受新计划；收尾阶段仍继续上面的回报和存储处理。
        if (!draining_since) {
            const auto plan_step =
                process_trade_plans(engine, plans, options.plan_budget, now, stats, plan_source);
            if (plan_step.failed) {
                return finish_run(TradingRunReason::EngineHalted, engine, stats, started_at, now);
            }
            made_progress = plan_step.progress || made_progress;
        }

        // 计划队列空只说明“没新计划”，还要等活动订单和保存等待都结束。
        if (get_all_accepted_work_finished(engine, broker_reports)) {
            if (draining_since) {
                return finish_run(
                    TradingRunReason::StoppedAfterDrain, engine, stats, started_at, now
                );
            }
            if (options.finish_when_idle && plans.get_size() == 0) {
                return finish_run(TradingRunReason::Completed, engine, stats, started_at, now);
            }
        }
        if (!made_progress) {
            wait_when_idle(options.idle_pause);
        }
    }
}
