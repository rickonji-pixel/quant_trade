#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "broker_report_source.h"
#include "engine.h"
#include "local_queue.h"

// 一条输入计划，含该次下单所需的风控约束；它还不是已接受的订单。
// 主循环调用 Engine::place 成功后，计划才进入订单池和保存流程。
struct TradePlan {
    OrderLimits limits{};         // 本单风控约束（单笔最大数量/金额等），随单提交给 Engine
    std::int64_t order_id{};      // 客户端订单编号；必须大于历史最大编号，且终生唯一
    Side side{Side::Buy};         // 买卖方向
    std::int64_t quantity{};      // 委托数量
    std::int64_t limit_price{};   // 限价
};

// 演示程序预装计划；服务程序由 Unix socket 在交易线程持续投递。
// 通信和消费都在同一线程，LocalQueue 不承担跨线程同步。
using TradePlansQueue = LocalQueue<TradePlan, 64>;

// 可选的持续输入来源。主循环先收消息，place 后通知结果；它不拥有交易状态。
// 接入层只能观察 Engine 和向 plans 投递，不能自己发券商订单或改变账户。
class TradePlanSource {
   public:
    virtual ~TradePlanSource() = default;
    virtual bool
    poll_plans(TradePlansQueue& plans, const Engine& engine, bool accepting) noexcept = 0;
    virtual void on_plan_processed(
        const TradePlan& plan,
        PlaceResult result,
        std::int64_t save_sequence
    ) noexcept = 0;
};

struct TradingRunOptions {
    std::size_t broker_report_budget{16};      // 每轮最多消费几条回报，避免其他事件一直等不到处理
    std::size_t plan_budget{16};               // 每轮最多处理几条输入计划
    std::chrono::microseconds idle_pause{50};  // 无进展时的等待；0=yield，可能持续耗CPU
    std::chrono::milliseconds max_run_time{5'000};   // 0=常驻；正数=演示/测试保护期限
    std::chrono::milliseconds drain_timeout{2'000};  // 停止接新计划后，等待已接受订单收尾的期限
    bool finish_when_idle{true};                     // 演示批次：计划空且全部已接受订单完成后返回
    std::optional<std::chrono::system_clock::time_point> refresh_at{};
};

enum class TradingRunReason : std::uint8_t {
    Completed,          // 计划均已处理，订单与保存等待均已清空
    StoppedAfterDrain,  // 收到停止请求，已接受订单收尾完成；未接计划仍保留在队列
    EngineHalted,       // Engine 已暂停，调用者保留数据库和队列供核对
    BrokerFailure,      // 回报通道异常，不能继续交易
    RunTimeout,         // 超过整次运行期限，可能仍有活动订单
    DrainTimeout,       // 停止请求后仍有订单未结束，保留现场，不谎称全部完成
    NotImplemented,     // 亲写的主循环尚未填入
};

// 运行统计和诊断，不拥有账户；账户、订单的唯一状态所有者仍是 Engine。
struct TradingRunStats {
    std::uint64_t iterations{};        // 主循环轮数，诊断空转/延迟用
    std::uint64_t accepted_plans{};    // Engine 接受的计划数
    std::uint64_t rejected_plans{};    // 被拒绝的计划数
    std::uint64_t consumed_reports{};  // 消费的券商回报条数
    std::int64_t last_rejected_plan_id{};  // 最后一个被拒计划的编号，便于对照客户端日志
    PlaceResult last_rejected_plan{};  // 最后一次拒绝的原因
    BrokerSourceError broker_error{BrokerSourceError::None};  // 回报通道最后错误
};

struct TradingRunResult {
    TradingRunReason reason{TradingRunReason::NotImplemented};
    TradingRunStats stats{};
    std::chrono::nanoseconds elapsed{};
    std::size_t active_orders{};  // 退出时仍有多少订单未回收，用于区分完成与中断
    std::size_t pending_saves{};
};

// 你亲写的主循环：由程序主线程调用，该线程随后就是交易线程。
// 输入：Engine、券商回报来源、交易线程内计划队列、停止标志，以及可选持续输入源。
// 输出：结束原因、统计和未完成数量；不会销毁任何订单、清库或代替恢复核对。
// stop_requested 只传“停止接新计划”这一位信息，不传其他数据，因此 relaxed 读取即可。
// 停止后仍推进已接受订单的保存、发送、回报；超过 drain_timeout 就带现场返回。
// 存储线程的关闭/join 由调用者在本函数返回后处理，避免提前关闭后丢最后的保存请求。
[[nodiscard]] TradingRunResult run_trading_loop(
    Engine& engine,
    BrokerReportSource& broker_reports,
    TradePlansQueue& plans,
    const std::atomic<bool>& stop_requested,
    TradingRunOptions options = {},
    TradePlanSource* plan_source = nullptr
);
