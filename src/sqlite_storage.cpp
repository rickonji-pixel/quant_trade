#include "sqlite_storage.h"

#include <sqlite3.h>

#include <array>
#include <limits>
#include <stdexcept>

namespace {
constexpr int app_id = 0x51545244; // QTRD
constexpr int format_version = 1;
constexpr const char *columns =
    "sequence,cash,reserved_cash,position,available_position,reserved_position,"
    "order_id,quantity,limit_price,filled_quantity,filled_amount,fee,side,done,purpose";

using Fields = std::array<sqlite3_int64, 15>;

Fields fields(const StorageSnapshot &r) noexcept {
  const auto &a = r.account;
  const auto &o = r.order;
  return {r.sequence, a.cash, a.reserved_cash, a.position, a.available_position,
          a.reserved_position, o.id, o.quantity, o.limit_price, o.filled_quantity,
          o.filled_amount, o.fee, static_cast<int>(o.side), o.done ? 1 : 0,
          static_cast<int>(r.purpose)};
}

bool valid(const StorageSnapshot &r) noexcept {
  const auto &o = r.order;
  if (r.sequence < 0 || !r.account.valid() ||
      (r.purpose != StoragePurpose::StateUpdate &&
       r.purpose != StoragePurpose::PrepareSubmit &&
       r.purpose != StoragePurpose::ReportAccounting) ||
      (o.side != Side::Buy && o.side != Side::Sell)) {
    return false;
  }
  if (o.id == 0) {
    return r.purpose == StoragePurpose::StateUpdate && o.quantity == 0 &&
           o.limit_price == 0 && o.filled_quantity == 0 && o.filled_amount == 0 &&
           o.fee == 0 && !o.done && r.account.reserved_cash == 0 &&
           r.account.reserved_position == 0;
  }
  if (o.id < 0 || o.quantity <= 0 || o.limit_price <= 0 ||
      o.filled_quantity < 0 || o.filled_quantity > o.quantity ||
      o.filled_amount < 0 || o.fee < 0 ||
      (o.filled_quantity == 0 && o.filled_amount != 0) ||
      (o.filled_quantity > 0 && o.filled_amount == 0)) {
    return false;
  }
  return r.purpose != StoragePurpose::PrepareSubmit ||
         (!o.done && o.filled_quantity == 0 && o.filled_amount == 0 && o.fee == 0);
}

struct Reset {
  sqlite3_stmt *statement;
  ~Reset() {
    sqlite3_reset(statement);
    sqlite3_clear_bindings(statement);
  }
};

int read_snapshot(sqlite3_stmt *statement,
                std::optional<StorageSnapshot> &storage_snapshot) noexcept {
  const Reset reset{statement};
  storage_snapshot.reset();
  const int result = sqlite3_step(statement);
  if (result == SQLITE_DONE) return SQLITE_OK;
  if (result != SQLITE_ROW) return result;
  Fields v{};
  for (int i = 0; i < static_cast<int>(v.size()); ++i) {
    if (sqlite3_column_type(statement, i) != SQLITE_INTEGER) {
      return static_cast<int>(StorageError::CorruptSnapshot);
    }
    v[i] = sqlite3_column_int64(statement, i);
  }
  if ((v[12] != 0 && v[12] != 1) || (v[13] != 0 && v[13] != 1) ||
      (v[14] != 0 && v[14] != 1 && v[14] != 2)) {
    return static_cast<int>(StorageError::CorruptSnapshot);
  }
  StorageSnapshot decoded{
      .sequence = v[0],
      .account = {v[1], v[2], v[3], v[4], v[5]},
      .order = {.id = v[6], .quantity = v[7], .limit_price = v[8],
                .filled_quantity = v[9], .filled_amount = v[10], .fee = v[11],
                .side = static_cast<Side>(v[12]), .done = v[13] != 0},
      .purpose = static_cast<StoragePurpose>(v[14])};
  if (!valid(decoded)) return static_cast<int>(StorageError::CorruptSnapshot);
  storage_snapshot = decoded;
  return SQLITE_OK;
}

int exec(sqlite3 *db, const char *sql) noexcept {
  return sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
}

std::string scalar(sqlite3 *db, const char *sql) {
  sqlite3_stmt *statement = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK) {
    throw std::runtime_error(sqlite3_errmsg(db));
  }
  struct Finalize {
    sqlite3_stmt *statement;
    ~Finalize() { sqlite3_finalize(statement); }
  } finalize{statement};
  if (sqlite3_step(statement) != SQLITE_ROW) {
    throw std::runtime_error(sqlite3_errmsg(db));
  }
  const auto *value = sqlite3_column_text(statement, 0);
  if (!value) throw std::runtime_error("missing SQLite configuration value");
  return reinterpret_cast<const char *>(value);
}
} // namespace

