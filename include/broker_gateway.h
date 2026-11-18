#pragma once

#include "order.h"

#include <cstdint>

enum class BrokerSubmitStatus : std::uint8_t {
  Submitted,  // 接口已接管这笔请求；不等于券商确认，更不等于成交
  RetryLater, // 明确没有接管、没有发送；暂时繁忙，可以稍后重试同一笔
  Rejected,   // 明确没有接管、没有发送；本次拒绝，不能自行循环重试
  Unknown,    // 可能已经接管或发送；必须停止重试并核对
};

struct BrokerSubmitResult {
  BrokerSubmitStatus status{BrokerSubmitStatus::Unknown};
  std::int32_t error_code{0}; // 适配层保留原接口错误码，便于诊断
};

// 一个窄的券商适配接口，不创建线程。由交易线程直接调用。
// 实现必须快速返回，不能等待网络响应或在里面无限重试。
// Submitted 时，适配层必须在返回前复制需要的数据，不能持有 order 的借用引用。
// 异步回调只能缓存/投递回报，不能重入 Engine 或在其他线程修改交易状态。
// 外部库异常需由适配层捕获并归类；无法证明未发送时返回 Unknown。
class BrokerGateway {
public:
  virtual ~BrokerGateway() = default;
  [[nodiscard]] virtual BrokerSubmitResult try_submit(const Order &order) noexcept = 0;
  // 接管撤单请求不等于撤单成功；只能由最终券商回报释放原订单预留。
  [[nodiscard]] virtual BrokerSubmitResult try_cancel(std::int64_t) noexcept {
    return {BrokerSubmitStatus::Rejected, -3};
  }
};
