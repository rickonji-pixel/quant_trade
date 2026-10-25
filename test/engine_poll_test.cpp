#include "engine.h"
#include "broker_test_support.h"
#include "storage_worker.h"
#include "test_support.h"

#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace {
using namespace std::chrono_literals;
using Clock = Engine::Clock;
using Halt = EngineHaltReason;
using Submit = BrokerSubmitStatus;
const auto start = Clock::time_point{10s};
const OrderLimits limits{1'000, 2'000, 100, 100, 10 * money_scale};
StorageSnapshot initial(std::int64_t sequence = 0) {
  return {sequence, {10'000 * money_scale, 0, 1'000, 800, 0}, {}, StoragePurpose::StateUpdate};
}
struct Fixture {
  StorageRequestsQueue requests;
  StorageAcksQueue acks;
  RecordingBroker broker;
  Engine engine{requests, acks, broker, initial(), {100ms, 50ms}};
};
void require(bool passed) {
  if (!passed) throw std::runtime_error("test setup failed");
}
void place(Fixture &f) {
  require(f.engine.place(limits, 1, Side::Buy, 100, 20 * money_scale, start).error == PlaceError::None);
}

void test_poll(TestChecks &checks) {
  {
    Fixture f;
    place(f);
    StorageSnapshot request{};
    checks.check(f.requests.pop(request) && request.sequence == 1 &&
        request.purpose == StoragePurpose::PrepareSubmit,
        "place 只产生存储请求，没有直接提交券商");
    checks.check(!f.engine.poll(start + 1ms) && f.broker.get_call_count() == 0 &&
        f.engine.get_account().reserved_cash == 0, "没有保存确认时不改变正式预留、不调用券商接口");
    require(f.acks.push({1, 0}));
    checks.check(f.engine.poll(start + 2ms) && f.broker.get_submitted_count() == 1 &&
        f.broker.get_last_order() && f.broker.get_last_order()->id == 1 &&
        f.broker.get_last_order()->quantity == 100 &&
        f.broker.get_last_order()->limit_price == 20 * money_scale &&
        f.broker.get_last_order()->side == Side::Buy,
        "保存成功后直接提交准确的订单");
    checks.check(f.broker.get_last_thread_id() == std::this_thread::get_id(),
        "券商接口在调用 poll 的同一线程执行，没有额外发送线程");
    checks.check(!f.engine.get_pending_broker_order() &&
        f.engine.get_account().reserved_cash == 2'010 * money_scale &&
        f.engine.get_has_active_order(), "接口接管后清待发标记，但订单和账户预留仍保留");
    require(f.acks.push({1, 0}));
    checks.check(!f.engine.poll(start + 3ms) && f.broker.get_call_count() == 1 &&
        !f.engine.get_halted(), "重复回执及后续轮询都不重复调用提交接口");
    checks.check(f.engine.place(limits, 2, Side::Buy, 100, 20 * money_scale, start + 4ms).error ==
        PlaceError::None, "接口接管后原单继续保留，另一个槽位接受下一单");
  }
  for (const StorageAck bad : {StorageAck{1, 5}, StorageAck{2, 0}, StorageAck{-1, 0}}) {
    Fixture f;
    place(f);
    require(f.acks.push(bad));
    checks.check(!f.engine.poll(start + 1ms) && f.engine.get_halted() &&
        f.broker.get_call_count() == 0, "失败或错配保存回执暂停，不调用券商");
    checks.check(f.engine.get_account().reserved_cash == 0 &&
        f.engine.get_halt_reason() == (bad.sequence == 1 ? Halt::StorageFailed : Halt::UnexpectedStorageAck),
        "只有一套暂停状态，保留具体原因和原正式账户");
  }
  {
    Fixture f;
    place(f);
    require(f.acks.push({0, 0}));
    checks.check(!f.engine.poll(start + 99ms) && !f.engine.get_halted(),
        "旧保存回执不结束当前保存等待");
    require(f.acks.push({1, 0}));
    checks.check(!f.engine.poll(start + 100ms) && f.engine.get_halt_reason() == Halt::StorageTimeout,
        "恰好到保存期限时暂停，不因已在队列中的迟到成功发单");
    checks.check(!f.engine.poll(start + 101ms) && f.broker.get_call_count() == 0 &&
        f.engine.place(limits, 2, Side::Buy, 100, 20 * money_scale, start + 102ms).error ==
          PlaceError::Halted, "超时后统一拒绝新单和自动提交");
    StorageAck preserved{};
    checks.check(f.acks.pop(preserved) && preserved.sequence == 1,
        "暂停后未消费的回执保留供核对");
  }
  {
    Fixture f;
    place(f);
    checks.check(f.engine.place(limits, 2, Side::Buy, 100, 20 * money_scale, start + 99ms).error ==
        PlaceError::None, "保存等待期间新编号订单可被接受");
    checks.check(!f.engine.poll(start + 100ms) && f.engine.get_halt_reason() == Halt::StorageTimeout,
        "后来接受的新请求不能延后较早请求的超时");
  }
  {
    Fixture f;
    place(f);
    checks.check(f.engine.on_storage_ack({1, 0}, start + 100ms) == StorageAckError::Halted &&
        f.engine.get_halt_reason() == Halt::StorageTimeout && f.broker.get_call_count() == 0,
        "直接调用同线程的确认处理入口也不能绕过超时保护");
  }
  {
    Fixture f;
    place(f);
    f.broker.set_result({Submit::RetryLater, 17});
    require(f.acks.push({1, 0}));
    checks.check(!f.engine.poll(start + 1ms) && !f.engine.get_halted() &&
        f.engine.get_pending_broker_order() && f.engine.get_pending_broker_order()->id == 1 &&
        f.broker.get_call_count() == 1, "接口明确未接管且暂忙时保留活动订单，每轮只尝试一次");
    require(f.acks.push({1, 0}));
    checks.check(!f.engine.poll(start + 2ms) && f.broker.get_call_count() == 2 &&
        f.engine.get_last_broker_submit_result()->error_code == 17,
        "重试使用同一订单，保留接口诊断码");
    f.broker.set_result({Submit::Submitted, 0});
    checks.check(f.engine.poll(start + 3ms) && f.broker.get_submitted_count() == 1 &&
        f.broker.get_last_order()->id == 1, "恢复可提交后下一轮直接提交原订单");
    checks.check(!f.engine.poll(start + 4ms) && f.broker.get_call_count() == 3,
        "接管成功后不重复尝试");
  }
  {
    Fixture f;
    place(f);
    f.broker.set_result({Submit::RetryLater, 17});
    require(f.acks.push({1, 0}));
    require(!f.engine.poll(start + 1ms));
    require(f.acks.push({1, 0}));
    require(!f.engine.poll(start + 50ms));
    f.broker.set_result({Submit::Submitted, 0});
    checks.check(!f.engine.poll(start + 51ms) && f.engine.get_halt_reason() == Halt::BrokerSubmitTimeout &&
        f.broker.get_call_count() == 2, "重复回执不推迟发送期限，到期不再调用提交接口");
    checks.check(f.engine.get_pending_broker_order() &&
        f.engine.get_account().reserved_cash == 2'010 * money_scale,
        "确定未接管的超时也保留已保存的预留，不能直接释放资金");
  }
  for (const auto status : {Submit::Rejected, Submit::Unknown, static_cast<Submit>(255)}) {
    Fixture f;
    place(f);
    f.broker.set_result({status, 91});
    require(f.acks.push({1, 0}));
    checks.check(!f.engine.poll(start + 1ms) && f.engine.get_halted() &&
        f.engine.get_halt_reason() == (status == Submit::Rejected ? Halt::BrokerRejected : Halt::BrokerOutcomeUnknown),
        "明确拒绝、结果未知或非法状态都暂停，不能自动重发");
    checks.check(f.engine.get_has_active_order() && f.engine.get_pending_broker_order() &&
        f.engine.get_account().reserved_cash == 2'010 * money_scale &&
        f.engine.get_last_broker_submit_result()->error_code == 91,
        "失败或未知保留活动订单、预留和接口错误码");
    f.broker.set_result({Submit::Submitted, 0});
    require(f.acks.push({1, 0}));
    checks.check(!f.engine.poll(start + 2ms) && f.broker.get_call_count() == 1 &&
        f.engine.place(limits, 2, Side::Buy, 100, 20 * money_scale, start + 3ms).error == PlaceError::Halted,
        "后续接口恢复和重复确认都不能解除暂停或产生第二次发送");
  }
  {
    Fixture f;
    place(f);
    require(f.acks.push({1, 0}));
    require(f.acks.push({2, 0}));
    checks.check(!f.engine.poll(start + 1ms) && f.engine.get_halted() &&
        f.broker.get_call_count() == 0 && f.engine.get_pending_broker_order(),
        "同一轮先成功后发现异常回执，停止提交并保留准备好的订单");
  }
  for (const bool after_ack : {false, true}) {
    Fixture f;
    place(f);
    require(f.acks.push({1, 0}));
    if (after_ack) {
      f.broker.set_result({Submit::RetryLater, 17});
      require(!f.engine.poll(start + 1ms));
    }
    const auto count = f.broker.get_call_count();
    f.engine.stop();
    checks.check(!f.engine.poll(start + 2ms) && f.engine.get_halt_reason() == Halt::Stopped &&
        f.broker.get_call_count() == count, "主动停止后不再消费确认或尝试待发订单");
  }
  {
    Fixture f;
    place(f);
    checks.check(!f.engine.poll(start - 1ms) && f.engine.get_halt_reason() == Halt::ClockWentBackwards,
        "拒绝测试注入的倒退时间");
  }
  {
    Fixture f;
    for (int i = 0; i < 16; ++i) require(f.requests.push(initial()));
    checks.check(f.engine.place(limits, 1, Side::Buy, 100, 20 * money_scale, start).error ==
        PlaceError::StorageQueueFull, "存储请求未发布时明确返回队列满");
    checks.check(!f.engine.poll(start + 1s) && !f.engine.get_halted(),
        "没有成功入队的请求不会留下超时计时");
  }
  {
    StorageRequestsQueue requests;
    StorageAcksQueue acks;
    RecordingBroker broker;
    Engine engine(requests, acks, broker, initial(41), {100ms, 50ms});
    require(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale, start).error == PlaceError::None);
    checks.check(!engine.poll(start + 100ms) && engine.get_halt_reason() == Halt::StorageTimeout,
        "直接使用 Engine 待确认记录中的真实序号处理超时");
    checks.rejects_invalid_argument([&] { Engine e(requests, acks, broker, initial(), {0ms, 1ms}); },
        "保存超时必须为正数");
    checks.rejects_invalid_argument([&] { Engine e(requests, acks, broker, initial(), {1ms, -1ms}); },
        "提交重试超时必须为正数");
  }
}

