#include "recovery.h"

#include <limits>
#include <stdexcept>

namespace {
bool same_account(const AccountState& a, const AccountState& b) noexcept {
    return a.cash == b.cash && a.reserved_cash == b.reserved_cash && a.position == b.position &&
           a.available_position == b.available_position &&
           a.reserved_position == b.reserved_position;
}
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
}  // namespace

std::vector<StorageSnapshot> prepare_reconciled_updates(
    const StoredTradingState& local,
    std::span<const BrokerEvidence> evidence,
    const AccountState& broker_account
) {
    require(
        broker_account.valid() && broker_account.reserved_cash == 0 &&
            broker_account.reserved_position == 0,
        "broker account still has reservations"
    );
    require(local.has_account, "no stored account");
    auto state = local;
    std::map<std::int64_t, BrokerEvidence> by_id;
    for (const auto& item : evidence) {
        require(by_id.emplace(item.order_id, item).second, "duplicate recovery evidence");
        require(state.orders.contains(item.order_id), "evidence references unknown local order");
    }
    std::vector<StorageSnapshot> result;
    auto append = [&](const AccountState& account, const Order& order, StoragePurpose purpose) {
        require(
            state.account_snapshot.sequence < std::numeric_limits<std::int64_t>::max(),
            "sequence exhausted"
        );
        const auto& entry = state.orders.at(order.id);
        state.account_snapshot = {
            state.account_snapshot.sequence + 1,
            account,
            order,
            purpose,
            entry.reserved_cash,
            entry.reserved_position,
            state.max_order_id
        };
        result.push_back(state.account_snapshot);
    };
    for (auto& [id, entry] : state.orders) {
        if (entry.order.done) continue;
        require(by_id.contains(id), "missing broker evidence; never resend automatically");
        const auto& item = by_id.at(id);
        require(
            decide_order_recovery(entry, item) == RecoveryDecision::ApplyTerminal,
            "recovery decision has not allowed final accounting"
        );
        const auto update = check_prepare_order_report_update(
            state.account_snapshot.account,
            entry,
            item.report,
            BoughtPositionAvailability::AfterSettlement
        );
        require(update.error == ReportUpdateError::None, "recovery accounting failed");
        entry = update.next_entry;
        append(update.next_account, entry.order, StoragePurpose::ReportAccounting);
    }
    // 当前版本以同一交易日的核对为单位；隔日可卖数量改变需明确的结算处理，不能静默覆盖。
    require(
        same_account(state.account_snapshot.account, broker_account),
        "broker/local account mismatch"
    );
    return result;
}
