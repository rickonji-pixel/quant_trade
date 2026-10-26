#include "sqlite_storage.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

namespace {
constexpr int app_id = 0x51545244;  // QTRD
constexpr int format_version = 2;
constexpr const char* columns =
    "sequence,cash,reserved_cash,position,available_position,reserved_position,"
    "order_id,quantity,limit_price,filled_quantity,filled_amount,fee,side,done,purpose,order_"
    "reserved_cash,order_reserved_position,max_order_id";

using Fields = std::array<sqlite3_int64, 18>;

Fields fields(const StorageSnapshot& r) noexcept {
    const auto& a = r.account;
    const auto& o = r.order;
    return {
        r.sequence,
        a.cash,
        a.reserved_cash,
        a.position,
        a.available_position,
        a.reserved_position,
        o.id,
        o.quantity,
        o.limit_price,
        o.filled_quantity,
        o.filled_amount,
        o.fee,
        static_cast<int>(o.side),
        o.done ? 1 : 0,
        static_cast<int>(r.purpose),
        r.order_reserved_cash,
        r.order_reserved_position,
        r.max_order_id
    };
}

bool valid(const StorageSnapshot& r) noexcept {
    const auto& o = r.order;
    if (r.sequence < 0 || r.max_order_id < 0 || !r.account.valid() || r.order_reserved_cash < 0 ||
        r.order_reserved_position < 0 || r.order_reserved_cash > r.account.reserved_cash ||
        r.order_reserved_position > r.account.reserved_position ||
        (o.done && (r.order_reserved_cash || r.order_reserved_position)) ||
        (r.purpose != StoragePurpose::StateUpdate && r.purpose != StoragePurpose::PrepareSubmit &&
         r.purpose != StoragePurpose::ReportAccounting) ||
        (o.side != Side::Buy && o.side != Side::Sell)) {
        return false;
    }
    if (o.id == 0) {
        return r.purpose == StoragePurpose::StateUpdate && o.quantity == 0 && o.limit_price == 0 &&
               o.filled_quantity == 0 && o.filled_amount == 0 && o.fee == 0 && !o.done &&
               r.account.reserved_cash == 0 && r.account.reserved_position == 0;
    }
    if (o.id < 0 || o.quantity <= 0 || o.limit_price <= 0 || o.filled_quantity < 0 ||
        o.filled_quantity > o.quantity || o.filled_amount < 0 || o.fee < 0 ||
        (o.filled_quantity == 0 && o.filled_amount != 0) ||
        (o.filled_quantity > 0 && o.filled_amount == 0)) {
        return false;
    }
    if (!o.done && r.purpose != StoragePurpose::StateUpdate) {
        if (o.quantity > std::numeric_limits<std::int64_t>::max() / o.limit_price) return false;
        const auto remaining = o.quantity - o.filled_quantity;
        if (o.side == Side::Buy ? (r.order_reserved_position != 0 ||
                                   r.order_reserved_cash < remaining * o.limit_price)
                                : (r.order_reserved_position != remaining))
            return false;
    }
    return r.purpose != StoragePurpose::PrepareSubmit ||
           (!o.done && o.filled_quantity == 0 && o.filled_amount == 0 && o.fee == 0);
}

struct Reset {
    sqlite3_stmt* statement;
    ~Reset() {
        sqlite3_reset(statement);
        sqlite3_clear_bindings(statement);
    }
};

int read_snapshot(
    sqlite3_stmt* statement,
    std::optional<StorageSnapshot>& storage_snapshot
) noexcept {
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
        .order =
            {.id = v[6],
             .quantity = v[7],
             .limit_price = v[8],
             .filled_quantity = v[9],
             .filled_amount = v[10],
             .fee = v[11],
             .side = static_cast<Side>(v[12]),
             .done = v[13] != 0},
        .purpose = static_cast<StoragePurpose>(v[14]),
        .order_reserved_cash = v[15],
        .order_reserved_position = v[16],
        .max_order_id = v[17]
    };
    if (!valid(decoded)) return static_cast<int>(StorageError::CorruptSnapshot);
    storage_snapshot = decoded;
    return SQLITE_OK;
}

int exec(sqlite3* db, const char* sql) noexcept {
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
}

std::string scalar(sqlite3* db, const char* sql) {
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    struct Finalize {
        sqlite3_stmt* statement;
        ~Finalize() { sqlite3_finalize(statement); }
    } finalize{statement};
    if (sqlite3_step(statement) != SQLITE_ROW) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const auto* value = sqlite3_column_text(statement, 0);
    if (!value) throw std::runtime_error("missing SQLite configuration value");
    return reinterpret_cast<const char*>(value);
}
}  // namespace

