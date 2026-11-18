#include "backtest/backtest_engine.h"
#include <fstream>
#include <iomanip>
#include <stdexcept>
namespace backtest {
namespace {
std::string money(Money value) {
    const auto magnitude = value < 0 ? static_cast<std::uint64_t>(-(value + 1)) + 1 : static_cast<std::uint64_t>(value);
    return (value < 0 ? "-" : "") + std::to_string(magnitude / money_scale) + "." + std::to_string(money_scale + magnitude % money_scale).substr(1);
}
// 研究报告约定比例保留八位小数，正好在中点时取偶数。用整数避免临界点的浮点偏差。
std::string ratio(Money numerator, Money denominator) {
    constexpr Money scale = 100000000;
    const __int128_t value = (numerator < 0 ? -__int128_t(numerator) : numerator) * scale;
    auto rounded = value / denominator;
    const auto twice_remainder = 2 * (value % denominator);
    if (twice_remainder > denominator || (twice_remainder == denominator && rounded % 2)) ++rounded;
    const auto whole = static_cast<std::uint64_t>(rounded / scale);
    const auto fraction = static_cast<Money>(rounded % scale);
    return (numerator < 0 ? "-" : "") + std::to_string(whole) + "." + std::to_string(scale + fraction).substr(1);
}
std::ofstream output(const std::filesystem::path& path) {
    std::ofstream file; file.exceptions(std::ios::badbit | std::ios::failbit); file.open(path); return file;
}
const char* status_name(OrderStatus status) {
    switch(status) {
    case OrderStatus::PartiallyFilledExpired: return "partially_filled_expired";
    case OrderStatus::Filled: return "filled";
    case OrderStatus::Rejected: return "rejected";
    case OrderStatus::Expired: return "expired";
    default: throw std::logic_error("输出含未完成订单");
    }
}
}
void write_result(const BacktestResult& result, const MarketData& market, const std::filesystem::path& directory, const std::string& info) {
    const auto summary = summarize(result);
    // 输出到新目录。中途失败清除本次创建的文件，既不覆盖旧结果，也不把半份结果当成成功。
    if (!std::filesystem::create_directory(directory)) throw std::runtime_error("结果目录已存在，请使用新的目录名");
    try {
        auto daily = output(directory / "daily.csv");
        daily << "day,cash,receivable,equity,total_fees";
        for (const auto& symbol : market.symbols) daily << ",quantity_" << symbol;
        daily << '\n';
        for (const auto& day : result.daily_accounts) {
            daily << day.day << ',' << money(day.cash) << ',' << money(day.receivable) << ',' << money(day.equity) << ',' << money(day.total_fees);
            for (auto q : day.quantities) daily << ',' << q;
            daily << '\n';
        }
        daily.close();
        auto orders = output(directory / "orders.csv");
        orders << "id,decision_day,execution_day,symbol,side,quantity,status,filled_price,fee,reason,submitted_limit,filled_quantity\n";
        for (const auto& order : result.orders) {
            const auto symbol = order.request.symbol < market.symbols.size() ? market.symbols[order.request.symbol] : "INVALID";
            orders << order.id << ',' << order.decision_day << ',' << order.execution_day << ',' << symbol << ','
                   << (order.request.side == Side::Buy ? "buy" : order.request.side == Side::Sell ? "sell" : "invalid") << ',' << order.request.quantity << ','
                   << status_name(order.status) << ',' << money(order.filled_price) << ',' << money(order.fee) << ',' << order.reason << ',' << money(order.submitted_limit) << ',' << order.filled_quantity << '\n';
        }
        orders.close();
        auto fills = output(directory / "fills.csv");
        fills << "order_id,day,symbol,side,quantity,price,notional,fee\n";
        for (const auto& order : result.orders) if (order.filled_quantity > 0)
            fills << order.id << ',' << order.execution_day << ',' << market.symbols[order.request.symbol] << ','
                  << (order.request.side == Side::Buy ? "buy" : "sell") << ',' << order.filled_quantity << ','
                  << money(order.filled_price) << ',' << money(order.filled_amount ? order.filled_amount : round_money(__int128_t(order.filled_price) * order.filled_quantity)) << ',' << money(order.fee) << '\n';
        fills.close();
        if (result.rules.execution_model == ExecutionModel::OpeningWindowV4) {
            auto minutes = output(directory / "minute_fills.csv");
            minutes << "order_id,day,symbol,minute_index,quantity,price,notional\n";
            for (const auto& order : result.orders) for (std::size_t i=0; i<execution_window_minutes; ++i)
                if (order.minute_quantities[i]) minutes << order.id << ',' << order.execution_day << ',' << market.symbols[order.request.symbol]
                    << ',' << i << ',' << order.minute_quantities[i] << ',' << money(order.minute_prices[i]) << ','
                    << money(round_money(__int128_t(order.minute_quantities[i]) * order.minute_prices[i])) << '\n';
            minutes.close();
        }
        auto ledger = output(directory / "ledger.csv");
        ledger << "day,symbol,kind,order_id,cash_delta_units,receivable_delta_units,quantity_delta,cash_after_units,action_id,eligible_quantity,gross_dividend_units,dividend_tax_units\n";
        for (const auto& entry : result.ledger)
            ledger << entry.day << ',' << market.symbols[entry.symbol] << ',' << entry.kind << ',' << entry.order_id << ','
                   << entry.cash_delta << ',' << entry.receivable_delta << ',' << entry.quantity_delta << ',' << entry.cash_after << ','
                   << (entry.action_index == no_action ? std::string{} : market.actions.at(entry.action_index).id) << ','
                   << entry.eligible_quantity << ',' << entry.gross_dividend << ',' << entry.dividend_tax << '\n';
        ledger.close();
        auto decisions = output(directory / "decisions.csv");
        decisions << "day,visible_days,request_count\n";
        for (const auto& entry : result.decisions) decisions << entry.day << ',' << entry.visible_days << ',' << entry.request_count << '\n';
        decisions.close();
        auto stats = output(directory / "summary.csv");
        stats << "initial_cash,final_equity,net_profit,total_fees,ending_cash,ending_receivable,total_return,max_daily_drawdown,filled,rejected,expired,partially_filled\n"
              << money(result.initial_cash) << ',' << money(summary.final_equity) << ',' << money(summary.final_equity - result.initial_cash) << ',' << money(result.daily_accounts.back().total_fees) << ',' << money(result.daily_accounts.back().cash) << ',' << money(result.daily_accounts.back().receivable) << ',' << std::setprecision(12)
              << ratio(summary.final_equity-result.initial_cash, result.initial_cash) << ',' << ratio(summary.drawdown_loss, summary.drawdown_peak) << ',' << summary.filled << ',' << summary.rejected << ',' << summary.expired << ',' << summary.partially_filled << '\n';
        stats.close();
        auto provenance = output(directory / "run.txt");
        provenance << info << "\nstatus=complete\n";
        provenance.close();
    } catch (...) { std::filesystem::remove_all(directory); throw; }
}
} // namespace backtest
