#pragma once

#include <cstdint>
#include <type_traits>

#include "account.h"
#include "order.h"
#include "spsc_queue.h"

// 存储快照的业务用途；枚举值已持久化，重命名不改变数值。
enum class StoragePurpose : std::uint8_t {
  StateUpdate = 0,    // 保存一般状态变化
  PrepareSubmit = 1,  // 保存下单准备，成功后才允许发单
  ReportAccounting = 2,    // 保存券商回报的本地记账结果；终态保存确认后才释放槽位
};

// 一次数据库事务要保存的结果：账户当前状态 + 本次变化的订单当前状态。
// 存储线程同时更新account_current和orders；records只留操作流水，不参与启动复算。
struct StorageSnapshot {
  std::int64_t sequence{ 0 };  // 存储序号，单调递增；回执按它匹配请求
  AccountState account{};      // 该序号对应的账户快照；确认后成为正式状态

  Order order{};                                        // 本记录涉及的订单
  StoragePurpose purpose{ StoragePurpose::StateUpdate };  // 记录目的
  // 本单剩余预留必须直接保存，重启按字段加载，不再从历史账户总额反推。
  std::int64_t order_reserved_cash{0};
  std::int64_t order_reserved_position{0};
  std::int64_t max_order_id{0}; // 已接受的最大订单编号，防止乱序结束/重启后重复编号
};

// 存储确认回执
struct StorageAck {
  std::int64_t sequence{ 0 };  // 对应保存请求的序号
  std::int32_t error_code{
    -1
  };  // 0 表示保存成功；非 0 为失败错误码，-1 为未填写
};

// 消息按字节过队列，必须可平凡拷贝（见 spsc_queue.h 的要求）。
static_assert(std::is_trivially_copyable_v<StorageSnapshot>);
static_assert(std::is_trivially_copyable_v<StorageAck>);

// 交易线程（生产）→ 存储线程（消费）：保存请求。
using StorageRequestsQueue = SpscQueue<StorageSnapshot, 16>;
// 存储线程（生产）→ 交易线程（消费）：保存回执。
using StorageAcksQueue = SpscQueue<StorageAck, 16>;
