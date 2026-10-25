#include "engine.h"
#include "broker_test_support.h"
#include "test_support.h"

#include <limits>
#include <cstdlib>
#include <new>

namespace {
thread_local bool forbid_allocations = false;
thread_local std::size_t allocation_attempts = 0;
thread_local std::size_t guarded_deallocations = 0;
}

// 仅替换本测试程序的标量 new/delete；保护区验证交易路径不分配/释放堆内存。
void *operator new(std::size_t size) {
  if (forbid_allocations) {
    ++allocation_attempts;
    throw std::bad_alloc{};
  }
  if (void *memory = std::malloc(size == 0 ? 1 : size)) return memory;
  throw std::bad_alloc{};
}
void operator delete(void *memory) noexcept {
  if (memory && forbid_allocations) ++guarded_deallocations;
  std::free(memory);
}
void operator delete(void *memory, std::size_t) noexcept {
  if (memory && forbid_allocations) ++guarded_deallocations;
  std::free(memory);
}

namespace {
StorageSnapshot initial_state() {
  StorageSnapshot storage_snapshot{};
  storage_snapshot.account.cash = 10'000 * money_scale;
  storage_snapshot.account.position = 1'000;
  storage_snapshot.account.available_position = 800;
  return storage_snapshot;
}

OrderLimits order_limits() {
  return {.max_order_quantity = 1'000,
          .max_position = 2'000,
          .buy_quantity_step = 100,
          .price_tick = 100,
          .fee_reserve = 10 * money_scale};
}
} // namespace

