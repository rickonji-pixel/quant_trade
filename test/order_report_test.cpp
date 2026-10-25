#include "order_report.h"

#include <limits>
#include <tuple>

#include "order_preparation.h"
#include "test_support.h"

namespace {
using Error = ReportUpdateError;
using Availability = BoughtPositionAvailability;
constexpr auto settled = Availability::AfterSettlement;
constexpr auto immediate = Availability::ImmediatelySellable;
constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
const AccountState initial{10'000 * money_scale, 0, 1'000, 800, 0};
const OrderLimits limits{1'000, 2'000, 100, 100, 10 * money_scale};

bool same(const AccountState& a, const AccountState& b) {
    return std::tie(a.cash, a.reserved_cash, a.position, a.available_position,
                    a.reserved_position) ==
           std::tie(b.cash, b.reserved_cash, b.position, b.available_position, b.reserved_position);
}
bool same(const Order& a, const Order& b) {
    return std::tie(a.id, a.quantity, a.limit_price, a.filled_quantity, a.filled_amount, a.fee,
                    a.side, a.done) == std::tie(b.id, b.quantity, b.limit_price, b.filled_quantity,
                                                b.filled_amount, b.fee, b.side, b.done);
}
PrepareResult prepared(Side side) {
    return prepare_order(initial, limits, 1, side, 100, 20 * money_scale);
}
BrokerOrderReport broker_report(std::int64_t quantity, std::int64_t amount_in_yuan, std::int64_t fee_in_yuan,
                   bool done = false) {
    return {1, quantity, amount_in_yuan * money_scale, fee_in_yuan * money_scale, done};
}
// 以下旧算术样例都只有一笔订单；测试中把全部预留显式归给该单。
// 多订单样例在下方直接传 OrderEntry，不使用这个适配函数。
struct SingleResult {
    Error error;
    AccountState next_account;
    Order next_order;
};
SingleResult prepare_single_update(const AccountState& account, const Order& order,
                                   const BrokerOrderReport& broker_report, Availability availability) {
    OrderEntry entry{order, OrderPhase::Submitted, account.reserved_cash,
                     account.reserved_position};
    const auto result = check_prepare_order_report_update(account, entry, broker_report, availability);
    return {result.error, result.next_account, result.next_entry.order};
}

void test_multiple_orders(TestChecks& checks) {
    // 买单A预留2010，买单B预留1010，卖单C预留10和100股。
    AccountState account{10000 * money_scale, 3030 * money_scale, 1000, 700, 100};
    OrderEntry a{{.id = 1, .quantity = 100, .limit_price = 20 * money_scale},
                 OrderPhase::Submitted,
                 2010 * money_scale,
                 0};
    const auto partial = check_prepare_order_report_update(account, a, broker_report(40, 780, 2), settled);
    checks.check(
        partial.error == Error::None &&
            same(partial.next_account, {9218 * money_scale, 2228 * money_scale, 1040, 700, 100}) &&
            partial.next_entry.reserved_cash == 1208 * money_scale,
        "多订单买入：A只减自己的802元预留，B/C的1020元和100股保留");
    const auto terminal = check_prepare_order_report_update(
        partial.next_account, partial.next_entry, broker_report(40, 780, 2, true), settled);
    checks.check(
        terminal.error == Error::None &&
            same(terminal.next_account, {9218 * money_scale, 1020 * money_scale, 1040, 700, 100}) &&
            terminal.next_entry.reserved_cash == 0,
        "多订单买单结束：只释放A的1208元，不清空整个账户预留");
    OrderEntry c{{.id = 3, .quantity = 100, .limit_price = 20 * money_scale, .side = Side::Sell},
                 OrderPhase::Submitted,
                 10 * money_scale,
                 100};
    const auto sell = check_prepare_order_report_update(
        terminal.next_account, c, {3, 40, 820 * money_scale, 2 * money_scale, false}, settled);
    const auto cancel = check_prepare_order_report_update(
        sell.next_account, sell.next_entry, {3, 40, 820 * money_scale, 2 * money_scale, true},
        settled);
    checks.check(
        sell.error == Error::None && cancel.error == Error::None &&
            same(cancel.next_account, {10036 * money_scale, 1010 * money_scale, 1000, 760, 0}),
        "买卖交错：卖出40股后撤余单，仅归还60股，仍保留买单B的1010元");
    checks.check(
        check_prepare_order_report_update(cancel.next_account, c, {3, 0, 0, 0, false}, settled)
                .error == Error::ReservationMismatch,
        "本单预留持仓不能超过账户合计");
    a.reserved_cash = -1;
    checks.check(check_prepare_order_report_update(account, a, broker_report(40, 780, 2), settled).error ==
                     Error::ReservationMismatch,
                 "负数本单预留不能参与差额扣减");
}
}  // namespace

