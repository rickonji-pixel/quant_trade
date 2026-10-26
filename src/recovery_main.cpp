#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

#include "ipc_protocol.h"
#include "process_lock.h"
#include "recovery.h"
#include "sqlite_storage.h"

// 离线恢复工具：默认只打印数据库当前状态。--apply才读取外部证据并追加恢复记录。
// 外部证据为Hello(账户)+Report(各未完成订单的已确认最终累计值)，由Python导出。
// 整个恢复期间持有数据库锁，不和交易主循环/存储线程同时写。
int main(int argc, char** argv) {
    if (argc != 2 && (argc != 4 || std::string_view(argv[2]) != "--apply")) {
        std::cerr << "Usage: cpp_recover DATABASE [--apply EVIDENCE_FILE]\n";
        return 2;
    }
    try {
        if (!std::filesystem::exists(argv[1])) throw std::runtime_error("database does not exist");
        ProcessLock lock(argv[1]);
        SqliteStorage storage(argv[1]);
        const auto state = storage.get_current_state();
        std::size_t active = 0;
        for (const auto& [id, entry] : state.orders) {
            if (!entry.order.done) ++active;
            std::cout << "order=" << id << " filled=" << entry.order.filled_quantity
                      << " done=" << entry.order.done << " reserved_cash=" << entry.reserved_cash
                      << '\n';
        }
        std::cout << "sequence=" << state.account_snapshot.sequence << " active=" << active
                  << " cash=" << state.account_snapshot.account.cash
                  << " position=" << state.account_snapshot.account.position << '\n';
        if (argc == 2) return 0;
        std::ifstream input(argv[3], std::ios::binary);
        if (!input) throw std::runtime_error("cannot open evidence");
        auto read = [&]() -> std::optional<ipc::Message> {
            ipc::Bytes bytes{};
            input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
            if (input.gcount() == 0 && input.eof()) return {};
            if (input.gcount() != static_cast<std::streamsize>(bytes.size()))
                throw std::runtime_error("partial evidence frame");
            const auto message = ipc::decode(bytes);
            if (!message) throw std::runtime_error("bad evidence frame");
            return message;
        };
        const auto hello = read();
        if (!hello || hello->type != ipc::Type::Hello)
            throw std::runtime_error("evidence requires initial account frame");
        const auto& a = hello->values;
        if (const auto identity = storage.get_execution_id(); identity && *identity != a[0])
            throw std::runtime_error("recovery evidence belongs to another execution identity");
        if (a[0] <= 0 || a[6] < 0 || a[6] > 64 || a[7] || a[8])
            throw std::runtime_error("invalid evidence header");
        const AccountState account{a[1], a[2], a[3], a[4], a[5]};
        std::vector<BrokerEvidence> evidence;
        while (const auto frame = read()) {
            const auto& v = frame->values;
            if (frame->type == ipc::Type::NeverSubmitted) {
                // 专门的离线证据类型；不与在线的“不确定错误”混用。
                if (v[0] <= 0 || std::any_of(v.begin() + 1, v.end(), [](auto n) { return n != 0; }))
                    throw std::runtime_error("invalid never-submitted evidence");
                evidence.push_back(
                    {v[0], BrokerEvidenceKind::NeverSubmitted, {v[0], 0, 0, 0, true}, true}
                );
                continue;
            }
            if (frame->type != ipc::Type::Report || (v[4] != 0 && v[4] != 1) || v[5] || v[6] ||
                v[7] || v[8])
                throw std::runtime_error("invalid evidence report");
            evidence.push_back(
                {v[0],
                 v[4] ? BrokerEvidenceKind::MatchedTerminal : BrokerEvidenceKind::MatchedActive,
                 {v[0], v[1], v[2], v[3], v[4] != 0},
                 v[4] != 0}
            );
            if (evidence.size() > 64) throw std::runtime_error("too many active recovery reports");
        }
        if (evidence.size() != static_cast<std::size_t>(a[6]))
            throw std::runtime_error("evidence count differs from header");
        const auto plan = prepare_reconciled_updates(state, evidence, account);
        for (const auto& snapshot : plan) {
            if (storage.save(snapshot).error_code)
                throw std::runtime_error("recovery save failed; reload current state before retry");
        }
        std::cout << "reconciled updates saved, count=" << plan.size() << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "恢复未放行：" << error.what() << '\n';
        return 1;
    }
}
