#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "broker_gateway.h"
#include "broker_report_source.h"
#include "local_queue.h"

// 一条测试回报：在该订单被测试券商接管后，至少等 delay 再对外可见。
// 回报仍是累计值。脚本可以故意写重复/倒退/超额数据，用来验证 Engine 的检查。
struct ScriptedReport {
    std::chrono::milliseconds delay{0};
    BrokerOrderReport broker_report{};
};

// 一笔订单的完整测试脚本，在启动时配置，运行中不分配脚本对象。
// 例：先 RetryLater 两次，再接管；2ms 后部分成交，5ms 后结束。
struct ScriptedOrder {
    Order expected_order{};                  // 核对 id、方向、数量、限价，防止测错订单
    std::uint32_t retries_before_accept{0};  // 前几次调用明确未接管，可安全重试
    BrokerSubmitStatus submit_status{BrokerSubmitStatus::Submitted};
    std::array<ScriptedReport, 4> reports{};
    std::size_t report_count{0};  // reports 中实际使用的项数；0 模拟一直没回报
};

// 本地可控测试券商：按脚本接单、产生回报，用于调试/故障测试，不连接外部账户。
// 所有方法只由交易线程调用，内部直接复用你写的 LocalQueue，不新增线程或锁。
// 它没有账户记账逻辑：账户始终由 Engine 管；测试器只模拟外部订单事件。
// 最多64笔脚本，每单4条回报；构造时复制脚本，随后没有逐单堆分配。
class ScriptedBroker final : public BrokerGateway, public BrokerReportSource {
   public:
    static constexpr std::size_t max_orders = 64;
    static constexpr std::size_t report_capacity = 16;

    // 启动时传入脚本；检查容量、重复编号、时间顺序并复制。
    // 错误脚本配置抛 invalid_argument；成交数据本身允许故意写错以测试 Engine。
    explicit ScriptedBroker(std::span<const ScriptedOrder> scripts);

    // Engine 在准备记录保存成功后调用；核对订单，消耗暂忙次数或复制并接管订单。
    // 不直接回调 Engine。接管后的消息只能在 poll_reports 中进入回报缓冲区。
    // 第一次 poll_reports 前返回 RetryLater，因为尚未建立测试时钟基准。
    [[nodiscard]] BrokerSubmitResult try_submit(const Order& order) noexcept override;

    // 每轮最多投递16条到期回报，按脚本顺序保持同单有序；满时保留脚本位置下轮再试。
    [[nodiscard]] BrokerSourceError poll_reports(Clock::time_point now) noexcept override;
    [[nodiscard]] const BrokerOrderReport* get_front_broker_report() const noexcept override;
    [[nodiscard]] bool pop_broker_report() noexcept override;

    [[nodiscard]] std::size_t get_submit_attempt_count() const noexcept { return submit_attempts_; }
    [[nodiscard]] std::size_t get_accepted_count() const noexcept { return accepted_count_; }
    [[nodiscard]] std::size_t get_buffered_report_count() const noexcept {
        return reports_.get_size();
    }

   private:
    // 每笔脚本自己的播放进度；复制订单是为了不持有 Engine 池内对象的借用引用。
    struct ScriptState {
        ScriptedOrder script{};
        std::uint32_t remaining_retries{0};
        std::optional<Clock::time_point> accepted_at{};
        Order accepted_order{};
        std::size_t next_report{0};
    };
    std::array<ScriptState, max_orders> scripts_{};
    std::size_t script_count_{0};
    std::size_t next_script_to_poll_{0};  // 轮转起点，避免第一单持续占用整个回报预算
    std::optional<Clock::time_point> last_poll_time_{};
    LocalQueue<BrokerOrderReport, report_capacity> reports_;
    std::size_t submit_attempts_{0};
    std::size_t accepted_count_{0};
};
