#pragma once
#include <optional>
#include <array>
#include <string_view>
#include "backtest/market_data.h"
namespace backtest {
enum class ExecutionModel { NextOpenV1, OpeningLimitV2, OpeningBookV3, OpeningWindowV4 };
struct TradingRules {
    Quantity buy_lot_size{100};
    Money price_tick{100};       // 100个整数单位 = 0.01元。
    Money minimum_fee{10'000}; // 最低佣金；费率全零时等同于固定每笔费用。
    std::int64_t slippage_rate{};
    // 费率以亿分之一表示，例如佣金0.001存100000；金额按分四舍五入，对齐Python Decimal。
    std::int64_t commission_rate{}, sell_tax_rate{}, transfer_fee_rate{}, dividend_tax_rate{};
    std::int64_t invest_rate{100'000'000};
    bool enforce_daily_range{false}; // 可选兼容Python的日线事后价格区间过滤。
    ExecutionModel execution_model{ExecutionModel::OpeningBookV3};
    std::int64_t opening_offset_ticks{3}; // 委托价偏移档数，独立于成交滑点；0表示开盘价限价。
    std::int64_t max_chase_rate{500000}; // 0.5%，始终相对首次参考价，不逐次累加。
    std::int64_t minute_participation_rate{1000000}; // 默认最多取首分钟成交量1%，工程保守假设。
    std::int64_t retry_seconds{5}, execution_seconds{60}; // 分钟回测只支持60秒窗口，不伪造5秒路径。
    std::int64_t crossing_volume_rate{}; // 跨限价分钟容量折扣，默认0，不以触价推断排队成交。
    std::size_t submission_delay_minutes{1}; // 跳过下单所在分钟，防止使用订单到达前的成交量。
};
struct MatchResult { std::optional<Fill> fill; std::string_view reason; };
inline constexpr std::size_t execution_window_minutes = 30;
using WindowQuantities = std::array<Quantity, execution_window_minutes>;
using WindowPrices = std::array<Money, execution_window_minutes>;
struct WindowMatch {
    std::optional<Fill> fill;
    std::string_view reason;
    WindowQuantities quantities{};
    WindowPrices prices{};
};
[[nodiscard]] Money get_window_limit(const OrderRequest&, const DailyBar&, const TradingRules&);
[[nodiscard]] Quantity calculate_quantity_at_limit(Money cash, Money limit, const TradingRules&);
[[nodiscard]] WindowMatch match_window(const OrderRequest&, const DailyBar&, const TradingRules&, const WindowQuantities& used = {});
void validate_rules(const TradingRules& rules);
inline constexpr std::int64_t rate_scale = 100'000'000;
[[nodiscard]] Money round_money(__int128_t value);
[[nodiscard]] Money calculate_fees(Money notional, Side side, const TradingRules& rules);
[[nodiscard]] Money calculate_rate(Money amount, std::int64_t rate);
[[nodiscard]] Quantity calculate_buy_quantity(Money cash, Money raw_close, const TradingRules& rules);
[[nodiscard]] Money quote_price(Money raw_price, Side side, const TradingRules& rules);
// 9:25报价：买入=原始开盘价+x档，卖出=原始开盘价-x档；不读取卖一或当天高低价。
// 涨跌停价是当天已知边界；策略另有限价时取更严格的一边，绝不偷偷放宽。
[[nodiscard]] Money get_opening_limit(const OrderRequest&, const DailyBar&, const TradingRules&);
[[nodiscard]] Money get_chase_limit(Money reference, Side side, const TradingRules&);
[[nodiscard]] MatchResult match_first_minute(const OrderRequest&, const DailyBar&, const TradingRules&, Quantity already_filled = 0);
// V3使用连续竞价首分钟；旧V1/V2使用日线开盘价。分钟高低价/成交量是事后成交估算依据，
// 不向前一天的策略泄漏；不能解释为09:30时已知一分钟全部行情。
// 成交模型给出候选成交，账户记账成功后引擎才将订单标记 Filled。
[[nodiscard]] MatchResult match_at_open(const OrderRequest&, const DailyBar&, const TradingRules&);
} // namespace backtest
