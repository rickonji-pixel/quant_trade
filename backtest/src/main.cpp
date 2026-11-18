#include "backtest/strategy.h"
#include "backtest/python_strategy.h"
#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>

namespace {
std::int64_t integer(const std::string& text) {
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos) throw std::invalid_argument("参数必须为非负十进制整数: " + text);
    std::int64_t result{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), result);
    if (error != std::errc{} || end != text.data() + text.size() || result < 0) throw std::invalid_argument("参数必须为非负整数: " + text);
    return result;
}

std::int64_t scaled(const std::string& value, int digits) {
    auto dot = value.find('.');
    auto whole = dot == std::string::npos ? value : value.substr(0, dot);
    auto fraction = dot == std::string::npos ? std::string{} : value.substr(dot + 1);
    if (fraction.size() > static_cast<std::size_t>(digits) || whole.empty() || (dot != std::string::npos && fraction.empty()))
        throw std::invalid_argument("小数精度或格式错误: " + value);
    fraction.append(static_cast<std::size_t>(digits) - fraction.size(), '0');
    std::int64_t scale = 1; for (int i = 0; i < digits; ++i) scale *= 10;
    const __int128_t number = __int128_t(integer(whole)) * scale + integer(fraction);
    if (number > std::numeric_limits<std::int64_t>::max()) throw std::overflow_error("参数溢出");
    return static_cast<std::int64_t>(number);
}
}
int main(int argc, char** argv) {
    try {
        std::map<std::string, std::string> args{{"--cash", "10000"}, {"--short", "5"}, {"--long", "20"},
            {"--window-plan", "0"}, {"--open-units", "0"}, {"--upper-units", "0"}, {"--lower-units", "0"}, {"--side", "buy"},
            {"--quantity", "0"}, {"--strategy", "ma"}, {"--minimum-fee", "1"}, {"--slippage", "0"}, {"--lot", "100"}, {"--tick", "0.01"},
            {"--commission", "0"}, {"--sell-tax", "0"}, {"--transfer-fee", "0"}, {"--dividend-tax", "0"},
            {"--invest-fraction", "1"}, {"--start", "0"}, {"--end", "0"}, {"--history-start", "0"}, {"--daily-range-check", "1"},
            {"--submission-delay-minutes", "1"}, {"--crossing-volume-fraction", "0"}, {"--retry-seconds", "5"}, {"--execution-model", "opening_window_v4"}, {"--opening-offset-ticks", "3"}, {"--max-chase", "0.005"}, {"--minute-participation", "0.01"}};
        if (argc == 1 || (argc == 2 && std::string(argv[1]) == "--help")) {
            std::cout << "cpp_backtest --data DATA_DIR --output NEW_DIR [--cash 10000 --short 5 --long 20]\n"
                "--strategy ma为双均线，buy_hold为买入持有基准，python由tools/run_python_strategy.py启动。\n"
                "--quantity 0按资金比例买入；正数表示固定股数。--invest-fraction 0.51 设置预算。\n"
                "--commission 0.001 --minimum-fee 5 --sell-tax 0.001 --transfer-fee 0 --slippage 0.0001\n"
                "--dividend-tax 0 --lot 100 --tick 0.01 --start YYYYMMDD --end YYYYMMDD --history-start YYYYMMDD\n"
                "--daily-range-check 1兼容Python的日线事后区间过滤，0仅使用开盘可用信息。\n"
                "默认--execution-model opening_window_v4：正式开盘价固定限价，必须提供execution_window.csv。\n"
                "--crossing-volume-fraction 0：默认不以跨界分钟推断成交；--submission-delay-minutes 1跳过下单所在分钟。\n"
                "--execution-model opening_book_v3：连续竞价首分钟开盘价+滑点，必须提供first_minute.csv。\n"
                "--max-chase 0.005：固定参考价偏离上限；--minute-participation 0.01：最多占首分钟成交量1%。\n"
                "分钟回测不模拟5秒撤改单；opening_limit_v2/next_open_v1仅用于旧研究复算。\n";
            return 0;
        }
        for (int i = 1; i < argc; i += 2) {
            const std::string key(argv[i]);
            if (i + 1 >= argc || (!args.contains(key) && key != "--data" && key != "--output" && key != "--strategy-fd" && key != "--strategy-timeout")) throw std::invalid_argument("未知参数或缺少参数值: " + key);
            args[key] = argv[i + 1];
        }
        backtest::TradingRules rules;
        rules.buy_lot_size = integer(args.at("--lot")); rules.price_tick = scaled(args.at("--tick"), 4);
        rules.minimum_fee = scaled(args.at("--minimum-fee"), 4); rules.slippage_rate = scaled(args.at("--slippage"), 8);
        rules.commission_rate = scaled(args.at("--commission"), 8); rules.sell_tax_rate = scaled(args.at("--sell-tax"), 8);
        rules.transfer_fee_rate = scaled(args.at("--transfer-fee"), 8); rules.dividend_tax_rate = scaled(args.at("--dividend-tax"), 8);
        rules.invest_rate = scaled(args.at("--invest-fraction"), 8);
        if (args.at("--daily-range-check") != "0" && args.at("--daily-range-check") != "1") throw std::invalid_argument("区间过滤只能为0或1");
        rules.enforce_daily_range = args.at("--daily-range-check") == "1";
        const auto& model = args.at("--execution-model");
        if (model != "opening_window_v4" && model != "opening_book_v3" && model != "opening_limit_v2" && model != "next_open_v1") throw std::invalid_argument("未知执行模型");
        rules.execution_model = model == "opening_window_v4" ? backtest::ExecutionModel::OpeningWindowV4 : model == "opening_book_v3" ? backtest::ExecutionModel::OpeningBookV3 : model == "opening_limit_v2" ? backtest::ExecutionModel::OpeningLimitV2 : backtest::ExecutionModel::NextOpenV1;
        rules.opening_offset_ticks = integer(args.at("--opening-offset-ticks"));
        rules.max_chase_rate = scaled(args.at("--max-chase"), 8);
        rules.minute_participation_rate = scaled(args.at("--minute-participation"), 8);
        rules.retry_seconds = integer(args.at("--retry-seconds"));
        rules.execution_seconds = model == "opening_window_v4" ? 1800 : 60;
        rules.crossing_volume_rate = scaled(args.at("--crossing-volume-fraction"), 8);
        rules.submission_delay_minutes = integer(args.at("--submission-delay-minutes"));
        backtest::validate_rules(rules);
        if (args.at("--window-plan") == "1") {
            // 模拟盘开盘时只需一次定价、定量；两项计算与历史回测调用相同函数。
            if (rules.execution_model != backtest::ExecutionModel::OpeningWindowV4)
                throw std::invalid_argument("开盘计划仅支持半小时固定限价");
            backtest::DailyBar bar{};
            bar.open = integer(args.at("--open-units"));
            bar.upper_limit = integer(args.at("--upper-units"));
            bar.lower_limit = integer(args.at("--lower-units"));
            if (!bar.lower_limit || bar.lower_limit > bar.open || bar.open > bar.upper_limit ||
                bar.upper_limit % rules.price_tick || bar.lower_limit % rules.price_tick)
                throw std::invalid_argument("开盘价或涨跌停价格无效");
            if (args.at("--side") != "buy" && args.at("--side") != "sell")
                throw std::invalid_argument("买卖方向错误");
            const auto side = args.at("--side") == "buy" ? backtest::Side::Buy : backtest::Side::Sell;
            const auto price = backtest::get_window_limit({0, side}, bar, rules);
            const auto quantity = side == backtest::Side::Buy
                ? std::min(integer(args.at("--quantity")), backtest::calculate_quantity_at_limit(scaled(args.at("--cash"), 4), price, rules))
                : integer(args.at("--quantity"));
            const auto fee_price = side == backtest::Side::Buy ? price : bar.upper_limit;
            const auto fees = backtest::calculate_fees(backtest::round_money(__int128_t(quantity) * fee_price), side, rules);
            std::cout << price << ' ' << quantity << ' ' << fees << '\n';
            return 0;
        }
        if (!args.contains("--data") || !args.contains("--output")) throw std::invalid_argument("需要 --data 和 --output");
        const auto initial_cash = scaled(args.at("--cash"), 4);
        if (initial_cash <= 0) throw std::invalid_argument("初始资金必须为正");
        const auto begin = std::chrono::steady_clock::now();
        // 1. 一次读入历史数据，后续回测计算不再逐条访问文件或网络。
        const auto market = backtest::load_market_data(args.at("--data"));
        const auto loaded = std::chrono::steady_clock::now();
        // 2. 账户、策略每次新建；行情只读共享。策略用复权价，账户始终用原始价。
        backtest::Portfolio account(initial_cash, market.symbols.size());
        const auto start = integer(args.at("--start")), end = integer(args.at("--end")), history_start = integer(args.at("--history-start"));
        if (start > 99991231 || end > 99991231 || history_start > 99991231) throw std::invalid_argument("日期超出范围");
        if (args.at("--strategy") != "python" && (args.contains("--strategy-fd") || args.contains("--strategy-timeout")))
            throw std::invalid_argument("套接字参数只用于Python策略");
        std::unique_ptr<backtest::Strategy> strategy;
        if (args.at("--strategy") == "ma") strategy = std::make_unique<backtest::MovingAverageStrategy>(integer(args.at("--short")), integer(args.at("--long")), integer(args.at("--quantity")), rules);
        else if (args.at("--strategy") == "buy_hold") strategy = std::make_unique<backtest::BuyAndHoldStrategy>(rules, integer(args.at("--quantity")));
        else if (args.at("--strategy") == "python") {
            if (market.symbols.size() != 1 || !args.contains("--strategy-fd"))
                throw std::invalid_argument("Python策略需要单标的数据和已连接套接字");
            const auto fd = integer(args.at("--strategy-fd"));
            const auto timeout = args.contains("--strategy-timeout") ? integer(args.at("--strategy-timeout")) : 65;
            if (fd < 3 || fd > std::numeric_limits<int>::max() || timeout < 1 || timeout > 310)
                throw std::invalid_argument("Python策略套接字参数错误");
            strategy = std::make_unique<backtest::PythonStrategy>(
                static_cast<int>(fd), static_cast<backtest::TradingDay>(start), rules, static_cast<int>(timeout));
        } else throw std::invalid_argument("策略只能是ma、buy_hold或python");
        // 3. 主流程：逐日处理事件和昨日订单，收盘后才调用策略。
        backtest::BacktestEngine engine(market, account, *strategy, rules);
        const auto result = engine.run(static_cast<backtest::TradingDay>(start), static_cast<backtest::TradingDay>(end), static_cast<backtest::TradingDay>(history_start));
        const auto finished = std::chrono::steady_clock::now();
        // 4. 整次成功后输出明细、统计和参数。报告区分读取与计算耗时。
        std::ostringstream info;
        info << "source_sha256=" << BACKTEST_SOURCE_SHA256 << "\ncompiler=" << BACKTEST_COMPILER << "\n";
        info << "input_content_id=" << market.content_id << "\n";
        info << "fill_assumption=" << (model == "opening_window_v4" ? "official_open_fixed_limit_half_hour_minute_capacity" : model == "opening_book_v3" ? "continuous_first_minute_open_plus_slippage_and_volume_cap" : "legacy_daily_open_plus_slippage") << "\n";
        info << "retry_seconds=" << rules.retry_seconds << "\nexecution_seconds=" << rules.execution_seconds << "\n";
        for (const auto& [key, value] : args) info << key << '=' << value << '\n';
        const double load_ms = std::chrono::duration<double, std::milli>(loaded - begin).count();
        const double compute_ms = std::chrono::duration<double, std::milli>(finished - loaded).count();
        info << "load_ms=" << load_ms << "\ncompute_including_validation_ms=" << compute_ms << '\n';
        std::ifstream manifest(std::filesystem::path(args.at("--data")) / "manifest.json");
        if (manifest) info << "input_manifest:\n" << manifest.rdbuf();
        backtest::write_result(result, market, args.at("--output"), info.str());
        const auto summary = backtest::summarize(result);
        std::cout << "完成 " << result.daily_accounts.size() << " 个交易日，" << market.symbols.size() << " 个标的；成交 "
            << summary.filled << " 笔，部分成交 " << summary.partially_filled << " 笔，拒绝 " << summary.rejected << " 笔，过期 " << summary.expired
            << " 笔；期末资产 " << static_cast<long double>(summary.final_equity) / backtest::money_scale
            << " 元。读取 " << load_ms << " ms，校验及计算 " << compute_ms << " ms。\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "回测失败：" << error.what() << '\n'; return 1;
    }
}
