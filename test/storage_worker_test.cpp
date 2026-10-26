#include "storage_worker.h"
#include "engine.h"
#include "broker_test_support.h"
#include "test_support.h"

#include <sqlite3.h>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>

namespace {
using namespace std::chrono_literals;
using ExitReason = StorageWorkerExitReason;

class TemporaryDirectory {
public:
  TemporaryDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() / "quant-worker-XXXXXX").string();
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    const char *created = mkdtemp(buffer.data());
    if (!created) throw std::runtime_error("mkdtemp failed");
    path = created;
  }
  ~TemporaryDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  std::filesystem::path path;
};

class RawConnection {
public:
  explicit RawConnection(const std::string &path) {
    if (sqlite3_open(path.c_str(), &db_) != SQLITE_OK) {
      sqlite3_close(db_);
      throw std::runtime_error("test database open failed");
    }
  }
  ~RawConnection() { sqlite3_close(db_); }
  void exec(const char *sql) {
    if (sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
      throw std::runtime_error(sqlite3_errmsg(db_));
  }
  std::int64_t get_latest_sequence() {
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT coalesce(max(sequence),-1) FROM records", -1,
                          &statement, nullptr) != SQLITE_OK)
      throw std::runtime_error(sqlite3_errmsg(db_));
    const int result = sqlite3_step(statement);
    const auto sequence = result == SQLITE_ROW ? sqlite3_column_int64(statement, 0) : -2;
    sqlite3_finalize(statement);
    if (result != SQLITE_ROW) throw std::runtime_error(sqlite3_errmsg(db_));
    return sequence;
  }
private:
  sqlite3 *db_{nullptr};
};

StorageSnapshot checkpoint(std::int64_t sequence = 0) {
  return {sequence, {10'000 * money_scale + sequence, 0, 1'000, 800, 0}, {}, StoragePurpose::StateUpdate};
}
const OrderLimits limits{1'000, 2'000, 100, 100, 10 * money_scale};

void push(StorageRequestsQueue &requests, const StorageSnapshot &storage_snapshot) {
  if (!requests.push(storage_snapshot)) throw std::runtime_error("test request queue unexpectedly full");
}
template<class Predicate>
void wait_until(Predicate predicate) {
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while (!predicate()) {
    if (std::chrono::steady_clock::now() >= deadline)
      throw std::runtime_error("worker test deadline exceeded");
    std::this_thread::sleep_for(50us);
  }
}
StorageAck take_ack(StorageWorker &worker, StorageAcksQueue &replies) {
  StorageAck ack{};
  wait_until([&] {
    if (replies.pop(ack)) return true;
    if (worker.get_finished()) {
      // finished 的发布可能发生在第一次 pop 之后，最后再取一次。
      if (replies.pop(ack)) return true;
      throw std::runtime_error("worker finished without expected reply");
    }
    return false;
  });
  return ack;
}
std::vector<StorageAck> drain_replies(StorageWorker &worker, StorageAcksQueue &replies) {
  std::vector<StorageAck> received;
  wait_until([&] {
    StorageAck ack{};
    while (replies.pop(ack)) received.push_back(ack);
    return worker.get_finished();
  });
  // finished 表示所有入队都已完成，但队列里可能仍有最后一批回执。
  StorageAck ack{};
  while (replies.pop(ack)) received.push_back(ack);
  return received;
}
bool ordered_success(const std::vector<StorageAck> &acks, int count) {
  if (acks.size() != static_cast<std::size_t>(count)) return false;
  for (int i = 0; i < count; ++i)
    if (acks[i].sequence != i || acks[i].error_code != 0) return false;
  return true;
}
template<class Function>
void rejects(TestChecks &checks, Function function, const char *name) {
  bool rejected = false;
  try { function(); } catch (const std::exception &) { rejected = true; }
  checks.check(rejected, name);
}

// 不消费回执，使用真实数据库确认第17条已经保存，使容量16的回执队列确实满。
void reach_reply_backpressure(StorageWorker &worker, StorageRequestsQueue &requests,
                              RawConnection &reader) {
  wait_until([&] { return reader.get_latest_sequence() == 15 || worker.get_finished(); });
  if (worker.get_finished()) throw std::runtime_error("worker stopped before backpressure");
  push(requests, checkpoint(16));
  push(requests, checkpoint(17));
  wait_until([&] { return reader.get_latest_sequence() == 16 || worker.get_finished(); });
  if (worker.get_finished()) throw std::runtime_error("worker stopped before pending reply");
}
} // namespace

