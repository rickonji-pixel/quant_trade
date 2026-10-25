#include "engine.h"
#include "broker_test_support.h"
#include "storage_worker.h"
#include "test_support.h"
#include <sqlite3.h>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace {
using namespace std::chrono_literals;
using Clock=Engine::Clock;
using Halt=EngineHaltReason;
using Submit=BrokerSubmitStatus;
const auto start=Clock::time_point{10s};
const OrderLimits limits{1000,2000,100,100,10*money_scale};
StorageSnapshot initial() { return {0,{10000*money_scale,0,1000,800,0},{},StoragePurpose::StateUpdate}; }
void require(bool ok) { if (!ok) throw std::runtime_error("multi-order test setup failed"); }
struct Fixture {
  StorageRequestsQueue requests;
  StorageAcksQueue acks;
  RecordingBroker broker;
  Engine engine;
  explicit Fixture(EngineOptions options={100ms,50ms}) : engine(requests,acks,broker,initial(),options) {}
  void place(std::int64_t id, Clock::time_point now=start) {
    require(engine.place(limits,id,Side::Buy,100,20*money_scale,now).error==PlaceError::None);
  }
};

void test_reservations(TestChecks &checks) {
  Fixture f;
  f.place(10); f.place(20);
  checks.check(f.engine.get_active_order_count()==2 && f.engine.get_pending_storage_count()==2 &&
    f.engine.get_account().reserved_cash==0 && f.engine.get_working_account().reserved_cash==4020*money_scale,
    "未收到任何确认时可接受两单；已确认账户与工作账户分开");
  checks.check(f.engine.get_order(10)->reserved_cash==2010*money_scale &&
    f.engine.get_order(20)->reserved_cash==2010*money_scale, "每笔订单单独保留自己的预留金额");
  const auto denied=f.engine.place(limits,30,Side::Buy,300,20*money_scale,start);
  checks.check(denied.error==PlaceError::PreparationRejected && denied.prepare_error==PrepareError::InsufficientCash,
    "新买单不能重复使用前面两笔尚未确认保存的预留资金");
  checks.check(f.engine.get_active_order_count()==2 && f.engine.get_last_requested_sequence()==2 &&
    f.engine.place(limits,20,Side::Buy,100,20*money_scale,start).error==PlaceError::InvalidOrderId,
    "风控拒绝不消耗序号；未保存的已接受订单编号也不能复用");
  StorageSnapshot a{},b{};
  require(f.requests.pop(a) && f.requests.pop(b));
  checks.check(a.sequence==1 && a.order.id==10 && a.account.reserved_cash==2010*money_scale &&
    b.sequence==2 && b.order.id==20 && b.account.reserved_cash==4020*money_scale,
    "保存记录按接受顺序累加预留，编号和序号分别关联");
  require(f.acks.push({1,0}));
  checks.check(f.engine.poll(start+1ms) && f.broker.get_call_count()==1 && f.broker.get_last_order()->id==10,
    "只收到第一笔确认时只提交第一笔");
  checks.check(f.engine.get_account().reserved_cash==2010*money_scale &&
    f.engine.get_working_account().reserved_cash==4020*money_scale &&
    f.engine.get_order(10)->phase==OrderPhase::Submitted && f.engine.get_order(20)->phase==OrderPhase::AwaitingStorage,
    "较早快照确认不抹掉后续订单的工作预留");
  f.place(30,start+2ms);
  require(f.acks.push({2,0}));
  require(f.engine.poll(start+3ms));
  checks.check(f.engine.get_account().reserved_cash==4020*money_scale &&
    f.engine.get_working_account().reserved_cash==6030*money_scale && f.broker.get_last_order()->id==20,
    "订单交错接受和确认时，两份账户各自正确推进");
  require(f.acks.push({3,0}));
  require(f.engine.poll(start+4ms));
  checks.check(f.engine.get_account().reserved_cash==6030*money_scale &&
    f.engine.get_pending_storage_count()==0 && f.engine.get_pending_broker_count()==0 &&
    f.engine.get_active_order_count()==3, "三笔均提交后预留和活动槽位仍保留，等待成交处理");
  require(f.acks.push({1,0})); require(f.acks.push({3,0}));
  checks.check(!f.engine.poll(start+5ms) && f.broker.get_call_count()==3,
    "旧回执和重复回执不重复发送任何订单");
  {
    Fixture s;
    require(s.engine.place(limits,1,Side::Sell,600,20*money_scale,start).error==PlaceError::None);
    const auto rejected=s.engine.place(limits,2,Side::Sell,300,20*money_scale,start);
    checks.check(rejected.prepare_error==PrepareError::InsufficientPosition &&
      s.engine.get_working_account().available_position==200 && s.engine.get_order(1)->reserved_position==600,
      "多卖单不能重复使用已被未确认订单预留的持仓");
    require(s.engine.place(limits,2,Side::Sell,200,20*money_scale,start).error==PlaceError::None);
    checks.check(s.engine.get_working_account().reserved_position==800 &&
      s.engine.get_order(2)->reserved_position==200 && s.engine.get_working_account().reserved_cash==20*money_scale,
      "刚好用尽可卖数量，各单费用与持仓分别预留");
  }
  {
    Fixture p;
    auto tight=limits; tight.max_position=1100;
    require(p.engine.place(tight,1,Side::Buy,100,20*money_scale,start).error==PlaceError::None);
    const auto rejected=p.engine.place(tight,2,Side::Buy,100,20*money_scale,start);
    checks.check(rejected.prepare_error==PrepareError::PositionLimit && p.engine.get_pending_buy_quantity()==100,
      "最大持仓同时计算实际持仓与在途买单，不把未成交卖单当作已减仓");
  }
}