int main() {
    TestChecks checks;
    const auto buy = prepared(Side::Buy);
    const auto sell = prepared(Side::Sell);
    checks.check(buy.error == PrepareError::None && sell.error == PrepareError::None,
                 "测试先经过真实下单准备，建立现金/持仓预留");

    const auto buy_report = broker_report(40, 780, 2);
    const auto partial_buy = prepare_single_update(buy.account, buy.order, buy_report, settled);
    checks.check(partial_buy.error == Error::None &&
                     same(partial_buy.next_account,
                          {9'218 * money_scale, 1'208 * money_scale, 1'040, 800, 0}),
                 "买入40股实际780元费用2元：扣782元，保留剩余限价1200元和费用8元");
    checks.check(partial_buy.next_order.filled_quantity == 40 &&
                     partial_buy.next_order.filled_amount == 780 * money_scale &&
                     partial_buy.next_order.fee == 2 * money_scale && !partial_buy.next_order.done,
                 "候选订单记录累计值，部分成交仍未结束");
    checks.check(same(buy.account, prepared(Side::Buy).account) &&
                     same(buy.order, prepared(Side::Buy).order),
                 "输入账户和订单始终不变");
    const auto immediate_buy = prepare_single_update(buy.account, buy.order, buy_report, immediate);
    checks.check(
        immediate_buy.error == Error::None && immediate_buy.next_account.available_position == 840,
        "立即可卖模式下，新买入40股同时加入可卖数量");

    const auto duplicate = prepare_single_update(partial_buy.next_account, partial_buy.next_order,
                                                 buy_report, settled);
    checks.check(duplicate.error == Error::Duplicate &&
                     same(duplicate.next_account, partial_buy.next_account) &&
                     same(duplicate.next_order, partial_buy.next_order),
                 "重复累计回报不重复扣钱加仓");
    const auto full_buy_report = broker_report(100, 1'980, 5, true);
    const auto full_buy = prepare_single_update(partial_buy.next_account, partial_buy.next_order,
                                                full_buy_report, settled);
    checks.check(full_buy.error == Error::None &&
                     same(full_buy.next_account, {8'015 * money_scale, 0, 1'100, 800, 0}) &&
                     full_buy.next_order.done,
                 "累计40到100只新增60股，最终扣1985元并释放剩余费用预留");
    const auto final_duplicate =
        prepare_single_update(full_buy.next_account, full_buy.next_order, full_buy_report, settled);
    checks.check(final_duplicate.error == Error::Duplicate &&
                     same(final_duplicate.next_account, full_buy.next_account),
                 "重复终态回报也不重复记账");
    checks.check(prepare_single_update(full_buy.next_account, full_buy.next_order,
                                       broker_report(100, 1'980, 6, true), settled)
                         .error == Error::OrderAlreadyDone,
                 "终态后的费用变化要求核对，不能静默覆盖");
    const auto filled_waiting_fee = prepare_single_update(
        partial_buy.next_account, partial_buy.next_order, broker_report(100, 1'980, 5), settled);
    checks.check(filled_waiting_fee.error == Error::None && !filled_waiting_fee.next_order.done &&
                     same(filled_waiting_fee.next_account,
                          {8'015 * money_scale, 5 * money_scale, 1'100, 800, 0}),
                 "数量已全部成交但费用未最终确认时，保留剩余费用预留");
    const auto final_fee =
        prepare_single_update(filled_waiting_fee.next_account, filled_waiting_fee.next_order,
                              broker_report(100, 1'980, 6, true), settled);
    checks.check(final_fee.error == Error::None && final_fee.next_order.done &&
                     same(final_fee.next_account, {8'014 * money_scale, 0, 1'100, 800, 0}),
                 "全部成交后的费用补报只再扣1元，最终确认时释放剩余预留");

    const auto cancelled_buy = prepare_single_update(
        partial_buy.next_account, partial_buy.next_order, broker_report(40, 780, 2, true), settled);
    checks.check(cancelled_buy.error == Error::None &&
                     same(cancelled_buy.next_account, {9'218 * money_scale, 0, 1'040, 800, 0}) &&
                     cancelled_buy.next_order.done,
                 "买单部分成交后撤单，只释放剩余预留，不撤销已经成交的40股");
    const auto rejected_buy =
        prepare_single_update(buy.account, buy.order, broker_report(0, 0, 0, true), settled);
    checks.check(rejected_buy.error == Error::None && same(rejected_buy.next_account, initial),
                 "买单未成交即结束，释放全部预留，资金持仓回到初始值");

    const auto partial_sell =
        prepare_single_update(sell.account, sell.order, broker_report(40, 820, 2), settled);
    checks.check(
        partial_sell.error == Error::None &&
            same(partial_sell.next_account, {10'818 * money_scale, 8 * money_scale, 960, 700, 60}),
        "卖出40股实收818元，总持仓减少40，可卖数量不重复扣减");
    const auto cancelled_sell = prepare_single_update(
        partial_sell.next_account, partial_sell.next_order, broker_report(40, 820, 2, true), settled);
    checks.check(cancelled_sell.error == Error::None &&
                     same(cancelled_sell.next_account, {10'818 * money_scale, 0, 960, 760, 0}),
                 "卖单部分成交后撤单，只把未成交的60股还给可卖持仓");
    const auto full_sell = prepare_single_update(partial_sell.next_account, partial_sell.next_order,
                                                 broker_report(100, 2'020, 5, true), settled);
    checks.check(full_sell.error == Error::None &&
                     same(full_sell.next_account, {12'015 * money_scale, 0, 900, 700, 0}),
                 "卖单累计全成，收入与持仓按差额结算");
    const auto rejected_sell =
        prepare_single_update(sell.account, sell.order, broker_report(0, 0, 0, true), settled);
    checks.check(rejected_sell.error == Error::None && same(rejected_sell.next_account, initial),
                 "卖单未成交即结束，恢复可卖数量和费用预留");
    const auto fee_only = prepare_single_update(partial_sell.next_account, partial_sell.next_order,
                                                broker_report(40, 820, 3), settled);
    checks.check(
        fee_only.error == Error::None &&
            same(fee_only.next_account, {10'817 * money_scale, 7 * money_scale, 960, 700, 60}),
        "订单未结束时允许只追加费用，现金减少但成交数量不变");
    checks.check(prepare_single_update(partial_buy.next_account, partial_buy.next_order,
                                       broker_report(20, 390, 1), settled)
                         .error == Error::CumulativeRegression,
                 "旧回报累计值倒退时要求核对，不能再次扣钱或回滚成交");
    checks.check(prepare_single_update(partial_buy.next_account, partial_buy.next_order,
                                       broker_report(50, 970, 1), settled)
                         .error == Error::CumulativeRegression,
                 "成交量增加但累计费用倒退也拒绝自动记账");
    checks.check(prepare_single_update(partial_buy.next_account, partial_buy.next_order,
                                       broker_report(50, 700, 3), settled)
                         .error == Error::CumulativeRegression,
                 "成交量增加但累计金额倒退也拒绝自动记账");
    checks.check(prepare_single_update(partial_buy.next_account, partial_buy.next_order,
                                       broker_report(40, 790, 2), settled)
                         .error == Error::InvalidReport,
                 "成交量不变而成交金额变化，不当作新成交处理");
    checks.check(prepare_single_update(partial_buy.next_account, partial_buy.next_order,
                                       broker_report(50, 990, 3), settled)
                         .error == Error::LimitPriceViolation,
                 "即使累计均价没超限，新增加的10股金额210元仍违反20元买入限价");
    checks.check(prepare_single_update(partial_sell.next_account, partial_sell.next_order,
                                       broker_report(50, 1'010, 3), settled)
                         .error == Error::LimitPriceViolation,
                 "卖单也检查本次新增成交的限价，不能被历史高价成交掩盖");
    checks.check(
        prepare_single_update(buy.account, buy.order, broker_report(100, 2'000, 11, true), settled)
                .error == Error::FeeReserveExceeded,
        "费用超过预留时要求核对，不能静默挪用其他现金");
    checks.check(
        prepare_single_update(buy.account, buy.order, broker_report(100, 2'000, 10, true), settled)
                .error == Error::None,
        "费用恰好用完预留时接受");

    for (const auto malformed :
         {BrokerOrderReport{2, 0, 0, 0, false}, broker_report(-1, 0, 0), broker_report(101, 2'000, 5, true),
          broker_report(0, 1, 0), broker_report(1, 0, 0), broker_report(1, -1, 0), broker_report(1, 20, -1)}) {
        const auto result = prepare_single_update(buy.account, buy.order, malformed, settled);
        checks.check(result.error ==
                         (malformed.order_id == 2 ? Error::OrderIdMismatch : Error::InvalidReport),
                     "错订单、负值、超量、量额不匹配均被拒绝");
    }
    auto invalid_account = buy.account;
    invalid_account.cash = -1;
    checks.check(prepare_single_update(invalid_account, buy.order, buy_report, settled).error ==
                     Error::InvalidAccount,
                 "原账户无效时停止计算");
    invalid_account = buy.account;
    invalid_account.reserved_cash = 1'999 * money_scale;
    checks.check(prepare_single_update(invalid_account, buy.order, buy_report, settled).error ==
                     Error::ReservationMismatch,
                 "买单剩余本金预留不足时停止计算");
    invalid_account = buy.account;
    invalid_account.reserved_position = 1;
    checks.check(prepare_single_update(invalid_account, buy.order, buy_report, settled).error ==
                     Error::ReservationMismatch,
                 "单活动买单不应同时存在卖出持仓预留");
    invalid_account = sell.account;
    invalid_account.reserved_position = 99;
    checks.check(
        prepare_single_update(invalid_account, sell.order, broker_report(40, 820, 2), settled).error ==
            Error::ReservationMismatch,
        "卖单的预留数量必须等于剩余未成交数量");
    auto invalid_order = buy.order;
    invalid_order.side = static_cast<Side>(7);
    checks.check(prepare_single_update(buy.account, invalid_order, buy_report, settled).error ==
                     Error::InvalidOrder,
                 "非法订单方向不进入买卖分支");
    invalid_order = buy.order;
    invalid_order.limit_price = maximum;
    checks.check(prepare_single_update(buy.account, invalid_order, buy_report, settled).error ==
                     Error::ArithmeticOverflow,
                 "数量乘限价溢出前返回错误");
    checks.check(
        prepare_single_update(buy.account, buy.order, buy_report, static_cast<Availability>(7))
                .error == Error::InvalidAvailability,
        "未知可卖规则不能默认为另一种市场规则");

    AccountState huge_position{10, 1, maximum, 0, 0};
    Order tiny_buy{.id = 1, .quantity = 1, .limit_price = 1};
    checks.check(
        prepare_single_update(huge_position, tiny_buy, {1, 1, 1, 0, true}, immediate).error ==
            Error::ArithmeticOverflow,
        "买入导致总持仓溢出时返回错误，不修改输入");
    Order tiny_sell{.id = 1, .quantity = 1, .limit_price = 1, .side = Side::Sell};
    checks.check(
        prepare_single_update({maximum, 0, 1, 0, 1}, tiny_sell, {1, 1, 1, 0, true}, settled)
                .error == Error::ArithmeticOverflow,
        "卖出净收入使现金溢出时返回错误");
    const auto net_zero =
        prepare_single_update({maximum - 1, 5, 1, 0, 1}, tiny_sell, {1, 1, 5, 5, true}, settled);
    checks.check(
        net_zero.error == Error::None && same(net_zero.next_account, {maximum - 1, 0, 0, 0, 0}),
        "卖出收入与费用相抵时，不因先加收入产生假的中间溢出");
    const auto exact_cash =
        prepare_single_update({2, 2, 0, 0, 0}, tiny_buy, {1, 1, 1, 1, true}, immediate);
    checks.check(exact_cash.error == Error::None && same(exact_cash.next_account, {0, 0, 1, 1, 0}),
                 "买入恰好耗尽现金时允许，余额为零");

    // 同一份最终成交拆成不同批次，或每批重复送达，最终账务结果必须相同。
    for (const auto side : {Side::Buy, Side::Sell}) {
        for (const auto availability : {settled, immediate}) {
            const auto start = prepared(side);
            const auto final_report = broker_report(100, 2'000, 10, true);
            const auto direct =
                prepare_single_update(start.account, start.order, final_report, availability);
            for (int split = 1; split < 100; ++split) {
                const auto first_report = broker_report(split, split * 20, split / 10);
                const auto first =
                    prepare_single_update(start.account, start.order, first_report, availability);
                const auto repeat = prepare_single_update(first.next_account, first.next_order,
                                                          first_report, availability);
                const auto last = prepare_single_update(repeat.next_account, repeat.next_order,
                                                        final_report, availability);
                checks.check(direct.error == Error::None && first.error == Error::None &&
                                 repeat.error == Error::Duplicate && last.error == Error::None &&
                                 same(direct.next_account, last.next_account) &&
                                 same(direct.next_order, last.next_order),
                             "不同拆单批次及重复消息不改变最终资金持仓和订单累计状态");
            }
        }
    }
    test_multiple_orders(checks);
    return checks.finish();
}
