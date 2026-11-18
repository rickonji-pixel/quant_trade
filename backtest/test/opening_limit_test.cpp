#include "backtest/backtest_engine.h"
#include <iostream>
#include <limits>
#include <stdexcept>
using namespace backtest;
namespace {
int failures{};
void check(bool ok, const char* why) { if (!ok) { ++failures; std::cerr << why << '\n'; } }
template<class F> void rejects(F f, const char* why) { try { f(); check(false, why); } catch (const std::exception&) {} }
struct Script final : Strategy {
    void on_close(HistoryView h, const Portfolio&, std::vector<OrderRequest>& out) override {
        out.clear();
        if (h.get_days().size() == 1) out = {{0, Side::Buy, 100}, {1, Side::Buy, 100}};
        if (h.get_days().size() == 2) out = {{0, Side::Sell, 100}, {1, Side::Buy, 100}};
    }
};
}
int main() {
    TradingRules rules; rules.execution_model = ExecutionModel::OpeningLimitV2; rules.minimum_fee = 0;
    DailyBar bar{100000,100000,true,1,0,0,110000,90000};
    check(get_opening_limit({0,Side::Buy,100},bar,rules)==100300,"10元买入限价10.03");
    check(get_opening_limit({0,Side::Sell,100},bar,rules)==99700,"10元卖出限价9.97");
    check(get_opening_limit({0,Side::Buy,100,100100},bar,rules)==100100,"保留更严格的策略限价");
    rules.slippage_rate=100000;
    auto matched=match_at_open({0,Side::Buy,100},bar,rules);
    check(matched.fill && matched.fill->price==100100,"限价10.03不代表必须按10.03成交");
    rules.slippage_rate=400000;
    check(!match_at_open({0,Side::Buy,100},bar,rules).fill,"买入滑点超过3档不成交");
    check(!match_at_open({0,Side::Sell,100},bar,rules).fill,"卖出滑点超过3档不成交");
    check(get_opening_limit({0,Side::Buy,100},bar,rules)==100300,"滑点不能改变委托限价");
    rules.opening_offset_ticks=0;
    check(get_opening_limit({0,Side::Buy,100},bar,rules)==100000,"0档合法");
    rules.opening_offset_ticks=3; bar.upper_limit=100200;bar.lower_limit=99800;
    check(get_opening_limit({0,Side::Buy,100},bar,rules)==100200,"涨停截断买价");
    check(get_opening_limit({0,Side::Sell,100},bar,rules)==99800,"跌停截断卖价");
    bar.upper_limit=0;bar.lower_limit=0;rules.price_tick=500;
    check(get_opening_limit({0,Side::Buy,100},bar,rules)==101500,"使用配置的价格单位");
    rules.opening_offset_ticks=-1;rejects([&]{validate_rules(rules);},"负档数应拒绝");
    rules.opening_offset_ticks=std::numeric_limits<std::int64_t>::max();
    rejects([&]{(void)get_opening_limit({0,Side::Buy,100},bar,rules);},"大整数偏移不能回绕");
    rules.opening_offset_ticks=3;rules.price_tick=100;rules.slippage_rate=0;
    check(calculate_buy_quantity(1000*money_scale,100000,rules)==0,"按限价余量预算整手数量");
    MarketData m; m.symbols={"A","B"};
    for (TradingDay day : {20240102,20240103,20240104}) m.days.push_back({day,{bar,bar}});
    Script strategy;Portfolio account(1500*money_scale,2);BacktestEngine engine(m,account,strategy,rules);
    const auto result=engine.run();
    check(result.orders[0].status==OrderStatus::Filled && result.orders[0].submitted_limit==100300,"9:25限价进入结果");
    check(result.orders[1].reason=="insufficient_cash_at_submission","多订单不能重复占用现金");
    check(result.orders[3].reason=="insufficient_cash_at_submission","不能拿9:30卖出所得资助9:25买单");
    check(result.orders[2].filled_price==100000 && result.orders[2].submitted_limit==99700,"卖出同样区分限价和成交价");
    auto altered=result;altered.orders[0].submitted_limit=99900;
    rejects([&]{validate_result(altered,m);},"核对发现违反限价的成交");
    std::cout << "开盘限价检查失败项: " << failures << '\n';return failures ? 1 : 0;
}
