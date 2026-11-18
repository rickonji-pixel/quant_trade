#pragma once
#include "backtest/fill_model.h"
#include <limits>
#include "backtest/portfolio.h"
namespace backtest {
class Strategy {
public:
    virtual ~Strategy() = default;
    // 引擎复用输出缓冲区，避免每次收盘重新分配订单vector。
    virtual void on_close(HistoryView history, const Portfolio& account, std::vector<OrderRequest>& output) = 0;
};
enum class OrderStatus { Pending, Filled, Rejected, Expired, PartiallyFilledExpired };
struct OrderResult {
    std::uint64_t id{};
    TradingDay decision_day{};
    TradingDay execution_day{};
    OrderRequest request{};
    OrderStatus status{OrderStatus::Pending};
    Money filled_price{};
    Money fee{};
    std::string_view reason;
    Money submitted_limit{}; // V3为首次参考价的固定追价边界；旧V2为9:25委托限价。
    Quantity filled_quantity{};
    Money filled_amount{};
    WindowQuantities minute_quantities{};
    WindowPrices minute_prices{};
};
struct DailyAccount {
    TradingDay day{};
    Money cash{};
    Money equity{};
    Money total_fees{};
    std::vector<Quantity> quantities;
    Money receivable{};
};
inline constexpr std::size_t no_action = std::numeric_limits<std::size_t>::max();
struct LedgerEntry {
    TradingDay day{};
    SymbolId symbol{};
    std::string_view kind;
    std::uint64_t order_id{};
    Money cash_delta{}, receivable_delta{};
    Quantity quantity_delta{};
    Money cash_after{};
    std::size_t action_index{no_action}; // 关联输入的公司事件；成交通过order_id关联。
    Quantity eligible_quantity{};       // 登记日股数，用于解释分红/送股金额。
    Money gross_dividend{}, dividend_tax{};
};
struct DecisionTrace { TradingDay day{}; std::size_t visible_days{}, request_count{}; };
struct BacktestResult {
    Money initial_cash{};
    TradingDay history_start{}, start_day{}, end_day{};
    TradingRules rules{};
    std::vector<OrderResult> orders;
    std::vector<DailyAccount> daily_accounts;
    std::vector<LedgerEntry> ledger;
    std::vector<DecisionTrace> decisions;
};
// 一个实例只运行一次。所有账户状态只由调用 run 的线程修改。
class BacktestEngine {
public:
    BacktestEngine(const MarketData& market, Portfolio& account, Strategy& strategy, TradingRules rules)
        : market_(market), account_(account), strategy_(strategy), rules_(rules) {}
    // start_day之前的数据只用于指标预热：忽略订单且账户保持空仓。
    [[nodiscard]] BacktestResult run(TradingDay start_day = 0, TradingDay end_day = 0, TradingDay history_start = 0);
private:
    const MarketData& market_;
    Portfolio& account_;
    Strategy& strategy_;
    TradingRules rules_;
    bool has_run_{};
};
struct Summary {
    std::size_t partially_filled{};
    Money final_equity{};
    double total_return{};
    Money drawdown_loss{};
    Money drawdown_peak{1};
    double max_drawdown{}; // 只按日终净值计算，不能解释为盘中最大回撤。
    std::size_t filled{}, rejected{}, expired{};
};
void validate_result(const BacktestResult&, const MarketData&);
[[nodiscard]] Summary summarize(const BacktestResult& result);
// 每日账户、订单、成交、流水、决策时间范围和统计；完成运行后才输出到新目录。
void write_result(const BacktestResult&, const MarketData&, const std::filesystem::path&, const std::string& run_info);
} // namespace backtest
