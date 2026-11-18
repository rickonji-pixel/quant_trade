#pragma once

#include <vector>

#include "backtest/fill_model.h"

namespace backtest {

enum class ApplyFillError {
    None,
    InvalidSymbol,
    InvalidSide,
    InvalidQuantity,
    InvalidPrice,
    InvalidFee,
    InsufficientCash,
    InsufficientPosition,
    ArithmeticOverflow,
};

// 一个回测实例拥有一个 Portfolio：所有标的共用现金，各自记录持仓。
// 只由回测线程修改，查询引用不能跨越对象的生命周期。
class Portfolio {
public:
    // 初始为空仓。symbol_count 决定持仓数组大小，运行中不会扩容。
    Portfolio(Money initial_cash, std::size_t symbol_count);

    // 应用一笔成交。先完整检查，再同时更新现金、持仓和费用。
    // 失败时三个状态均保持原样；成功只表示记账完成，不负责输出文件。
    [[nodiscard]] ApplyFillError apply_fill(const Fill& fill) noexcept;

    // V4通过模拟券商驱动与模拟盘相同的交易核心，确认终态后更新该标的账户视图。
    ApplyFillError execute_window_order(std::int64_t id, const OrderRequest&, Money limit, const DailyBar&,
                                        const TradingRules&, const WindowQuantities& used, WindowMatch&);
    void finish_window();

    // 应收权益计入资产，派息日才成为可花的现金。
    void add_dividend_receivable(Money amount);
    void pay_dividend(Money amount);
    void add_shares(SymbolId symbol, Quantity quantity, bool available);
    void release_shares(SymbolId symbol, Quantity quantity);
    [[nodiscard]] Money get_receivable() const noexcept { return receivable_; }
    [[nodiscard]] Money get_cash() const noexcept { return cash_; }
    [[nodiscard]] Money get_total_fees() const noexcept { return total_fees_; }
    [[nodiscard]] std::size_t get_symbol_count() const noexcept { return positions_.size(); }
    [[nodiscard]] const Position& get_position(SymbolId symbol) const { return positions_.at(symbol); }

private:
    // 记账前统一检查，核心状态转换无需再次分散检查。
    // None 保证 apply_fill 中的加减乘法不会溢出，也不会造成负现金/负持仓。
    [[nodiscard]] ApplyFillError check_fill(const Fill& fill) const noexcept;

    std::vector<Quantity> bought_in_window_;
    Money receivable_{};             // 尚未到账的分红权益。
    Money cash_{};                    // 账户共享的现金，不是总资产。
    Money total_fees_{};              // 本次回测累计实际扣除的费用，便于核对收益。
    std::vector<Position> positions_; // 下标就是 SymbolId；A、B 的持仓互不覆盖。
};

}  // namespace backtest