void test_capacity_and_backpressure(TestChecks &checks) {
  {
    Fixture f({100ms,50ms,2}); f.place(1); f.place(2);
    checks.check(f.engine.place(limits,3,Side::Buy,100,20*money_scale,start).error==PlaceError::OrderCapacityReached &&
      !f.engine.get_halted(), "活动订单容量满是可解释的拒绝，不暂停其他订单");
    require(f.acks.push({1,0})); require(f.acks.push({2,0})); require(f.engine.poll(start+1ms));
    checks.check(f.engine.get_active_order_count()==2 &&
      f.engine.place(limits,3,Side::Buy,100,20*money_scale,start+2ms).error==PlaceError::OrderCapacityReached,
      "提交成功不提前归还槽位；需等待未来终态回报");
  }
  const OrderLimits cheap{1000,10000,1,1,0};
  {
    Fixture f;
    for(int i=1;i<=16;++i) require(f.engine.place(cheap,i,Side::Buy,1,money_scale,start).error==PlaceError::None);
    checks.check(f.engine.place(cheap,17,Side::Buy,1,money_scale,start).error==PlaceError::StorageQueueFull,
      "正常多订单可真实填满存储队列，下一笔明确未接受");
    checks.check(f.engine.get_active_order_count()==16 && f.engine.get_pending_storage_count()==16 &&
      f.engine.get_working_account().reserved_cash==16*money_scale &&
      f.engine.get_pending_buy_quantity()==16 && f.engine.get_last_requested_sequence()==16 && !f.engine.get_order(17),
      "入队失败撤回本次槽位和编号索引，不污染已有预留、等待队列或序号");
    StorageSnapshot removed{}; require(f.requests.pop(removed));
    require(f.engine.place(cheap,17,Side::Buy,1,money_scale,start).error==PlaceError::None);
    checks.check(f.engine.get_last_requested_sequence()==17 && f.engine.get_active_order_count()==17 &&
      f.engine.get_order(17) && f.engine.get_order(17)->order.id==17 && f.engine.get_order(1),
      "腾出队列后，同一编号可以重新接受，序号没有缺口");
  }
  {
    Fixture f;
    StorageSnapshot storage_snapshot{};
    for(int i=1;i<=64;++i) {
      require(f.engine.place(cheap,i,Side::Buy,1,money_scale,start).error==PlaceError::None);
      require(f.requests.pop(storage_snapshot)); // 模拟存储端已取走请求，回执尚未回来。
    }
    checks.check(f.engine.get_active_order_count()==64 && f.engine.get_pending_storage_count()==64,
      "订单容量独立于跨线程队列容量，可同时保留64笔待确认记录");
    for(int batch=0;batch<4;++batch) {
      for(int i=1;i<=16;++i) require(f.acks.push({batch*16+i,0}));
      require(f.engine.poll(start+1ms));
    }
    bool ordered=f.broker.get_call_count()==64;
    for(int i=0;i<64;++i) ordered=ordered && f.broker.get_call_order(i)->id==i+1;
    checks.check(ordered && f.engine.get_account().reserved_cash==64*money_scale,
      "多轮批量确认和提交不串单、不漏单，按接受顺序发送");
  }
  {
    Fixture f;
    StorageSnapshot storage_snapshot{};
    for(int i=1;i<=20;++i) {
      require(f.engine.place(cheap,i,Side::Buy,1,money_scale,start).error==PlaceError::None);
      require(f.requests.pop(storage_snapshot));
      require(f.engine.on_storage_ack({i,0},start)==StorageAckError::None);
    }
    require(f.engine.poll(start+1ms));
    checks.check(f.broker.get_call_count()==16 && f.engine.get_pending_broker_count()==4,
      "一次poll的提交次数受预算限制，不无限处理整个待发队列");
    require(f.engine.poll(start+2ms));
    checks.check(f.broker.get_call_count()==20 && !f.engine.get_pending_broker_count(), "下一轮继续剩余待发订单");
  }
}

