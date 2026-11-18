#include "backtest/fill_model.h"
#include <limits>
#include <algorithm>
#include <stdexcept>
namespace backtest {
void validate_rules(const TradingRules& r) {
    if (r.opening_offset_ticks < 0 || (r.execution_model != ExecutionModel::NextOpenV1 && r.execution_model != ExecutionModel::OpeningLimitV2 && r.execution_model != ExecutionModel::OpeningBookV3 && r.execution_model != ExecutionModel::OpeningWindowV4))
        throw std::invalid_argument("开盘限价档数或执行模型非法");
    if (r.max_chase_rate < 0 || r.max_chase_rate >= rate_scale || r.minute_participation_rate <= 0 || r.minute_participation_rate > rate_scale ||
        r.retry_seconds <= 0 || r.retry_seconds > 60 || r.execution_seconds != (r.execution_model == ExecutionModel::OpeningWindowV4 ? 1800 : 60) ||
        r.crossing_volume_rate < 0 || r.crossing_volume_rate > rate_scale || r.submission_delay_minutes < 1 || r.submission_delay_minutes >= 30)
        throw std::invalid_argument("追价/成交量参数非法，分钟模型只支持60秒执行窗口");
    if (r.buy_lot_size <= 0 || r.price_tick <= 0 || r.minimum_fee < 0 ||
        r.slippage_rate < 0 || r.slippage_rate >= rate_scale || r.invest_rate <= 0 || r.invest_rate > rate_scale ||
        r.commission_rate < 0 || r.commission_rate >= rate_scale || r.sell_tax_rate < 0 || r.sell_tax_rate >= rate_scale ||
        r.transfer_fee_rate < 0 || r.transfer_fee_rate >= rate_scale || r.dividend_tax_rate < 0 || r.dividend_tax_rate >= rate_scale)
        throw std::invalid_argument("交易单位、价格单位、费用或滑点参数非法");
}
namespace {
Money checked(__int128_t value) {
    if (value < 0 || value > std::numeric_limits<Money>::max()) throw std::overflow_error("金额计算溢出");
    return static_cast<Money>(value);
}
}
Money round_money(__int128_t value) {
    if (value < 0) throw std::invalid_argument("金额不能为负");
    return checked(((value + 50) / 100) * 100);
}
// 金额单位为万分之一元，费率单位为亿分之一；乘法用128位，再按分四舍五入。
Money calculate_rate(Money amount, std::int64_t rate) {
    return checked(((__int128_t(amount) * rate + __int128_t(rate_scale) * 50) / (__int128_t(rate_scale) * 100)) * 100);
}
// 每个费用分项先舍入，再相加，与Python Decimal的逐项计算顺序保持一致。
Money calculate_fees(Money amount, Side side, const TradingRules& r) {
    const __int128_t commission = std::max(__int128_t(r.minimum_fee) * rate_scale, __int128_t(amount) * r.commission_rate);
    const auto rounded_commission = checked(((commission + __int128_t(rate_scale) * 50) / (__int128_t(rate_scale) * 100)) * 100);
    return checked(__int128_t(rounded_commission) + calculate_rate(amount, r.transfer_fee_rate) +
                   (side == Side::Sell ? calculate_rate(amount, r.sell_tax_rate) : 0));
}
Money quote_price(Money raw_price, Side side, const TradingRules& r) {
    // 用128位中间值避免 price * 比例溢出；买入上取整、卖出下取整到报价单位。
    // __int128 是本模块选用 GCC/Clang 的原因，最后仍严格检查 int64 可表示范围。
    using Wide = __int128_t;
    const Wide numerator = Wide(raw_price) * (rate_scale + (side == Side::Buy ? r.slippage_rate : -r.slippage_rate));
    const Wide denominator = Wide(rate_scale) * r.price_tick;
    const Wide ticks = side == Side::Buy ? (numerator + denominator - 1) / denominator : numerator / denominator;
    const Wide price = ticks * r.price_tick;
    if (price <= 0 || price > std::numeric_limits<Money>::max()) throw std::overflow_error("成交报价超出范围");
    return static_cast<Money>(price);
}
// 按给定现金与参考价计算可支付股数。V3在执行时调用，旧模型在前一日收盘调用。
Quantity calculate_buy_quantity(Money cash, Money raw_close, const TradingRules& r) {
    const Money price = r.execution_model == ExecutionModel::OpeningLimitV2
        ? std::max(quote_price(raw_close, Side::Buy, r), get_opening_limit({0, Side::Buy, 1}, DailyBar{raw_close, raw_close}, r))
        : quote_price(raw_close, Side::Buy, r);
    const __int128_t budget_numerator = __int128_t(cash) * r.invest_rate;
    Quantity left = 0;
    Quantity right = static_cast<Quantity>(budget_numerator / rate_scale / price / r.buy_lot_size);
    // 二分求最大可支付整手数，比Python逐手递减在大账户场景更稳定。
    while (left < right) {
        const auto middle = left + (right - left) / 2 + (right - left) % 2;
        const auto amount = round_money(__int128_t(middle) * r.buy_lot_size * price);
        const auto fees = calculate_fees(amount, Side::Buy, r);
        if ((__int128_t(amount) + fees) * rate_scale <= budget_numerator) left = middle;
        else right = middle - 1;
    }
    return left * r.buy_lot_size;
}
Money get_opening_limit(const OrderRequest& order, const DailyBar& bar, const TradingRules& r) {
    validate_rules(r);
    if (order.side != Side::Buy && order.side != Side::Sell) throw std::invalid_argument("买卖方向非法");
    if (bar.open <= 0 || bar.open % r.price_tick || order.limit_price < 0 || order.limit_price % r.price_tick)
        throw std::invalid_argument("开盘价及策略限价必须为有效价格档位");
    if (bar.upper_limit < 0 || bar.lower_limit < 0 || bar.upper_limit % r.price_tick || bar.lower_limit % r.price_tick ||
        (bar.upper_limit && bar.open > bar.upper_limit) || (bar.lower_limit && bar.open < bar.lower_limit))
        throw std::invalid_argument("开盘价与当日涨跌停边界不一致");
    __int128_t price = __int128_t(bar.open) + (order.side == Side::Buy ? 1 : -1) * __int128_t(r.opening_offset_ticks) * r.price_tick;
    if (order.side == Side::Buy) {
        if (bar.upper_limit) price = std::min(price, __int128_t(bar.upper_limit));
        if (order.limit_price) price = std::min(price, __int128_t(order.limit_price));
    } else {
        price = std::max(price, __int128_t(std::max(bar.lower_limit, r.price_tick)));
        if (order.limit_price) price = std::max(price, __int128_t(order.limit_price));
    }
    if (price <= 0 || price > std::numeric_limits<Money>::max()) throw std::overflow_error("开盘委托限价溢出");
    return static_cast<Money>(price);
}
Money get_chase_limit(Money reference, Side side, const TradingRules& r) {
    if (reference <= 0 || reference % r.price_tick) throw std::invalid_argument("首次执行参考价非法");
    const __int128_t n = __int128_t(reference) * (rate_scale + (side == Side::Buy ? r.max_chase_rate : -r.max_chase_rate));
    const __int128_t d = __int128_t(rate_scale) * r.price_tick;
    // 买入上限向下取整，卖出下限向上取整，保证不因价格档位舍入越过0.5%边界。
    return checked((side == Side::Buy ? n / d : (n + d - 1) / d) * r.price_tick);
}
Money get_window_limit(const OrderRequest& order, const DailyBar& bar, const TradingRules& r) {
    Money price = get_chase_limit(bar.open, order.side, r);
    if (order.limit_price) price = order.side == Side::Buy ? std::min(price, order.limit_price) : std::max(price, order.limit_price);
    if (order.side == Side::Buy && bar.upper_limit) price = std::min(price, bar.upper_limit);
    if (order.side == Side::Sell && bar.lower_limit) price = std::max(price, bar.lower_limit);
    return price;
}
Quantity calculate_quantity_at_limit(Money cash, Money price, const TradingRules& r) {
    if (price <= 0) throw std::invalid_argument("预算限价必须为正");
    const __int128_t budget = __int128_t(cash) * r.invest_rate;
    Quantity lo = 0, hi = static_cast<Quantity>(budget / rate_scale / price / r.buy_lot_size);
    while (lo < hi) {
        const auto mid = lo + (hi - lo + 1) / 2;
        const Money amount = round_money(__int128_t(mid) * r.buy_lot_size * price);
        if ((__int128_t(amount) + calculate_fees(amount, Side::Buy, r)) * rate_scale <= budget) lo = mid;
        else hi = mid - 1;
    }
    return lo * r.buy_lot_size;
}
WindowMatch match_window(const OrderRequest& order, const DailyBar& bar, const TradingRules& r, const WindowQuantities& used) {
    WindowMatch result;
    if (!bar.tradable) { result.reason = "not_tradable"; return result; }
    if (bar.window_minutes.size() != execution_window_minutes) throw std::invalid_argument("缺少9:30—10:00完整分钟行情");
    if (!bar.official_open_known_by_0930) { result.reason = "official_open_not_available_at_submission"; return result; }
    const Money cap = get_window_limit(order, bar, r);
    Quantity quantity = 0;
    __int128_t amount = 0;
    for (std::size_t i = r.submission_delay_minutes; i < execution_window_minutes && quantity < order.quantity; ++i) {
        const auto& m = bar.window_minutes[i];
        if (!m.present) throw std::invalid_argument("半小时分钟缺失，不能当成无成交");
        if (!m.volume) continue;
        if ((order.side == Side::Buy && bar.upper_limit && m.low >= bar.upper_limit) ||
            (order.side == Side::Sell && bar.lower_limit && m.high <= bar.lower_limit)) continue;
        const bool inside = order.side == Side::Buy ? m.high <= cap : m.low >= cap;
        const bool touches = order.side == Side::Buy ? m.low <= cap : m.high >= cap;
        if (!touches) continue;
        const auto discount = inside ? rate_scale : r.crossing_volume_rate;
        const Quantity capacity = static_cast<Quantity>(__int128_t(m.volume) * r.minute_participation_rate * discount / rate_scale / rate_scale);
        Quantity q = std::min(order.quantity - quantity, std::max(Quantity{0}, capacity - used[i]));
        if (order.side == Side::Buy) q = q / r.buy_lot_size * r.buy_lot_size;
        if (!q) continue;
        const Money price = inside ? quote_price(m.open, order.side, r) : cap;
        if (price < m.low || price > m.high || (order.side == Side::Buy ? price > cap : price < cap)) continue;
        result.quantities[i] = q; result.prices[i] = price;
        quantity += q; amount += round_money(__int128_t(q) * price);
        (void)checked(amount);
    }
    if (!quantity) { result.reason = "no_eligible_window_liquidity"; return result; }
    // 均价向下保留万分之一元，账户按精确累计金额扣款，不用舍入均价反算金额。
    const Money notional = checked(amount);
    result.fill = Fill{order.symbol, order.side, quantity, notional / quantity, calculate_fees(notional, order.side, r), notional};
    return result;
}
MatchResult match_first_minute(const OrderRequest& order, const DailyBar& bar, const TradingRules& r, Quantity already_filled) {
    const auto& minute = bar.opening_minute;
    if (!bar.tradable) return {{}, "not_tradable"};
    if (!minute.present) throw std::invalid_argument("缺少排除集合竞价的09:30—09:31分钟行情，禁止退回日线撮合");
    if (!bar.tradable) return {{}, "not_tradable"};
    if (minute.volume == 0 || minute.open <= 0) return {{}, "no_continuous_trade"};
    if (order.quantity <= 0) return {{}, "insufficient_cash_at_execution"};
    if (minute.open % r.price_tick) return {{}, "invalid_minute_price"};
    if ((bar.upper_limit && order.side == Side::Buy && minute.open >= bar.upper_limit) ||
        (bar.lower_limit && order.side == Side::Sell && minute.open <= bar.lower_limit)) return {{}, "locked_price_limit"};
    const Money price = quote_price(minute.open, order.side, r);
    Money limit = get_chase_limit(minute.open, order.side, r);
    if (order.limit_price) limit = order.side == Side::Buy ? std::min(limit,order.limit_price) : std::max(limit,order.limit_price);
    if ((order.side == Side::Buy && price > limit) || (order.side == Side::Sell && price < limit)) return {{}, "chase_limit_exceeded"};
    if (price < minute.low || price > minute.high || (bar.upper_limit && price > bar.upper_limit) || (bar.lower_limit && price < bar.lower_limit))
        return {{}, "outside_first_minute_range"};
    Quantity capacity = static_cast<Quantity>(__int128_t(minute.volume) * r.minute_participation_rate / rate_scale);
    Quantity quantity = std::min(order.quantity, std::max(Quantity{0}, capacity - already_filled));
    if (order.side == Side::Buy) quantity = quantity / r.buy_lot_size * r.buy_lot_size;
    if (quantity <= 0) return {{}, "minute_volume_capacity"};
    const auto amount = round_money(__int128_t(price) * quantity);
    return {Fill{order.symbol,order.side,quantity,price,calculate_fees(amount,order.side,r)}, {}};
}
MatchResult match_at_open(const OrderRequest& order, const DailyBar& bar, const TradingRules& r) {
    validate_rules(r);
    if (order.side != Side::Buy && order.side != Side::Sell) return {{}, "invalid_side"};
    if (order.quantity <= 0 && !(order.size_at_execution && r.execution_model == ExecutionModel::OpeningBookV3)) return {{}, "invalid_quantity"};
    if (order.side == Side::Buy && order.quantity % r.buy_lot_size != 0) return {{}, "buy_lot_size"};
    if (r.execution_model == ExecutionModel::OpeningWindowV4) {
        const auto result = match_window(order, bar, r);
        return {result.fill, result.reason};
    }
    if (r.execution_model == ExecutionModel::OpeningBookV3) return match_first_minute(order,bar,r);
    if (!bar.tradable) return {{}, "not_tradable"};
    // V1 的开盘价是计算成交估价的输入，quote_price 会按买卖方向取整到档位。
    // V2 则以正式开盘报价推导委托限价，要求参考报价本身已落在档位上。
    if (bar.open <= 0 || (r.execution_model == ExecutionModel::OpeningLimitV2 && bar.open % r.price_tick != 0))
        return {{}, "invalid_open_price"};
    if (bar.upper_limit && order.side == Side::Buy && bar.open >= bar.upper_limit)
        return {{}, "open_at_upper_limit"};
    if (bar.lower_limit && order.side == Side::Sell && bar.open <= bar.lower_limit)
        return {{}, "open_at_lower_limit"};

    const Money price = quote_price(bar.open, order.side, r);
    const Money limit = r.execution_model == ExecutionModel::OpeningLimitV2 ? get_opening_limit(order, bar, r) : order.limit_price;
    if (limit && ((order.side == Side::Buy && price > limit) ||
        (order.side == Side::Sell && price < limit))) return {{}, "limit_price_exceeded"};
    // Python的此项过滤使用当日完整OHLC，属于日线事后撮合假设，不可解释成开盘实时信息。
    if (r.enforce_daily_range && (price < bar.low || price > bar.high)) return {{}, "outside_daily_range"};
    if ((bar.upper_limit && price > bar.upper_limit) || (bar.lower_limit && price < bar.lower_limit))
        return {{}, "slippage_outside_price_limits"};
    const Money amount = round_money(__int128_t(price) * order.quantity);
    return {Fill{order.symbol, order.side, order.quantity, price, calculate_fees(amount, order.side, r)}, {}};
}
} // namespace backtest
