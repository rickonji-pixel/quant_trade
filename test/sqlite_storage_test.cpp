#include "order_preparation.h"
#include "sqlite_storage.h"
#include "test_support.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <sqlite3.h>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
class TemporaryDirectory {
public:
  TemporaryDirectory() {
    auto pattern =
        (std::filesystem::temp_directory_path() / "quant-storage-XXXXXX")
            .string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    const auto *created = mkdtemp(buffer.data());
    if (!created)
      throw std::runtime_error("mkdtemp failed");
    path = created;
  }
  ~TemporaryDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  std::filesystem::path path;
};

StorageSnapshot initial() {
  StorageSnapshot r{};
  r.account = {10'000 * money_scale, 0, 1'000, 800, 0};
  return r;
}

StorageSnapshot prepared() {
  const OrderLimits limits{1'000, 2'000, 100, 100, 10 * money_scale};
  const auto result = prepare_order(initial().account, limits, 1, Side::Buy,
                                    100, 20 * money_scale);
  if (result.error != PrepareError::None)
    throw std::runtime_error("invalid test fixture");
  return {1, result.account, result.order, StoragePurpose::PrepareSubmit, result.account.reserved_cash, 0, 1};
}

struct RawConnection {
  sqlite3 *db{nullptr};
  explicit RawConnection(const std::string &path) {
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK) {
      sqlite3_close(db);
      throw std::runtime_error("test database open failed");
    }
  }
  ~RawConnection() { sqlite3_close(db); }
  void exec(const char *sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) {
      throw std::runtime_error(sqlite3_errmsg(db));
    }
  }
  int count() {
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT count(*) FROM records", -1, &statement,
                           nullptr) != SQLITE_OK) {
      throw std::runtime_error("count prepare failed");
    }
    const int result = sqlite3_step(statement);
    const int count =
        result == SQLITE_ROW ? sqlite3_column_int(statement, 0) : -1;
    sqlite3_finalize(statement);
    return count;
  }
};

template <class Function>
void rejects(TestChecks &checks, Function function, const char *name) {
  bool rejected = false;
  try {
    function();
  } catch (const std::exception &) {
    rejected = true;
  }
  checks.check(rejected, name);
}
} // namespace