SqliteStorage::SqliteStorage(const std::string &path, int busy_timeout_ms) {
  if (path.empty() || path == ":memory:" || path.starts_with("file:") ||
      path.find('\0') != std::string::npos || busy_timeout_ms < 0) {
    throw std::invalid_argument("storage requires a local file and a valid timeout");
  }
  try {
    require(sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE |
                           SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX, nullptr), "open");
    require(sqlite3_extended_result_codes(db_, 1), "extended result codes");
    require(sqlite3_busy_timeout(db_, busy_timeout_ms), "busy timeout");

    const auto version = scalar(db_, "PRAGMA user_version");
    const auto application = scalar(db_, "PRAGMA application_id");
    const bool fresh = version == "0" && application == "0" &&
        scalar(db_, "SELECT count(*) FROM sqlite_schema WHERE name NOT LIKE 'sqlite_%'") == "0";
    if (!fresh && (version != std::to_string(format_version) ||
                   application != std::to_string(app_id))) {
      throw std::runtime_error("unsupported database format or application");
    }
    if (scalar(db_, "PRAGMA journal_mode=WAL") != "wal") {
      throw std::runtime_error("WAL mode unavailable");
    }
    require(exec(db_, "PRAGMA synchronous=FULL"), "synchronous");
    if (scalar(db_, "PRAGMA synchronous") != "2") {
      throw std::runtime_error("FULL synchronization unavailable");
    }
#ifdef __APPLE__
    require(exec(db_, "PRAGMA fullfsync=ON"), "fullfsync");
    require(exec(db_, "PRAGMA checkpoint_fullfsync=ON"), "checkpoint fullfsync");
#endif
    if (fresh) {
      require(exec(db_, "BEGIN IMMEDIATE"), "begin schema");
      require(exec(db_,
          "CREATE TABLE records("
          "sequence INTEGER PRIMARY KEY CHECK(sequence>=0),"
          "cash INTEGER NOT NULL,reserved_cash INTEGER NOT NULL,"
          "position INTEGER NOT NULL,available_position INTEGER NOT NULL,"
          "reserved_position INTEGER NOT NULL,order_id INTEGER NOT NULL,"
          "quantity INTEGER NOT NULL,limit_price INTEGER NOT NULL,"
          "filled_quantity INTEGER NOT NULL,filled_amount INTEGER NOT NULL,"
          "fee INTEGER NOT NULL,side INTEGER NOT NULL,done INTEGER NOT NULL,"
          "purpose INTEGER NOT NULL) STRICT"), "create schema");
      require(exec(db_, ("PRAGMA application_id=" + std::to_string(app_id)).c_str()), "application id");
      require(exec(db_, "PRAGMA user_version=1"), "schema version");
      require(exec(db_, "COMMIT"), "commit schema");
    }
    if (scalar(db_, "PRAGMA quick_check") != "ok") {
      throw std::runtime_error("database integrity check failed");
    }
    const std::string insert = std::string("INSERT INTO records(") + columns +
        ") VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
    const std::string by_sequence = std::string("SELECT ") + columns +
        " FROM records WHERE sequence=?";
    const std::string latest = std::string("SELECT ") + columns +
        " FROM records ORDER BY sequence DESC LIMIT 1";
    require(sqlite3_prepare_v2(db_, insert.c_str(), -1, &insert_, nullptr), "prepare insert");
    require(sqlite3_prepare_v2(db_, by_sequence.c_str(), -1, &by_sequence_, nullptr), "prepare lookup");
    require(sqlite3_prepare_v2(db_, latest.c_str(), -1, &latest_, nullptr), "prepare recovery");
  } catch (...) {
    close();
    throw;
  }
}

