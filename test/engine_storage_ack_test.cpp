#include "engine.h"
#include "broker_test_support.h"
#include "test_support.h"

namespace {
StorageSnapshot initial() {
  StorageSnapshot r{};
  r.account = {10'000 * money_scale, 0, 1'000, 800, 0};
  return r;
}
const OrderLimits limits{1'000, 2'000, 100, 100, 10 * money_scale};

bool place(Engine &engine, StorageRequestsQueue &requests, TestChecks &checks,
           Side side = Side::Buy) {
  const auto result = engine.place(limits, 1, side, 100, 20 * money_scale);
  StorageSnapshot storage_snapshot{};
  return checks.check(result.error == PlaceError::None && requests.pop(storage_snapshot) && storage_snapshot.sequence == 1,
                      "先建立一笔待确认的保存请求");
}
} // namespace

int main() {
  TestChecks checks;
  for (const auto side : {Side::Buy, Side::Sell}) {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    Engine engine(requests, acks, broker, initial());
    if (!place(engine, requests, checks, side)) continue;
    const auto result = engine.on_storage_ack({1, 0});
    checks.check(result == StorageAckError::None && engine.get_awaiting_broker_submission() && engine.get_pending_broker_order()->id == 1 &&
        engine.get_pending_broker_order()->side == side && engine.get_pending_broker_order()->quantity == 100 && engine.get_pending_broker_order()->limit_price == 20 * money_scale,
        "匹配成功回执提交状态并标记准确的待发订单");
    checks.check(!engine.get_awaiting_storage_ack() && engine.get_has_active_order() && !engine.get_halted(),
                 "保存成功结束等待，但订单仍在处理中");
    checks.check(engine.get_account().reserved_cash == (side == Side::Buy ? 2'010 : 10) * money_scale &&
        engine.get_account().reserved_position == (side == Side::Sell ? 100 : 0) &&
        engine.get_account().available_position == (side == Side::Sell ? 700 : 800),
        "确认成功后候选账户才正式生效");
    const auto duplicate = engine.on_storage_ack({1, 0});
    checks.check(duplicate == StorageAckError::StaleAck && engine.get_awaiting_broker_submission() && !engine.get_halted(),
                 "重复成功回执不重复提交，原待发标记仍保留");
    checks.check(!engine.on_storage_timeout(1) && !engine.get_halted(), "保存成功后的陈旧超时不暂停系统");
    checks.check(engine.place(limits, 2, Side::Buy, 100, 20 * money_scale).error == PlaceError::None,
                 "第一笔尚未结束，也可用另一个槽位接新单");
  }
  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    Engine engine(requests, acks, broker, initial());
    place(engine, requests, checks);
    const auto old = engine.on_storage_ack({0, 0});
    checks.check(old == StorageAckError::StaleAck && !engine.get_awaiting_broker_submission() && engine.get_awaiting_storage_ack() && !engine.get_halted(),
                 "旧回执不会覆盖正在等待的新状态");
    checks.check((engine.on_storage_ack({1, 0}) == StorageAckError::None), "忽略旧回执后仍能处理正确回执");
  }
  for (const StorageAck ack : {StorageAck{1, 10}, StorageAck{2, 0}, StorageAck{-1, 0}}) {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    Engine engine(requests, acks, broker, initial());
    place(engine, requests, checks);
    const auto result = engine.on_storage_ack(ack);
    checks.check(result == (ack.sequence == 1 ? StorageAckError::StorageFailed : StorageAckError::UnexpectedAck) &&
        !engine.get_awaiting_broker_submission() && engine.get_halted() && engine.get_awaiting_storage_ack() && engine.get_has_active_order(),
        "存储失败或序号异常暂停，并保留待确认现场");
    checks.check(engine.get_account().reserved_cash == 0 && engine.get_account().cash == initial().account.cash,
                 "异常回执不能提交候选账户");
    const auto late = engine.on_storage_ack({1, 0});
    checks.check(late == StorageAckError::Halted && !engine.get_awaiting_broker_submission() && engine.get_awaiting_storage_ack(),
                 "暂停后即使收到迟到成功也不能自动发单");
    checks.check(engine.place(limits, 2, Side::Buy, 100, 20 * money_scale).error == PlaceError::Halted,
                 "暂停期间拒绝新单");
  }
  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    Engine engine(requests, acks, broker, initial());
    place(engine, requests, checks);
    checks.check(!engine.on_storage_timeout(2) && !engine.get_halted(), "其他序号的超时不能影响当前请求");
    checks.check(engine.on_storage_timeout(1) && engine.get_halted() && engine.get_awaiting_storage_ack() && engine.get_has_active_order(),
                 "匹配的超时保留状态并暂停");
    checks.check(!(engine.on_storage_ack({1, 0}) == StorageAckError::None) && engine.get_account().reserved_cash == 0,
                 "超时后迟到确认不能自动发单或提交状态");
  }
  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    Engine engine(requests, acks, broker, initial());
    checks.check(!engine.on_storage_timeout(1) && !engine.get_halted(), "没有待确认请求时超时无效");
    const auto unexpected = engine.on_storage_ack({1, 0});
    checks.check(unexpected == StorageAckError::UnexpectedAck && !engine.get_awaiting_broker_submission() && engine.get_halted(),
                 "没有待确认请求时收到新序号回执，应报协议异常");
  }
  return checks.finish();
}
