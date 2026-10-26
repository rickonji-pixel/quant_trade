#pragma once

#include "sqlite_storage.h"

#include <atomic>
#include <chrono>
#include <exception>
#include <optional>
#include <string>
#include <thread>

struct StorageWorkerOptions {
  int sqlite_busy_timeout_ms{1000};
  // 空闲/回执队列满时的轮询间隔；0 表示 yield 轮询，可能持续占用 CPU。
  // 默认避免空转，但会增加唤醒延迟；不是已经测出的最优值。
  std::chrono::microseconds idle_pause{50};
};

enum class StorageWorkerExitReason {
  Drained,         // 已关闭输入，所有已有请求都处理完，回执都已入队
  SaveFailed,      // 已返回失败回执，停止读取后续请求
  Aborted,         // 请求中止；未保证排空，必须检查未处理请求和数据库
  UnexpectedError, // 非正常异常；exception 保留原因
};

struct StorageWorkerExit {
  StorageWorkerExitReason reason{StorageWorkerExitReason::Aborted};
  std::optional<StorageAck> last_ack{};
  // 仅表示回执已进入队列，不表示交易线程已经处理它。
  bool last_ack_enqueued{false};
  std::exception_ptr exception{};
};

// 一个长期运行的存储线程。只有它访问自己的 SqliteStorage 对象。
// requests 的唯一生产者、replies 的唯一消费者都是交易线程。
// 两条队列必须比本对象活得更久；控制接口由同一个外部管理线程调用。
class StorageWorker {
public:
  // 在工作线程里打开数据库并读取account_current当前账户；成功后才返回。
  // 启动错误在调用线程抛出。新数据库保持空，不自动创建初始资金。
  StorageWorker(StorageRequestsQueue &requests, StorageAcksQueue &replies,
                std::string database_path, StorageWorkerOptions options = {});
  // jthread 析构兜底请求中止并等待退出；不等于正常排空。
  ~StorageWorker() = default;

  StorageWorker(const StorageWorker &) = delete;
  StorageWorker &operator=(const StorageWorker &) = delete;
  StorageWorker(StorageWorker &&) = delete;
  StorageWorker &operator=(StorageWorker &&) = delete;

  // 仅是启动时读出的本地账户，之后不会刷新；不表示已核对券商或已确认没有未结束订单。
  [[nodiscard]] const std::optional<StorageSnapshot> &
  get_startup_snapshot() const noexcept {
    return startup_snapshot_;
  }

  // 唯一生产者最后一次 push 之后调用，此后不允许再投递。
  // 调用后仍须继续消费回执，直到 get_finished()，再读空回执队列并 join。
  void close_requests() noexcept;
  // 异常退出用：中止空闲/队列等待，保留最后回执状态；不打断正在进行的磁盘调用。
  void request_abort() noexcept;
  // 工作线程已退出主循环（数据库已关闭）；true 后才可安全 join 并读取退出报告。
  [[nodiscard]] bool get_finished() const noexcept;
  // 等待线程结束并取得退出报告；不要在停止消费回执后盲目 join。
  [[nodiscard]] StorageWorkerExit join();

private:
  StorageRequestsQueue
      &storage_requests_; // 入站请求队列：交易线程生产，工作线程消费
  StorageAcksQueue
      &storage_replies_;         // 出站回执队列：工作线程生产，交易线程消费
  StorageWorkerOptions options_; // 运行参数（超时、轮询间隔），构造后不再变化
  std::optional<StorageSnapshot>
      startup_snapshot_{}; // 启动快照：仅构造时读一次，之后不刷新
  std::atomic<bool> requests_closed_{
      false}; // 管理线程置位：输入已关闭，工作线程据此排空后退出
  std::atomic<bool> finished_{
      false}; // 工作线程置位：已退出主循环，管理线程据此判断可 join
  StorageWorkerExit exit_report_{}; // 工作线程写；管理线程 join 后才能读取

  // 最后声明，因此最先析构；其 join 完成后，其他成员才允许销毁。
  std::jthread worker_thread_;

  void run(std::stop_token stop, SqliteStorage &storage);
  void pause_polling() const;
};
