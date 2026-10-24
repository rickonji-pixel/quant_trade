#include "engine.h"
#include "test_support.h"

#include <limits>

namespace {
StorageRecord initial_state() {
  StorageRecord record{};
  record.account.cash = 10'000 * money_scale;
  record.account.position = 1'000;
  record.account.available_position = 800;
  return record;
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
    Engine engine(requests, initial_state());
    checks.check(!engine.has_active_order() && !engine.awaiting_storage() &&
                     !engine.halted(),
                 "合法空闲状态可以启动");

    const auto result = engine.place(limits, 1, Side::Buy, 100, 20 * money_scale);
    checks.check(result.error == PlaceError::None,
                 "合法请求成功提交保存队列");
    checks.check(engine.has_active_order() && engine.awaiting_storage() &&
                     !engine.halted(),
                 "保存未确认时保留订单并等待");
    checks.check(engine.account().cash == 10'000 * money_scale &&
                     engine.account().reserved_cash == 0 &&
                     engine.account().position == 1'000,
                 "入队不能提前改变已确认账户");

    StorageRecord request{};
    checks.check(requests.pop(request), "存储端可读取准备记录");
    checks.check(request.sequence == 1 && request.order.id == 1 &&
                     request.order.side == Side::Buy &&
                     request.order.quantity == 100 &&
                     request.order.limit_price == 20 * money_scale &&
                     request.account.cash == 10'000 * money_scale &&
                     request.account.reserved_cash == 2'010 * money_scale &&
                     request.purpose == RecordPurpose::PrepareSubmit,
                 "准备记录包含同一笔订单及对应账户预留");

    checks.check(engine.place(limits, 2, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::Busy,
                 "即使存储已取走请求，未确认前也不能接第二单");
    checks.check(!requests.pop(request), "拒绝第二单不产生额外保存请求");
  }

  {
    StorageRequestsQueue requests;
    Engine engine(requests, initial_state());
    const auto rejected = engine.place(limits, 1, Side::Buy, 101, 20 * money_scale);
    checks.check(rejected.error == PlaceError::PreparationRejected &&
                     rejected.prepare_error == PrepareError::QuantityStep,
                 "交易核心保留下层的具体拒绝原因");
    checks.check(!engine.has_active_order() && !engine.awaiting_storage() &&
                     !engine.halted(),
                 "普通风控拒绝不占用订单、不暂停系统");
    StorageRecord request{};
    checks.check(!requests.pop(request), "风控拒绝不会产生保存请求");
    checks.check(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::None,
                 "纠正未接受的请求后可使用同一订单编号");
  }

  {
    StorageRequestsQueue requests;
    // 人工制造队列拥塞，验证失败路径；不是正常生产队列的初始化方式。
    StorageRecord filler{};
    filler.sequence = 999;
    for (int i = 0; i < 16; ++i) {
      checks.check(requests.push(filler), "填充存储队列");
    }
    Engine engine(requests, initial_state());
    checks.check(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::StorageQueueFull,
                 "队列满时明确返回未入队");
    checks.check(!engine.has_active_order() && !engine.awaiting_storage() &&
                     !engine.halted() && engine.account().reserved_cash == 0,
                 "确定未入队时归还订单并保持原账户");
    StorageRecord request{};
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
    auto checkpoint = initial_state();
    checkpoint.sequence = 41;
    checkpoint.order.id = 7;
    checkpoint.order.quantity = 100;
    checkpoint.order.limit_price = 20 * money_scale;
    checkpoint.order.done = true;
    Engine engine(requests, checkpoint);
    checks.check(engine.place(limits, 7, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::InvalidOrderId,
                 "不能复用最近已提交的订单编号");
    checks.check(engine.place(limits, 8, Side::Sell, 300, 20 * money_scale).error ==
                     PlaceError::None,
                 "可从已核对的空闲记录继续准备订单");
    StorageRecord request{};
    checks.check(requests.pop(request) && request.sequence == 42 &&
                     request.account.available_position == 500 &&
                     request.account.reserved_position == 300 &&
                     request.account.reserved_cash == 10 * money_scale,
                 "序号延续且卖出候选状态正确");
  }

  {
    StorageRequestsQueue requests;
    auto checkpoint = initial_state();
    checkpoint.sequence = std::numeric_limits<std::int64_t>::max();
    Engine engine(requests, checkpoint);
    checks.check(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::SequenceExhausted && engine.halted(),
                 "序号耗尽时暂停，避免整数回绕");
    checks.check(engine.place(limits, 2, Side::Buy, 100, 20 * money_scale).error ==
                     PlaceError::Halted,
                 "暂停后不能继续接新单");
    StorageRecord request{};
    checks.check(!requests.pop(request) && !engine.has_active_order(),
                 "序号耗尽不产生半个请求");
  }

  {
    StorageRequestsQueue requests;
    auto bad = initial_state();
    bad.account.cash = -1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, bad); },
                                   "非法现金不能通过启动检查");
    bad = initial_state();
    bad.account.reserved_cash = 1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, bad); },
                                   "已有资金预留不能走空闲入口");
    bad = initial_state();
    bad.account.reserved_position = 1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, bad); },
                                   "已有持仓预留不能走空闲入口");
    bad = initial_state();
    bad.order.id = 1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, bad); },
                                   "未完成订单不能被当成空闲状态");
    bad = initial_state();
    bad.purpose = RecordPurpose::PrepareSubmit;
    checks.rejects_invalid_argument([&] { Engine engine(requests, bad); },
                                   "准备提交记录需要恢复处理");
    bad = initial_state();
    bad.sequence = -1;
    checks.rejects_invalid_argument([&] { Engine engine(requests, bad); },
                                   "负数存储序号不能用于启动");
  }

  return checks.finish();
}
