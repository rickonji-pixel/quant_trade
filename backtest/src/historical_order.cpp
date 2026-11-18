#include "backtest/portfolio.h"
#include "backtest/fill_model.h"
#include "engine.h"
#include <limits>
#include <stdexcept>

namespace backtest {
namespace {
// 历史券商只确认接单。成交价、数量由分钟行情模型产生，然后作为累计回报送回同一个 Engine。
class HistoricalBroker final : public BrokerGateway {
public:
    BrokerSubmitResult try_submit(const Order& order) noexcept override {
        submitted_id = order.id;
        return {BrokerSubmitStatus::Submitted, 0};
    }
    std::int64_t submitted_id{};
};
}

ApplyFillError Portfolio::execute_window_order(std::int64_t id, const OrderRequest& request, Money limit,
                                              const DailyBar& bar, const TradingRules& rules,
                                              const WindowQuantities& used, WindowMatch& match) {
    auto& holding = positions_.at(request.symbol);
    StorageSnapshot initial{};
    initial.account = {cash_, 0, holding.quantity, holding.quantity - holding.locked_quantity, 0};
    StorageRequestsQueue requests;
    StorageAcksQueue acknowledgements;
    HistoricalBroker broker;
    Engine engine(requests, acknowledgements, broker, initial);
    const auto clock = Engine::Clock::time_point{};  // 同步回放没有墙钟延迟。
    const auto confirm = [&] {
        StorageSnapshot write{};
        if (!requests.pop(write) || !acknowledgements.push({write.sequence, 0}))
            throw std::logic_error("历史委托缺少待确认的账户记录");
        (void)engine.poll(clock);
        if (engine.get_halted() || engine.get_committed_sequence() != write.sequence)
            throw std::logic_error("历史委托的账户记录未确认");
    };

    // 买单按限价预算。卖单成交可能优于卖出限价，按已知涨停价估算费用上界。
    const Money fee_price = request.side == Side::Sell && bar.upper_limit ? bar.upper_limit : limit;
    const Money fees = calculate_fees(round_money(__int128_t(request.quantity) * fee_price), request.side, rules);
    const auto maximum = std::numeric_limits<Quantity>::max();
    OrderLimits limits{maximum, maximum, rules.buy_lot_size, rules.price_tick, fees};
    const auto side = request.side == Side::Buy ? ::Side::Buy : ::Side::Sell;
    const auto placement = engine.place(limits, id, side, request.quantity, limit, clock);
    if (placement.error == PlaceError::PreparationRejected) {
        if (placement.prepare_error == PrepareError::InsufficientCash) return ApplyFillError::InsufficientCash;
        if (placement.prepare_error == PrepareError::InsufficientPosition) return ApplyFillError::InsufficientPosition;
        if (placement.prepare_error == PrepareError::AmountOverflow) return ApplyFillError::ArithmeticOverflow;
    }
    if (placement.error != PlaceError::None) throw std::logic_error("回放订单未通过交易核心下单检查");
    confirm();
    if (broker.submitted_id != id) throw std::logic_error("回放订单未到达历史券商");

    // 此处之后才可读成交分钟。同一委托多次成交只在终态结算最终的整单费用。
    match = match_window(request, bar, rules, used);
    BrokerOrderReport report{id};
    const auto deliver = [&] {
        if (engine.on_order_report(report, clock).error != OrderReportError::None)
            throw std::runtime_error("交易核心拒绝历史券商回报，请核对委托限价、数量和费用预留");
        confirm();
    };
    for (std::size_t i = 0; i < match.quantities.size(); ++i) {
        if (!match.quantities[i]) continue;
        report.cumulative_filled_quantity += match.quantities[i];
        report.cumulative_filled_amount += round_money(__int128_t(match.quantities[i]) * match.prices[i]);
        deliver();
    }
    report.done = true;  // 10:00撤余单；零成交同样必须收到终态，才释放预留。
    report.cumulative_fee = match.fill ? match.fill->fee : 0;
    deliver();
    const auto& settled = engine.get_account();
    if (engine.get_has_active_order() || settled.reserved_cash || settled.reserved_position)
        throw std::logic_error("窗口结束后仍有活动委托或预留");
    if (report.cumulative_fee > maximum - total_fees_) return ApplyFillError::ArithmeticOverflow;
    cash_ = settled.cash;
    holding.quantity = settled.position;
    // A股当日买入不能在同一开盘窗口卖出。日终策略生成的是下一交易日的委托。
    bought_in_window_[request.symbol] += request.side == Side::Buy ? report.cumulative_filled_quantity : 0;
    holding.locked_quantity = settled.position - settled.available_position;
    total_fees_ += report.cumulative_fee;
    return ApplyFillError::None;
}

void Portfolio::finish_window() {
    for (std::size_t i = 0; i < positions_.size(); ++i) {
        positions_[i].locked_quantity -= bought_in_window_[i];
        bought_in_window_[i] = 0;
    }
}
}  // namespace backtest