int main() {
  TestChecks checks;
  try {
    TemporaryDirectory temporary;
    const auto file = [&](const char *name) { return (temporary.path / name).string(); };

    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      StorageWorker worker(requests, replies, file("roundtrip.db"));
      checks.check(!worker.get_startup_snapshot(), "工作线程启动不凭空创建初始资金");
      push(requests, checkpoint());
      const auto initial_ack = take_ack(worker, replies);
      checks.check(initial_ack.sequence == 0 && initial_ack.error_code == 0,
                   "初始账户也经请求队列保存并收到真实回执");
      RecordingBroker broker;
      Engine engine(requests, replies, broker, checkpoint());
      checks.check(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error == PlaceError::None &&
          engine.get_account().reserved_cash == 0 && engine.get_awaiting_storage_ack(),
          "交易线程准备后等待保存确认，正式账户预留仍为0");
      const auto ack = take_ack(worker, replies);
      const auto result = engine.on_storage_ack(ack);
      checks.check(result == StorageAckError::None && ack.sequence == 1 && ack.error_code == 0 && engine.get_awaiting_broker_submission() &&
          engine.get_pending_broker_order()->id == 1 && engine.get_account().reserved_cash == 2'010 * money_scale,
          "真实存储线程保存后，Engine确认预留2010元并标记待发");
      checks.check(engine.on_storage_ack(ack) == StorageAckError::StaleAck, "重复收到同一回执只返回 StaleAck，不重复提交状态");
      std::cout << "实跑链路：place → 请求队列 → SQLite提交 → 回执队列 → on_storage_ack\n"
                   "结果：订单1允许提交，正式账户预留2010元；本测试未连接券商。\n";
      worker.close_requests();
      const auto tail = drain_replies(worker, replies);
      const auto exit = worker.join();
      checks.check(exit.reason == ExitReason::Drained && exit.last_ack && exit.last_ack->sequence == 1 &&
          exit.last_ack_enqueued && !exit.exception && tail.empty(), "正常关闭排空后退出，最后回执已经入队");
      SqliteStorage reopened(file("roundtrip.db"));
      checks.check(reopened.get_latest()->account.reserved_cash == engine.get_account().reserved_cash,
                   "线程结束重开数据库，保存的账户与已确认账户一致");
    }
    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      StorageWorker worker(requests, replies, file("roundtrip.db"));
      checks.check(worker.get_startup_snapshot() && worker.get_startup_snapshot()->sequence == 1 &&
          worker.get_startup_snapshot()->account.reserved_cash == 2010*money_scale,
          "启动读回准备状态，不能把有未完成订单的数据库当空闲账户");
      checks.rejects_invalid_argument([&] {
        RecordingBroker broker;
        Engine engine(requests, replies, broker, *worker.get_startup_snapshot());
      },
          "未核对的准备状态不能直接作为Engine空闲启动点");
      worker.close_requests();
      checks.check(drain_replies(worker, replies).empty() && worker.join().reason == ExitReason::Drained,
                   "只读取启动快照不会自动重发保存或生成交易");
    }
    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      for (int i = 0; i < 16; ++i) push(requests, checkpoint(i));
      StorageWorker worker(requests, replies, file("backpressure.db"));
      RawConnection reader(file("backpressure.db"));
      reach_reply_backpressure(worker, requests, reader);
      checks.check(!worker.get_finished() && reader.get_latest_sequence() == 16,
                   "回执队列满时保留第17个回执，不继续保存下一笔");
      worker.close_requests();
      const auto received = drain_replies(worker, replies);
      const auto exit = worker.join();
      checks.check(ordered_success(received, 18) && exit.reason == ExitReason::Drained,
                   "关闭输入后边消费边排空，18条回执无丢失、无重复、顺序正确");
      checks.check(reader.get_latest_sequence() == 17, "消费者恢复后继续保存剩余请求");
    }
    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      for (int i = 0; i < 16; ++i) push(requests, checkpoint(i));
      StorageWorker worker(requests, replies, file("abort-full.db"));
      RawConnection reader(file("abort-full.db"));
      reach_reply_backpressure(worker, requests, reader);
      worker.request_abort();
      wait_until([&] { return worker.get_finished(); });
      const auto exit = worker.join();
      checks.check(exit.reason == ExitReason::Aborted && exit.last_ack && exit.last_ack->sequence == 16 &&
          exit.last_ack->error_code == 0 && !exit.last_ack_enqueued,
          "中止满队列等待时保留已保存但未入队的成功回执，不谎报正常排空");
      checks.check(reader.get_latest_sequence() == 16, "回执未送达不等于数据未保存");
      StorageSnapshot unprocessed{};
      // 工作线程已 join，测试此时才接管队列消费端检查剩余消息。
      checks.check(requests.pop(unprocessed) && unprocessed.sequence == 17 && !requests.pop(unprocessed),
                   "中止后未处理的后续请求仍留在原队列");
      checks.check(ordered_success(drain_replies(worker, replies), 16), "中止不覆盖之前已经入队的回执");
    }
    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      for (int i = 0; i < 16; ++i) push(requests, checkpoint(i));
      {
        StorageWorker worker(requests, replies, file("destructor.db"));
        RawConnection reader(file("destructor.db"));
        reach_reply_backpressure(worker, requests, reader);
        // 故意不消费回执、不手动停止，验证析构兜底不会永久卡在满队列。
      }
      SqliteStorage reopened(file("destructor.db"));
      checks.check(reopened.get_latest()->sequence == 16, "满回执队列下析构可退出，已经提交的数据仍可恢复");
    }
    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      push(requests, checkpoint(0));
      push(requests, checkpoint(2));
      push(requests, checkpoint(3));
      StorageWorker worker(requests, replies, file("save-failure.db"));
      worker.close_requests();
      const auto received = drain_replies(worker, replies);
      const auto exit = worker.join();
      checks.check(received.size() == 2 && received[0].error_code == 0 && received[1].sequence == 2 &&
          received[1].error_code == static_cast<int>(StorageError::SequenceMismatch),
          "保存失败返回真实序号和错误码，错误后不再读取下一笔");
      checks.check(exit.reason == ExitReason::SaveFailed && exit.last_ack_enqueued && !exit.exception,
                   "正常的数据库保存错误与意外线程异常区分开");
      StorageSnapshot unprocessed{};
      checks.check(requests.pop(unprocessed) && unprocessed.sequence == 3, "失败后的后续请求仍留在队列供核对");
      SqliteStorage reopened(file("save-failure.db"));
      checks.check(reopened.get_latest()->sequence == 0, "错误后数据库保留最后一笔成功记录");
    }
    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      StorageWorker worker(requests, replies, file("locked.db"), {.sqlite_busy_timeout_ms = 0});
      push(requests, checkpoint());
      checks.check(take_ack(worker, replies).error_code == 0, "锁竞争测试先保存初始账户");
      RawConnection locker(file("locked.db"));
      locker.exec("BEGIN IMMEDIATE");
      RecordingBroker broker;
      Engine engine(requests, replies, broker, checkpoint());
      checks.check(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error == PlaceError::None,
                   "存在数据库写锁时，交易线程仍能非阻塞投递请求");
      const auto ack = take_ack(worker, replies);
      const auto result = engine.on_storage_ack(ack);
      checks.check((ack.error_code & 0xff) == SQLITE_BUSY && result == StorageAckError::StorageFailed &&
          !engine.get_awaiting_broker_submission() && engine.get_halted() && engine.get_awaiting_storage_ack() &&
          engine.get_account().reserved_cash == 0, "真实写锁错误经回执传到Engine，暂停且不发单、不提交候选状态");
      wait_until([&] { return worker.get_finished(); });
      checks.check(worker.join().reason == ExitReason::SaveFailed, "存储失败后工作线程退出，等待管理端核对处理");
      locker.exec("ROLLBACK");
    }
    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      push(requests, checkpoint());
      rejects(checks, [&] { StorageWorker worker(requests, replies, temporary.path.string()); },
              "数据库打开失败通过启动交接在调用线程抛出，不静默死掉或终止进程");
      StorageSnapshot untouched{};
      checks.check(requests.pop(untouched) && untouched.sequence == 0, "启动失败没有取走保存请求");
      checks.rejects_invalid_argument([&] {
        StorageWorker worker(requests, replies, file("bad-options.db"), {.idle_pause = -1us});
      }, "拒绝负轮询间隔");
      checks.rejects_invalid_argument([&] {
        StorageWorker worker(requests, replies, file("bad-options.db"), {.sqlite_busy_timeout_ms = -1});
      }, "拒绝负数据库等待时长");
    }
    {
      const auto corrupt_path = file("corrupt-startup.db");
      { SqliteStorage storage(corrupt_path); (void)storage.save(checkpoint()); }
      { RawConnection raw(corrupt_path); raw.exec("UPDATE account_current SET cash=-1"); }
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      rejects(checks, [&] { StorageWorker worker(requests, replies, corrupt_path); },
              "启动读取发现损坏记录时拒绝启动，不自动生成空账户");
    }
    {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      StorageWorker worker(requests, replies, file("abort-idle.db"));
      worker.request_abort();
      wait_until([&] { return worker.get_finished(); });
      const auto exit = worker.join();
      checks.check(exit.reason == ExitReason::Aborted && !exit.last_ack && !exit.last_ack_enqueued,
                   "空闲时可请求中止，退出报告不伪造保存结果");
      checks.check(worker.join().reason == ExitReason::Aborted, "重复join可读取相同退出报告");
    }
    for (int round = 0; round < 12; ++round) {
      StorageRequestsQueue requests;
      StorageAcksQueue replies;
      const auto path = (temporary.path / ("closing-" + std::to_string(round) + ".db")).string();
      StorageWorker worker(requests, replies, path, {.idle_pause = 0us});
      push(requests, checkpoint());
      worker.close_requests();
      const auto received = drain_replies(worker, replies);
      checks.check(ordered_success(received, 1) && worker.join().reason == ExitReason::Drained,
                   "最后一次投递紧接关闭输入，仍必须处理完最后一笔");
    }
  } catch (const std::exception &error) {
    std::cerr << "测试异常：" << error.what() << '\n';
    return 1;
  }
  return checks.finish();
}
