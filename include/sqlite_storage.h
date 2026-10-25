#pragma once

#include "storage_message.h"

#include <optional>
#include <string>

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
  explicit SqliteStorage(const std::string &path, int busy_timeout_ms = 1000);
  ~SqliteStorage();

  SqliteStorage(const SqliteStorage &) = delete;
  SqliteStorage &operator=(const SqliteStorage &) = delete;
  SqliteStorage(SqliteStorage &&) = delete;
  SqliteStorage &operator=(SqliteStorage &&) = delete;

  // 0 仅表示事务提交成功；同序号同内容可重复确认，不重复插入。
  // 任一保存错误后停止写入。交易端仍应将失败/超时按未知结果处理。
  [[nodiscard]] StorageAck save(const StorageSnapshot &storage_snapshot) noexcept;
  // 仅恢复本地记录，不代表已经与券商核对、也不自动重新发单。
  [[nodiscard]] std::optional<StorageSnapshot> get_latest();
  [[nodiscard]] bool get_halted() const noexcept { return halted_; }

private:
  sqlite3 *db_{nullptr};
  sqlite3_stmt *insert_{nullptr};
  sqlite3_stmt *by_sequence_{nullptr};
  sqlite3_stmt *latest_{nullptr};
  bool halted_{false};

  void close() noexcept;
  void require(int result, const char *operation);
  [[nodiscard]] StorageAck fail(std::int64_t sequence, int error) noexcept;
};