SqliteStorage::~SqliteStorage() { close(); }

void SqliteStorage::close() noexcept {
  sqlite3_finalize(insert_);
  sqlite3_finalize(by_sequence_);
  sqlite3_finalize(latest_);
  insert_ = by_sequence_ = latest_ = nullptr;
  if (db_) sqlite3_close_v2(db_);
  db_ = nullptr;
}

void SqliteStorage::require(int result, const char *operation) {
  if (result != SQLITE_OK) {
    throw std::runtime_error(std::string(operation) + ": " +
                            (db_ ? sqlite3_errmsg(db_) : "SQLite allocation failure"));
  }
}

StorageAck SqliteStorage::fail(std::int64_t sequence, int error) noexcept {
  if (db_ && !sqlite3_get_autocommit(db_)) exec(db_, "ROLLBACK");
  halted_ = true;
  return {sequence, error};
}

StorageAck SqliteStorage::save(const StorageSnapshot &storage_snapshot) noexcept {
  if (halted_) return {storage_snapshot.sequence, static_cast<int>(StorageError::Halted)};
  if (!valid(storage_snapshot)) return fail(storage_snapshot.sequence, static_cast<int>(StorageError::InvalidSnapshot));
  int result = exec(db_, "BEGIN IMMEDIATE");
  if (result != SQLITE_OK) return fail(storage_snapshot.sequence, result);

  std::optional<StorageSnapshot> existing;
  result = sqlite3_bind_int64(by_sequence_, 1, storage_snapshot.sequence);
  if (result != SQLITE_OK) return fail(storage_snapshot.sequence, result);
  result = read_snapshot(by_sequence_, existing);
  if (result != SQLITE_OK) return fail(storage_snapshot.sequence, result);
  if (existing) {
    if (fields(*existing) != fields(storage_snapshot)) {
      return fail(storage_snapshot.sequence, static_cast<int>(StorageError::ConflictingSnapshot));
    }
  } else {
    std::optional<StorageSnapshot> previous;
    result = read_snapshot(latest_, previous);
    if (result != SQLITE_OK) return fail(storage_snapshot.sequence, result);
    if (previous ? (previous->sequence == std::numeric_limits<std::int64_t>::max() ||
                    storage_snapshot.sequence != previous->sequence + 1)
                 : (storage_snapshot.sequence != 0 || storage_snapshot.purpose != StoragePurpose::StateUpdate ||
                    storage_snapshot.order.id != 0)) {
      return fail(storage_snapshot.sequence, static_cast<int>(StorageError::SequenceMismatch));
    }
    {
      const Reset reset{insert_};
      const auto values = fields(storage_snapshot);
      for (int i = 0; i < static_cast<int>(values.size()); ++i) {
        result = sqlite3_bind_int64(insert_, i + 1, values[i]);
        if (result != SQLITE_OK) return fail(storage_snapshot.sequence, result);
      }
      result = sqlite3_step(insert_);
      if (result != SQLITE_DONE) return fail(storage_snapshot.sequence, result);
    }
  }
  result = exec(db_, "COMMIT");
  if (result != SQLITE_OK) return fail(storage_snapshot.sequence, result);
  return {storage_snapshot.sequence, 0};
}

std::optional<StorageSnapshot> SqliteStorage::get_latest() {
  std::optional<StorageSnapshot> result;
  const int code = read_snapshot(latest_, result);
  if (code != SQLITE_OK) {
    halted_ = true;
    throw std::runtime_error("invalid or unreadable storage record: " + std::to_string(code));
  }
  return result;
}
