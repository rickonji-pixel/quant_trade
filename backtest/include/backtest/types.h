#pragma once

#include <cstddef>
#include <cstdint>

namespace backtest {

// 一元 = 10000 个整数单位。价格、现金、费用统一使用这个单位，股数仍是整数。
// 例如 11.25 元写作 112500，买 100 股的成交金额就是 112500 * 100。
using Money = std::int64_t;
using Quantity = std::int64_t;
using SymbolId = std::size_t;
using TradingDay = std::int32_t;  // YYYYMMDD；只用于比较和标识，不用于日期加减。
inline constexpr Money money_scale = 10'000;

enum class Side : std::uint8_t { Buy, Sell };

// 一个标的的持仓。资金属于整个账户，不属于某一只股票。
// 第一版只在开盘执行上一交易日产生的订单，并统一先卖后买。
// 日内新增买入不会再次交给策略卖出；如扩展盘中交易，需另加可卖数量/结算管理。
struct Position {
    Quantity quantity{};
    Quantity locked_quantity{}; // 已取得但尚未上市可卖的新增股份。
};

// 成交事实：价格和费用已经由成交模型确定，账户只负责记账。
// symbol 是标的表的下标，例如 0 = A、1 = B，内层计算不反复比较字符串。
// 引擎保证每一笔成交只投递一次；这个类不处理外部券商回报重传。
struct Fill {
    SymbolId symbol{};
    Side side{Side::Buy};
    Quantity quantity{};
    Money price{};
    Money fee{};
    Money notional{}; // 0沿用单价×数量；V4使用分钟切片的精确累计金额，均价仅用于展示。
};

// 策略的下单意图，还没有成交价格、费用和账户变动。
// 引擎接收时赋予订单编号，并记录产生日期和最终状态。
struct OrderRequest {
    SymbolId symbol{};
    Side side{Side::Buy};
    Quantity quantity{};
    Money limit_price{}; // 0表示无额外限价；有值时按原始价格判断。
    bool size_at_execution{}; // 新模型的买入目标：09:30按执行参考价与可用资金估量。
};

}  // namespace backtest
