#include "order_pool.h"
#include "test_support.h"

int main() {
  TestChecks checks;
  OrderPool pool;
  Order foreign{};
  checks.check(!pool.release(nullptr), "空池不能释放空指针");
  checks.check(!pool.release(&foreign), "空池不能释放外部对象");

  Order *first = pool.acquire();
  if (!checks.check(first != nullptr, "首次获取成功")) {
    return checks.finish();
  }
  checks.check(pool.acquire() == nullptr, "单槽位不会同时借出两次");
  first->id = 42;
  first->filled_quantity = 100;
  first->fee = 123;
  first->done = true;
  checks.check(!pool.release(&foreign), "拒绝释放不属于池的对象");
  checks.check(pool.acquire() == nullptr, "错误释放不能导致槽位提前复用");
  checks.check(pool.release(first), "合法对象归还成功");
  checks.check(!pool.release(first), "拒绝在未重新借出前重复归还");

  Order *second = pool.acquire();
  if (checks.check(second != nullptr, "归还后可以再次获取")) {
    checks.check(second == first, "固定槽位地址复用");
    checks.check(second->id == 0 && second->filled_quantity == 0 &&
                     second->fee == 0 && !second->done,
                 "新订单不继承上一单的成交和结束状态");
    checks.check(pool.release(second), "复用后的对象正常归还");
  }
  return checks.finish();
}
