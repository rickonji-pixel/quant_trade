#include "backtest/portfolio.h"
#include "backtest/fill_model.h"

#include <limits>
#include <stdexcept>

namespace backtest {

Portfolio::Portfolio(Money initial_cash, std::size_t symbol_count) : bought_in_window_(symbol_count), cash_(initial_cash) {
    if (initial_cash < 0 || symbol_count == 0) {
        throw std::invalid_argument("初始现金不能为负，标的数量必须大于零");
    }
    cash_ = round_money(initial_cash); // 与Python账户一致：初始现金也四舍五入到分。
    positions_.resize(symbol_count);
}

ApplyFillError Portfolio::check_fill(const Fill& fill) const noexcept {
    if (fill.symbol >= positions_.size()) return ApplyFillError::InvalidSymbol;
    if (fill.side != Side::Buy && fill.side != Side::Sell) return ApplyFillError::InvalidSide;
    if (fill.quantity <= 0) return ApplyFillError::InvalidQuantity;
    if (fill.price <= 0) return ApplyFillError::InvalidPrice;
    if (fill.fee < 0) return ApplyFillError::InvalidFee;
    if (fill.notional < 0) return ApplyFillError::InvalidPrice;

    constexpr auto max_value = std::numeric_limits<Money>::max();
    if (fill.price > max_value / fill.quantity) return ApplyFillError::ArithmeticOverflow;
    const __int128_t rounded = ((__int128_t(fill.price) * fill.quantity + 50) / 100) * 100;
    if (rounded > max_value) return ApplyFillError::ArithmeticOverflow;
    if (fill.notional && (fill.notional % 100 || __int128_t(fill.notional) < __int128_t(fill.price) * fill.quantity ||
        __int128_t(fill.notional) - __int128_t(fill.price) * fill.quantity >= fill.quantity))
        return ApplyFillError::InvalidPrice;
    const Money trade_amount = fill.notional ? fill.notional : static_cast<Money>(rounded);
    if (total_fees_ > max_value - fill.fee) return ApplyFillError::ArithmeticOverflow;

    const auto& position = positions_[fill.symbol];
    if (fill.side == Side::Buy) {
        if (fill.fee > max_value - trade_amount) return ApplyFillError::ArithmeticOverflow;
        if (cash_ < trade_amount + fill.fee) return ApplyFillError::InsufficientCash;
        if (position.quantity > max_value - fill.quantity) return ApplyFillError::ArithmeticOverflow;
    } else {
        if (position.quantity - position.locked_quantity < fill.quantity) return ApplyFillError::InsufficientPosition;
        // 费用可能大于小额卖出的所得；净流入为负时，需要已有现金补足费用。
        const Money net_proceeds = trade_amount - fill.fee;
        if (net_proceeds >= 0 && cash_ > max_value - net_proceeds)
            return ApplyFillError::ArithmeticOverflow;
        if (net_proceeds < 0 && cash_ < -net_proceeds) return ApplyFillError::InsufficientCash;
    }
    return ApplyFillError::None;
}

ApplyFillError Portfolio::apply_fill(const Fill& fill) noexcept {
    const auto error = check_fill(fill);
    if (error != ApplyFillError::None) return error;

    // 检查全部完成后再修改：失败时不能留下“钱扣了、持仓没加”的半状态。
    auto& position = positions_[fill.symbol];
    const Money amount = fill.notional ? fill.notional : round_money(__int128_t(fill.price) * fill.quantity);
    if (fill.side == Side::Buy) {
        cash_ -= amount + fill.fee;
        position.quantity += fill.quantity;
    } else {
        cash_ += amount - fill.fee;
        position.quantity -= fill.quantity;
    }
    total_fees_ += fill.fee;
    return ApplyFillError::None;
}

// 公司事件由引擎按日期调用一次；金额已经按登记日持仓计算，不按当前持仓重算。
void Portfolio::add_dividend_receivable(Money amount) {
    if (amount < 0 || receivable_ > std::numeric_limits<Money>::max() - amount)
        throw std::overflow_error("应收分红溢出或为负");
    receivable_ += amount;
}
void Portfolio::pay_dividend(Money amount) {
    if (amount < 0 || amount > receivable_ || cash_ > std::numeric_limits<Money>::max() - amount)
        throw std::runtime_error("分红到账金额非法或现金溢出");
    cash_ += amount;
    receivable_ -= amount;
}
void Portfolio::add_shares(SymbolId symbol, Quantity quantity, bool available) {
    auto& position = positions_.at(symbol);
    if (quantity < 0 || position.quantity > std::numeric_limits<Quantity>::max() - quantity)
        throw std::overflow_error("新增股份溢出");
    position.quantity += quantity;
    if (!available) position.locked_quantity += quantity;
}
void Portfolio::release_shares(SymbolId symbol, Quantity quantity) {
    auto& position = positions_.at(symbol);
    if (quantity < 0 || quantity > position.locked_quantity) throw std::runtime_error("解锁股份数量非法");
    position.locked_quantity -= quantity;
}

}  // namespace backtest