void test_failures_and_retries(TestChecks &checks) {
  {
    Fixture f; f.place(1); f.place(2);
    require(f.acks.push({2,0}));
    checks.check(!f.engine.poll(start+1ms) && f.engine.get_halt_reason()==Halt::UnexpectedStorageAck &&
      f.engine.get_pending_storage_count()==2 && f.broker.get_call_count()==0,
      "回执乱序不能越过前一笔尚未确认的记录");
  }
  {
    Fixture f; f.place(1); f.place(2);
    require(f.acks.push({1,0})); require(f.acks.push({2,5}));
    checks.check(!f.engine.poll(start+1ms) && f.engine.get_halt_reason()==Halt::StorageFailed &&
      f.engine.get_account().reserved_cash==2010*money_scale &&
      f.engine.get_working_account().reserved_cash==4020*money_scale && f.broker.get_call_count()==0,
      "前一笔保存成功后一笔失败，保留已确认进度及全部工作预留，并停止发单");
  }
  {
    Fixture f; f.place(1); f.place(2);
    require(f.acks.push({1,0})); require(f.acks.push({2,0}));
    f.broker.set_result({Submit::RetryLater,7});
    checks.check(!f.engine.poll(start+1ms) && f.broker.get_call_count()==1 &&
      f.engine.get_pending_broker_count()==2, "首单暂忙时保留两单，后面的订单不抢先提交");
    checks.check(!f.engine.poll(start+1500us) && f.broker.get_call_count()==1,
      "重试间隔未到，频繁poll也不反复调用券商接口");
    f.broker.set_result({Submit::Submitted,0});
    require(f.engine.poll(start+2ms));
    checks.check(f.broker.get_call_count()==3 && f.broker.get_call_order(0)->id==1 &&
      f.broker.get_call_order(1)->id==1 && f.broker.get_call_order(2)->id==2 &&
      f.engine.get_order(1)->phase==OrderPhase::Submitted && f.engine.get_order(2)->phase==OrderPhase::Submitted,
      "间隔到期重试原单，成功后继续下一单，不能串号或重复成功单");
  }
  {
    Fixture f; f.place(1); f.place(2);
    require(f.acks.push({1,0})); require(f.acks.push({2,0}));
    f.broker.set_results({{Submit::Submitted,0},{Submit::Unknown,99}});
    checks.check(f.engine.poll(start+1ms) && f.engine.get_halted() &&
      f.engine.get_halt_reason()==Halt::BrokerOutcomeUnknown && f.broker.get_submitted_count()==1 &&
      f.engine.get_order(1)->phase==OrderPhase::Submitted &&
      f.engine.get_order(2)->phase==OrderPhase::AwaitingBrokerSubmission,
      "批次中前一单成功后一单未知，返回曾有提交且保留暂停状态，不能谎报全批成功");
    checks.check(!f.engine.poll(start+2ms) && f.broker.get_call_count()==2 &&
      f.engine.get_order(2)->last_submit_result->error_code==99, "未知结果不重试，诊断码关联到对应订单");
  }
  {
    Fixture f; f.place(1); f.place(2,start+99ms);
    checks.check(!f.engine.poll(start+100ms) && f.engine.get_halt_reason()==Halt::StorageTimeout &&
      f.engine.get_pending_storage_count()==2, "晚来的订单不能延长第一笔保存等待的期限");
  }
  {
    Fixture f; f.place(1); f.place(2);
    require(f.acks.push({1,0})); f.broker.set_result({Submit::RetryLater,1});
    require(!f.engine.poll(start+1ms));
    require(f.acks.push({2,0})); require(!f.engine.poll(start+20ms));
    checks.check(!f.engine.poll(start+51ms) && f.engine.get_halt_reason()==Halt::BrokerSubmitTimeout,
      "后续确认和暂忙重试都不能重置最早待发订单的期限");
  }
  {
    Fixture f;
    checks.rejects_invalid_argument([&]{ Engine e(f.requests,f.acks,f.broker,initial(),{100ms,50ms,0}); },
      "业务订单容量不能为零");
    checks.rejects_invalid_argument([&]{ Engine e(f.requests,f.acks,f.broker,initial(),{100ms,50ms,65}); },
      "业务容量不能大于物理订单池");
    checks.rejects_invalid_argument([&]{ Engine e(f.requests,f.acks,f.broker,initial(),{100ms,50ms,64,0ms}); },
      "重试间隔必须为正");
    auto checkpoint=initial(); checkpoint.sequence=std::numeric_limits<std::int64_t>::max()-1;
    Engine engine(f.requests,f.acks,f.broker,checkpoint);
    require(engine.place(limits,1,Side::Buy,100,20*money_scale,start).error==PlaceError::None);
    checks.check(engine.place(limits,2,Side::Buy,100,20*money_scale,start).error==PlaceError::SequenceExhausted &&
      engine.get_pending_storage_count()==1, "尚未确认的记录也消耗序号，最大值后不得回绕");
  }
}