// 打开/创建账本文件并初始化全部预编译语句。只接受本地文件（拒绝 :memory:/URI）。
// 新库保持空表，不自动生成账户资金；建表细节见下，出错即抛出并回滚一切。
SqliteStorage::SqliteStorage(const std::string& path, int busy_timeout_ms) {
    if (path.empty() || path == ":memory:" || path.starts_with("file:") ||
        path.find('\0') != std::string::npos || busy_timeout_ms < 0) {
        throw std::invalid_argument("storage requires a local file and a valid timeout");
    }
    try {
        require(
            sqlite3_open_v2(
                path.c_str(),
                &db_,
                SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX,
                nullptr
            ),
            "open"
        );
        require(sqlite3_extended_result_codes(db_, 1), "extended result codes");
        require(sqlite3_busy_timeout(db_, busy_timeout_ms), "busy timeout");

        const auto version = scalar(db_, "PRAGMA user_version");
        const auto application = scalar(db_, "PRAGMA application_id");
        const bool fresh =
            version == "0" && application == "0" &&
            scalar(db_, "SELECT count(*) FROM sqlite_schema WHERE name NOT LIKE 'sqlite_%'") == "0";
        if (!fresh &&
            (version != std::to_string(format_version) || application != std::to_string(app_id))) {
            if (version == "1" && application == std::to_string(app_id))
                throw std::runtime_error(
                    "legacy storage format: run tools/migrate_storage_v1.py on the stopped "
                    "database first"
                );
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
            require(
                exec(
                    db_,
                    "CREATE TABLE records("
                    "sequence INTEGER PRIMARY KEY CHECK(sequence>=0),"
                    "cash INTEGER NOT NULL,reserved_cash INTEGER NOT NULL,"
                    "position INTEGER NOT NULL,available_position INTEGER NOT NULL,"
                    "reserved_position INTEGER NOT NULL,order_id INTEGER NOT NULL,"
                    "quantity INTEGER NOT NULL,limit_price INTEGER NOT NULL,"
                    "filled_quantity INTEGER NOT NULL,filled_amount INTEGER NOT NULL,"
                    "fee INTEGER NOT NULL,side INTEGER NOT NULL,done INTEGER NOT NULL,"
                    "purpose INTEGER NOT NULL,order_reserved_cash INTEGER NOT NULL,"
                    "order_reserved_position INTEGER NOT NULL,max_order_id INTEGER NOT NULL) STRICT"
                ),
                "create audit table"
            );
            require(
                exec(
                    db_,
                    "CREATE TABLE account_current("
                    "singleton INTEGER PRIMARY KEY CHECK(singleton=1),sequence INTEGER NOT NULL,"
                    "cash INTEGER NOT NULL,reserved_cash INTEGER NOT NULL,position INTEGER NOT "
                    "NULL,"
                    "available_position INTEGER NOT NULL,reserved_position INTEGER NOT NULL,"
                    "max_order_id INTEGER NOT NULL) STRICT"
                ),
                "create account table"
            );
            require(
                exec(
                    db_,
                    "CREATE TABLE orders("
                    "order_id INTEGER PRIMARY KEY,quantity INTEGER NOT NULL,limit_price INTEGER "
                    "NOT NULL,"
                    "filled_quantity INTEGER NOT NULL,filled_amount INTEGER NOT NULL,fee INTEGER "
                    "NOT NULL,"
                    "side INTEGER NOT NULL,done INTEGER NOT NULL,reserved_cash INTEGER NOT NULL,"
                    "reserved_position INTEGER NOT NULL,last_sequence INTEGER NOT NULL,purpose "
                    "INTEGER NOT NULL) STRICT;"
                    "CREATE INDEX orders_active ON orders(order_id) WHERE done=0"
                ),
                "create orders table"
            );
            require(
                exec(db_, ("PRAGMA application_id=" + std::to_string(app_id)).c_str()),
                "application id"
            );
            require(exec(db_, "PRAGMA user_version=2"), "schema version");
            require(exec(db_, "COMMIT"), "commit schema");
        }
        const std::string insert = std::string("INSERT INTO records(") + columns +
                                   ") VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
        const std::string by_sequence =
            std::string("SELECT ") + columns + " FROM records WHERE sequence=?";
        const std::string latest =
            std::string("SELECT ") + columns + " FROM records ORDER BY sequence DESC LIMIT 1";
        require(sqlite3_prepare_v2(db_, insert.c_str(), -1, &insert_, nullptr), "prepare insert");
        require(
            sqlite3_prepare_v2(db_, by_sequence.c_str(), -1, &by_sequence_, nullptr),
            "prepare lookup"
        );
        require(sqlite3_prepare_v2(db_, latest.c_str(), -1, &latest_, nullptr), "prepare recovery");
        // 当前账户和本单状态与操作流水共用一次COMMIT；事务失败时三张表一起回滚。
        require(
            sqlite3_prepare_v2(
                db_,
                "INSERT INTO account_current VALUES(1,?,?,?,?,?,?,?) ON CONFLICT(singleton) DO "
                "UPDATE SET "
                "sequence=excluded.sequence,cash=excluded.cash,reserved_cash=excluded.reserved_"
                "cash,"
                "position=excluded.position,available_position=excluded.available_position,"
                "reserved_position=excluded.reserved_position,max_order_id=MAX(account_current.max_"
                "order_id,excluded.max_order_id)",
                -1,
                &save_account_,
                nullptr
            ),
            "prepare account save"
        );
        require(
            sqlite3_prepare_v2(
                db_,
                "INSERT INTO orders VALUES(?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(order_id) DO "
                "UPDATE SET "
                "filled_quantity=excluded.filled_quantity,filled_amount=excluded.filled_amount,fee="
                "excluded.fee,"
                "done=excluded.done,reserved_cash=excluded.reserved_cash,reserved_position="
                "excluded.reserved_position,"
                "last_sequence=excluded.last_sequence,purpose=excluded.purpose "
                "WHERE orders.quantity=excluded.quantity AND "
                "orders.limit_price=excluded.limit_price "
                "AND orders.side=excluded.side AND orders.last_sequence<excluded.last_sequence AND "
                "orders.done=0",
                -1,
                &save_order_,
                nullptr
            ),
            "prepare order save"
        );
        require(
            sqlite3_prepare_v2(
                db_,
                "SELECT sequence FROM account_current WHERE singleton=1",
                -1,
                &account_sequence_,
                nullptr
            ),
            "prepare sequence lookup"
        );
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
    sqlite3_finalize(save_account_);
    sqlite3_finalize(save_order_);
    sqlite3_finalize(account_sequence_);
    insert_ = by_sequence_ = latest_ = save_account_ = save_order_ = account_sequence_ = nullptr;
    if (db_) sqlite3_close_v2(db_);
    db_ = nullptr;
}

void SqliteStorage::require(int result, const char* operation) {
    if (result != SQLITE_OK) {
        throw std::runtime_error(
            std::string(operation) + ": " +
            (db_ ? sqlite3_errmsg(db_) : "SQLite allocation failure")
        );
    }
}

StorageAck SqliteStorage::fail(std::int64_t sequence, int error) noexcept {
    if (db_ && !sqlite3_get_autocommit(db_)) exec(db_, "ROLLBACK");
    halted_ = true;
    return {sequence, error};
}

StorageAck SqliteStorage::save(const StorageSnapshot& storage_snapshot) noexcept {
    if (halted_) return {storage_snapshot.sequence, static_cast<int>(StorageError::Halted)};
    if (!valid(storage_snapshot))
        return fail(storage_snapshot.sequence, static_cast<int>(StorageError::InvalidSnapshot));
    int result = exec(db_, "BEGIN IMMEDIATE");
    if (result != SQLITE_OK) return fail(storage_snapshot.sequence, result);

    std::optional<StorageSnapshot> existing;
    result = sqlite3_bind_int64(by_sequence_, 1, storage_snapshot.sequence);
    if (result != SQLITE_OK) return fail(storage_snapshot.sequence, result);
    result = read_snapshot(by_sequence_, existing);
    if (result != SQLITE_OK) return fail(storage_snapshot.sequence, result);
    if (existing) {
        if (fields(*existing) != fields(storage_snapshot)) {
            return fail(
                storage_snapshot.sequence, static_cast<int>(StorageError::ConflictingSnapshot)
            );
        }
    } else {
        // 序号直接从当前账户读取，不再依赖“最后一条历史流水”推测当前状态。
        std::optional<std::int64_t> previous_sequence;
        {
            const Reset reset{account_sequence_};
            result = sqlite3_step(account_sequence_);
            if (result == SQLITE_ROW)
                previous_sequence = sqlite3_column_int64(account_sequence_, 0);
            else if (result != SQLITE_DONE)
                return fail(storage_snapshot.sequence, result);
        }
        if (previous_sequence ? (*previous_sequence == std::numeric_limits<std::int64_t>::max() ||
                                 storage_snapshot.sequence != *previous_sequence + 1)
                              : (storage_snapshot.sequence != 0 ||
                                 storage_snapshot.purpose != StoragePurpose::StateUpdate ||
                                 storage_snapshot.order.id != 0)) {
            return fail(
                storage_snapshot.sequence, static_cast<int>(StorageError::SequenceMismatch)
            );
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
        {
            const auto& r = storage_snapshot;
            const auto& a = r.account;
            const auto maximum_id = std::max(r.max_order_id, r.order.id);
            const std::array<sqlite3_int64, 7> values{
                r.sequence,
                a.cash,
                a.reserved_cash,
                a.position,
                a.available_position,
                a.reserved_position,
                maximum_id
            };
            const Reset reset{save_account_};
            for (int i = 0; i < static_cast<int>(values.size()); ++i) {
                result = sqlite3_bind_int64(save_account_, i + 1, values[i]);
                if (result != SQLITE_OK) return fail(r.sequence, result);
            }
            result = sqlite3_step(save_account_);
            if (result != SQLITE_DONE) return fail(r.sequence, result);
        }
        // StateUpdate只是账户初始化/券商账户同步，不借用某笔历史订单来承载账户状态。
        if (storage_snapshot.purpose != StoragePurpose::StateUpdate) {
            const auto& r = storage_snapshot;
            const auto& o = r.order;
            const std::array<sqlite3_int64, 12> values{
                o.id,
                o.quantity,
                o.limit_price,
                o.filled_quantity,
                o.filled_amount,
                o.fee,
                static_cast<int>(o.side),
                o.done ? 1 : 0,
                r.order_reserved_cash,
                r.order_reserved_position,
                r.sequence,
                static_cast<int>(r.purpose)
            };
            const Reset reset{save_order_};
            for (int i = 0; i < static_cast<int>(values.size()); ++i) {
                result = sqlite3_bind_int64(save_order_, i + 1, values[i]);
                if (result != SQLITE_OK) return fail(r.sequence, result);
            }
            result = sqlite3_step(save_order_);
            if (result != SQLITE_DONE) return fail(r.sequence, result);
            if (sqlite3_changes(db_) != 1)
                return fail(r.sequence, static_cast<int>(StorageError::ConflictingSnapshot));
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

std::vector<StorageSnapshot> SqliteStorage::get_history(std::size_t max_records) {
    require(exec(db_, "BEGIN"), "begin recovery read");
    try {
        const auto latest = get_latest();
        std::vector<StorageSnapshot> history;
        if (latest) {
            if (max_records == 0 || static_cast<std::uint64_t>(latest->sequence) >= max_records) {
                throw std::runtime_error("recovery log exceeds configured record limit");
            }
            history.reserve(static_cast<std::size_t>(latest->sequence) + 1);
            for (std::int64_t sequence = 0; sequence <= latest->sequence; ++sequence) {
                require(sqlite3_bind_int64(by_sequence_, 1, sequence), "bind recovery sequence");
                std::optional<StorageSnapshot> snapshot;
                require(read_snapshot(by_sequence_, snapshot), "read recovery snapshot");
                if (!snapshot) throw std::runtime_error("recovery log has a sequence gap");
                history.push_back(*snapshot);
            }
        }
        require(exec(db_, "COMMIT"), "finish recovery read");
        return history;
    } catch (...) {
        exec(db_, "ROLLBACK");
        throw;
    }
}

// 读取执行身份表；表不存在（首次启动还没绑定）返回空。
// main 重启核对时用它与券商 Hello 上报的执行 ID 比对，防止账本被另一套配置复用。
std::optional<std::int64_t> SqliteStorage::get_execution_id() {
    if (scalar(db_, "SELECT count(*) FROM sqlite_schema WHERE name='execution_context'") == "0")
        return {};
    const auto value = scalar(db_, "SELECT execution_id FROM execution_context WHERE singleton=1");
    return std::stoll(value);
}

// 幂等绑定执行身份：已绑定同 ID 什么都不发生，绑定过不同 ID 则抛出拒绝。
// 建表+插入+复核在一个 IMMEDIATE 事务里，中途失败整体回滚。
void SqliteStorage::bind_execution_id(std::int64_t execution_id) {
    if (execution_id <= 0) throw std::invalid_argument("execution ID must be positive");
    require(exec(db_, "BEGIN IMMEDIATE"), "begin execution identity");
    try {
        require(
            exec(
                db_,
                "CREATE TABLE IF NOT EXISTS execution_context("
                "singleton INTEGER PRIMARY KEY CHECK(singleton=1),"
                "execution_id INTEGER NOT NULL CHECK(execution_id>0)) STRICT"
            ),
            "create identity table"
        );
        require(
            exec(
                db_,
                ("INSERT OR IGNORE INTO execution_context VALUES(1," +
                 std::to_string(execution_id) + ")")
                    .c_str()
            ),
            "bind execution identity"
        );
        if (get_execution_id() != execution_id)
            throw std::runtime_error("database execution identity differs");
        require(exec(db_, "COMMIT"), "commit execution identity");
    } catch (...) {
        exec(db_, "ROLLBACK");
        throw;
    }
}

// 读取已经保存好的当前值，不重跑prepare_order或成交记账。
StoredTradingState SqliteStorage::get_current_state(std::size_t recent_orders) {
    if (recent_orders > 1024) throw std::invalid_argument("recent order limit exceeds 1024");
    StoredTradingState state;
    require(exec(db_, "BEGIN"), "begin current state read");
    sqlite3_stmt* query = nullptr;
    try {
        require(
            sqlite3_prepare_v2(
                db_,
                "SELECT "
                "sequence,cash,reserved_cash,position,available_position,reserved_position,max_"
                "order_id FROM account_current WHERE singleton=1",
                -1,
                &query,
                nullptr
            ),
            "read account"
        );
        int rc = sqlite3_step(query);
        if (rc == SQLITE_ROW) {
            for (int i = 0; i < 7; ++i)
                if (sqlite3_column_type(query, i) != SQLITE_INTEGER)
                    throw std::runtime_error("invalid current account field");
            auto& row = state.account_snapshot;
            row.sequence = sqlite3_column_int64(query, 0);
            row.account = {
                sqlite3_column_int64(query, 1),
                sqlite3_column_int64(query, 2),
                sqlite3_column_int64(query, 3),
                sqlite3_column_int64(query, 4),
                sqlite3_column_int64(query, 5)
            };
            state.max_order_id = row.max_order_id = sqlite3_column_int64(query, 6);
            if (row.sequence < 0 || row.max_order_id < 0 || !row.account.valid())
                throw std::runtime_error("invalid current account");
            state.has_account = true;
        } else if (rc != SQLITE_DONE)
            require(rc, "read account row");
        sqlite3_finalize(query);
        query = nullptr;
        // 部分索引读取未结束订单；主键倒序只读近期订单，不扫描全部历史。
        require(
            sqlite3_prepare_v2(
                db_,
                "SELECT * FROM orders WHERE done=0 UNION SELECT * FROM (SELECT * FROM orders ORDER "
                "BY order_id DESC LIMIT ?)",
                -1,
                &query,
                nullptr
            ),
            "read current orders"
        );
        require(
            sqlite3_bind_int64(query, 1, static_cast<sqlite3_int64>(recent_orders)),
            "bind order limit"
        );
        while ((rc = sqlite3_step(query)) == SQLITE_ROW) {
            std::array<std::int64_t, 12> v{};
            for (int i = 0; i < 12; ++i) {
                if (sqlite3_column_type(query, i) != SQLITE_INTEGER)
                    throw std::runtime_error("invalid current order field");
                v[i] = sqlite3_column_int64(query, i);
            }
            if (!state.has_account || v[0] <= 0 || v[0] > state.max_order_id || v[1] <= 0 ||
                v[2] <= 0 || v[3] < 0 || v[3] > v[1] || v[4] < 0 || v[5] < 0 ||
                (v[6] != 0 && v[6] != 1) || (v[7] != 0 && v[7] != 1) || v[8] < 0 || v[9] < 0 ||
                v[10] < 0 || v[10] > state.account_snapshot.sequence ||
                (v[11] != 1 && v[11] != 2) || (v[7] && (v[8] || v[9])))
                throw std::runtime_error("invalid current order");
            OrderEntry entry;
            entry.order = {v[0], v[1], v[2], v[3], v[4], v[5], static_cast<Side>(v[6]), v[7] != 0};
            entry.reserved_cash = v[8];
            entry.reserved_position = v[9];
            // 这只是本地已保存阶段；不能把准备已落库解释为券商已经接单。
            entry.phase = v[11] == 1 ? OrderPhase::AwaitingBrokerSubmission : OrderPhase::Submitted;
            state.orders.emplace(v[0], entry);
            if (state.orders.size() > recent_orders + 1024)
                throw std::runtime_error("too many unfinished orders");
        }
        if (rc != SQLITE_DONE) require(rc, "read order rows");
        sqlite3_finalize(query);
        query = nullptr;
        require(exec(db_, "COMMIT"), "finish current state read");
        return state;
    } catch (...) {
        sqlite3_finalize(query);
        exec(db_, "ROLLBACK");
        halted_ = true;
        throw;
    }
}
