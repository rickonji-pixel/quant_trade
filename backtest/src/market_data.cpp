#include "backtest/market_data.h"
#include <charconv>
#include <algorithm>
#include <array>
#include <sstream>
#include <chrono>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>
namespace backtest {
namespace {
void require(bool ok, std::string_view message) { if (!ok) throw std::invalid_argument(std::string(message)); }
bool valid_day(TradingDay value) {
    using namespace std::chrono;
    return value >= 19000101 && value <= 99991231 &&
        year_month_day{year{value / 10000}, month{static_cast<unsigned>(value / 100 % 100)}, day{static_cast<unsigned>(value % 100)}}.ok();
}
bool safe_name(const std::string& name) {
    return !name.empty() && name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == std::string::npos;
}
template<std::size_t N> std::array<std::string_view, N> split(const std::string& line) {
    std::array<std::string_view, N> fields;
    std::size_t begin = 0;
    for (std::size_t i = 0; i < N; ++i) {
        const auto end = line.find(',', begin);
        if ((i + 1 < N && end == std::string::npos) || (i + 1 == N && end != std::string::npos))
            throw std::invalid_argument("CSV列数不符");
        fields[i] = std::string_view(line).substr(begin, end == std::string::npos ? end : end - begin);
        begin = end == std::string::npos ? line.size() : end + 1;
    }
    return fields;
}
template<class T> T number(std::string_view value) {
    T parsed{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size()) throw std::invalid_argument("CSV数字非法: " + std::string(value));
    return parsed;
}
std::ifstream open_csv(const std::filesystem::path& path, const char* header) {
    std::ifstream input(path);
    std::string line;
    require(input.good() && static_cast<bool>(std::getline(input, line)), "无法读取CSV: " + path.string());
    if (!line.empty() && line.back() == '\r') line.pop_back();
    require(line == header, "CSV表头/版本不符: " + path.string());
    return input;
}
}

void validate_market_data(const MarketData& market) {
    require(!market.symbols.empty() && !market.days.empty(), "行情不能为空");
    std::set<std::string> names;
    for (const auto& symbol : market.symbols) require(safe_name(symbol) && names.insert(symbol).second, "标的名称非法或重复");
    std::map<TradingDay, std::size_t> day_indices;
    TradingDay previous = 0;
    for (std::size_t i = 0; i < market.days.size(); ++i) {
        const auto& day = market.days[i];
        require(valid_day(day.day) && day.day > previous, "交易日期非法、重复或乱序");
        previous = day.day; day_indices.emplace(day.day, i);
        require(day.bars.size() == market.symbols.size(), "每天必须明确提供全部标的行情；缺失不能填零");
        for (const auto& bar : day.bars) {
            require(bar.open > 0 && bar.close > 0 && std::isfinite(bar.factor) && bar.factor > 0,
                    "原始价格/复权因子非法");
            require(bar.volume >= 0 && bar.turnover >= 0, "成交量和成交额不能为负");
            if (!bar.window_minutes.empty()) {
                require(bar.window_minutes.size() == 30, "半小时分钟数量不完整");
                __int128_t volume = 0;
                for (const auto& m : bar.window_minutes) {
                    require(m.present && m.volume >= 0, "半小时分钟缺失或量为负");
                    require((m.volume == 0 && m.open == 0 && m.high == 0 && m.low == 0 && m.close == 0) ||
                        (m.volume > 0 && m.low > 0 && m.low <= std::min(m.open,m.close) && m.high >= std::max(m.open,m.close)), "半小时分钟量价非法");
                    require(!m.volume || ((bar.high == 0 || m.high <= bar.high) && (bar.low == 0 || m.low >= bar.low)), "半小时分钟超出日线范围");
                    volume += m.volume;
                }
                require(volume <= bar.volume, "半小时成交量超过全天");
            }
            if (bar.opening_minute.present) {
                const auto& m = bar.opening_minute;
                require(m.volume <= bar.volume,"首分钟成交量超过全天成交量");
                require(m.volume >= 0 && ((m.volume == 0 && m.open == 0 && m.high == 0 && m.low == 0 && m.close == 0) ||
                    (m.volume > 0 && m.low > 0 && m.low <= std::min(m.open,m.close) && m.high >= std::max(m.open,m.close))), "首分钟价格或成交量非法");
                require(m.volume == 0 || ((bar.high == 0 || m.high <= bar.high) && (bar.low == 0 || m.low >= bar.low)), "分钟价格超出当日日线范围");
            }
            require((bar.high == 0 && bar.low == 0) || (bar.low > 0 && bar.low <= std::min(bar.open, bar.close) &&
                    bar.high >= std::max(bar.open, bar.close)), "最高最低价格与开收盘关系错误");
            require((bar.upper_limit == 0 && bar.lower_limit == 0) ||
                    (bar.lower_limit > 0 && bar.upper_limit >= bar.lower_limit &&
                     bar.open >= bar.lower_limit && bar.open <= bar.upper_limit &&
                     bar.close >= bar.lower_limit && bar.close <= bar.upper_limit &&
                     (bar.high == 0 || (bar.high <= bar.upper_limit && bar.low >= bar.lower_limit))), "涨跌停字段不完整或行情超限");
        }
    }
    std::set<std::string> ids;
    std::map<std::pair<TradingDay, SymbolId>, const CorporateAction*> event_by_day;
    for (const auto& action : market.actions) {
        require(safe_name(action.id) && ids.insert(action.id).second && action.symbol < market.symbols.size(), "公司事件编号/标的非法");
        require(day_indices.contains(action.record_day) && day_indices.contains(action.ex_day) &&
                day_indices.contains(action.release_day) && action.record_day < action.ex_day &&
                action.release_day >= action.ex_day, "公司事件日期必须完整覆盖在输入交易日内");
        require(day_indices.at(action.ex_day) == day_indices.at(action.record_day) + 1,
                "本版本要求登记后下一交易日除权除息");
        require(action.type == ActionType::CashDividend || action.type == ActionType::ShareDistribution, "未知公司事件类型");
        require(action.type == ActionType::CashDividend ? action.cash_per_share > 0 && action.share_ratio == 1
                    : action.share_ratio >= 2 && action.cash_per_share == 0, "公司事件比例/金额非法");
        require(event_by_day.emplace(std::make_pair(action.ex_day, action.symbol), &action).second,
                "同标的同日复合公司事件暂不支持，需要明确建模");
    }
    // 因子跳变必须有可解释事件；否则价格调整了，账户可能漏掉一笔权益。
    for (std::size_t d = 1; d < market.days.size(); ++d) for (SymbolId s = 0; s < market.symbols.size(); ++s) {
        const auto& old = market.days[d - 1].bars[s];
        const auto& current = market.days[d].bars[s];
        const auto it = event_by_day.find({market.days[d].day, s});
        double expected = 1.0;
        if (it != event_by_day.end()) {
            const auto& action = *it->second;
            if (action.type == ActionType::CashDividend) {
                require(action.cash_per_share < old.close, "每股分红必须小于除息前收盘价");
                expected = static_cast<double>(old.close) / static_cast<double>(old.close - action.cash_per_share);
            } else expected = static_cast<double>(action.share_ratio);
        }
        const auto actual = current.factor / old.factor;
        const auto tolerance = it == event_by_day.end() ? 1e-12 : 2e-4;
        if (!std::isfinite(actual) || std::abs(actual - expected) > tolerance)
            throw std::invalid_argument("复权因子变动与公司事件不一致: " + market.symbols[s] + " " + std::to_string(market.days[d].day));
    }
}

MarketData load_market_data(const std::filesystem::path& directory) {
    // Python已把金额转换为1/10000元整数。这里只做确定性解析，不依赖机器浮点舍入金额。
    MarketData market;
    auto input = open_csv(directory / "market.csv", "day,symbol,open,close,tradable,factor,upper_limit,lower_limit,high,low,volume_shares,turnover_units");
    std::string line;
    std::uint64_t fingerprint = 14695981039346656037ULL;
    const auto hash_line = [&](const std::string& value) {
        for (unsigned char c : value) { fingerprint ^= c; fingerprint *= 1099511628211ULL; }
        fingerprint ^= 10; fingerprint *= 1099511628211ULL;
    };
    hash_line("quant_daily_v2_market");
    while (std::getline(input, line)) {
        hash_line(line);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto f = split<12>(line);

        const auto day = number<TradingDay>(f[0]);
        if (market.days.empty() || market.days.back().day != day) {
            if (!market.days.empty()) {
                require(day > market.days.back().day, "market.csv必须按日期、标的排序");
                require(market.days.back().bars.size() == market.symbols.size(), "上一交易日缺标的");
            }
            market.days.push_back({day, {}});
            if (market.days.size() > 1) market.days.back().bars.reserve(market.symbols.size());
        }
        auto& bars = market.days.back().bars;
        if (market.days.size() == 1) {
            require(market.symbols.empty() || f[1] > market.symbols.back(), "首日标的必须严格按名称排序");
            market.symbols.emplace_back(f[1]);
        } else require(bars.size() < market.symbols.size() && f[1] == market.symbols[bars.size()], "当日缺少/重复/混入标的");
        require(f[4] == "0" || f[4] == "1", "tradable只能为0或1");
        bars.push_back({number<Money>(f[2]), number<Money>(f[3]), f[4] == "1", number<double>(f[5]),
                        number<Money>(f[6]), number<Money>(f[7]), number<Money>(f[8]), number<Money>(f[9]), number<std::int64_t>(f[10]), number<Money>(f[11])});
    }
    require(!input.bad(), "行情文件读取失败");
    auto events = open_csv(directory / "events.csv", "id,symbol,type,record_day,ex_day,release_day,cash_per_share,share_ratio");
    std::map<std::string, SymbolId> symbol_ids;
    for (SymbolId s = 0; s < market.symbols.size(); ++s) symbol_ids.emplace(market.symbols[s], s);
    hash_line("events");
    while (std::getline(events, line)) {
        hash_line(line);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto f = split<8>(line);
        require(f.size() == 8 && symbol_ids.contains(std::string(f[1])), "events.csv列数或标的错误");
        require(f[2] == "cash_dividend" || f[2] == "share_distribution", "未支持的公司事件");
        market.actions.push_back({std::string(f[0]), symbol_ids.at(std::string(f[1])), f[2] == "cash_dividend" ? ActionType::CashDividend : ActionType::ShareDistribution,
            number<TradingDay>(f[3]), number<TradingDay>(f[4]), number<TradingDay>(f[5]), number<Money>(f[6]), number<std::int64_t>(f[7])});
    }
    require(!events.bad(), "事件文件读取失败");
    if (std::filesystem::exists(directory / "first_minute.csv")) {
        auto minutes = open_csv(directory / "first_minute.csv", "day,symbol,start,end,auction_excluded,open,high,low,close,volume_shares");
        hash_line("continuous_first_minute_v1");
        while (std::getline(minutes,line)) {
            hash_line(line);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto f = split<10>(line);
            const auto d = number<TradingDay>(f[0]);
            auto it = std::lower_bound(market.days.begin(),market.days.end(),d,[](const DailyMarket& row,TradingDay value){return row.day<value;});
            require(it != market.days.end() && it->day == d && symbol_ids.contains(std::string(f[1])), "分钟行情日期或标的不存在");
            require(f[2]=="09:30:00" && f[3]=="09:31:00" && f[4]=="1", "首分钟必须是已排除集合竞价的09:30—09:31区间");
            auto& minute = it->bars[symbol_ids.at(std::string(f[1]))].opening_minute;
            require(!minute.present,"首分钟行情重复");
            minute={number<Money>(f[5]),number<Money>(f[6]),number<Money>(f[7]),number<Money>(f[8]),number<Quantity>(f[9]),true};
        }
        require(!minutes.bad(),"分钟文件读取失败");
    }
    if (std::filesystem::exists(directory / "execution_window.csv")) {
        auto minutes = open_csv(directory / "execution_window.csv", "day,symbol,index,open_known_by_0930,open,high,low,close,volume_shares");
        hash_line("fixed_opening_window_v4");
        while (std::getline(minutes, line)) {
            hash_line(line);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto f = split<9>(line);
            const auto d = number<TradingDay>(f[0]);
            auto it = std::lower_bound(market.days.begin(),market.days.end(),d,[](const DailyMarket& row,TradingDay value){return row.day<value;});
            require(it != market.days.end() && it->day == d && symbol_ids.contains(std::string(f[1])), "半小时日期或标的不存在");
            const auto index = number<std::size_t>(f[2]);
            require(index < 30 && (f[3] == "0" || f[3] == "1"), "分钟序号或开盘价可得性错误");
            auto& bar = it->bars[symbol_ids.at(std::string(f[1]))];
            if (bar.window_minutes.empty()) {
                bar.window_minutes.resize(30);
                bar.official_open_known_by_0930 = f[3] == "1";
            }
            require(bar.official_open_known_by_0930 == (f[3] == "1"), "同日开盘价可得性不一致");
            require(!bar.window_minutes[index].present, "半小时分钟重复");
            bar.window_minutes[index] = {number<Money>(f[4]),number<Money>(f[5]),number<Money>(f[6]),number<Money>(f[7]),number<Quantity>(f[8]),true};
        }
        require(!minutes.bad(), "半小时分钟文件读取失败");
    }
    // 完整校验由 run 在任何账户变动之前执行，避免文件导入和回测各扫描一遍大行情。
    std::ostringstream identity; identity << "fnv1a64:" << std::hex << fingerprint;
    market.content_id = identity.str();
    return market;
}
} // namespace backtest
