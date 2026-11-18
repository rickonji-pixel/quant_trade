#include "backtest/backtest_engine.h"
#include <algorithm>
#include <limits>
#include <map>
#include <stdexcept>

namespace backtest {
namespace {
Money checked_money(__int128_t value) {
    if (value < 0 || value > std::numeric_limits<Money>::max()) throw std::overflow_error("账户金额/股份溢出");
    return static_cast<Money>(value);
}
const char* error_name(ApplyFillError error) {
    switch (error) {
    case ApplyFillError::InsufficientCash: return "insufficient_cash";
    case ApplyFillError::InsufficientPosition: return "insufficient_available_position";
    case ApplyFillError::ArithmeticOverflow: return "account_arithmetic_overflow";
    default: return "invalid_fill";
    }
}
DailyAccount mark_account(const Portfolio& account, const DailyMarket& day) {
    DailyAccount mark{day.day, account.get_cash(), 0, account.get_total_fees(), {}, account.get_receivable()};
    mark.quantities.reserve(account.get_symbol_count());
    __int128_t equity = __int128_t(mark.cash) + mark.receivable;
    for (SymbolId symbol = 0; symbol < account.get_symbol_count(); ++symbol) {
        const auto quantity = account.get_position(symbol).quantity;
        mark.quantities.push_back(quantity);
        equity += round_money(__int128_t(quantity) * day.bars[symbol].close);
        (void)checked_money(equity);
    }
    mark.equity = checked_money(equity);
    return mark;
}
}

BacktestResult BacktestEngine::run(TradingDay start_day, TradingDay end_day, TradingDay history_start) {
    if (has_run_) throw std::logic_error("一个回测实例只能运行一次");
    validate_rules(rules_);
    validate_market_data(market_);
    if (account_.get_symbol_count() != market_.symbols.size() || account_.get_cash() <= 0 ||
        account_.get_receivable() != 0 || account_.get_total_fees() != 0)
        throw std::invalid_argument("回测要求正初始现金、空仓、无未处理权益");
    for (SymbolId s = 0; s < account_.get_symbol_count(); ++s)
        if (account_.get_position(s).quantity != 0) throw std::invalid_argument("回测初始持仓必须为空");
    if (!start_day) start_day = market_.days.front().day;
    if (!end_day) end_day = market_.days.back().day;
    if (!history_start) history_start = market_.days.front().day;
    std::map<TradingDay, std::size_t> indices;
    for (std::size_t i = 0; i < market_.days.size(); ++i) indices.emplace(market_.days[i].day, i);
    if (!indices.contains(start_day) || !indices.contains(end_day) || !indices.contains(history_start) || history_start > start_day || start_day > end_day)
        throw std::invalid_argument("起止日期必须是已提供的交易日，且开始不晚于结束");
    has_run_ = true;
    BacktestResult result; result.initial_cash = account_.get_cash();
    result.history_start = history_start; result.start_day = start_day; result.end_day = end_day; result.rules = rules_;
    const auto history_index = indices.at(history_start);
    const auto active_days = indices.at(end_day) - indices.at(start_day) + 1;
    result.decisions.reserve(active_days);
    result.daily_accounts.reserve(active_days);
    std::vector<std::size_t> pending_order_indices; // 保存订单结果的下标，vector扩容不会使这些编号失效。
    std::uint64_t next_order_id = 1;

    // 事件预先按日期分组，日循环不反复扫描整个公司事件列表。
    std::vector<std::vector<std::size_t>> record_events_by_day(market_.days.size()), ex_events_by_day(market_.days.size()), release_events_by_day(market_.days.size());
    std::vector<Quantity> eligible_quantities(market_.actions.size());
    std::vector<Money> dividend_amounts(market_.actions.size());
    std::vector<Quantity> distributed_quantities(market_.actions.size());
    for (std::size_t i = 0; i < market_.actions.size(); ++i) {
        const auto& action = market_.actions[i];
        if (action.record_day < start_day || action.record_day > end_day) continue;
        record_events_by_day[indices.at(action.record_day)].push_back(i);
        ex_events_by_day[indices.at(action.ex_day)].push_back(i);
        release_events_by_day[indices.at(action.release_day)].push_back(i);
    }
    std::vector<bool> has_ex_event_today(market_.symbols.size());
    // 报单预算缓冲区在回测开始时一次分配，逐日复用，不在订单热路径动态分配。
    std::vector<Quantity> submission_available_positions(market_.symbols.size());
    std::vector<Quantity> minute_filled(market_.symbols.size());
    std::vector<WindowQuantities> window_used(market_.symbols.size());
    std::vector<OrderRequest> new_orders;
    new_orders.reserve(market_.symbols.size());
    const auto append_ledger_entry = [&](TradingDay day, SymbolId symbol, std::string_view kind,
                            std::uint64_t order_id, Money cash_delta, Money receivable_delta, Quantity quantity_delta,
                            std::size_t action = no_action, Quantity eligible_quantity = 0, Money gross = 0, Money tax = 0) {
        result.ledger.push_back({day, symbol, kind, order_id, cash_delta, receivable_delta, quantity_delta, account_.get_cash(), action, eligible_quantity, gross, tax});
    };
    for (std::size_t day_index = history_index; day_index < market_.days.size(); ++day_index) {
        const auto& day = market_.days[day_index];
        if (day.day > end_day) break;
        if (day.day < start_day) {
            new_orders.clear();
            strategy_.on_close(HistoryView(std::span<const DailyMarket>(market_.days.data() + history_index, day_index - history_index + 1)), account_, new_orders);
            continue; // 预热只推进指标，不产生成交或登记权益。
        }
        std::fill(has_ex_event_today.begin(), has_ex_event_today.end(), false);

        // 1. 先处理除权除息：股票参考价格改变时，账户必须同步出现应收权益/新增股份。
        for (auto i : ex_events_by_day[day_index]) {
            const auto& action = market_.actions[i];
            has_ex_event_today[action.symbol] = true;
            if (action.type == ActionType::CashDividend) {
                const auto gross = round_money(__int128_t(eligible_quantities[i]) * action.cash_per_share);
                dividend_amounts[i] = gross - calculate_rate(gross, rules_.dividend_tax_rate);
                account_.add_dividend_receivable(dividend_amounts[i]);
                append_ledger_entry(day.day, action.symbol, "dividend_receivable", 0, 0, dividend_amounts[i], 0, i, eligible_quantities[i], gross, gross - dividend_amounts[i]);
            } else {
                distributed_quantities[i] = checked_money(__int128_t(eligible_quantities[i]) * (action.share_ratio - 1));
                account_.add_shares(action.symbol, distributed_quantities[i], false);
                append_ledger_entry(day.day, action.symbol, "share_distribution", 0, 0, 0, distributed_quantities[i], i, eligible_quantities[i]);
            }
        }
        // 股份在上市日开盘前解锁；现金分红保守地在当日开盘成交之后才可用。
        for (auto i : release_events_by_day[day_index])
            if (market_.actions[i].type == ActionType::ShareDistribution)
                account_.release_shares(market_.actions[i].symbol, distributed_quantities[i]);

        // 2a. 新模型先模拟9:25的统一报单：用开盘价确定限价，并按限价预算占用现金。
        // 此时卖单尚未成交，不能提前拿9:30卖出所得给同批买单垫钱。
        // 旧模型保留原语义，便于旧研究复算；V2仅供旧研究复算。
        if (rules_.execution_model == ExecutionModel::OpeningLimitV2) {
            __int128_t available_cash = account_.get_cash();
            for (SymbolId s = 0; s < market_.symbols.size(); ++s) {
                const auto& position = account_.get_position(s);
                submission_available_positions[s] = position.quantity - position.locked_quantity;
            }
            for (auto index : pending_order_indices) {
                auto& order = result.orders[index];
                const auto& bar = day.bars[order.request.symbol];
                order.execution_day = day.day;
                if (has_ex_event_today[order.request.symbol] || !bar.tradable || bar.open <= 0 || bar.open % rules_.price_tick) continue;
                if ((order.request.side == Side::Buy && (order.request.quantity % rules_.buy_lot_size || (bar.upper_limit && bar.open >= bar.upper_limit))) ||
                    (order.request.side == Side::Sell && bar.lower_limit && bar.open <= bar.lower_limit)) continue;
                order.submitted_limit = get_opening_limit(order.request, bar, rules_);
                if (order.request.side == Side::Buy) {
                    const auto amount = round_money(__int128_t(order.submitted_limit) * order.request.quantity);
                    const __int128_t required = __int128_t(amount) + calculate_fees(amount, Side::Buy, rules_);
                    if (required > available_cash) {
                        order.status = OrderStatus::Rejected; order.reason = "insufficient_cash_at_submission";
                    } else available_cash -= required;
                } else if (order.request.quantity > submission_available_positions[order.request.symbol]) {
                    order.status = OrderStatus::Rejected; order.reason = "insufficient_position_at_submission";
                } else submission_available_positions[order.request.symbol] -= order.request.quantity;
            }
        }
        // V3：先用09:30首次成交的代理价格分配买入预算，不能先拿本分钟尚未确认的卖出所得垫付。
        if (rules_.execution_model == ExecutionModel::OpeningBookV3) {
            Money budget = account_.get_cash();
            for (auto index : pending_order_indices) {
                auto& order = result.orders[index]; const auto& bar = day.bars[order.request.symbol];
                if (has_ex_event_today[order.request.symbol] || !bar.tradable) continue;
                if (!bar.opening_minute.present) throw std::invalid_argument("缺少首分钟数据: " + market_.symbols[order.request.symbol] + " " + std::to_string(day.day));
                if (!bar.opening_minute.volume || bar.opening_minute.open <= 0) continue;
                order.submitted_limit = get_chase_limit(bar.opening_minute.open,order.request.side,rules_);
                if (order.request.limit_price) order.submitted_limit = order.request.side == Side::Buy
                    ? std::min(order.submitted_limit,order.request.limit_price) : std::max(order.submitted_limit,order.request.limit_price);
                if (order.request.side != Side::Buy) continue;
                if (order.request.size_at_execution) order.request.quantity = calculate_buy_quantity(budget,bar.opening_minute.open,rules_);
                const auto price = quote_price(bar.opening_minute.open,Side::Buy,rules_);
                const auto amount = round_money(__int128_t(price) * order.request.quantity);
                const __int128_t required = __int128_t(amount) + calculate_fees(amount,Side::Buy,rules_);
                if (required > budget || order.request.quantity <= 0) {
                    order.execution_day=day.day;order.status=OrderStatus::Rejected;order.reason="insufficient_cash_at_execution";
                } else budget-=static_cast<Money>(required);
            }
        }
        if (rules_.execution_model == ExecutionModel::OpeningWindowV4) {
            Money budget = account_.get_cash();
            for (auto index : pending_order_indices) {
                auto& order = result.orders[index];
                const auto& bar = day.bars[order.request.symbol];
                if (has_ex_event_today[order.request.symbol] || !bar.tradable) continue;
                if (bar.window_minutes.size() != execution_window_minutes) throw std::invalid_argument("缺少完整半小时行情");
                if (!bar.official_open_known_by_0930) continue;
                order.submitted_limit = get_window_limit(order.request, bar, rules_);
                if (order.request.side != Side::Buy) continue;
                if (order.request.size_at_execution)
                    order.request.quantity = calculate_quantity_at_limit(budget, order.submitted_limit, rules_);
                const Money amount = round_money(__int128_t(order.submitted_limit) * order.request.quantity);
                const __int128_t required = __int128_t(amount) + calculate_fees(amount, Side::Buy, rules_);
                if (required > budget || order.request.quantity <= 0) {
                    order.execution_day = day.day; order.status = OrderStatus::Rejected; order.reason = "insufficient_cash_at_submission";
                } else budget -= static_cast<Money>(required);
            }
        }
        std::fill(minute_filled.begin(),minute_filled.end(),0);
        std::fill(window_used.begin(),window_used.end(),WindowQuantities{});
        // 2b. 撮合模型提供候选成交。V3只估算首分钟执行，不虚构分钟内5秒追价轨迹。
        // 固定先卖后买只是记账顺序，新模型报单预算已经在上一步独立检查。
        // 每笔成功记账后，下一笔立即看到更新后的现金，防止多标的重复花同一笔钱。
        for (const auto side : {Side::Sell, Side::Buy}) for (auto index : pending_order_indices) {
            auto& order = result.orders[index];
            if (order.request.side != side) continue;
            if (order.status == OrderStatus::Rejected) continue;
            order.execution_day = day.day;
            order.status = OrderStatus::Rejected;
            if (has_ex_event_today[order.request.symbol]) { order.reason = "corporate_action_cancel"; continue; }
            if (rules_.execution_model == ExecutionModel::NextOpenV1) order.submitted_limit = order.request.limit_price;
            WindowMatch window_match;
            auto matched = rules_.execution_model == ExecutionModel::OpeningWindowV4 ? MatchResult{} : rules_.execution_model == ExecutionModel::OpeningBookV3
                ? match_first_minute(order.request,day.bars[order.request.symbol],rules_,minute_filled[order.request.symbol])
                : match_at_open(order.request, day.bars[order.request.symbol], rules_);
            const auto cash_before = account_.get_cash();
            const bool window = rules_.execution_model == ExecutionModel::OpeningWindowV4;
            if (window) {
                if (order.submitted_limit > 0) {
                    const auto error = account_.execute_window_order(order.id, order.request, order.submitted_limit,
                        day.bars[order.request.symbol], rules_, window_used[order.request.symbol], window_match);
                    if (error == ApplyFillError::ArithmeticOverflow) throw std::overflow_error("历史账户溢出");
                    if (error != ApplyFillError::None) { order.reason = error_name(error); continue; }
                } else {
                    window_match.reason = day.bars[order.request.symbol].tradable
                        ? "official_open_not_available_at_submission" : "not_tradable";
                }
                matched = {window_match.fill, window_match.reason};
            }
            if (!matched.fill) {
                order.reason = matched.reason;
                if (rules_.execution_model == ExecutionModel::OpeningBookV3 || rules_.execution_model == ExecutionModel::OpeningWindowV4) order.status=OrderStatus::Expired;
                continue;
            }
            const auto error = window ? ApplyFillError::None : account_.apply_fill(*matched.fill);
            if (error == ApplyFillError::ArithmeticOverflow) throw std::overflow_error("成交记账溢出，停止整次回测");
            if (error != ApplyFillError::None) { order.reason = error_name(error); continue; }
            order.status = matched.fill->quantity == order.request.quantity ? OrderStatus::Filled : OrderStatus::PartiallyFilledExpired;
            order.filled_quantity = matched.fill->quantity;
            order.filled_amount = matched.fill->notional ? matched.fill->notional : round_money(__int128_t(matched.fill->price) * matched.fill->quantity);
            if (rules_.execution_model == ExecutionModel::OpeningWindowV4) {
                order.minute_quantities = window_match.quantities;
                order.minute_prices = window_match.prices;
                for (std::size_t i=0; i<execution_window_minutes; ++i)
                    window_used[order.request.symbol][i] += window_match.quantities[i];
            }
            minute_filled[order.request.symbol] += order.filled_quantity;
            if (order.status == OrderStatus::PartiallyFilledExpired) order.reason="execution_window_ended";
            order.filled_price = matched.fill->price;
            order.fee = matched.fill->fee;
            append_ledger_entry(day.day, order.request.symbol, "fill", order.id, account_.get_cash() - cash_before, 0,
                   side == Side::Buy ? order.filled_quantity : -order.filled_quantity);
        }
        if (rules_.execution_model == ExecutionModel::OpeningWindowV4) account_.finish_window();
        pending_order_indices.clear();

        // 3. 派息日把应收转成现金；按登记日股数算，即使现在已经卖掉也照常到账。
        for (auto i : release_events_by_day[day_index])
            if (market_.actions[i].type == ActionType::CashDividend) {
                account_.pay_dividend(dividend_amounts[i]);
                append_ledger_entry(day.day, market_.actions[i].symbol, "dividend_paid", 0, dividend_amounts[i], -dividend_amounts[i], 0, i, eligible_quantities[i]);
            }
        for (auto i : record_events_by_day[day_index])
            eligible_quantities[i] = account_.get_position(market_.actions[i].symbol).quantity;

        // 4. 所有标的同时进入今天收盘。策略只得到历史前缀，今天产生的订单留到明天。
        const HistoryView history(std::span<const DailyMarket>(market_.days.data() + history_index, day_index - history_index + 1));
        new_orders.clear();
        strategy_.on_close(history, account_, new_orders);
        result.decisions.push_back({day.day, history.get_days().size(), new_orders.size()});
        for (const auto& request : new_orders) {
            if (next_order_id == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("订单编号用尽");
            OrderResult order; order.id = next_order_id++; order.decision_day = day.day; order.request = request;
            if ((request.side == Side::Buy && request.quantity % rules_.buy_lot_size) || request.symbol >= market_.symbols.size() || request.quantity < 0 || (request.quantity == 0 && !(request.size_at_execution && request.side == Side::Buy && (rules_.execution_model == ExecutionModel::OpeningBookV3 || rules_.execution_model == ExecutionModel::OpeningWindowV4))) || request.limit_price < 0 || request.limit_price % rules_.price_tick ||
                (request.side != Side::Buy && request.side != Side::Sell)) {
                order.status = OrderStatus::Rejected; order.reason = "invalid_order_request";
            }
            result.orders.push_back(std::move(order));
            if (result.orders.back().status == OrderStatus::Pending) pending_order_indices.push_back(result.orders.size() - 1);
        }
        result.daily_accounts.push_back(mark_account(account_, day));
    }
    // 末日订单没有下一次开盘，明确过期；已有持仓仍按末日收盘价估值。
    for (auto index : pending_order_indices) {
        result.orders[index].status = OrderStatus::Expired;
        result.orders[index].reason = "no_next_trading_day";
    }
    validate_result(result, market_);
    return result;
}

// 只把已经发生的成交和公司事件流水逐笔加回，核对日终账户。
// 这里不会再次调用策略，也不会重新决定成交；与真实交易服务的重启恢复无关。
void validate_result(const BacktestResult& result, const MarketData& market) {
    Money cash = result.initial_cash, receivable = 0, fees = 0;
    const auto history_begin = std::lower_bound(market.days.begin(), market.days.end(), result.history_start,
        [](const DailyMarket& day, TradingDay value) { return day.day < value; });
    if (history_begin == market.days.end() || history_begin->day != result.history_start) throw std::logic_error("预热开始日期不存在");
    const auto history_index = static_cast<std::size_t>(history_begin - market.days.begin());
    std::vector<Quantity> positions(market.symbols.size());
    std::vector<Quantity> minute_used(market.symbols.size());
    std::vector<WindowQuantities> window_used(market.symbols.size());
    std::vector<bool> fills_seen(result.orders.size());
    std::vector<bool> ex_seen(market.actions.size()), payments_seen(market.actions.size());
    std::vector<Quantity> eligibility(market.actions.size());
    std::vector<Money> dividend_rights(market.actions.size());
    std::map<TradingDay, std::vector<std::size_t>> record_dates;
    for (std::size_t i = 0; i < market.actions.size(); ++i) record_dates[market.actions[i].record_day].push_back(i);
    const auto first = std::lower_bound(market.days.begin(), market.days.end(), result.start_day,
        [](const DailyMarket& day, TradingDay value) { return day.day < value; });
    const auto last = std::lower_bound(first, market.days.end(), result.end_day,
        [](const DailyMarket& day, TradingDay value) { return day.day < value; });
    if (first == market.days.end() || last == market.days.end() || first->day != result.start_day || last->day != result.end_day ||
        result.daily_accounts.size() != static_cast<std::size_t>(last - first + 1)) throw std::logic_error("回测交易日不完整");
    const auto first_index = static_cast<std::size_t>(first - market.days.begin());
    std::size_t next_entry = 0, market_day = first_index;
    if (result.decisions.size() != result.daily_accounts.size()) throw std::logic_error("决策与交易日不一致");
    for (std::size_t d = 0; d < result.daily_accounts.size(); ++d) {
        std::fill(minute_used.begin(),minute_used.end(),0);
        std::fill(window_used.begin(),window_used.end(),WindowQuantities{});
        const auto& snapshot = result.daily_accounts[d];
        while (market_day < market.days.size() && market.days[market_day].day < snapshot.day) ++market_day;
        if (market_day == market.days.size() || market.days[market_day].day != snapshot.day || market_day != first_index + d ||
            result.decisions[d].day != snapshot.day || result.decisions[d].visible_days != market_day - history_index + 1)
            throw std::logic_error("每日账户与可见历史日期不符");
        while (next_entry < result.ledger.size() && result.ledger[next_entry].day == snapshot.day) {
            const auto& entry = result.ledger[next_entry++];
            if (entry.symbol >= positions.size()) throw std::logic_error("流水标的不存在");
            if (entry.kind != "fill") {
                if (entry.action_index >= market.actions.size()) throw std::logic_error("公司事件流水缺关联编号");
                const auto i = entry.action_index;
                const auto& action = market.actions[i];
                if (action.symbol != entry.symbol || entry.eligible_quantity != eligibility[i] || entry.order_id)
                    throw std::logic_error("公司事件流水与登记资格不一致");
                if (entry.kind == "dividend_paid") {
                    if (action.type != ActionType::CashDividend || entry.day != action.release_day ||
                        !ex_seen[i] || payments_seen[i] || entry.cash_delta != dividend_rights[i])
                        throw std::logic_error("分红到账缺少应收或重复支付");
                    payments_seen[i] = true;
                } else {
                    if (entry.day != action.ex_day || ex_seen[i]) throw std::logic_error("除权日期不符或重复处理");
                    ex_seen[i] = true;
                    if (action.type == ActionType::CashDividend) {
                        const Money gross = round_money(__int128_t(eligibility[i]) * action.cash_per_share);
                        const Money tax = calculate_rate(gross, result.rules.dividend_tax_rate);
                        dividend_rights[i] = gross - tax;
                        if (entry.kind != "dividend_receivable" || entry.gross_dividend != gross || entry.dividend_tax != tax || entry.receivable_delta != gross - tax)
                            throw std::logic_error("应收金额与公司事件及税率不一致");
                    } else if (entry.kind != "share_distribution" || entry.quantity_delta != __int128_t(eligibility[i]) * (action.share_ratio - 1))
                        throw std::logic_error("送股数量与登记资格不一致");
                }
            } else if (entry.action_index != no_action) throw std::logic_error("成交不能关联公司事件");
            if (entry.kind == "fill") {
                if (!entry.order_id || entry.order_id > result.orders.size()) throw std::logic_error("成交流水缺订单");
                const auto index = static_cast<std::size_t>(entry.order_id - 1);
                const auto& order = result.orders[index];
                const auto amount = order.filled_amount ? order.filled_amount : round_money(__int128_t(order.filled_price) * order.filled_quantity);
                if (result.rules.execution_model != ExecutionModel::OpeningWindowV4 &&
                    amount != round_money(__int128_t(order.filled_price) * order.filled_quantity))
                    throw std::logic_error("单价成交金额与订单不符");
                const __int128_t expected_cash = order.request.side == Side::Buy ? -__int128_t(amount) - order.fee : __int128_t(amount) - order.fee;
                if (fills_seen[index] || order.id != entry.order_id || (order.status != OrderStatus::Filled && order.status != OrderStatus::PartiallyFilledExpired) ||
                    order.execution_day != entry.day || order.request.symbol != entry.symbol || entry.cash_delta != expected_cash ||
                    entry.receivable_delta != 0 || entry.quantity_delta != (order.request.side == Side::Buy ? order.filled_quantity : -order.filled_quantity) ||
                    order.filled_quantity <= 0 || order.filled_quantity > order.request.quantity)
                    throw std::logic_error("成交流水与订单不一致或重复");
                if (order.fee != calculate_fees(amount, order.request.side, result.rules)) throw std::logic_error("成交费用与规则不一致");
                if (result.rules.execution_model == ExecutionModel::OpeningLimitV2 &&
                    order.submitted_limit != get_opening_limit(order.request, market.days[market_day].bars[order.request.symbol], result.rules))
                    throw std::logic_error("委托限价与开盘规则不一致");
                if (order.submitted_limit && ((order.request.side == Side::Buy && order.filled_price > order.submitted_limit) ||
                    (order.request.side == Side::Sell && order.filled_price < order.submitted_limit)))
                    throw std::logic_error("成交价格违反委托限价");
                if (result.rules.execution_model == ExecutionModel::OpeningBookV3) {
                    const auto& minute=market.days[market_day].bars[order.request.symbol].opening_minute;
                    if(!minute.present)throw std::logic_error("成交缺首分钟数据");
                    Money cap=get_chase_limit(minute.open,order.request.side,result.rules);
                    if(order.request.limit_price)cap=order.request.side==Side::Buy?std::min(cap,order.request.limit_price):std::max(cap,order.request.limit_price);
                    const __int128_t used=__int128_t(minute_used[order.request.symbol])+order.filled_quantity;
                    if(order.submitted_limit!=cap || order.filled_price!=quote_price(minute.open,order.request.side,result.rules) ||
                       order.filled_price<minute.low || order.filled_price>minute.high ||
                       used*rate_scale>__int128_t(minute.volume)*result.rules.minute_participation_rate)
                        throw std::logic_error("首分钟成交价格或累计容量不符");
                    minute_used[order.request.symbol]=static_cast<Quantity>(used);
                }
                if (result.rules.execution_model == ExecutionModel::OpeningWindowV4) {
                    const auto& bar = market.days[market_day].bars[order.request.symbol];
                    const auto match = match_window(order.request, bar, result.rules, window_used[order.request.symbol]);
                    if (!match.fill || match.fill->quantity != order.filled_quantity || match.fill->price != order.filled_price ||
                        match.fill->notional != amount || match.fill->fee != order.fee || match.quantities != order.minute_quantities ||
                        match.prices != order.minute_prices || order.submitted_limit != get_window_limit(order.request,bar,result.rules))
                        throw std::logic_error("半小时累计成交或分钟容量不符");
                    for (std::size_t i=0; i<execution_window_minutes; ++i) window_used[order.request.symbol][i] += match.quantities[i];
                }
                fees = checked_money(__int128_t(fees) + order.fee);
                fills_seen[index] = true;
            } else if (entry.kind == "dividend_receivable") {
                if (entry.cash_delta || entry.quantity_delta || entry.receivable_delta < 0) throw std::logic_error("应收分红流水非法");
            } else if (entry.kind == "dividend_paid") {
                if (entry.quantity_delta || entry.cash_delta < 0 || entry.receivable_delta != -entry.cash_delta) throw std::logic_error("到账流水非法");
            } else if (entry.kind == "share_distribution") {
                if (entry.cash_delta || entry.receivable_delta || entry.quantity_delta < 0) throw std::logic_error("送股流水非法");
            } else throw std::logic_error("未知账户流水");
            cash = checked_money(__int128_t(cash) + entry.cash_delta);
            receivable = checked_money(__int128_t(receivable) + entry.receivable_delta);
            positions[entry.symbol] = checked_money(__int128_t(positions[entry.symbol]) + entry.quantity_delta);
            if (cash != entry.cash_after) throw std::logic_error("流水现金不平");
        }
        if (const auto it = record_dates.find(snapshot.day); it != record_dates.end())
            for (auto i : it->second) eligibility[i] = positions[market.actions[i].symbol];
        __int128_t equity = __int128_t(cash) + receivable;
        for (SymbolId symbol = 0; symbol < positions.size(); ++symbol)
            equity += round_money(__int128_t(positions[symbol]) * market.days[market_day].bars[symbol].close);
        if (cash != snapshot.cash || receivable != snapshot.receivable || positions != snapshot.quantities || equity != snapshot.equity || snapshot.total_fees != fees)
            throw std::logic_error("账户快照与流水/原始行情估值不一致");
    }
    if (next_entry != result.ledger.size()) throw std::logic_error("流水日期无法匹配");
    for (std::size_t i = 0; i < market.actions.size(); ++i) {
        const auto& action = market.actions[i];
        const bool eligible_period = !result.daily_accounts.empty() && action.record_day >= result.daily_accounts.front().day;
        const bool should_ex = eligible_period && action.ex_day <= result.daily_accounts.back().day;
        const bool should_pay = should_ex && action.type == ActionType::CashDividend && action.release_day <= result.daily_accounts.back().day;
        if (ex_seen[i] != should_ex || payments_seen[i] != should_pay) throw std::logic_error("公司事件存在遗漏流水");
    }
    Money final_fees = 0;
    for (std::size_t i = 0; i < result.orders.size(); ++i) {
        const auto& order = result.orders[i];
        const bool filled = order.status == OrderStatus::Filled || order.status == OrderStatus::PartiallyFilledExpired;
        if (order.status == OrderStatus::Pending || fills_seen[i] != filled) throw std::logic_error("订单终态与流水不一致");
        if ((order.status == OrderStatus::Filled && order.filled_quantity != order.request.quantity) ||
            (order.status == OrderStatus::PartiallyFilledExpired && !(order.filled_quantity > 0 && order.filled_quantity < order.request.quantity)) ||
            (!filled && order.filled_quantity != 0)) throw std::logic_error("订单成交数量与终态不一致");
        if (filled) final_fees = checked_money(__int128_t(final_fees) + order.fee);
    }
    if (result.daily_accounts.empty() || result.daily_accounts.back().total_fees != final_fees) throw std::logic_error("费用累计不一致");
}

Summary summarize(const BacktestResult& result) {
    if (result.initial_cash <= 0 || result.daily_accounts.empty()) throw std::invalid_argument("回测结果为空");
    Summary summary;
    summary.final_equity = result.daily_accounts.back().equity;
    summary.total_return = static_cast<double>(summary.final_equity) / static_cast<double>(result.initial_cash) - 1;
    Money peak = result.initial_cash;
    for (const auto& day : result.daily_accounts) {
        peak = std::max(peak, day.equity);
        const auto loss = peak - day.equity;
        if (__int128_t(loss) * summary.drawdown_peak > __int128_t(summary.drawdown_loss) * peak) {
            summary.drawdown_peak = peak;
            summary.drawdown_loss = loss;
        }
    }
    summary.max_drawdown = static_cast<double>(summary.drawdown_loss) / static_cast<double>(summary.drawdown_peak);
    for (const auto& order : result.orders) {
        if (order.status == OrderStatus::Filled) ++summary.filled;
        else if (order.status == OrderStatus::PartiallyFilledExpired) ++summary.partially_filled;
        else if (order.status == OrderStatus::Rejected) ++summary.rejected;
        else if (order.status == OrderStatus::Expired) ++summary.expired;
        else throw std::logic_error("回测结束后仍存在待处理订单");
    }
    return summary;
}
} // namespace backtest
