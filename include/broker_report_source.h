#pragma once

#include <chrono>
#include <cstdint>

#include "order_report.h"

// 描述“取得回报这条通道”是否正常，不是某笔订单成交与否。
// 例如 Python 接入进程退出属于 Disconnected；收到无法解释的消息属于 InvalidMessage。
// 通道异常时停止交易并保留订单，不能把它当成订单拒单，更不能直接重新发送。
enum class BrokerSourceError : std::uint8_t {
    None,
    Disconnected,
    InvalidMessage,
    OutcomeUnknown,
    ClockWentBackwards,
};

// 回报接收接口：把不同券商/测试器的回报交给同一个交易主循环。
// 谁调用：交易线程。它与 BrokerGateway（向外发单）合起来构成双向交接。
// 当前 ScriptedBroker 同时实现两者；以后独立 Python 进程的 C++ 通信端也实现两者。
// 本接口不拥有账户，不改变 Engine，不在回调里重入 Engine。
class BrokerReportSource {
   public:
    using Clock = std::chrono::steady_clock;
    virtual ~BrokerReportSource() = default;

    // 主循环每轮先调用一次，让适配器把已经可取得的消息放入自身缓冲区。
    // 输入 now 是本轮单调时钟；输出是通道状态。None 不保证本轮有新回报。
    // 必须有界、非阻塞；不能等待未来网络数据。实现自行限制每轮处理量。
    [[nodiscard]] virtual BrokerSourceError poll_reports(Clock::time_point now) noexcept = 0;

    // 查看队首回报，nullptr 表示暂时没有；不移除消息。
    // 保留队首，是为了 Engine 暂忙时下轮还能处理同一条，不能先弹出再丢失。
    // 返回指针只允许交易线程使用；pop_broker_report 后不能继续使用这个指针。
    [[nodiscard]] virtual const BrokerOrderReport* get_front_broker_report() const noexcept = 0;

    // 主循环确认 Engine 已接管或识别为重复后，才移除队首。
    // true 表示确实移除一条；false 表示没有队首。必须不阻塞、不抛异常。
    [[nodiscard]] virtual bool pop_broker_report() noexcept = 0;
};
