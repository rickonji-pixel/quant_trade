#include "engine.h"
#include "order.h"
#include "order_preparation.h"
#include "storage_message.h"

#include <limits>
#include <stdexcept>

Engine::Engine(StorageRequestsQueue &requests,
               const StorageRecord &idle_checkpoint)
    : requests_(requests), committed_(idle_checkpoint) {
  const auto &account = committed_.account;
  const auto &order = committed_.order;

  if (committed_.sequence < 0 ||
      committed_.purpose != RecordPurpose::StateUpdate || !account.valid() ||
      account.reserved_cash != 0 || account.reserved_position != 0 ||
      order.id < 0 || (order.id != 0 && !order.done)) {
    throw std::invalid_argument("Engine requires a reconciled idle checkpoint");
  }
}

PlaceResult Engine::place(const OrderLimits &limits, std::int64_t id, Side side,
                          std::int64_t quantity,
                          std::int64_t limit_price) noexcept {
  if (halted_) {
    return {PlaceError::Halted};
  }

  if (active_ != nullptr || awaiting_storage_) {
    return {PlaceError::Busy};
  }

  if (id <= committed_.order.id) {
    return {PlaceError::InvalidOrderId};
  }

  if (committed_.sequence == std::numeric_limits<std::int64_t>::max()) {
    halted_ = true;
    return {PlaceError::SequenceExhausted};
  }

  const auto prepared = prepare_order(committed_.account, limits, id, side,
                                      quantity, limit_price);
  if (prepared.error != PrepareError::None) {
    return {PlaceError::PreparationRejected, prepared.error};
  }

  active_ = order_pool_.acquire();
  if (active_ == nullptr) {
    halted_ = true;
    return {PlaceError::OrderPoolError};
  }

  *active_ = prepared.order;
  pending_ = StorageRecord{
      .sequence = committed_.sequence + 1,
      .account = prepared.account,
      .order = prepared.order,
      .purpose = RecordPurpose::PrepareSubmit,
  };

  // 先建立本地等待状态，再发布消息。
  // 本对象的所有方法都只能由交易线程调用。
  awaiting_storage_ = true;

  if (requests_.push(pending_)) {
    return {PlaceError::None};
  }

  // push 返回 false：消息确定没有发布给存储线程。
  // 可以撤回本次准备，正式账户始终没有被修改。
  awaiting_storage_ = false;
  if (!order_pool_.release(active_)) {
    halted_ = true;
    return {PlaceError::OrderPoolError};
  }

  active_ = nullptr;
  pending_ = {};
  return {PlaceError::StorageQueueFull};
}
