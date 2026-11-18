#include "backtest/backtest_engine.h"
#include <iostream>
#include <stdexcept>
using namespace backtest;
namespace {
void check(bool v,const char* message){if(!v)throw std::runtime_error(message);}
struct Script final:Strategy {
    std::vector<OrderRequest> requests{{0,Side::Buy,300}};
    void on_close(HistoryView h,const Portfolio&,std::vector<OrderRequest>& out)override{
        out.clear();if(h.get_days().size()==1)out=requests;
    }
};
DailyBar bar(){DailyBar b{200000,200800,true,1,0,0,201000,199000,100000,0};
    b.opening_minute={200200,201000,200100,200800,20000,true};return b;}
}
int main(){try{
    TradingRules r;r.slippage_rate=100000;r.minimum_fee=10000;
    auto b=bar();auto m=match_at_open({0,Side::Buy,300},b,r);
    check(m.fill && m.fill->price==200500 && m.fill->quantity==200,"20.02首分钟+滑点=20.05，容量仅200股");
    check(get_chase_limit(200200,Side::Buy,r)==201200,"固定0.5%上限向下取档");
    check(get_chase_limit(200200,Side::Sell,r)==199200,"卖出下限向上取档");
    b.open=190000;check(match_at_open({0,Side::Buy,300},b,r).fill->price==200500,"集合竞价价格不能决定执行价");
    b=bar();b.opening_minute.volume=5000;
    check(!match_at_open({0,Side::Buy,300},b,r).fill,"不足一手容量不虚构成交");
    b=bar();r.slippage_rate=600000;
    check(match_at_open({0,Side::Buy,300},b,r).reason=="chase_limit_exceeded","超追价上限不成交");
    r.slippage_rate=100000;b.opening_minute.high=200400;
    check(match_at_open({0,Side::Buy,300},b,r).reason=="outside_first_minute_range","不能用全天最高价证明首分钟成交");
    b=bar();b.opening_minute={0,0,0,0,0,true};
    check(match_at_open({0,Side::Buy,300},b,r).reason=="no_continuous_trade","明确零成交分钟过期");
    b.opening_minute.present=false;bool failed=false;
    try{(void)match_at_open({0,Side::Buy,300},b,r);}catch(const std::invalid_argument&){failed=true;}
    check(failed,"数据缺失不能当成未成交或退回日线");
    MarketData market;market.symbols={"A"};market.days={{20240102,{bar()}},{20240103,{bar()}}};
    Script strategy;Portfolio account(10000*money_scale,1);BacktestEngine engine(market,account,strategy,r);
    auto result=engine.run();check(result.orders[0].status==OrderStatus::PartiallyFilledExpired && result.orders[0].filled_quantity==200,"部分成交后剩余过期");
    check(result.daily_accounts.back().cash==5989*money_scale,"只扣实际成交200股及1元费用");
    result.orders[0].filled_quantity=300;failed=false;
    try{validate_result(result,market);}catch(const std::logic_error&){failed=true;}
    check(failed,"核对能发现把200股篡改成300股");
    strategy.requests={{0,Side::Buy,200},{0,Side::Buy,200}};Portfolio account2(10000*money_scale,1);
    BacktestEngine engine2(market,account2,strategy,r);result=engine2.run();
    check(result.daily_accounts.back().quantities[0]==200,"同标的多个订单共享分钟成交容量");
    std::cout<<"首分钟价格、滑点、固定追价边界、容量、部分成交、缺失数据和资金记账通过\n";
    return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
