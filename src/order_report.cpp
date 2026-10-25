#include "order_report.h"

#include <limits>

#include "order.h"

namespace {
constexpr auto maximum = std::numeric_limits<std::int64_t>::max();  // 溢出检查用的上界

// 包装函数已经检查过：增量非负、限价、费用预留和所有整数运算边界。
struct ReportDelta {
    std::int64_t filled_quantity{};        // 本次新增的成交数量
    std::int64_t filled_amount{};          // 本次新增的成交金额（不含费）
    std::int64_t fee{};                    // 本次新增的手续费
    std::int64_t remaining_fee_reserve{};  // 本次费用扣除前，本单尚余的费用预算
};

/**
`on_order_report` →`process_order_report` →`prepare_order_report_update`
（本函数）→`apply_report_accounting` （亲写 1）→`publish_order_update` （亲写
2）→ 等待存储成功回执，经 `on_storage_ack` 分流
→ `on_order_report_storage_confirmed` （亲写 3）
*/

// 亲写 1：整条链路里唯一真正做加减法的地方。
// 包装层已把 delta 校验完（非负、限价、费用预算、溢出边界都查过），
// 这里只需把本次增量应用到【副本】上，算出 next_account / next_entry，
// 订单结束后再按本单份额扣掉释放的预留。不改任何入参。
ReportUpdateResult apply_report_accounting(
    const AccountState& account,
    const OrderEntry& entry,
    const BrokerOrderReport& broker_report,
    const ReportDelta& delta,
    BoughtPositionAvailability availability
) noexcept {
    ReportUpdateResult result{ReportUpdateError::None, account, entry};

    auto& next_account = result.next_account;
    // next_entry是指这笔订单如果还没完全做完，传给后边的继续用
    auto& next_entry = result.next_entry;
    const auto& order = entry.order;

    if (order.side == Side::Buy) {
        next_account.cash -= delta.filled_amount + delta.fee;
        next_account.position += delta.filled_quantity;

        if (availability == BoughtPositionAvailability::ImmediatelySellable) {
            next_account.available_position += delta.filled_quantity;
        }
        const auto remaining_quantity = order.quantity - broker_report.cumulative_filled_quantity;
        next_entry.reserved_cash =
            remaining_quantity * order.limit_price + (delta.remaining_fee_reserve - delta.fee);
    } else {
        next_account.cash += delta.filled_amount - delta.fee;
        next_account.position -= delta.filled_quantity;
        next_entry.reserved_cash -= delta.fee;
        next_entry.reserved_position -= delta.filled_quantity;
    }

    if (broker_report.done) {
        // 卖单结束：未成交的剩余数量重新成为可卖数量。
        if (order.side == Side::Sell) {
            next_account.available_position += next_entry.reserved_position;
        }
        next_entry.reserved_cash = 0;
        next_entry.reserved_position = 0;
    }

    // 账户合计只减掉本单消耗或释放的预留，保留其他订单的部分。
    next_account.reserved_cash -= entry.reserved_cash - next_entry.reserved_cash;
    next_account.reserved_position -= entry.reserved_position - next_entry.reserved_position;

    next_entry.order.filled_quantity = broker_report.cumulative_filled_quantity;
    next_entry.order.filled_amount = broker_report.cumulative_filled_amount;
    next_entry.order.fee = broker_report.cumulative_fee;
    next_entry.order.done = broker_report.done;

    return result;
}
}  // namespace

