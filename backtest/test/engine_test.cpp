#include "backtest/strategy.h"
#include <cmath>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
using namespace backtest;
namespace {
int failures{};
void check(bool value, const char* name) { if (!value) { ++failures; std::cerr << "失败: " << name << '\n'; } }
void rejects(const std::function<void()>& action, const char* name) { try { action(); check(false,name); } catch(const std::exception&) {} }
struct Script final : Strategy {
    std::map<TradingDay, std::vector<OrderRequest>> orders;
    void on_close(HistoryView h, const Portfolio&, std::vector<OrderRequest>& out) override {
        out.clear(); const auto it = orders.find(h.get_days().back().day);
        if (it != orders.end()) out.insert(out.end(), it->second.begin(), it->second.end());
    }
};
MarketData market(std::size_t count = 6, std::size_t symbols = 2) {
    const TradingDay dates[]{20240102,20240103,20240104,20240105,20240108,20240109};
    MarketData m;
    for (std::size_t s=0;s<symbols;++s) m.symbols.push_back(std::string(1,static_cast<char>('A'+s)));
    for(std::size_t d=0;d<count;++d) m.days.push_back({dates[d],std::vector<DailyBar>(symbols,{100000,100000,true,1,0,0,110000,90000})});
    return m;
}
BacktestResult run(MarketData& m, Script& strategy, Money cash=10000*money_scale, TradingRules rules={}) {
    // 以下是原next_open_v1独立手算的兼容回归；新规则另在opening_limit_test中检查。
    rules.execution_model = ExecutionModel::NextOpenV1;
    Portfolio account(cash,m.symbols.size()); BacktestEngine engine(m,account,strategy,rules); return engine.run();
}
void golden() {
    auto m=market(3); m.days[0].bars[1]={200000,200000};
    m.days[1].bars={{110000,120000},{190000,180000}};
    m.days[2].bars={{130000,130000},{170000,180000}};
    Script s;s.orders={{20240102,{{0,Side::Buy,100},{1,Side::Buy,100}}},
        {20240103,{{1,Side::Buy,100},{0,Side::Sell,100}}},{20240104,{{0,Side::Buy,100}}}};
    const auto result=run(m,s);
    check(result.daily_accounts[0].cash==10000*money_scale && result.daily_accounts[0].quantities[0]==0,"收盘订单不能在同一天成交");
    check(result.daily_accounts[1].cash==6998*money_scale && result.daily_accounts[1].equity==9998*money_scale,"第二天独立手算");
    const auto& last=result.daily_accounts.back();
    check(last.cash==6596*money_scale && last.equity==10196*money_scale && last.total_fees==4*money_scale && last.quantities==std::vector<Quantity>{0,200},"第三天独立手算及先卖后买");
    check(result.orders.back().status==OrderStatus::Expired && result.orders.back().execution_day==0,"末日订单过期且持仓保留");
    const auto again=run(m,s);check(again.daily_accounts.back().equity==last.equity,"重复运行结果一致");
    auto broken=result;broken.daily_accounts[1].cash+=100;rejects([&]{validate_result(broken,m);},"独立流水核对发现篡改");
    Portfolio a(10000*money_scale,2);BacktestEngine engine(m,a,s,[]{TradingRules r;r.execution_model=ExecutionModel::NextOpenV1;return r;}());(void)engine.run();rejects([&]{(void)engine.run();},"禁止同一引擎重复执行");
}
void trading() {
    auto m=market(3);Script s;s.orders={{20240102,{{0,Side::Buy,100},{1,Side::Buy,100},{8,Side::Sell,1}}}};
    auto r=run(m,s,1500*money_scale,TradingRules{100,100,0});
    check(summarize(r).filled==1 && summarize(r).rejected==2 && r.daily_accounts[1].cash==500*money_scale,"共享资金不足以及非法标的");
    m.days[1].bars[0].tradable=false;r=run(m,s);check(r.orders[0].reason=="not_tradable","停牌不能成交");
    m=market(3);m.days[1].bars[0].upper_limit=100000;m.days[1].bars[0].lower_limit=90000;m.days[1].bars[0].high=100000;
    r=run(m,s);check(r.orders[0].reason=="open_at_upper_limit","开盘涨停保守拒绝买入");
    TradingRules rules;rules.execution_model=ExecutionModel::NextOpenV1;rules.slippage_rate=10000;
    check(quote_price(100000,Side::Buy,rules)==100100 && quote_price(100000,Side::Sell,rules)==99900,"滑点按不利方向对齐价格单位");
    auto matched=match_at_open({0,Side::Buy,100,100000},m.days[0].bars[0],rules);
    check(!matched.fill && matched.reason=="limit_price_exceeded","滑点超过限价不能成交");
    rules={100,100,0};rules.commission_rate=100000;rules.sell_tax_rate=50000;rules.transfer_fee_rate=1000;rules.invest_rate=51000000;
    check(calculate_fees(1000*money_scale,Side::Sell,rules)==15100,"佣金、卖出税、过户费分别舍入后相加");
    check(calculate_buy_quantity(10000*money_scale,10*money_scale,rules)==500,"按预算和费用求整手数");
}
void corporate() {
    for (auto tax : {0,20000000}) {
        auto m=market(6,1);for(std::size_t d=3;d<6;++d)m.days[d].bars[0]={90000,90000,true,10.0/9,0,0,100000,80000};
        m.actions={{"div",0,ActionType::CashDividend,20240104,20240105,20240109,10000,1}};
        Script s;s.orders={{20240102,{{0,Side::Buy,100}}},{20240104,{{0,Side::Sell,100}}},{20240105,{{0,Side::Sell,100}}}};
        TradingRules rules{100,100,0};rules.dividend_tax_rate=tax;const auto r=run(m,s,10000*money_scale,rules);
        auto broken=r;
        for (auto& entry : broken.ledger) if (entry.kind == "dividend_receivable") ++entry.eligible_quantity;
        rejects([&]{validate_result(broken,m);},"分红核对必须检查登记日资格");
        const Money dividend=(tax?80:100)*money_scale;
        check(r.orders[1].reason=="corporate_action_cancel","除权日撤销旧口径订单");
        check(r.daily_accounts[3].cash==9000*money_scale && r.daily_accounts[3].receivable==dividend,"除息记应收而非可用现金");
        check(r.daily_accounts[4].quantities[0]==0 && r.daily_accounts[4].receivable==dividend,"卖出后仍保留登记日权益");
        check(r.daily_accounts[5].cash==9900*money_scale+dividend && r.daily_accounts[5].receivable==0,"派息到账及分红税口径");
    }
    {
        auto m=market(6,1);for(std::size_t d=3;d<6;++d)m.days[d].bars[0]={90000,90000,true,10.0/9,0,0,100000,80000};
        m.actions={{"cash",0,ActionType::CashDividend,20240104,20240105,20240109,10000,1}};
        Script s;s.orders={{20240102,{{0,Side::Buy,100}}},{20240108,{{0,Side::Buy,10}}}};
        const auto r=run(m,s,1000*money_scale,TradingRules{1,100,0});
        check(r.orders[1].reason=="insufficient_cash" && r.daily_accounts.back().cash==100*money_scale,
              "派息日现金在开盘成交后可用，不能提前花");
    }
    auto m=market(6,1);for(std::size_t d=3;d<6;++d)m.days[d].bars[0]={50000,50000,true,2,0,0,60000,40000};
    m.actions={{"split",0,ActionType::ShareDistribution,20240104,20240105,20240109,0,2}};
    Script s;s.orders={{20240102,{{0,Side::Buy,100}}},{20240105,{{0,Side::Sell,200}}},{20240108,{{0,Side::Sell,200}}}};
    auto r=run(m,s,10000*money_scale,TradingRules{100,100,0});
    check(r.daily_accounts[3].quantities[0]==200 && r.daily_accounts[3].equity==10000*money_scale,"送股同步增加数量维持资产");
    check(r.orders[1].reason=="insufficient_available_position" && r.orders[2].status==OrderStatus::Filled,"未上市新股不能提前卖出");
    m.actions.clear();rejects([&]{run(m,s);},"复权因子跳变不能缺公司事件");
}
void time_and_data() {
    auto m=market(6,1);
    for(std::size_t d=0;d<6;++d) {auto& b=m.days[d].bars[0];b.open=b.close=(10+static_cast<Money>(d))*money_scale;b.high=b.close+money_scale;b.low=b.close-money_scale;}
    auto changed=m;changed.days[4].bars[0]={500000,500000};changed.days[5].bars[0]={600000,600000};
    auto simulate=[](const MarketData& data) { Portfolio a(10000*money_scale,1);MovingAverageStrategy s(1,2,100);BacktestEngine e(data,a,s,[]{TradingRules r;r.execution_model=ExecutionModel::NextOpenV1;return r;}());return e.run();};
    const auto a=simulate(m), b=simulate(changed);
    for(std::size_t d=0;d<4;++d)check(a.daily_accounts[d].equity==b.daily_accounts[d].equity && a.daily_accounts[d].quantities==b.daily_accounts[d].quantities,"未来价格变化不影响过去结果");
    Portfolio account(10000*money_scale,1);MovingAverageStrategy strategy(1,2,100);BacktestEngine engine(m,account,strategy,[]{TradingRules r;r.execution_model=ExecutionModel::NextOpenV1;return r;}());
    const auto scoped=engine.run(20240104,20240108);
    check(scoped.daily_accounts.size()==3 && scoped.daily_accounts[0].quantities[0]==0 && scoped.decisions[0].visible_days==3,"预热历史只更新指标且交易区间正确");
    Script script;m.days[1].day=m.days[0].day;rejects([&]{run(m,script);},"重复日期必须报错");
    m=market(3);m.days[1].bars.pop_back();rejects([&]{run(m,script);},"缺失标的必须报错");
}
}
int main(){try{golden();trading();corporate();time_and_data();}catch(const std::exception& e){++failures;std::cerr<<e.what()<<'\n';}std::cout<<"失败项: "<<failures<<'\n';return failures?1:0;}
