#include "backtest/backtest_engine.h"
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <algorithm>
using namespace backtest;
struct Targets final : Strategy {
    std::map<TradingDay,int> targets;
    TradingRules rules;
    void on_close(HistoryView history,const Portfolio& account,std::vector<OrderRequest>& out) override {
        out.clear();const auto& today=history.get_days().back();
        const auto quantity=account.get_position(0).quantity;
        if(targets.at(today.day)==1 && quantity==0)out.push_back(rules.execution_model==ExecutionModel::OpeningBookV3 ? OrderRequest{0,Side::Buy,0,0,true} : OrderRequest{0,Side::Buy,calculate_buy_quantity(account.get_cash(),today.bars[0].close,rules)});
        else if(targets.at(today.day)==0 && quantity)out.push_back({0,Side::Sell,quantity});
    }
};
int main(int argc,char** argv){try{
    if(argc!=18 && argc!=20)throw std::invalid_argument("parity driver arguments");
    const auto market=load_market_data(argv[1]);Targets strategy;std::ifstream input(argv[2]);std::string line;
    while(std::getline(input,line)){std::replace(line.begin(),line.end(),',',' ');std::istringstream stream(line);TradingDay day;int target;if(!(stream>>day>>target))throw std::runtime_error("bad target");strategy.targets[day]=target;}
    auto n=[&](int i){return std::stoll(argv[i]);};
    strategy.rules={n(7),n(8),n(9),n(10),n(11),n(12),n(13),n(14),n(15),true};
    strategy.rules.execution_model=std::string(argv[16])=="opening_book_v3" ? ExecutionModel::OpeningBookV3 : std::string(argv[16])=="opening_limit_v2" ? ExecutionModel::OpeningLimitV2 : ExecutionModel::NextOpenV1;
    strategy.rules.opening_offset_ticks=n(17);
    if(argc==20){strategy.rules.max_chase_rate=n(18);strategy.rules.minute_participation_rate=n(19);}
    Portfolio account(n(6),market.symbols.size());BacktestEngine engine(market,account,strategy,strategy.rules);
    const auto result=engine.run(static_cast<TradingDay>(n(4)),static_cast<TradingDay>(n(5)));
    write_result(result,market,argv[3],"python differential fixture");return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