class TemporaryDirectory {
public:
  TemporaryDirectory() {
    auto pattern=(std::filesystem::temp_directory_path()/"quant-multi-XXXXXX").string();
    std::vector<char> name(pattern.begin(),pattern.end()); name.push_back('\0');
    if (!mkdtemp(name.data())) throw std::runtime_error("mkdtemp failed");
    path=name.data();
  }
  ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path,ignored); }
  std::filesystem::path path;
};
void test_real_storage(TestChecks &checks) {
  TemporaryDirectory directory;
  const auto path=(directory.path/"orders.db").string();
  { SqliteStorage storage(path); require(storage.save(initial()).error_code==0); }
  StorageRequestsQueue requests; StorageAcksQueue acks; RecordingBroker broker;
  StorageWorker worker(requests,acks,path);
  Engine engine(requests,acks,broker,*worker.get_startup_snapshot(),{5s,5s});
  for(int i=1;i<=4;++i) require(engine.place(limits,i,Side::Buy,100,20*money_scale).error==PlaceError::None);
  const auto deadline=Clock::now()+10s;
  while(broker.get_submitted_count()<4 && !engine.get_halted()) {
    (void)engine.poll();
    if(Clock::now()>=deadline) throw std::runtime_error("integration timeout");
    std::this_thread::sleep_for(50us);
  }
  checks.check(!engine.get_halted() && broker.get_submitted_count()==4 &&
    engine.get_account().reserved_cash==8040*money_scale && engine.get_active_order_count()==4,
    "真实SQLite线程逐笔保存，四笔订单确认后全部提交，账户累计正确");
  checks.check(broker.get_last_thread_id()==std::this_thread::get_id(), "多订单仍由同一交易线程调用券商接口");
  worker.close_requests();
  while(!worker.get_finished()) {
    (void)engine.poll();
    if(Clock::now()>=deadline) throw std::runtime_error("worker drain timeout");
    std::this_thread::sleep_for(50us);
  }
  checks.check(worker.join().reason==StorageWorkerExitReason::Drained,"多订单存储正常排空退出");
  sqlite3 *db=nullptr; require(sqlite3_open_v2(path.c_str(),&db,SQLITE_OPEN_READONLY,nullptr)==SQLITE_OK);
  sqlite3_stmt *query=nullptr;
  require(sqlite3_prepare_v2(db,"SELECT sequence,order_id,reserved_cash FROM records ORDER BY sequence",-1,&query,nullptr)==SQLITE_OK);
  int count=0; bool ordered=true;
  while(sqlite3_step(query)==SQLITE_ROW) {
    ordered=ordered && sqlite3_column_int64(query,0)==count && sqlite3_column_int64(query,1)==count &&
      sqlite3_column_int64(query,2)==count*2010*money_scale;
    ++count;
  }
  sqlite3_finalize(query); sqlite3_close(db);
  checks.check(ordered && count==5,"重读数据库，初始状态及四笔记录全部保留，序号、订单和账户快照对应");
  SqliteStorage reopened(path);
  checks.rejects_invalid_argument([&]{ Engine wrong(requests,acks,broker,*reopened.get_latest()); },
    "最新一行不是全部活动订单清单，不能把它当成已核对的空闲账户自动启动");
}
}
int main() {
  TestChecks checks;
  try { test_reservations(checks); test_capacity_and_backpressure(checks);
        test_failures_and_retries(checks); test_real_storage(checks); }
  catch(const std::exception &error) { std::cerr<<error.what()<<'\n'; checks.check(false,"测试必须正常完成"); }
  return checks.finish();
}
