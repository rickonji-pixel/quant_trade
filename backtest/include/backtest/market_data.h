#pragma once
#include <filesystem>
#include <span>
#include <string>
#include <vector>
#include "backtest/types.h"

namespace backtest {
// 只保存09:30—09:31连续竞价区间，数据提供方必须明确排除09:25集合竞价。
// 不用日线开盘价代填缺失值。present=false时新模型会停止，不能冒充当天没有成交。
struct OpeningMinute {
    Money open{}, high{}, low{}, close{};
    Quantity volume{};
    bool present{};
};
// 原始价格决定成交和估值；factor 只用于策略的趋势计算，不拿它扣账户现金。
struct DailyBar {
    Money open{};
    Money close{};
    bool tradable{true};
    double factor{1.0};
    Money upper_limit{}; // 0/0 表示输入没有涨跌停限制；有则必须提供完整一对。
    Money lower_limit{};
    Money high{};
    Money low{};
    std::int64_t volume{}; // 已统一为股，保留原始成交量，不跟随价格复权。
    Money turnover{};      // 已统一为1/10000元，来自原始成交额。
    OpeningMinute opening_minute{};
    // 加载时一次分配30根，内层撮合不分配内存；旧数据保持空vector。
    std::vector<OpeningMinute> window_minutes{};
    bool official_open_known_by_0930{};
};
struct DailyMarket { TradingDay day{}; std::vector<DailyBar> bars; };
enum class ActionType { CashDividend, ShareDistribution };
struct CorporateAction {
    std::string id;
    SymbolId symbol{};
    ActionType type{ActionType::CashDividend};
    TradingDay record_day{}; // 收盘记下有资格的股数；之后卖出不丢失权益。
    TradingDay ex_day{};     // 除权除息日：记应收现金/新增股份，并取消该标的昨日订单。
    TradingDay release_day{};// 派息日或新增股份可交易日。
    Money cash_per_share{};  // 税前每股金额；引擎按配置的固定分红税率计算税后应收。
    std::int64_t share_ratio{1}; // 2 表示1股变2股；本版支持整数倍送转/拆股。
};
struct MarketData {
    std::vector<std::string> symbols;
    std::vector<DailyMarket> days;
    std::vector<CorporateAction> actions;
    std::string content_id; // 读取内容的FNV-1a标识用于复现核对，不是安全签名。
};
// 这是只读借用，底层行情在整个 run 期间不变。可见范围由引擎截到当前收盘。
class HistoryView {
public:
    explicit HistoryView(std::span<const DailyMarket> days) : days_(days) {}
    [[nodiscard]] std::span<const DailyMarket> get_days() const noexcept { return days_; }
private:
    std::span<const DailyMarket> days_;
};
void validate_market_data(const MarketData& market);
[[nodiscard]] MarketData load_market_data(const std::filesystem::path& directory);
} // namespace backtest
