#pragma once
#include <map>
#include <span>
#include <vector>

#include "order_report.h"
#include "storage_message.h"
#include "stored_trading_state.h"

// BrokerEvidence描述启动时查到的外部事实，不是根据本地记录推测的结果。
// Absent只代表这次没查到，绝不等价于“从没发送”。费用/成交金额不完整也不能终结订单。
enum class BrokerEvidenceKind { MatchedTerminal, MatchedActive, Absent, Ambiguous, NeverSubmitted };
struct BrokerEvidence {
    std::int64_t order_id{};
    BrokerEvidenceKind kind{BrokerEvidenceKind::Ambiguous};
    BrokerOrderReport report{};
    bool final_accounting_confirmed{};
};
enum class RecoveryDecision { ApplyTerminal, WaitForBroker, HaltForReview, NotImplemented };

// ★留给你亲写：一笔未完成订单与外部证据应怎样对应？
// 输入已经归一化；输出只做判断，不保存、不撤单、不重发。参考实现见reference/。
[[nodiscard]] RecoveryDecision
decide_order_recovery(const OrderEntry& local_order, const BrokerEvidence& evidence) noexcept;

// 先在副本上计算所有恢复记账，再与券商账户核对；完全一致才返回待保存记录。
// 只生成待补记的订单更新；不追加空闲检查点，不复算已经落库的历史成交。
// active/absent/ambiguous/金额冲突都会抛异常，调用方必须停止启动，不能自动重发。
[[nodiscard]] std::vector<StorageSnapshot> prepare_reconciled_updates(
    const StoredTradingState& local,
    std::span<const BrokerEvidence> evidence,
    const AccountState& broker_account
);
