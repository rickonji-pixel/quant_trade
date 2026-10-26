#pragma once

#include <optional>
#include <string>
#include <vector>

#include "storage_message.h"
#include "stored_trading_state.h"

struct sqlite3;
struct sqlite3_stmt;

// 正数为 SQLite 错误码；负数为本组件的协议错误。成功只使用 0。
enum class StorageError : std::int32_t {
    InvalidSnapshot = -1,
    SequenceMismatch = -2,
    ConflictingSnapshot = -3,
    CorruptSnapshot = -4,
    Halted = -5,
};

// 同步磁盘组件，只能由存储线程使用；不在交易线程调用。
// 第一条必须显式保存 sequence=0 的空闲账户，绝不自动生成账户资金。
class SqliteStorage {
   public:
    explicit SqliteStorage(const std::string& path, int busy_timeout_ms = 1000);
    ~SqliteStorage();

    SqliteStorage(const SqliteStorage&) = delete;
    SqliteStorage& operator=(const SqliteStorage&) = delete;
    SqliteStorage(SqliteStorage&&) = delete;
    SqliteStorage& operator=(SqliteStorage&&) = delete;

    // 0 仅表示事务提交成功；同序号同内容可重复确认，不重复插入。
    // 任一保存错误后停止写入。交易端仍应将失败/超时按未知结果处理。
    [[nodiscard]] StorageAck save(const StorageSnapshot& storage_snapshot) noexcept;
    // 读取最后一条操作流水，供诊断/测试使用。正式启动读取get_current_state()。
    [[nodiscard]] std::optional<StorageSnapshot> get_latest();
    // 直接读account_current和orders：一条当前账户 + 未结束订单 + 最近recent_orders笔订单。
    // 同一读事务保证账户/订单来自一致视图；不读取records、不调用任何记账计算函数。
    [[nodiscard]] StoredTradingState get_current_state(std::size_t recent_orders = 128);
    // 只供诊断工具读取操作流水；正式启动/停止不使用此接口。
    [[nodiscard]] std::vector<StorageSnapshot> get_history(std::size_t max_records = 1'000'000);
    // 将数据库绑定到一次明确的执行账户配置。不同execution_id不能复用这份账本。
    // 启动阶段调用；这个编号应由上层固定绑定模拟账户及标的，而不是每次重启重新生成。
    void bind_execution_id(std::int64_t execution_id);
    // 读取本账本绑定的执行 ID；从未绑定返回空。重启核对时与券商上报的执行 ID 比对。
    [[nodiscard]] std::optional<std::int64_t> get_execution_id();
    // 任一保存错误后永久置位；此后拒绝写入，防止在不确定状态上继续记账。
    [[nodiscard]] bool get_halted() const noexcept { return halted_; }

   private:
    sqlite3* db_{nullptr};              // SQLite 连接；仅存储线程访问
    sqlite3_stmt* insert_{nullptr};     // 向 records 插入一条操作流水
    sqlite3_stmt* by_sequence_{nullptr};  // 按序号读一条流水（恢复/诊断用）
    sqlite3_stmt* latest_{nullptr};     // 读最后一条流水
    sqlite3_stmt* save_account_{nullptr};  // 更新 account_current 当前账户
    sqlite3_stmt* save_order_{nullptr};    // 写入/更新 orders 一行订单
    sqlite3_stmt* account_sequence_{nullptr};  // 读当前保存序号，校验顺序连续
    bool halted_{false};                // 粘性错误标志，见 get_halted()

    void close() noexcept;
    void require(int result, const char* operation);
    [[nodiscard]] StorageAck fail(std::int64_t sequence, int error) noexcept;
};
