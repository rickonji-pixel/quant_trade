#pragma once
#include "backtest/backtest_engine.h"
namespace backtest {
// 双均线：短线高于长线且空仓时买入；低于时卖出可卖持仓。
// buy_quantity为0时按预算求股数，正数则固定股数。
// 每个回测实例使用独立策略对象，均线累计值不会串到下一次回测。
class MovingAverageStrategy final : public Strategy {
public:
    MovingAverageStrategy(std::size_t short_window, std::size_t long_window, Quantity buy_quantity, TradingRules rules = {});
    void on_close(HistoryView, const Portfolio&, std::vector<OrderRequest>& output) override;
private:
    std::size_t short_window_, long_window_, seen_{};
    Quantity buy_quantity_;
    TradingRules rules_;
    std::vector<long double> short_sums_, long_sums_;
};
// 买入并持有作为基准。每次收盘为空仓时才提出买单；遇到拒单会在下个收盘重新提出。
class BuyAndHoldStrategy final : public Strategy {
public:
    explicit BuyAndHoldStrategy(TradingRules rules, Quantity quantity = 0) : rules_(rules), quantity_(quantity) {}
    void on_close(HistoryView, const Portfolio&, std::vector<OrderRequest>&) override;
private:
    TradingRules rules_;
    Quantity quantity_;
};
} // namespace backtest
