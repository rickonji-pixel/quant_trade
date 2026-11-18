#include "backtest/strategy.h"
#include <chrono>
#include <iostream>
#include <stdexcept>
using namespace backtest;
int main(int argc,char** argv){try{
    const std::size_t stocks=argc>1?std::stoull(argv[1]):500;
    const std::size_t days=argc>2?std::stoull(argv[2]):2500;
    const std::size_t runs=argc>3?std::stoull(argv[3]):5;
    if(!stocks||stocks>10000||!days||days>10000||!runs||runs>100)throw std::invalid_argument("benchmark range");
    MarketData m;m.days.reserve(days);
    for(std::size_t s=0;s<stocks;++s)m.symbols.push_back("S"+std::to_string(s));
    auto date=std::chrono::sys_days{std::chrono::year{2000}/1/1};
    for(std::size_t d=0;d<days;++d){const std::chrono::year_month_day ymd{date+std::chrono::days{d}};
        DailyMarket day;day.day=int(ymd.year())*10000+int(unsigned(ymd.month()))*100+int(unsigned(ymd.day()));day.bars.reserve(stocks);
        for(std::size_t s=0;s<stocks;++s){const Money price=100000+static_cast<Money>((d+s)%40)*100;day.bars.push_back({price,price,true,1,0,0,price+10000,price-10000,1000000,0,{price,price+10000,price-10000,price,100000,true}});}
        m.days.push_back(std::move(day));}
    const auto begin=std::chrono::steady_clock::now();Money checksum=0;std::size_t orders=0;
    for(std::size_t run=0;run<runs;++run){Portfolio a(1000000000000LL,stocks);MovingAverageStrategy s(5,20,100);TradingRules r;BacktestEngine e(m,a,s,r);
        const auto result=e.run();checksum^=result.daily_accounts.back().equity;orders+=result.orders.size();}
    const double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();
    std::cout<<"model=opening_book_v3 symbols="<<stocks<<" days="<<days<<" runs="<<runs<<" seconds="<<seconds
        <<" symbol_days_per_second="<<double(stocks)*double(days)*double(runs)/seconds<<" orders="<<orders<<" checksum="<<checksum<<'\n';
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
