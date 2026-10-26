#include "storage_worker.h"

#include <future>
#include <stdexcept>
#include <utility>

StorageWorker::StorageWorker(StorageRequestsQueue &requests,
                             StorageAcksQueue &replies,
                             std::string database_path,
                             StorageWorkerOptions options)
    : storage_requests_(requests), storage_replies_(replies),
      options_(options) {
  if (options_.idle_pause.count() < 0 || options_.sqlite_busy_timeout_ms < 0) {
    throw std::invalid_argument("storage worker timeout must be nonnegative");
  }

  // Promise/Future 只用于一次启动交接，不在逐笔保存路径上分配共享状态。
  std::promise<void> startup_promise;
  auto startup_future = startup_promise.get_future();
  worker_thread_ = std::jthread(
      [this, path = std::move(database_path),
       ready = std::move(startup_promise)](std::stop_token stop) mutable {
        bool startup_announced = false;
        try {
          // 数据库的打开、使用和关闭均在这个线程中完成。
          SqliteStorage storage(path, options_.sqlite_busy_timeout_ms);
          const auto current = storage.get_current_state(0);
          if (current.has_account) startup_snapshot_ = current.account_snapshot;
          ready.set_value();
          startup_announced = true;
          run(stop, storage);
        } catch (...) {
          exit_report_.reason = StorageWorkerExitReason::UnexpectedError;
          exit_report_.exception = std::current_exception();
          if (!startup_announced) {
            ready.set_exception(exit_report_.exception);
          }
        }
        // 到这里数据库已关闭。交易线程可据此结束回执消费循环。
        finished_.store(true, std::memory_order_release);
      });
  // 启动失败会在这里重新抛出；成员 jthread 析构时回收已经启动的线程。
  startup_future.get();
}

void StorageWorker::close_requests() noexcept {
  requests_closed_.store(true, std::memory_order_release);
}

void StorageWorker::request_abort() noexcept { worker_thread_.request_stop(); }

bool StorageWorker::get_finished() const noexcept {
  return finished_.load(std::memory_order_acquire);
}

StorageWorkerExit StorageWorker::join() {
  if (worker_thread_.joinable())
    worker_thread_.join();
  return exit_report_;
}

// 空闲等待（队列空或回执队列满）时让出 CPU 的两种策略，由 options_.idle_pause
// 选择：
void StorageWorker::pause_polling() const {
  if (options_.idle_pause.count() == 0) {
    // yield 轮询：给调度器让出执行机会，再重试；不保证立即恢复或最低延迟。
    // 代价是空转期间可能持续占用一个核。
    std::this_thread::yield();
  } else {
    // 睡眠轮询：暂停一小段以减少空转；
    // 实际恢复执行可能晚于 idle_pause；它不是等待时间的上限。
    std::this_thread::sleep_for(options_.idle_pause);
  }
}

void StorageWorker::run(std::stop_token stop, SqliteStorage &storage) {
  while (!stop.stop_requested()) {
    // 必须先观察“输入已关闭”，再判断队列是否为空。
    // 若反过来，可能先看到空队列，随后生产者 push 最后一笔并关闭输入，
    // 本线程再看到关闭就退出，把那最后一笔漏掉。
    const bool input_closed = requests_closed_.load(std::memory_order_acquire);
    StorageSnapshot storage_snapshot{};
    if (!storage_requests_.pop(storage_snapshot)) {
      if (input_closed) {
        exit_report_.reason = StorageWorkerExitReason::Drained;
        return;
      }
      pause_polling();
      continue;
    }

    exit_report_.last_ack = storage.save(storage_snapshot);
    exit_report_.last_ack_enqueued = false;

    // 当前回执没有交出去之前，不读取下一笔请求。满队列不会导致丢回执。
    while (!storage_replies_.push(*exit_report_.last_ack)) {
      if (stop.stop_requested())
        return;
      pause_polling();
    }
    exit_report_.last_ack_enqueued = true;

    if (exit_report_.last_ack->error_code != 0) {
      exit_report_.reason = StorageWorkerExitReason::SaveFailed;
      return;
    }
  }
  // request_abort / jthread 析构请求中止时，保留默认的 Aborted 原因。
}
