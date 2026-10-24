#pragma once

#include <cstdint>

#include "order_pool.h"
#include "order_preparation.h"
#include "storage_message.h"

enum class PlaceError : std::uint8_t {
  None,                // 保存请求已入队，尚未发单
  Halted,              // 已暂停接受新订单
  Busy,                // 已有活动订单或正在等待保存
  InvalidOrderId,      // 订单编号无效或没有递增
  PreparationRejected, // 下单准备检查未通过
  StorageQueueFull,    // 存储队列满，本次请求没有入队
  SequenceExhausted,   // 存储序号已经达到上限
  OrderPoolError,      // 订单池状态与交易核心不一致
};

struct PlaceResult {
  PlaceError error{PlaceError::OrderPoolError};
  PrepareError prepare_error{PrepareError::None};
};

class Engine {
public:
  // 只接受已经保存、完成启动核对且没有未完成订单的状态。
  // 存储请求队列必须由本对象独占生产端，并且比本对象活得更久。
  Engine(StorageRequestsQueue &storage_requests,
         const StorageRecord &idle_checkpoint);

  Engine(const Engine &) = delete;
  Engine &operator=(const Engine &) = delete;
  Engine(Engine &&) = delete;
  Engine &operator=(Engine &&) = delete;

  // 下单
  [[nodiscard]] PlaceResult place(const OrderLimits &limits, std::int64_t id,
                                  Side side, std::int64_t quantity,
                                  std::int64_t limit_price) noexcept;

  // 获取当前账户状态
  [[nodiscard]] const AccountState &account() const noexcept {
    return committed_.account;
  }

  [[nodiscard]] bool has_active_order() const noexcept {
    return active_ != nullptr;
  }

  [[nodiscard]] bool awaiting_storage() const noexcept {
    return awaiting_storage_;
  }

  // 是否已暂停接受新订单
  [[nodiscard]] bool halted() const noexcept { return halted_; }

private:
  StorageRequestsQueue &requests_;

  OrderPool order_pool_;
  Order *active_{nullptr};

  StorageRecord committed_{};
  StorageRecord pending_{};

  // 是否有一笔保存结果尚未确认
  bool awaiting_storage_{false};
  // 是否已暂停接受新订单
  bool halted_{false};
};