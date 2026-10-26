#include "recovery.h"
#include "engine.h"
#include "broker_test_support.h"

#include <unistd.h>

#include <filesystem>
#include <iostream>
#include <stdexcept>

#include "order_preparation.h"
#include "process_lock.h"
#include "sqlite_storage.h"

namespace {
int checks = 0;
void expect(bool ok, const char* message) {
    ++checks;
    if (!ok) throw std::runtime_error(message);
}
template <class F>
void rejects(F f, const char* message) {
    bool failed = false;
    try {
        f();
    } catch (...) {
        failed = true;
    }
    expect(failed, message);
}
}  // namespace
int main() {
    const auto path = std::filesystem::temp_directory_path() /
                      ("quant-current-recovery-" + std::to_string(getpid()) + ".db");
    try {
        ProcessLock lock(path.string());
        rejects([&] { ProcessLock second(path.string()); }, "process lock");
        SqliteStorage storage(path.string());
        storage.bind_execution_id(42);
        rejects([&] { storage.bind_execution_id(43); }, "identity cannot change");
        const AccountState initial{100000, 0, 100, 100, 0};
        const OrderLimits limits{100, 1000, 1, 1, 100};
        const auto p1 = prepare_order(initial, limits, 1, Side::Buy, 10, 100);
        const auto p2 = prepare_order(p1.account, limits, 2, Side::Sell, 10, 100);
        expect(
            storage.save({0, initial, {}, StoragePurpose::StateUpdate}).error_code == 0,
            "initial account"
        );
        expect(
            storage.save({1, p1.account, p1.order, StoragePurpose::PrepareSubmit, 1100, 0, 1})
                    .error_code == 0,
            "buy current state"
        );
        expect(
            storage.save({2, p2.account, p2.order, StoragePurpose::PrepareSubmit, 100, 10, 2})
                    .error_code == 0,
            "sell current state"
        );
        const auto state = storage.get_current_state();
        expect(
            state.orders.size() == 2 && state.orders.at(1).reserved_cash == 1100 &&
                state.orders.at(2).reserved_cash == 100 &&
                state.orders.at(2).reserved_position == 10,
            "load explicitly saved per-order reservations"
        );
        const BrokerEvidence buy{
            1, BrokerEvidenceKind::MatchedTerminal, {1, 10, 990, 10, true}, true
        };
        const BrokerEvidence sell{
            2, BrokerEvidenceKind::MatchedTerminal, {2, 4, 410, 10, true}, true
        };
        const std::array evidence{buy, sell};
        const AccountState expected{99400, 0, 106, 96, 0};
        rejects(
            [&] { (void)prepare_reconciled_updates(state, {}, expected); },
            "unknown order requires broker evidence"
        );
        auto wrong = expected;
        wrong.cash++;
        rejects(
            [&] { (void)prepare_reconciled_updates(state, evidence, wrong); },
            "reconciled account must match"
        );
        auto absent = buy;
        absent.kind = BrokerEvidenceKind::Absent;
        expect(
            decide_order_recovery(state.orders.at(1), absent) == RecoveryDecision::HaltForReview,
            "absent not never submitted"
        );
        absent.kind = BrokerEvidenceKind::MatchedActive;
        expect(
            decide_order_recovery(state.orders.at(1), absent) == RecoveryDecision::WaitForBroker,
            "active order remains unresolved"
        );
        absent = buy;
        absent.final_accounting_confirmed = false;
        expect(
            decide_order_recovery(state.orders.at(1), absent) == RecoveryDecision::HaltForReview,
            "unknown fee cannot close order"
        );
        const std::array never_sent{
            BrokerEvidence{1, BrokerEvidenceKind::NeverSubmitted, {1, 0, 0, 0, true}, true},
            BrokerEvidence{2, BrokerEvidenceKind::NeverSubmitted, {2, 0, 0, 0, true}, true}
        };
        auto released = prepare_reconciled_updates(state, never_sent, initial);
        expect(
            released.size() == 2 && released.back().account.reserved_cash == 0 &&
                released.back().account.available_position == 100,
            "never submitted releases per-order reserves without resubmitting"
        );
        const auto updates = prepare_reconciled_updates(state, evidence, expected);
        expect(
            updates.size() == 2 && updates.back().purpose == StoragePurpose::ReportAccounting,
            "only missing broker updates; no synthetic checkpoint"
        );
        for (const auto& row : updates)
            expect(storage.save(row).error_code == 0, "save reconciled current state");
        const auto restarted = storage.get_current_state();
        expect(
            restarted.account_snapshot.account.cash == 99400 &&
                restarted.account_snapshot.max_order_id == 2 && restarted.orders.at(1).order.done &&
                restarted.orders.at(1).reserved_cash == 0,
            "load current account and terminal order directly"
        );
        expect(
            prepare_reconciled_updates(restarted, {}, expected).empty(),
            "repeat reconciliation does not book twice or append checkpoint"
        );
        // 券商新账户同步（如隔日可卖增加）只更新账户，历史订单保持原样。
        auto synced = restarted.account_snapshot;
        ++synced.sequence;
        synced.account.available_position = 106;
        expect(storage.save(synced).error_code == 0, "save broker account refresh");
        const auto refreshed = storage.get_current_state(0);
        expect(
            refreshed.max_order_id == 2 && refreshed.orders.empty() &&
                refreshed.account_snapshot.account.available_position == 106,
            "current account and max ID do not depend on cached orders"
        );
        StorageRequestsQueue requests;
        StorageAcksQueue replies;
        RecordingBroker broker;
        Engine restarted_engine(requests,replies,broker,refreshed.account_snapshot);
        expect(restarted_engine.place(limits,2,Side::Buy,10,100).error==PlaceError::InvalidOrderId,
               "restart uses account max ID even with no recent orders loaded");
        std::cout << checks << " 当前状态/券商核对检查通过\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    std::filesystem::remove(path);
    std::filesystem::remove(path.string() + "-wal");
    std::filesystem::remove(path.string() + "-shm");
    std::filesystem::remove(path.string() + ".lock");
    return 0;
}