int main() {
  TestChecks checks;
  const auto limits = order_limits();

  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    const auto now = Engine::Clock::now();
    const OrderLimits cheap{1000, 10000, 1, 1, 0};
    allocation_attempts = 0;
    guarded_deallocations = 0;
    forbid_allocations = true;
    // 连构造也放入保护区：固定索引无需启动时申请桶或节点。
    Engine engine(requests, acks, broker, initial_state());
    bool correct = true;
    StorageSnapshot request{};
    for (int id = 1; id <= 64; ++id) {
      correct = (engine.place(cheap, id, Side::Buy, 1, money_scale, now).error == PlaceError::None) && correct;
      correct = requests.pop(request) && request.order.id == id && correct;
      correct = acks.push({id, 0}) && correct;
      correct = engine.poll(now) && correct;
      const auto order = engine.get_order(id);
      correct = order && order->phase == OrderPhase::Submitted && correct;
    }
    correct = (engine.place(cheap, 65, Side::Buy, 1, money_scale, now).error == PlaceError::OrderCapacityReached) && correct;
    forbid_allocations = false;
    checks.check(correct && !engine.get_halted() && engine.get_active_order_count() == 64 &&
                 broker.get_submitted_count() == 64,
                 "64笔订单的准备、保存确认、提交与编号查询关联正确");
    checks.check(allocation_attempts == 0 && guarded_deallocations == 0,
                 "Engine构造及64笔核心交易处理不发生C++堆分配或释放");
  }
  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    Engine engine(requests, acks, broker, initial_state());
    StorageSnapshot filler{};
    for (int i = 0; i < 16; ++i) (void)requests.push(filler);
    const auto now = Engine::Clock::now();
    allocation_attempts = 0;
    guarded_deallocations = 0;
    forbid_allocations = true;
    bool correct = true;
    for (int id = 1; id <= 2000; ++id) {
      correct = (engine.place(limits, id, Side::Buy, 100, 20 * money_scale, now).error == PlaceError::StorageQueueFull) && correct;
      correct = !engine.get_order(id) && correct;
    }
    forbid_allocations = false;
    checks.check(correct && !engine.get_halted() && engine.get_active_order_count() == 0 &&
                 engine.get_last_requested_sequence() == 0 &&
                 engine.get_working_account().reserved_cash == 0 &&
                 allocation_attempts == 0 && guarded_deallocations == 0,
                 "队列满反复插入并撤回2000次，不残留编号且不发生C++堆分配或释放");
  }

  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    Engine engine(requests, acks, broker, initial_state());
    checks.check(!engine.get_has_active_order() && !engine.get_awaiting_storage_ack() &&
                     !engine.get_halted(),
                 "合法空闲状态可以启动");

    const auto result = engine.place(limits, 1, Side::Buy, 100, 20 * money_scale);
    checks.check(result.error == PlaceError::None,
                 "合法请求成功提交保存队列");
    checks.check(engine.get_has_active_order() && engine.get_awaiting_storage_ack() &&
                     !engine.get_halted(),
                 "保存未确认时保留订单并等待");
    checks.check(engine.get_account().cash == 10'000 * money_scale &&
                     engine.get_account().reserved_cash == 0 &&
                     engine.get_account().position == 1'000,
                 "入队不能提前改变已确认账户");

    StorageSnapshot request{};
    checks.check(requests.pop(request), "存储端可读取准备记录");
    checks.check(request.sequence == 1 && request.order.id == 1 &&
                     request.order.side == Side::Buy &&
                     request.order.quantity == 100 &&
                     request.order.limit_price == 20 * money_scale &&
                     request.account.cash == 10'000 * money_scale &&
                     request.account.reserved_cash == 2'010 * money_scale &&
                     request.purpose == StoragePurpose::PrepareSubmit,
                 "准备记录包含同一笔订单及对应账户预留");

    checks.check(engine.place(limits, 2, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::None,
                 "第一单保存未确认前也可以接受第二单");
    checks.check(requests.pop(request) && request.sequence == 2 && request.account.reserved_cash == 4'020 * money_scale,
                 "第二笔保存快照包含两笔预留且序号递增");
  }

  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    Engine engine(requests, acks, broker, initial_state());
    const auto rejected = engine.place(limits, 1, Side::Buy, 101, 20 * money_scale);
    checks.check(rejected.error == PlaceError::PreparationRejected &&
                     rejected.prepare_error == PrepareError::QuantityStep,
                 "交易核心保留下层的具体拒绝原因");
    checks.check(!engine.get_has_active_order() && !engine.get_awaiting_storage_ack() &&
                     !engine.get_halted(),
                 "普通风控拒绝不占用订单、不暂停系统");
    StorageSnapshot request{};
    checks.check(!requests.pop(request), "风控拒绝不会产生保存请求");
    checks.check(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::None,
                 "纠正未接受的请求后可使用同一订单编号");
  }

  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    // 人工制造队列拥塞，验证失败路径；不是正常生产队列的初始化方式。
    StorageSnapshot filler{};
    filler.sequence = 999;
    for (int i = 0; i < 16; ++i) {
      checks.check(requests.push(filler), "填充存储队列");
    }
    Engine engine(requests, acks, broker, initial_state());
    checks.check(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::StorageQueueFull,
                 "队列满时明确返回未入队");
    checks.check(!engine.get_has_active_order() && !engine.get_awaiting_storage_ack() &&
                     !engine.get_halted() && engine.get_account().reserved_cash == 0,
                 "确定未入队时归还订单并保持原账户");
    StorageSnapshot request{};
    for (int i = 0; i < 16; ++i) {
      checks.check(requests.pop(request) && request.sequence == 999,
                   "入队失败没有覆盖队列中的旧消息");
    }
    checks.check(!requests.pop(request), "失败请求没有偷偷入队");
    checks.check(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::None,
                 "队列恢复后可以重试确定未接受的请求");
    checks.check(requests.pop(request) && request.sequence == 1 &&
                     request.order.id == 1,
                 "失败准备没有消耗提交序号");
  }

  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    auto checkpoint = initial_state();
    checkpoint.sequence = 41;
    checkpoint.order.id = 7;
    checkpoint.order.quantity = 100;
    checkpoint.order.limit_price = 20 * money_scale;
    checkpoint.order.done = true;
    Engine engine(requests, acks, broker, checkpoint);
    checks.check(engine.place(limits, 7, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::InvalidOrderId,
                 "不能复用最近已提交的订单编号");
    checks.check(engine.place(limits, 8, Side::Sell, 300, 20 * money_scale).error ==
                     PlaceError::None,
                 "可从已核对的空闲记录继续准备订单");
    StorageSnapshot request{};
    checks.check(requests.pop(request) && request.sequence == 42 &&
                     request.account.available_position == 500 &&
                     request.account.reserved_position == 300 &&
                     request.account.reserved_cash == 10 * money_scale,
                 "序号延续且卖出候选状态正确");
  }

  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    auto checkpoint = initial_state();
    checkpoint.sequence = std::numeric_limits<std::int64_t>::max();
    Engine engine(requests, acks, broker, checkpoint);
    checks.check(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::SequenceExhausted && engine.get_halted(),
                 "序号耗尽时暂停，避免整数回绕");
    checks.check(engine.place(limits, 2, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::Halted,
                 "暂停后不能继续接新单");
    StorageSnapshot request{};
    checks.check(!requests.pop(request) && !engine.get_has_active_order(),
                 "序号耗尽不产生半个请求");
  }

  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    auto bad = initial_state();
    bad.account.cash = -1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, acks, broker, bad); },
                                   "非法现金不能通过启动检查");
    bad = initial_state();
    bad.account.reserved_cash = 1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, acks, broker, bad); },
                                   "已有资金预留不能走空闲入口");
    bad = initial_state();
    bad.account.reserved_position = 1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, acks, broker, bad); },
                                   "已有持仓预留不能走空闲入口");
    bad = initial_state();
    bad.order.id = 1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, acks, broker, bad); },
                                   "未完成订单不能被当成空闲状态");
    bad = initial_state();
    bad.purpose = StoragePurpose::PrepareSubmit;
    checks.rejects_invalid_argument([&] { Engine engine(requests, acks, broker, bad); },
                                   "准备提交记录需要恢复处理");
    bad = initial_state();
    bad.sequence = -1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, acks, broker, bad); },
                                   "负数存储序号不能用于启动");
  }

  return checks.finish();
}
