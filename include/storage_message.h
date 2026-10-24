#pragma once

#include <cstdint>
#include <type_traits>

#include "account.h"
#include "order.h"
#include "spsc_queue.h"

// 记录目的
enum class RecordPurpose : std::uint8_t {
  StateUpdate,   // 保存一般状态变化
  PrepareSubmit, // 保存下单准备，成功后才允许发单
};

// 存储记录
struct StorageRecord {
  std::int64_t sequence{0};
  AccountState account{};

  Order order{};
  RecordPurpose purpose{RecordPurpose::StateUpdate};
};

// 存储确认回执
struct StorageAck {
  std::int64_t sequence{0};
  std::int32_t error_code{-1};
};

static_assert(std::is_trivially_copyable_v<StorageRecord>);
static_assert(std::is_trivially_copyable_v<StorageAck>);

using StorageRequestsQueue = SpscQueue<StorageRecord, 16>;
using StorageRepliesQueue = SpscQueue<StorageAck, 16>;