int main(int argc, char **argv) {
  // exec 后独立启动，提交完成后直接退出，不调用存储对象析构。
  if (argc == 3 && std::string(argv[1]) == "--exit-after-commit") {
    try {
      SqliteStorage storage(argv[2]);
      if (storage.save(initial()).error_code != 0 ||
          storage.save(prepared()).error_code != 0) {
        std::_Exit(2);
      }
      std::_Exit(0);
    } catch (...) {
      std::_Exit(3);
    }
  }

  TestChecks checks;
  try {
    TemporaryDirectory temporary;
    const auto file = [&](const char *name) {
      return (temporary.path / name).string();
    };
    {
      SqliteStorage storage(file("normal.db"));
      checks.check(!storage.get_latest(), "新数据库没有凭空生成账户");
      checks.check(storage.save(initial()).error_code == 0, "显式保存初始账户");
      checks.check(storage.save(prepared()).error_code == 0,
                   "保存账户与订单的同一事务快照");
      checks.check(storage.save(prepared()).error_code == 0,
                   "同序号同内容重复保存成功");
      checks.check(storage.save(initial()).error_code == 0,
                   "旧序号同内容可重复确认");
      RawConnection raw(file("normal.db"));
      checks.check(raw.count() == 2, "重复保存没有重复插入或覆盖新状态");
      const auto current=storage.get_current_state();
      checks.check(current.has_account && current.account_snapshot.sequence==1 && current.max_order_id==1 &&
                   current.account_snapshot.account.reserved_cash==2010*money_scale &&
                   current.orders.size()==1 && current.orders.at(1).reserved_cash==2010*money_scale,
                   "直接读取当前账户与本单预留，不需要历史复算");
    }
    {
      SqliteStorage storage(file("normal.db"));
      const auto recovered = storage.get_latest();
      checks.check(recovered && recovered->sequence == 1 &&
                       recovered->purpose == StoragePurpose::PrepareSubmit &&
                       recovered->order.id == 1 &&
                       recovered->account.reserved_cash ==
                           2'010 * money_scale &&
                       !recovered->order.done,
                   "重新打开恢复准备状态，不误当空闲、不自动发单");
      auto conflict = prepared();
      ++conflict.account.cash;
      checks.check(storage.save(conflict).error_code ==
                       static_cast<int>(StorageError::ConflictingSnapshot),
                   "同序号不同内容拒绝覆盖");
      checks.check(storage.get_halted() &&
                       storage.save(prepared()).error_code ==
                           static_cast<int>(StorageError::Halted),
                   "存储错误后停止后续写入");
      checks.check(storage.get_latest()->account.cash == initial().account.cash,
                   "冲突没有修改已保存账户");
    }
    {
      SqliteStorage storage(file("sequence.db"));
      checks.check(storage.save(prepared()).error_code ==
                       static_cast<int>(StorageError::SequenceMismatch),
                   "没有初始记录时不能直接写入下单准备");
      checks.check(!storage.get_latest(), "拒绝初始序号错误后数据库仍为空");
    }
    {
      SqliteStorage storage(file("gap.db"));
      checks.check(storage.save(initial()).error_code == 0, "序号测试初始保存");
      auto gap = prepared();
      gap.sequence = 2;
      checks.check(storage.save(gap).error_code ==
                       static_cast<int>(StorageError::SequenceMismatch),
                   "拒绝跳过存储序号");
      checks.check(storage.get_latest()->sequence == 0, "序号拒绝没有改变最新记录");
    }
    {
      SqliteStorage storage(file("invalid.db"));
      auto bad = initial();
      bad.account.reserved_cash = bad.account.cash + 1;
      checks.check(storage.save(bad).error_code ==
                       static_cast<int>(StorageError::InvalidSnapshot),
                   "非法账户状态不能落库");
      checks.check(!storage.get_latest(), "非法状态没有部分落库");
    }
    {
      SqliteStorage storage(file("busy.db"), 0);
      checks.check(storage.save(initial()).error_code == 0,
                   "锁竞争测试初始保存");
      RawConnection locker(file("busy.db"));
      locker.exec("BEGIN IMMEDIATE");
      const auto ack = storage.save(prepared());
      checks.check((ack.error_code & 0xff) == SQLITE_BUSY && storage.get_halted(),
                   "真实数据库写锁竞争返回失败而非虚假成功");
      locker.exec("ROLLBACK");
      checks.check(storage.get_latest()->sequence == 0, "锁竞争失败未产生新记录");
    }
    {
      SqliteStorage storage(file("busy.db"));
      checks.check(storage.save(prepared()).error_code == 0,
                   "关闭重开并核查后可以继续保存");
    }
    {
      SqliteStorage storage(file("abort.db"));
      checks.check(storage.save(initial()).error_code == 0,
                   "事务中止测试初始保存");
      RawConnection raw(file("abort.db"));
      raw.exec("CREATE TRIGGER fail_insert AFTER INSERT ON records WHEN "
               "NEW.sequence=1 "
               "BEGIN SELECT RAISE(ABORT,'injected failure'); END");
      const auto ack = storage.save(prepared());
      checks.check((ack.error_code & 0xff) == SQLITE_CONSTRAINT &&
                       storage.get_halted(),
                   "插入过程中失败不会返回保存成功");
      checks.check(raw.count() == 1 && storage.get_latest()->sequence == 0,
                   "事务中止没有留下部分记录");
    }
    {
      SqliteStorage storage(file("atomic-current.db"));
      checks.check(storage.save(initial()).error_code==0,"多表原子保存初始账户");
      RawConnection raw(file("atomic-current.db"));
      raw.exec("CREATE TRIGGER fail_order AFTER INSERT ON orders BEGIN SELECT RAISE(ABORT,'injected order failure'); END");
      checks.check(storage.save(prepared()).error_code!=0,"订单表更新失败不确认保存成功");
      const auto current=storage.get_current_state();
      checks.check(raw.count()==1 && current.account_snapshot.sequence==0 && current.orders.empty() &&
                   current.account_snapshot.account.reserved_cash==0,
                   "账户更新和流水随订单写入失败一起回滚");
    }
    {
      SqliteStorage storage(file("direct-current.db"));
      checks.check(storage.save(initial()).error_code==0 && storage.save(prepared()).error_code==0,"保存当前状态测试准备");
      RawConnection raw(file("direct-current.db"));
      raw.exec("DELETE FROM records");
      const auto current=storage.get_current_state();
      checks.check(current.account_snapshot.sequence==1 && current.orders.at(1).reserved_cash==2010*money_scale,
                   "当前状态读取完全独立于历史流水");
    }
    {
      SqliteStorage storage(file("corrupt.db"));
      checks.check(storage.save(initial()).error_code == 0,
                   "字段损坏测试初始保存");
      RawConnection raw(file("corrupt.db"));
      raw.exec("UPDATE records SET side=256");
      rejects(
          checks, [&] { (void)storage.get_latest(); },
          "损坏枚举不能窄化后伪装成合法值");
      checks.check(storage.get_halted(), "恢复校验失败后不继续写入");
    }
    {
      RawConnection raw(file("corrupt.db"));
      raw.exec("PRAGMA user_version=99");
      rejects(
          checks, [&] { SqliteStorage storage(file("corrupt.db")); },
          "未知版本拒绝打开，不自动升级覆盖");
    }
    rejects(
        checks, [&] { SqliteStorage storage(temporary.path.string()); },
        "数据库路径不可写时启动失败");
    rejects(
        checks, [&] { SqliteStorage storage(":memory:"); },
        "内存数据库不能冒充持久化");
    {
      const auto crash_file = file("exit.db");
      const auto executable = std::filesystem::absolute(argv[0]).string();
      const pid_t child = fork();
      if (child < 0)
        throw std::runtime_error("fork failed");
      if (child == 0) {
        execl(executable.c_str(), executable.c_str(), "--exit-after-commit",
              crash_file.c_str(), nullptr);
        _exit(127);
      }
      int status = 0;
      while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
          throw std::runtime_error("waitpid failed");
      }
      checks.check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                   "子进程提交后直接退出");
      SqliteStorage storage(crash_file);
      const auto recovered = storage.get_latest();
      checks.check(recovered && recovered->sequence == 1 && recovered->order.id == 1,
                   "没有正常析构仍能读回已提交记录");
      const auto current=storage.get_current_state();
      checks.check(current.account_snapshot.sequence==1 && current.orders.at(1).reserved_cash==2010*money_scale,
                   "进程直接退出后账户和订单表仍一起恢复");
    }
    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      std::atomic<bool> worker_failed{false};
      const auto path = file("thread.db");
      std::jthread worker([&](std::stop_token stop) {
        try {
          SqliteStorage storage(path);
          while (!stop.stop_requested()) {
            StorageSnapshot storage_snapshot{};
            if (!requests.pop(storage_snapshot)) {
              std::this_thread::yield();
              continue;
            }
            const auto ack = storage.save(storage_snapshot);
            while (!replies.push(ack)) {
              if (stop.stop_requested())
                return;
              std::this_thread::yield();
            }
          }
        } catch (...) {
          worker_failed.store(true, std::memory_order_release);
        }
      });
      checks.check(requests.push(initial()) && requests.push(prepared()),
                   "交易端连续提交两条存储消息");
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(5);
      int received = 0;
      while (received < 2 && std::chrono::steady_clock::now() < deadline &&
             !worker_failed.load(std::memory_order_acquire)) {
        StorageAck ack{};
        if (replies.pop(ack)) {
          checks.check(ack.sequence == received && ack.error_code == 0,
                       "独立存储线程提交后按序回执");
          ++received;
        } else {
          std::this_thread::yield();
        }
      }
      worker.request_stop();
      worker.join();
      checks.check(received == 2 && !worker_failed.load(),
                   "双队列与真实数据库连接跑通");
    }
  } catch (const std::exception &error) {
    std::cerr << "测试异常：" << error.what() << '\n';
    return 1;
  }
  return checks.finish();
}
