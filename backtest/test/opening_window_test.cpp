#include "backtest/backtest_engine.h"
#include <iostream>
#include <stdexcept>
using namespace backtest;
namespace {
void check(bool v, const char* message) { if (!v) throw std::runtime_error(message); }
DailyBar bar() {
    DailyBar b; b.open=200000;b.close=200800;b.high=203000;b.low=198000;b.volume=1000000;
    b.upper_limit=220000;b.lower_limit=180000;b.official_open_known_by_0930=true;
    b.window_minutes.assign(30,OpeningMinute{202000,203000,201500,202200,20000,true});
    b.window_minutes[4]={200200,200800,200100,200400,20000,true};
    b.window_minutes[12]={200300,200900,200200,200600,10000,true};return b;
}
struct Script:Strategy {
    void on_close(HistoryView h,const Portfolio&,std::vector<OrderRequest>& out)override {
        out.clear();if(h.get_days().size()==1)out.push_back({0,Side::Buy,400});
    }
};
}
int main(){try{
    TradingRules r;r.execution_model=ExecutionModel::OpeningWindowV4;r.execution_seconds=1800;r.minimum_fee=50000;
    auto b=bar();auto m=match_window({0,Side::Buy,400},b,r);
    check(m.fill && m.fill->quantity==300 && m.fill->notional==60070000 && m.fill->price==200233,"分钟金额精确累加，均价只展示");
    check(m.fill->fee==50000,"同一委托部分成交最低费用只计一次");
    check(m.quantities[4]==200 && m.quantities[12]==100,"先超上限、后回落仍可成交");
    check(match_at_open({0,Side::Buy,400},b,r).fill->quantity==300,"通用撮合入口正确分发V4");
    check(calculate_quantity_at_limit(60300000,201000,r)==200,"按最高买价和费用预算");
    WindowQuantities used{};used[4]=200;
    check(match_window({0,Side::Buy,400},b,r,used).fill->quantity==100,"多订单不能重复使用分钟容量");
    b.window_minutes[4].low=200900;b.window_minutes[4].high=203000;b.window_minutes[4].open=202000;b.window_minutes[4].close=202100;
    check(match_window({0,Side::Buy,400},b,r).fill->quantity==100,"跨限价默认不估成交");
    r.crossing_volume_rate=50000000;
    check(match_window({0,Side::Buy,400},b,r).fill->quantity==200,"跨限价显式折扣容量");
    r.crossing_volume_rate=0;b=bar();b.official_open_known_by_0930=false;
    check(!match_window({0,Side::Buy,400},b,r).fill,"不能提前使用尚未形成的开盘价");
    b=bar();b.window_minutes.pop_back();bool missing=false;
    try{(void)match_window({0,Side::Buy,400},b,r);}catch(const std::invalid_argument&){missing=true;}
    check(missing,"缺分钟不能自动当成未成交");
    MarketData market;market.symbols={"A"};market.days={{20240102,{bar()}},{20240103,{bar()}}};
    Script script;Portfolio account(100000000,1);BacktestEngine engine(market,account,script,r);
    auto result=engine.run();check(result.orders[0].status==OrderStatus::PartiallyFilledExpired,"余量到期");
    check(account.get_cash()==39880000,"按6007元及5元费用扣款");
    result.orders[0].minute_quantities[4]=100;bool tampered=false;
    try{validate_result(result,market);}catch(const std::logic_error&){tampered=true;}
    check(tampered,"篡改分钟切片被检查发现");
    std::cout<<"opening_window checks passed\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
