#include "scripted_broker.h"

#include <limits>
#include <stdexcept>

ScriptedBroker::ScriptedBroker(std::span<const ScriptedOrder> scripts) {
    if (scripts.size() > max_orders) {
        throw std::invalid_argument("too many scripted orders");
    }
    for (const auto& script : scripts) {
        const auto& order = script.expected_order;
        if (order.id <= 0 || order.quantity <= 0 || order.limit_price <= 0 ||
            (order.side != Side::Buy && order.side != Side::Sell) || order.done ||
            order.filled_quantity != 0 || order.filled_amount != 0 || order.fee != 0 ||
            script.report_count > script.reports.size() ||
            (script.submit_status != BrokerSubmitStatus::Submitted &&
             script.submit_status != BrokerSubmitStatus::Rejected &&
             script.submit_status != BrokerSubmitStatus::Unknown)) {
            throw std::invalid_argument("invalid scripted order");
        }
        for (std::size_t i = 0; i < script_count_; ++i) {
            if (scripts_[i].script.expected_order.id == order.id) {
                throw std::invalid_argument("duplicate scripted order id");
            }
        }
        for (std::size_t i = 0; i < script.report_count; ++i) {
            const auto delay = script.reports[i].delay;
            if (delay.count() < 0 || delay > std::chrono::hours(24) ||
                (i != 0 && delay < script.reports[i - 1].delay)) {
                throw std::invalid_argument("invalid scripted report delay");
            }
        }
        auto& state = scripts_[script_count_++];
        state.script = script;
        state.remaining_retries = script.retries_before_accept;
    }
}

BrokerSubmitResult ScriptedBroker::try_submit(const Order& order) noexcept {
    ++submit_attempts_;
    if (!last_poll_time_) {
        return {BrokerSubmitStatus::RetryLater, -1001};
    }
    for (std::size_t i = 0; i < script_count_; ++i) {
        auto& state = scripts_[i];
        const auto& expected = state.script.expected_order;
        if (expected.id != order.id) {
            continue;
        }
        if (state.accepted_at || order.side != expected.side ||
            order.quantity != expected.quantity || order.limit_price != expected.limit_price ||
            order.done || order.filled_quantity != 0 || order.filled_amount != 0 ||
            order.fee != 0) {
            return {BrokerSubmitStatus::Rejected, -1002};
        }
        if (state.remaining_retries != 0) {
            --state.remaining_retries;
            return {BrokerSubmitStatus::RetryLater, 0};
        }
        if (state.script.submit_status == BrokerSubmitStatus::Rejected) {
            return {BrokerSubmitStatus::Rejected, -1003};
        }
        // Unknown 脚本刻意模拟“券商实际上已接管，但调用方没拿到确定结果”。
        // Engine 应暂停核对；如果盲目重发，测试器会发现同一单被重复提交。
        state.accepted_order = order;
        state.accepted_at = *last_poll_time_;
        ++accepted_count_;
        return {state.script.submit_status, 0};
    }
    return {BrokerSubmitStatus::Rejected, -1004};
}

BrokerSourceError ScriptedBroker::poll_reports(Clock::time_point now) noexcept {
    if (last_poll_time_ && now < *last_poll_time_) {
        return BrokerSourceError::ClockWentBackwards;
    }
    last_poll_time_ = now;
    std::size_t emitted = 0;
    // 一轮最多查看64笔脚本，每笔最多4条，并且最多发布16条，工作量有明确上限。
    for (std::size_t checked = 0; checked < script_count_; ++checked) {
        const auto index = (next_script_to_poll_ + checked) % script_count_;
        auto& state = scripts_[index];
        while (state.accepted_at && state.next_report < state.script.report_count) {
            const auto& next = state.script.reports[state.next_report];
            if (now - *state.accepted_at < next.delay) {
                break;  // 该单后面的回报时间更晚，本轮无需继续检查该单。
            }
            if (!reports_.push(next.broker_report)) {
                // Engine 还没消费旧回报：不能前移脚本位置，否则这条成交就丢了。
                next_script_to_poll_ = index;
                return BrokerSourceError::None;
            }
            ++state.next_report;
            if (++emitted == report_capacity) {
                next_script_to_poll_ = (index + 1) % script_count_;
                return BrokerSourceError::None;
            }
        }
    }
    if (script_count_ != 0) {
        next_script_to_poll_ = (next_script_to_poll_ + 1) % script_count_;
    }
    return BrokerSourceError::None;
}

const BrokerOrderReport* ScriptedBroker::get_front_broker_report() const noexcept {
    return reports_.get_front();
}

bool ScriptedBroker::pop_broker_report() noexcept { return reports_.pop_front(); }
