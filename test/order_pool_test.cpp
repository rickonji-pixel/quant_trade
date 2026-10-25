#include "order_pool.h"
#include "local_queue.h"
#include "order_index.h"
#include "test_support.h"
#include <array>
#include <deque>
#include <random>
#include <utility>
#include <unordered_map>
#include <limits>

int main() {
  TestChecks checks;
  BasicOrderPool<4> pool; // 测试使用 2 的幂容量，与 Engine 的配置方式一致。
  std::array<OrderHandle, 4> handles{};
  for (int i = 0; i < 4; ++i) {
    const auto handle = pool.acquire(Order{.id = i + 1});
    if (!checks.check(handle.has_value(), "每个空槽位都能取得")) return checks.finish();
    handles[i] = *handle;
  }
  checks.check(pool.get_size() == 4 && pool.get_free_count() == 0 &&
               !pool.acquire(Order{.id=100}), "满池不会覆盖活动订单");
  auto *old_entry = pool.get(handles[1]);
  old_entry->reserved_cash = 123;
  old_entry->reserved_position = 456;
  old_entry->phase = OrderPhase::Submitted;
  old_entry->last_submit_result = BrokerSubmitResult{BrokerSubmitStatus::Submitted, 7};
  const auto stale = handles[1];
  checks.check(pool.release(stale) && !pool.release(stale) && !pool.get(stale),
               "归还后旧句柄失效且不能重复归还");
  const auto replacement = pool.acquire(Order{.id=33});
  if (!checks.check(replacement.has_value(), "归还后槽位可以复用")) return checks.finish();
  checks.check(replacement->index == stale.index && replacement->generation != stale.generation,
               "同一槽位复用时代际编号改变");
  checks.check(!pool.get(stale) && !pool.release(stale) && pool.get(*replacement),
               "旧句柄不能访问或释放新订单");
  const auto *fresh = std::as_const(pool).get(*replacement);
  checks.check(fresh && fresh->order.id == 33 && fresh->reserved_cash == 0 && fresh->reserved_position == 0 &&
               !fresh->last_submit_result && fresh->phase == OrderPhase::AwaitingStorage, "复用时清空旧状态");
  checks.check(!pool.release({999,1}) && !pool.get({}) && !pool.get({0,0}), "非法槽位或代际不会越界访问");
  // index == capacity 是刚好越过数组末端的边界，两个 get 重载和 release 都应拒绝。
  const OrderHandle past_end{decltype(pool)::capacity, 1};
  checks.check(!pool.get(past_end) && !std::as_const(pool).get(past_end) &&
               !pool.release(past_end) && pool.get_size() == 4,
               "恰好等于容量的槽位编号必须被拒绝且不改变活动订单");
  checks.check(pool.get(handles[0])->order.id == 1 && pool.get(handles[2])->order.id == 3,
               "归还中间槽位不改变其他活动订单");
  (void)pool.release(handles[0]); (void)pool.release(handles[2]); (void)pool.release(handles[3]); (void)pool.release(*replacement);
  checks.check(pool.get_size() == 0 && pool.get_free_count() == 4, "所有槽位正常回收");
  bool correct = true;
  for (int round=0; round<2000; ++round) {
    for (int i=0; i<4; ++i) {
      const auto handle=pool.acquire(Order{.id=i+1});
      if (!handle) { correct=false; break; }
      handles[i]=*handle;
    }
    for (int i : {2,0,3,1}) correct = pool.release(handles[i]) && correct;
  }
  checks.check(correct && pool.get_size()==0 && pool.get_free_count()==4,
               "反复申请和乱序归还不会丢失槽位");
  BasicOrderPool<2> storage_only;
  const auto first=storage_only.acquire(Order{.id=10});
  const auto second=storage_only.acquire(Order{.id=10});
  checks.check(first && second && first->index != second->index,
               "池只负责对象存放；业务编号唯一性由 Engine 检查");

  constexpr int queue_capacity = 4;
  LocalQueue<int, queue_capacity> queue;
  checks.check(!queue.get_front() && !queue.pop_front() && !queue.pop_back(), "本地空队列不弹出");
  bool fifo=true;
  for (int round=0; round<1000; ++round) {
    for (int i=0;i<4;++i) fifo = queue.push(round*queue_capacity+i) && fifo;
    fifo = !queue.push(999) && fifo;
    fifo = queue.pop_back() && queue.push(round*queue_capacity+queue_capacity-1) && fifo;
    for (int i=0;i<4;++i) {
      fifo = queue.get_front() && *queue.get_front()==round*queue_capacity+i && fifo;
      fifo = queue.pop_front() && fifo;
    }
  }
  checks.check(fifo && !queue.get_size(), "本地队列满空及尾部撤回保持顺序");
  // 与标准容器对照，交错读写使队首跨越数组末端，而不只是反复清空队列。
  std::deque<int> expected;
  std::mt19937 random(20261025);
  bool agrees=true;
  for (int step=0; step<10000; ++step) {
    switch (random()%3) {
    case 0: {
      const bool accepted=expected.size()<queue_capacity;
      agrees=(queue.push(step)==accepted) && agrees;
      if(accepted) expected.push_back(step);
      break;
    }
    case 1: {
      const bool exists=!expected.empty();
      agrees=(queue.pop_front()==exists) && agrees;
      if(exists) expected.pop_front();
      break;
    }
    default: {
      const bool exists=!expected.empty();
      agrees=(queue.pop_back()==exists) && agrees;
      if(exists) expected.pop_back();
      break;
    }
    }
    const auto *front=std::as_const(queue).get_front();
    agrees=(queue.get_size()==expected.size()) && (queue.get_full()==(expected.size()==queue_capacity)) && agrees;
    agrees=(expected.empty() ? front==nullptr : front && *front==expected.front()) && agrees;
  }
  checks.check(agrees,"随机交错入队、出队和尾部撤回与标准容器一致");
  LocalQueue<int,1> single;
  checks.check(single.push(7) && !single.push(8) && *single.get_front()==7 && single.pop_front() &&
               single.push(9) && *single.get_front()==9 && single.pop_back() && !single.get_front(),
               "容量为1时可以区分满空并复用");
  auto verify_wrap = []<std::size_t Capacity>() {
    LocalQueue<int, Capacity> local;
    std::deque<int> model;
    std::mt19937 random(20261025);
    for (int step = 0; step < 10000; ++step) {
      const auto action = random() % 4;
      if (action < 2) {
        const bool accepted = model.size() < Capacity;
        if (local.push(step) != accepted) return false;
        if (accepted) model.push_back(step);
      } else if (action == 2) {
        const bool existed = !model.empty();
        if (local.pop_front() != existed) return false;
        if (existed) model.pop_front();
      } else {
        const bool existed = !model.empty();
        if (local.pop_back() != existed) return false;
        if (existed) model.pop_back();
      }
      const auto *front = local.get_front();
      if (local.get_size() != model.size() || local.get_full() != (model.size() == Capacity)) return false;
      if (model.empty() ? front != nullptr : !front || *front != model.front()) return false;
    }
    return true;
  };
  checks.check(verify_wrap.template operator()<2>() && verify_wrap.template operator()<64>(),
               "容量2与Engine实际容量64的环形读写及尾部撤回正确");

  {
    OrderIndex<4> index;
    const std::array<std::int64_t, 4> ids{9,19,33,44};
    std::array<OrderHandle, 4> handles{};
    bool inserted = true;
    for (std::size_t i = 0; i < ids.size(); ++i) {
      handles[i] = {i, 1};
      inserted = index.insert(ids[i], handles[i]) && inserted;
    }
    checks.check(inserted && index.get_size() == 4 && !index.insert(9999, {0,2}),
                 "固定编号表碰撞绕回后正确填满，满时不覆盖原记录");
    checks.check(!index.erase(ids[1], {1,2}) && index.get_handle(ids[1]) == handles[1],
                 "错误代际的删除请求不能移除有效编号");
    checks.check(index.erase(ids[1], handles[1]) && index.get_handle(ids[0]) == handles[0] &&
                 index.get_handle(ids[2]) == handles[2] && index.get_handle(ids[3]) == handles[3],
                 "删除跨数组末端的碰撞簇中间元素，后续编号仍可查找");
    checks.check(!index.get_handle(ids[1]) && !index.erase(ids[1], handles[1]) &&
                 !index.insert(ids[2], {1,2}) && index.get_size() == 3,
                 "重复删除和重复插入不改变已有编号");
    checks.check(index.insert(ids[1], {1,2}) && index.get_handle(ids[1]) == OrderHandle{1,2} &&
                 !index.erase(ids[1], handles[1]), "删除后重新插入新代际，旧句柄不能误删新关联");
    checks.check(!index.get_handle(0) && !index.get_handle(-1), "非正订单编号不会误命中空桶");
    for (std::size_t i = 0; i < ids.size(); ++i) {
      (void)index.erase(ids[i], OrderHandle{i, i == 1 ? 2U : 1U});
    }
    checks.check(index.get_size() == 0 && index.insert(std::numeric_limits<std::int64_t>::max(), {0,1}) &&
                 index.get_handle(std::numeric_limits<std::int64_t>::max()) == OrderHandle{0,1},
                 "清空后可以继续使用，最大正编号不会溢出");
    OrderIndex<1> single_index;
    checks.check(!single_index.insert(0, {0,1}) && !single_index.insert(-1, {0,1}) &&
                 !single_index.insert(1, {1,1}) && !single_index.insert(1, {0,0}) &&
                 single_index.insert(1, {0,1}) && !single_index.insert(2, {0,2}) &&
                 single_index.erase(1, {0,1}) && single_index.insert(2, {0,2}),
                 "单项索引检查无效编号和句柄、满容量及删除复用");
  }
  {
    OrderIndex<64> index;
    std::unordered_map<std::int64_t, OrderHandle> model;
    std::mt19937_64 random(20261025);
    bool agrees = true;
    // 高占用下持续混合插入、查找、删除，与标准容器比较。
    for (int step = 0; step < 100000 && agrees; ++step) {
      const auto id = static_cast<std::int64_t>(random() % 128 + 1);
      const OrderHandle handle{static_cast<std::size_t>(random() % 64), random() % 100 + 1};
      const auto found = model.find(id);
      if (random() % 2 == 0) {
        const bool expected = model.size() < 64 && found == model.end();
        agrees = index.insert(id, handle) == expected;
        if (expected) model.emplace(id, handle);
      } else {
        const bool exists = found != model.end();
        const auto requested = exists && random() % 2 == 0 ? found->second : handle;
        const bool expected = exists && found->second == requested;
        agrees = index.erase(id, requested) == expected;
        if (expected) model.erase(found);
      }
      agrees = agrees && index.get_size() == model.size();
      if (step % 127 == 0 || !agrees) {
        for (std::int64_t query = 1; query <= 128; ++query) {
          const auto expected = model.find(query);
          const auto actual = index.get_handle(query);
          agrees = agrees && (expected == model.end() ? !actual : actual && *actual == expected->second);
        }
      }
    }
    checks.check(agrees, "编号表十万次混合操作与标准容器一致，删除不破坏探测链");
  }
  return checks.finish();
}