// 校验包装层（链路全景图见 order_report.h 的函数注释）：
// 按下面第 1～8 道顺序做全部入参/一致性检查，算出本次增量 delta，
// 全部通过才交给亲写核心在副本上记账；任何一项失败都不动状态、直接返回错误码。
ReportUpdateResult check_prepare_order_report_update(
    const AccountState& account,
    const OrderEntry& entry,
    const BrokerOrderReport& broker_report,
    BoughtPositionAvailability availability
) noexcept {
    using Error = ReportUpdateError;
    const auto& order = entry.order;

    // ---- 第 1 道：基础入参 ----
    if (!account.valid()) {
        return {Error::InvalidAccount};
    }
    // 枚举值可能被外部强转塞进非法值，先做范围检查。
    if (availability != BoughtPositionAvailability::AfterSettlement &&
        availability != BoughtPositionAvailability::ImmediatelySellable) {
        return {Error::InvalidAvailability};
    }
    // ---- 第 2 道：本地订单字段自洽 ----
    if (order.id <= 0 || order.quantity <= 0 || order.limit_price <= 0 ||
        (order.side != Side::Buy && order.side != Side::Sell) || order.filled_quantity < 0 ||
        order.filled_quantity > order.quantity || order.filled_amount < 0 || order.fee < 0 ||
        ((order.filled_quantity == 0) != (order.filled_amount == 0))) {
        return {Error::InvalidOrder};
    }
    // 后面要用 quantity * limit_price 算本金，先证明乘法不会溢出。
    if (order.quantity > maximum / order.limit_price) {
        return {Error::ArithmeticOverflow};
    }

    // ---- 第 3 道：本单预留必须是账户预留的子集，超出说明两者被改得不同步 ----
    if (entry.reserved_cash < 0 || entry.reserved_cash > account.reserved_cash ||
        entry.reserved_position < 0 || entry.reserved_position > account.reserved_position) {
        return {Error::ReservationMismatch};
    }

    // ---- 第 4 道：按订单状态/方向核对预留结构 ----
    // 买单预留 = 未成交部分本金 + 费用预算；卖单预留 = 未成交部分持仓。
    const auto remaining_quantity = order.quantity - order.filled_quantity;
    std::int64_t remaining_fee_reserve = entry.reserved_cash;
    if (order.done) {
        // 已结束订单不该再占任何资源。
        if (entry.reserved_cash != 0 || entry.reserved_position != 0) {
            return {Error::ReservationMismatch};
        }
    } else if (order.side == Side::Buy) {
        const auto remaining_principal = remaining_quantity * order.limit_price;
        if (entry.reserved_position != 0 || entry.reserved_cash < remaining_principal) {
            return {Error::ReservationMismatch};
        }
        // 买单的现金预留刨掉未成交本金，剩下的才是费用预算。
        remaining_fee_reserve -= remaining_principal;
    } else if (entry.reserved_position != remaining_quantity) {
        // 卖单预留的持仓必须正好等于未成交数量。
        return {Error::ReservationMismatch};
    }

    // ---- 第 5 道：回报字段合法性 ----
    if (broker_report.order_id != order.id) {
        return {Error::OrderIdMismatch};
    }
    if (broker_report.cumulative_filled_quantity < 0 ||
        broker_report.cumulative_filled_quantity > order.quantity || broker_report.cumulative_filled_amount < 0 ||
        broker_report.cumulative_fee < 0 ||
        ((broker_report.cumulative_filled_quantity == 0) != (broker_report.cumulative_filled_amount == 0))) {
        return {Error::InvalidReport};
    }
    // ---- 第 6 道：与已记账状态比对 ----
    // 三项累计值和 done 都一样：重复回报，原样返回，不触发新记账。
    if (broker_report.cumulative_filled_quantity == order.filled_quantity &&
        broker_report.cumulative_filled_amount == order.filled_amount &&
        broker_report.cumulative_fee == order.fee && broker_report.done == order.done) {
        return {Error::Duplicate, account, entry};
    }
    // 订单已结束又来变化：可能是迟到/更正回报，交给人核对。
    if (order.done) {
        return {Error::OrderAlreadyDone};
    }
    // 累计值倒退：回报乱序或券商更正，不擅自覆盖。
    if (broker_report.cumulative_filled_quantity < order.filled_quantity ||
        broker_report.cumulative_filled_amount < order.filled_amount ||
        broker_report.cumulative_fee < order.fee) {
        return {Error::CumulativeRegression};
    }
    // ---- 第 7 道：算本次增量，校验增量自身 ----
    // 新累计值减旧累计值 = 本次回报带来的变化。
    const ReportDelta delta{
        broker_report.cumulative_filled_quantity - order.filled_quantity,
        broker_report.cumulative_filled_amount - order.filled_amount,
        broker_report.cumulative_fee - order.fee,
        remaining_fee_reserve,
    };
    // 增量要么数量金额一起为零，要么都不为零。
    if ((delta.filled_quantity == 0) != (delta.filled_amount == 0)) {
        return {Error::InvalidReport};
    }
    // 限价检查：买单成交均价不得超过限价，卖单不得低于限价。
    const auto limit_amount = delta.filled_quantity * order.limit_price;
    if ((order.side == Side::Buy && delta.filled_amount > limit_amount) ||
        (order.side == Side::Sell && delta.filled_amount < limit_amount)) {
        return {Error::LimitPriceViolation};
    }
    // 费用花超了下单时预留的预算。
    if (delta.fee > remaining_fee_reserve) {
        return {Error::FeeReserveExceeded};
    }
    // ---- 第 8 道：账户资金/持仓够不够、运算会不会溢出 ----
    if (order.side == Side::Buy) {
        if (delta.filled_amount > maximum - delta.fee ||
            delta.filled_quantity > maximum - account.position) {
            return {Error::ArithmeticOverflow};
        }
        // 买入要付出现金（成交额+费），账户必须付得起。
        if (delta.filled_amount + delta.fee > account.cash) {
            return {Error::ReservationMismatch};
        }
    } else {
        // 先计算净收入，避免“收入和费用相抵，却在中间加法溢出”。
        const auto net_income = delta.filled_amount - delta.fee;
        if (net_income > 0 && account.cash > maximum - net_income) {
            return {Error::ArithmeticOverflow};
        }
        // 卖出要扣持仓（付得起股数），净收入为负时现金也得兜得住。
        if (delta.filled_quantity > account.position ||
            (net_income < 0 && account.cash < -net_income)) {
            return {Error::ReservationMismatch};
        }
    }
    // ---- 全部通过，核心记账，再兜底校验结果 ----
    auto result = apply_report_accounting(account, entry, broker_report, delta, availability);
    // 亲写核心若算出非法账户，兜底转成错误，防止坏状态被当成成功。
    if (result.error == Error::None && !result.next_account.valid()) {
        return {Error::InvalidAccount};
    }
    return result;
}
