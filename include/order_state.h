#pragma once

#include "broker_gateway.h"
#include <cstdint>
#include <optional>

enum class OrderPhase : std::uint8_t {
  AwaitingStorage,          // 已接受，等待自己的准备记录保存成功
  AwaitingBrokerSubmission, // 保存已确认，尚未被券商接口接管
  Submitted,                // 接口已接管，仍需等待券商回报；不表示成交
  AwaitingFinalStorage,     // 终态回报已入保存队列，确认前不归还槽位
};

// 只由交易线程访问。每笔订单的预留单独保留，不能在结束时释放整个账户的预留。
struct OrderEntry {
  Order order{};
  OrderPhase phase{OrderPhase::AwaitingStorage};
  // 本单占用的预留，与 AccountState 的预留是“份额 vs 总数”的关系：
  // account.reserved_cash 是全部活动订单预留之和（总数），
  // 而这里是【本单自己】的那一份（份额），下单时拿账户新旧快照做差存入：
  //   entry.reserved_cash = 本单预留后账户.reserved_cash - 预留前账户.reserved_cash
  // 恒等式：所有活动 entry 的 reserved_* 相加 == working_account_.reserved_*。
  // 本单买单：预留现金 = 未成交部分本金 + 费用预算；
  // 本单卖单：预留现金 = 剩余费用预算，reserved_position = 未成交数量。
  // 本单成交/撤销结束时只按这里的份额精确释放，绝不动其他订单的预留。
  std::int64_t reserved_cash{0};     // 本单份额：预留的现金
  std::int64_t reserved_position{0}; // 本单份额：预留的可卖持仓
  std::optional<BrokerSubmitResult> last_submit_result{};
};
