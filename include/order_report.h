#pragma once

#include <cstdint>
#include <type_traits>

#include "account.h"
#include "order_state.h"

// 券商适配层归一化后的订单累计回报，不是“本次成交量”。
// BrokerOrderReport 是外部输入；处理后生成 StorageSnapshot 保存本地账务结果。
// done=true 表示订单已结束，且本协议要求累计成交和费用已完整。
// 无成交的撤单/拒单也可结束订单；数量已全成但费用未最终确认时，仍不能提前置
// done。
struct BrokerOrderReport {
    std::int64_t order_id{0};                    // 回报对应的业务订单编号，须与本地订单一致
    std::int64_t cumulative_filled_quantity{0};  // 累计成交数量（自下单至今，含本次）
    std::int64_t cumulative_filled_amount{0};    // 累计成交金额，不含手续费，沿用 money_scale
    std::int64_t cumulative_fee{0};              // 累计手续费，沿用 money_scale
    bool done{false};                            // 订单是否进入终态（全成/撤单/被拒）
};

// 显式配置买入后的可卖规则，不在记账函数中猜测交易市场。
enum class BoughtPositionAvailability : std::uint8_t {
    ImmediatelySellable,  // 当日买入可立即卖出（如 T+0 市场）
    AfterSettlement,      // 买入须结算后才能卖出（如 A 股 T+1）
};

enum class ReportUpdateError : std::uint8_t {
    None,                  // 校验通过，记账成功，next_* 为新状态
    Duplicate,             // 与已记账状态完全相同，不需要再次保存
    InvalidAccount,        // 账户状态不满足内部约束（或记账结果自相矛盾）
    InvalidOrder,          // 本地订单字段非法或数量/金额不自洽
    InvalidReport,         // 回报字段非法或累计值自相矛盾
    InvalidAvailability,   // 可卖规则取值超出枚举范围
    OrderIdMismatch,       // 回报的订单编号与本地订单不一致
    OrderAlreadyDone,      // 结束后的变化需核对，不能自动再次记账
    CumulativeRegression,  // 累计值倒退：可能乱序或更正，不擅自覆盖
    LimitPriceViolation,   // 成交价突破限价：买超上限或卖低于下限
    ReservationMismatch,   // 本单预留与剩余数量/账户合计不匹配
    FeeReserveExceeded,    // 累计费用超出下单时预留的费用预算
    ArithmeticOverflow,    // 金额或数量运算超出 int64 表示范围
    NotImplemented,        // 亲写核心尚未填入，不得当作记账成功
};

struct ReportUpdateResult {
    ReportUpdateError error{ReportUpdateError::InvalidReport};  // 结果状态，默认取失败防漏填
    AccountState next_account{};                                // 记账后的账户候选快照
    OrderEntry next_entry{};  // 记账后的订单候选状态，同时携带本单剩余预留
};

// 成交回报记账的纯计算函数：只算“记账后应该长什么样”，不改入参、不落库。
//
// 【它在整条回报链路里的位置】
//   Engine::on_order_report            对外入口（交易线程调用）
//     → Engine::process_order_report   找到订单、做前置检查
//       → 本函数                       校验 + 算出候选状态（★这里）
//         → apply_report_accounting    亲写 1：在副本上做资金/持仓加减
//       ← 返回 next_account / next_entry
//     → Engine::publish_order_update   亲写 2：入保存队列，更新工作状态
//   （稍后）保存回执到达
//     → Engine::on_order_report_storage_confirmed    亲写 3：推进已确认状态，回收订单槽位
//
// 【参数怎么理解】
// - account：整个账户的当前“工作快照”，包含【所有】活动订单的预留，
//   不只是本单的。本函数只读它，用它算出新快照。
// - entry：本单档案。它的 reserved_cash / reserved_position 是【本单自己】
//   的预留份额（下单时拿账户新旧快照做差存进去的），不是账户总数。
// - broker_report：券商回报，累计值口径（自下单至今的总和），不是本次增量。
//
// 【返回值怎么处理】
// - None：校验通过。next_account / next_entry 是记账后的完整新状态，
//   由调用方入保存队列；保存确认前不得当作正式状态。
// - Duplicate：回报与已记账状态一模一样（重复推送），
//   next_* 原样返回现状态，不需要记账也不需要保存。
// - 其他错误：某项校验不通过。注意“报错 ≠ 这笔成交没发生”——
//   可能是回报乱序/更正或本地状态不一致，调用方必须暂停并核对，
//   不能丢掉回报继续交易。
[[nodiscard]] ReportUpdateResult check_prepare_order_report_update(
    const AccountState& account, const OrderEntry& entry, const BrokerOrderReport& broker_report,
    BoughtPositionAvailability bought_position_availability) noexcept;

static_assert(std::is_trivially_copyable_v<BrokerOrderReport>);
