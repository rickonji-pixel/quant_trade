#include "engine.h"
#include "broker_test_support.h"
#include "storage_worker.h"
#include "test_support.h"
#include <sqlite3.h>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>
#include <unistd.h>

namespace {
thread_local bool watch_allocations = false;
thread_local std::size_t allocation_count = 0;
thread_local std::size_t deallocation_count = 0;
}
void* operator new(std::size_t size) {
  if (watch_allocations) ++allocation_count;
  if (auto* memory = std::malloc(size ? size : 1)) return memory;
  throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept {
  if (memory && watch_allocations) ++deallocation_count;
  std::free(memory);
}
void operator delete[](void* memory) noexcept { ::operator delete(memory); }

namespace {
using namespace std::chrono_literals;
using Clock = Engine::Clock;
using Error = OrderReportError;
using Halt = EngineHaltReason;
const auto now = Clock::time_point{10s};
const OrderLimits limits{1000,2000,100,100,10*money_scale};
StorageSnapshot initial() { return {0,{10000*money_scale,0,1000,800,0},{},StoragePurpose::StateUpdate}; }
void require(bool ok) { if (!ok) throw std::runtime_error("order-report test setup failed"); }
bool same(const AccountState& a, const AccountState& b) {
  return std::tie(a.cash,a.reserved_cash,a.position,a.available_position,a.reserved_position) ==
         std::tie(b.cash,b.reserved_cash,b.position,b.available_position,b.reserved_position);
}
BrokerOrderReport broker_report(std::int64_t id, std::int64_t qty, std::int64_t amount,
                   std::int64_t fee, bool done=false) {
  return {id,qty,amount*money_scale,fee*money_scale,done};
}
struct Fixture {
  StorageRequestsQueue requests;
  StorageAcksQueue acks;
  RecordingBroker broker;
  Engine engine;
  explicit Fixture(EngineOptions options={100ms,50ms}, StorageSnapshot checkpoint=initial())
      : engine(requests,acks,broker,checkpoint,options) {}
  void place(std::int64_t id, Side side=Side::Buy) {
    require(engine.place(limits,id,side,100,20*money_scale,now).error==PlaceError::None);
  }
  StorageSnapshot take_request() { StorageSnapshot storage_snapshot{}; require(requests.pop(storage_snapshot)); return storage_snapshot; }
  void confirm(const StorageSnapshot& storage_snapshot) {
    require(engine.on_storage_ack({storage_snapshot.sequence,0},now)==StorageAckError::None);
  }
  void submit(std::int64_t id, Side side=Side::Buy) {
    place(id,side); confirm(take_request()); require(engine.poll(now));
  }
};

void test_interleaving(TestChecks& checks) {
  Fixture f;
  f.submit(1); f.submit(2);
  checks.check(f.engine.on_order_report(broker_report(1,40,780,2),now).error==Error::None,
               "部分成交入队后立即更新工作账户");
  const auto partial = f.take_request();
  checks.check(partial.purpose==StoragePurpose::ReportAccounting && partial.sequence==3 &&
    same(f.engine.get_working_account(),{9218*money_scale,3218*money_scale,1040,800,0}) &&
    f.engine.get_order(1)->reserved_cash==1208*money_scale &&
    f.engine.get_pending_buy_quantity()==160,
    "只扣本次实际成交款与费用，另一个买单的2010元预留保持不变");
  checks.check(f.engine.on_order_report(broker_report(1,40,780,2),now).error==Error::Duplicate &&
    f.engine.get_last_requested_sequence()==3,"保存确认前重复回报也不重复记账和占用序号");
  require(f.engine.on_order_report(broker_report(1,100,1980,5,true),now).error==Error::None);
  const auto terminal = f.take_request();
  const auto latest = f.engine.get_working_account();
  checks.check(same(latest,{8015*money_scale,2010*money_scale,1100,800,0}) &&
    f.engine.get_order(1)->phase==OrderPhase::AwaitingFinalStorage &&
    f.engine.get_active_order_count()==2 && f.engine.get_pending_buy_quantity()==100,
    "终态已入队：工作预留释放，但槽位仍等待保存确认");
  f.place(3);
  const auto prepared3 = f.take_request();
  f.confirm(partial);
  checks.check(same(f.engine.get_account(),partial.account) &&
    f.engine.get_order(1)->order.filled_quantity==100 &&
    f.engine.get_working_account().reserved_cash==4020*money_scale,
    "较早的部分成交确认不覆盖新的终态和第三单预留");
  f.confirm(terminal);
  checks.check(!f.engine.get_order(1) && f.engine.get_completed_order(1)->done &&
    f.engine.get_order(2) && f.engine.get_order(3) && f.engine.get_active_order_count()==2,
    "终态保存确认后仅回收自己的槽位与索引");
  f.place(4); // 常见空闲栈会复用第一笔槽位，迟到回报不能污染第四笔。
  const auto sequence = f.engine.get_last_requested_sequence();
  checks.check(f.engine.on_order_report(broker_report(1,100,1980,5,true),now).error==Error::Duplicate &&
    f.engine.get_order(4)->order.filled_quantity==0 && f.engine.get_last_requested_sequence()==sequence,
    "旧终态重复回报通过近期缓存核对，不会作用于复用槽位的新订单");
  f.confirm(prepared3); require(f.engine.poll(now));
  checks.check(f.broker.get_submitted_count()==3 && f.broker.get_last_order()->id==3,
    "成交释放资源后的新单也必须等自己的准备记录保存成功才发送");
}

void test_sell_cancel_and_fees(TestChecks& checks) {
  Fixture f;
  f.submit(1,Side::Sell); f.submit(2,Side::Sell);
  require(f.engine.on_order_report(broker_report(1,40,820,2),now).error==Error::None);
  f.confirm(f.take_request());
  require(f.engine.on_order_report(broker_report(1,40,820,2,true),now).error==Error::None);
  const auto final = f.take_request();
  checks.check(same(f.engine.get_working_account(),{10818*money_scale,10*money_scale,960,660,100}) &&
    f.engine.get_order(2)->reserved_position==100,
    "两笔卖单：A成40撤60，只归还60股，保留B的100股与费用");
  f.confirm(final);
  require(f.engine.on_order_report(broker_report(2,0,0,0,true),now).error==Error::None);
  f.confirm(f.take_request());
  checks.check(same(f.engine.get_account(),{10818*money_scale,0,960,760,0}) &&
    f.engine.get_active_order_count()==0,"无成交拒单也走终态路径，释放本单全部预留");
  Fixture buy;
  buy.submit(1);
  require(buy.engine.on_order_report(broker_report(1,100,1980,5),now).error==Error::None);
  buy.confirm(buy.take_request());
  checks.check(buy.engine.get_order(1)->reserved_cash==5*money_scale &&
    buy.engine.get_order(1)->phase==OrderPhase::Submitted && buy.engine.get_pending_buy_quantity()==0,
    "数量全成但费用未最终确认：保留5元，不提前释放槽位");
  require(buy.engine.on_order_report(broker_report(1,100,1980,6,true),now).error==Error::None);
  buy.confirm(buy.take_request());
  checks.check(buy.engine.get_account().cash==8014*money_scale && buy.engine.get_active_order_count()==0,
    "最终费用只补扣1元，确认保存后回收订单");
}

void test_storage_backpressure(TestChecks& checks) {
  Fixture f;
  f.submit(1);
  const OrderLimits cheap{1000,2000,1,1,0};
  for (int i=2;i<=17;++i) {
    require(f.engine.place(cheap,i,Side::Buy,1,money_scale,now).error==PlaceError::None);
  }
  const auto before = f.engine.get_working_account();
  const auto result = f.engine.on_order_report(broker_report(1,40,780,2),now);
  checks.check(result.error==Error::Deferred && f.engine.get_has_deferred_broker_report() &&
    same(before,f.engine.get_working_account()) && f.engine.get_pending_storage_count()==16,
    "存储队列满：撤回未发布记录，保留成交回报，不假装成交不存在");
  checks.check(f.engine.place(cheap,18,Side::Buy,1,money_scale,now).error==PlaceError::ReportBackpressure &&
    f.engine.on_order_report(broker_report(1,100,1980,5,true),now).error==Error::RetryLater,
    "待处理回报阻止接新单，第二条回报明确由调用者保留");
  const auto prepared2 = f.take_request();
  f.confirm(prepared2);
  const auto prepared3 = f.take_request();
  // 把跨线程队列再填满，确认已有待发订单仍被阻止。
  require(f.requests.push(prepared2)); require(f.requests.push(prepared3));
  checks.check(!f.engine.poll(now) && f.broker.get_call_count()==1 &&
    f.engine.get_has_deferred_broker_report(),"回报尚未入队时禁止发送已准备订单");
  // 两条重复占位仅测试队列容量；清空后按原序确认真实准备记录。
  StorageSnapshot ignored{}; while(f.requests.pop(ignored)) {}
  (void)f.engine.poll(now);
  const auto saved_report = f.take_request();
  checks.check(!f.engine.get_has_deferred_broker_report() && saved_report.sequence==18 &&
    saved_report.order.filled_quantity==40 &&
    f.engine.get_working_account().cash==9218*money_scale && f.broker.get_call_count()==2,
    "腾出位置后poll自动重试原回报一次，成功入队后恢复待发流程");
  for (int sequence=3;sequence<=17;++sequence) {
    require(f.engine.on_storage_ack({sequence,0},now)==StorageAckError::None);
  }
  f.confirm(saved_report);
  checks.check(f.engine.get_account().cash==9218*money_scale && !f.engine.get_halted(),
    "重试后保存序号没有缺口，全部旧回执可按序提交");

  Fixture local;
  local.submit(1);
  // 同一笔订单64条费用回报填满本地待保存队列，跨线程请求都已被取走。
  for (int fee=1;fee<=64;++fee) {
    require(local.engine.on_order_report({1,0,0,fee,false},now).error==Error::None);
    (void)local.take_request();
  }
  checks.check(local.engine.on_order_report({1,0,0,65,false},now).error==Error::Deferred &&
    local.engine.get_pending_storage_count()==64,"同一单很多回报也受本地容量限制，满时保留而非丢弃");
  require(local.engine.on_storage_ack({2,0},now)==StorageAckError::None);
  (void)local.engine.poll(now);
  checks.check(!local.engine.get_has_deferred_broker_report() && local.engine.get_order(1)->order.fee==65 &&
    local.engine.get_pending_storage_count()==64,"本地腾出一个位置即可重试，不会重复扣费用");
}

void test_failures(TestChecks& checks) {
  for (const auto malformed : {broker_report(1,40,780,11),broker_report(99,40,780,2),broker_report(1,101,2000,2)}) {
    Fixture f; f.submit(1);
    const auto before=f.engine.get_working_account();
    const auto result=f.engine.on_order_report(malformed,now);
    checks.check(result.error!=Error::None && f.engine.get_halted() &&
      f.engine.get_last_unapplied_broker_report()->order_id==malformed.order_id &&
      same(before,f.engine.get_working_account()) && f.engine.get_order(1),
      "费用超额、未知编号、超量回报保留原文并暂停，不能丢弃继续交易");
  }
  {
    Fixture f; f.place(1);
    checks.check(f.engine.on_order_report(broker_report(1,0,0,0,true),now).error==Error::InvalidOrderState &&
      f.engine.get_halted(),"尚未提交的订单收到回报时暂停核对");
  }
  {
    Fixture f; f.submit(1);
    require(f.engine.on_order_report(broker_report(1,40,780,2),now).error==Error::None);
    checks.check(f.engine.on_order_report(broker_report(1,20,390,1),now).update_error==ReportUpdateError::CumulativeRegression &&
      f.engine.get_order(1)->order.filled_quantity==40,"累计值倒退不自动覆盖较新成交");
  }
  for (bool timeout : {false,true}) {
    Fixture f; f.submit(1);
    require(f.engine.on_order_report(broker_report(1,0,0,0,true),now).error==Error::None);
    const auto final=f.take_request();
    if(timeout) (void)f.engine.poll(now+100ms);
    else (void)f.engine.on_storage_ack({final.sequence,5},now);
    checks.check(f.engine.get_halted() && f.engine.get_order(1)->phase==OrderPhase::AwaitingFinalStorage &&
      !f.engine.get_completed_order(1) && f.engine.get_pending_storage_count()==1 &&
      f.engine.get_committed_sequence()==1,"终态保存失败/超时仍保留槽位、候选和已确认旧快照");
  }
  {
    Fixture f; f.submit(1);
    require(f.engine.on_order_report(broker_report(1,100,1980,5,true),now).error==Error::None);
    f.confirm(f.take_request());
    checks.check(f.engine.on_order_report(broker_report(1,100,1980,6,true),now).update_error==ReportUpdateError::OrderAlreadyDone &&
      f.engine.get_last_unapplied_broker_report()->cumulative_fee==6*money_scale,
      "终态后不同费用不是重复回报，必须暂停核对");
  }
  {
    auto checkpoint=initial(); checkpoint.sequence=std::numeric_limits<std::int64_t>::max()-1;
    Fixture f({100ms,50ms},checkpoint); f.submit(1);
    checks.check(f.engine.on_order_report(broker_report(1,40,780,2),now).error==Error::SequenceExhausted &&
      f.engine.get_last_unapplied_broker_report()->cumulative_filled_quantity==40,
      "保存序号耗尽时保留真实回报，不能溢出或忽略");
  }
  {
    Fixture f;
    for(int id=1;id<=65;++id) {
      f.submit(id);
      require(f.engine.on_order_report(broker_report(id,0,0,0,true),now).error==Error::None);
      f.confirm(f.take_request());
    }
    checks.check(!f.engine.get_completed_order(1) && f.engine.get_completed_order(65) &&
      f.engine.on_order_report(broker_report(1,0,0,0,true),now).error==Error::UnknownOrder,
      "近期缓存有界：淘汰的旧回报要求历史核对，不把所有旧编号当成重复");
  }
  {
    auto options=EngineOptions{};
    options.bought_position_availability=static_cast<BoughtPositionAvailability>(7);
    checks.rejects_invalid_argument([&]{Fixture f(options);},"启动时拒绝未知的买入可卖规则");
  }
}

void test_no_cpp_heap(TestChecks& checks) {
  Fixture f;
  allocation_count=0; deallocation_count=0; watch_allocations=true;
  const auto placed=f.engine.place(limits,1,Side::Buy,100,20*money_scale,now);
  StorageSnapshot storage_snapshot{}; bool ok=f.requests.pop(storage_snapshot);
  ok=ok && f.engine.on_storage_ack({storage_snapshot.sequence,0},now)==StorageAckError::None;
  ok=f.engine.poll(now) && ok;
  const auto partial=f.engine.on_order_report(broker_report(1,40,780,2),now);
  ok=f.requests.pop(storage_snapshot) && ok;
  ok=ok && f.engine.on_storage_ack({storage_snapshot.sequence,0},now)==StorageAckError::None;
  const auto final=f.engine.on_order_report(broker_report(1,40,780,2,true),now);
  ok=f.requests.pop(storage_snapshot) && ok;
  ok=ok && f.engine.on_storage_ack({storage_snapshot.sequence,0},now)==StorageAckError::None;
  const auto duplicate=f.engine.on_order_report(broker_report(1,40,780,2,true),now);
  watch_allocations=false;
  checks.check(ok && placed.error==PlaceError::None && partial.error==Error::None &&
    final.error==Error::None && duplicate.error==Error::Duplicate &&
    allocation_count==0 && deallocation_count==0,
    "受监测的准备/部分成交/终态/迟到重复路径没有调用普通C++ new/delete");
}

class TemporaryDirectory {
 public:
  TemporaryDirectory() {
    auto pattern=(std::filesystem::temp_directory_path()/"quant-reports-test-XXXXXX").string();
    std::vector<char> name(pattern.begin(),pattern.end()); name.push_back('\0');
    if(!mkdtemp(name.data())) throw std::runtime_error("mkdtemp failed");
    path=name.data();
  }
  ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path,ignored); }
  std::filesystem::path path;
};
void test_real_storage(TestChecks& checks) {
  TemporaryDirectory directory; const auto path=(directory.path/"orders.db").string();
  { SqliteStorage store(path); require(store.save(initial()).error_code==0); }
  StorageRequestsQueue requests; StorageAcksQueue acks; RecordingBroker broker;
  StorageWorker worker(requests,acks,path);
  Engine engine(requests,acks,broker,*worker.get_startup_snapshot(),{5s,5s});
  const auto deadline=Clock::now()+10s;
  auto until=[&](auto predicate) {
    while(!predicate()) {
      (void)engine.poll();
      if(engine.get_halted() || Clock::now()>=deadline) throw std::runtime_error("real report integration failed");
      std::this_thread::sleep_for(50us);
    }
  };
  require(engine.place(limits,1,Side::Buy,100,20*money_scale).error==PlaceError::None);
  require(engine.place(limits,2,Side::Sell,100,20*money_scale).error==PlaceError::None);
  until([&]{return broker.get_submitted_count()==2;});
  require(engine.on_order_report(broker_report(1,40,780,2)).error==Error::None);
  require(engine.on_order_report(broker_report(2,40,820,2)).error==Error::None);
  require(engine.on_order_report(broker_report(1,100,1980,5,true)).error==Error::None);
  require(engine.on_order_report(broker_report(2,40,820,2,true)).error==Error::None);
  until([&]{return engine.get_active_order_count()==0;});
  checks.check(same(engine.get_account(),{8833*money_scale,0,1060,760,0}) &&
    engine.get_committed_sequence()==6 && engine.get_pending_storage_count()==0,
    "真实存储线程依次保存两笔准备和四笔回报，资金持仓及终态回收一致");
  worker.close_requests(); until([&]{return worker.get_finished();});
  require(worker.join().reason==StorageWorkerExitReason::Drained);
  {
    SqliteStorage reopened(path); const auto latest=reopened.get_latest();
    checks.check(latest && latest->purpose==StoragePurpose::ReportAccounting &&
      latest->sequence==6 && same(latest->account,engine.get_account()),
      "重开数据库可解码新的回报记录类型，最终快照一致");
    require(latest.has_value());
    checks.check(reopened.save(*latest).error_code==0,"同序号相同回报持久化幂等");
    checks.rejects_invalid_argument([&]{Engine invalid(requests,acks,broker,*latest);},
      "最后一行终态记录不能冒充已完成重启核对的空闲检查点");
  }
  sqlite3* db=nullptr; require(sqlite3_open_v2(path.c_str(),&db,SQLITE_OPEN_READONLY,nullptr)==SQLITE_OK);
  sqlite3_stmt* stmt=nullptr;
  require(sqlite3_prepare_v2(db,"SELECT sequence,order_id,purpose FROM records ORDER BY sequence",-1,&stmt,nullptr)==SQLITE_OK);
  int count=0; bool consistent=true;
  const int expected_ids[]{0,1,2,1,2,1,2};
  while(sqlite3_step(stmt)==SQLITE_ROW) {
    consistent=consistent && count<7 && sqlite3_column_int64(stmt,0)==count &&
      sqlite3_column_int64(stmt,1)==expected_ids[count] &&
      sqlite3_column_int64(stmt,2)==(count==0 ? 0 : count<3 ? 1 : 2);
    ++count;
  }
  sqlite3_finalize(stmt); sqlite3_close(db);
  checks.check(consistent && count==7,"逐行核对序号、订单编号与记录目的，不能只查最后一行");
}
} // namespace

int main() {
  TestChecks checks;
  try {
    test_interleaving(checks); test_sell_cancel_and_fees(checks);
    test_storage_backpressure(checks); test_failures(checks);
    test_no_cpp_heap(checks); test_real_storage(checks);
  } catch(const std::exception& error) {
    watch_allocations=false;
    std::cerr<<error.what()<<'\n'; checks.check(false,"测试必须正常完成");
  }
  return checks.finish();
}