class TemporaryDirectory {
public:
  TemporaryDirectory() {
    auto pattern = (std::filesystem::temp_directory_path() / "quant-engine-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    if (!mkdtemp(name.data())) throw std::runtime_error("mkdtemp failed");
    path = name.data();
  }
  ~TemporaryDirectory() {
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
  std::filesystem::path path;
};
template<class Predicate>
void wait_until(Predicate predicate) {
  const auto deadline = Clock::now() + 10s;
  while (!predicate()) {
    if (Clock::now() >= deadline) throw std::runtime_error("test deadline exceeded");
    std::this_thread::sleep_for(50us);
  }
}

void test_real_storage(TestChecks &checks) {
  TemporaryDirectory directory;
  const auto path = (directory.path / "orders.db").string();
  { SqliteStorage storage(path); require(storage.save(initial()).error_code == 0); }
  StorageRequestsQueue requests;
  StorageAcksQueue acks;
  RecordingBroker broker;
  StorageWorker worker(requests, acks, path);
  require(worker.get_startup_snapshot().has_value());
  Engine engine(requests, acks, broker, *worker.get_startup_snapshot(), {5s, 5s});
  require(engine.place(limits, 1, Side::Buy, 100, 20 * money_scale).error == PlaceError::None);
  bool submitted = false;
  wait_until([&] {
    submitted = engine.poll();
    return submitted || engine.get_halted() || worker.get_finished();
  });
  checks.check(submitted && broker.get_submitted_count() == 1 && broker.get_last_order() &&
      broker.get_last_order()->id == 1, "真实存储线程保存成功后 Engine 直接调用券商替身");
  checks.check(broker.get_last_thread_id() == std::this_thread::get_id(),
      "真实存储集成中，确认处理与券商调用仍在同一线程");
  {
    SqliteStorage observer(path);
    const auto saved = observer.get_latest();
    checks.check(saved && broker.get_last_order() && saved->sequence == 1 &&
        saved->order.id == broker.get_last_order()->id &&
        saved->account.reserved_cash == 2'010 * money_scale,
        "调用券商时同一笔准备记录已在真实数据库提交");
  }
  checks.check(!engine.poll() && broker.get_call_count() == 1, "真实集成路径只提交一次");
  engine.stop();
  worker.close_requests();
  wait_until([&] { return worker.get_finished(); });
  checks.check(worker.join().reason == StorageWorkerExitReason::Drained,
      "保存与确认已经处理完，存储线程正常排空退出");
}
} // namespace

int main() {
  TestChecks checks;
  try {
    test_poll(checks);
    test_real_storage(checks);
  } catch (const std::exception &error) {
    std::cerr << "测试异常：" << error.what() << '\n';
    checks.check(false, "测试必须正常完成");
  }
  return checks.finish();
}
