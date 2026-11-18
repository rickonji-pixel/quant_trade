#include "backtest/strategy.h"
#include <cmath>
#include <stdexcept>
namespace backtest {
MovingAverageStrategy::MovingAverageStrategy(std::size_t short_window, std::size_t long_window, Quantity quantity, TradingRules rules)
    : short_window_(short_window), long_window_(long_window), buy_quantity_(quantity), rules_(rules) {
    if (!short_window || short_window >= long_window || quantity < 0)
        throw std::invalid_argument("要求 0 < 短窗口 < 长窗口，买入数量不能为负（0表示按预算计算）");
}
void MovingAverageStrategy::on_close(HistoryView history, const Portfolio& account, std::vector<OrderRequest>& orders) {
    const auto days = history.get_days();
    if (days.size() != seen_ + 1) throw std::logic_error("策略必须按交易日逐次调用，不能复用到其他回测");
    ++seen_;
    if (short_sums_.empty()) { short_sums_.resize(account.get_symbol_count()); long_sums_.resize(account.get_symbol_count()); }
    orders.clear();
    for (SymbolId symbol = 0; symbol < account.get_symbol_count(); ++symbol) {
        const auto value = [&](std::size_t day) {
            const auto& bar = days[day].bars.at(symbol);
            return static_cast<long double>(bar.close) * bar.factor;
        };
        // 每天增加新值、减去离开窗口的旧值，无需每次复制/扫描完整历史。
        short_sums_[symbol] += value(seen_ - 1);
        long_sums_[symbol] += value(seen_ - 1);
        if (seen_ > short_window_) short_sums_[symbol] -= value(seen_ - short_window_ - 1);
        if (seen_ > long_window_) long_sums_[symbol] -= value(seen_ - long_window_ - 1);
        if (!std::isfinite(short_sums_[symbol]) || !std::isfinite(long_sums_[symbol])) throw std::overflow_error("均线计算溢出");
        if (seen_ < long_window_) continue;
        const auto fast = short_sums_[symbol] / short_window_;
        const auto slow = long_sums_[symbol] / long_window_;
        const auto& position = account.get_position(symbol);
        if (fast > slow && position.quantity == 0) {
            const bool at_execution = buy_quantity_ == 0 && (rules_.execution_model == ExecutionModel::OpeningBookV3 || rules_.execution_model == ExecutionModel::OpeningWindowV4);
            orders.push_back({symbol,Side::Buy,at_execution ? 0 : buy_quantity_ ? buy_quantity_ : calculate_buy_quantity(account.get_cash(),days.back().bars[symbol].close,rules_),0,at_execution});
        }
        else if (fast < slow && position.quantity > position.locked_quantity)
            orders.push_back({symbol, Side::Sell, position.quantity - position.locked_quantity});
    }
}
void BuyAndHoldStrategy::on_close(HistoryView history, const Portfolio& account, std::vector<OrderRequest>& orders) {
    orders.clear();
    for (SymbolId symbol = 0; symbol < account.get_symbol_count(); ++symbol) {
        if (account.get_position(symbol).quantity != 0) continue;
        const bool at_execution = quantity_ == 0 && (rules_.execution_model == ExecutionModel::OpeningBookV3 || rules_.execution_model == ExecutionModel::OpeningWindowV4);
        const Quantity quantity = at_execution ? 0 : quantity_ ? quantity_ : calculate_buy_quantity(account.get_cash(), history.get_days().back().bars[symbol].close, rules_);
        orders.push_back({symbol,Side::Buy,quantity,0,at_execution});
    }
}
} // namespace backtest
