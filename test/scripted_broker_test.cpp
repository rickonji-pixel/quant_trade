#include "scripted_broker.h"

#include <array>
#include <chrono>
#include <stdexcept>

#include "test_support.h"

namespace {
using namespace std::chrono_literals;
const auto start = BrokerReportSource::Clock::time_point{10s};
ScriptedOrder get_script(std::int64_t id = 1) {
    ScriptedOrder script;
    script.expected_order = {.id = id, .quantity = 100, .limit_price = 20 * money_scale};
    script.reports[0] = {2ms, {id, 40, 780 * money_scale, 2 * money_scale, false}};
    script.reports[1] = {5ms, {id, 100, 1980 * money_scale, 5 * money_scale, true}};
    script.report_count = 2;
    return script;
}
void require(bool value) {
    if (!value) throw std::runtime_error("scripted broker setup failed");
}
}  // namespace
int main() {
    TestChecks checks;
    try {
        {
            auto script = get_script();
            ScriptedBroker broker(std::span(&script, 1));
            checks.check(
                broker.try_submit(script.expected_order).status == BrokerSubmitStatus::RetryLater,
                "时钟尚未初始化时暂不接管订单"
            );
            require(broker.poll_reports(start) == BrokerSourceError::None);
            auto input = script.expected_order;
            require(broker.try_submit(input).status == BrokerSubmitStatus::Submitted);
            input.id = 999;
            require(broker.poll_reports(start + 1ms) == BrokerSourceError::None);
            checks.check(
                !broker.get_front_broker_report(), "报告未到期时保持为空，不同步回调Engine"
            );
            require(broker.poll_reports(start + 2ms) == BrokerSourceError::None);
            const auto* first = broker.get_front_broker_report();
            checks.check(
                first && first->order_id == 1 && first->cumulative_filled_quantity == 40 &&
                    first == broker.get_front_broker_report(),
                "查看队首不消费，修改传入订单也不影响券商已接管的数据"
            );
            require(broker.pop_broker_report());
            require(broker.poll_reports(start + 5ms) == BrokerSourceError::None);
            checks.check(
                broker.get_front_broker_report() && broker.get_front_broker_report()->done,
                "后续poll产生最终累计回报"
            );
            require(broker.pop_broker_report());
            checks.check(!broker.pop_broker_report(), "空队列不能再次消费");
            checks.check(
                broker.poll_reports(start) == BrokerSourceError::ClockWentBackwards,
                "测试时钟倒退会显式报错"
            );
        }
        {
            auto script = get_script();
            script.retries_before_accept = 2;
            ScriptedBroker broker(std::span(&script, 1));
            require(broker.poll_reports(start) == BrokerSourceError::None);
            checks.check(
                broker.try_submit(script.expected_order).status == BrokerSubmitStatus::RetryLater &&
                    broker.try_submit(script.expected_order).status ==
                        BrokerSubmitStatus::RetryLater &&
                    broker.get_accepted_count() == 0,
                "暂忙次数不等于接受订单次数"
            );
            require(
                broker.try_submit(script.expected_order).status == BrokerSubmitStatus::Submitted
            );
            checks.check(
                broker.get_accepted_count() == 1 && broker.get_submit_attempt_count() == 3 &&
                    broker.try_submit(script.expected_order).status == BrokerSubmitStatus::Rejected,
                "暂忙后只接受一次，重复调用不能生成第二笔订单"
            );
        }
        for (const auto status : {BrokerSubmitStatus::Rejected, BrokerSubmitStatus::Unknown}) {
            auto script = get_script();
            script.submit_status = status;
            ScriptedBroker broker(std::span(&script, 1));
            require(broker.poll_reports(start) == BrokerSourceError::None);
            checks.check(
                broker.try_submit(script.expected_order).status == status &&
                    broker.get_accepted_count() ==
                        (status == BrokerSubmitStatus::Unknown ? 1u : 0u),
                "未知结果可模拟实际已接管，不能把它和明确拒绝混为一谈"
            );
        }
        {
            std::array<ScriptedOrder, 8> scripts;
            for (std::size_t i = 0; i < scripts.size(); ++i) {
                scripts[i] = get_script(static_cast<std::int64_t>(i + 1));
                scripts[i].report_count = 4;
                for (int j = 0; j < 4; ++j)
                    scripts[i].reports[j] = {
                        0ms, {static_cast<std::int64_t>(i + 1), j + 1, j + 1, 0, j == 3}
                    };
            }
            ScriptedBroker broker(scripts);
            require(broker.poll_reports(start) == BrokerSourceError::None);
            for (const auto& script : scripts)
                require(
                    broker.try_submit(script.expected_order).status == BrokerSubmitStatus::Submitted
                );
            require(broker.poll_reports(start) == BrokerSourceError::None);
            require(
                broker.poll_reports(start) == BrokerSourceError::None
            );  // 队列满后再次poll，不能跳过未发布回报。
            checks.check(broker.get_buffered_report_count() == 16, "回报缓冲有界，满时保持16条");
            std::array<int, 8> received{};
            int total = 0;
            bool ordered = true;
            for (int round = 0; round < 4; ++round) {
                while (const auto* report = broker.get_front_broker_report()) {
                    const auto index = static_cast<std::size_t>(report->order_id - 1);
                    ordered = ordered && index < received.size();
                    if (index < received.size())
                        ordered =
                            ordered && report->cumulative_filled_quantity == ++received[index];
                    ++total;
                    require(broker.pop_broker_report());
                }
                require(broker.poll_reports(start) == BrokerSourceError::None);
            }
            checks.check(
                ordered && total == 32, "消费腾出位置后全部回报都能继续发布，同单顺序不乱、不丢不重"
            );
        }
        {
            auto script = get_script();
            auto other = script;
            std::array duplicates{script, other};
            checks.rejects_invalid_argument(
                [&] { ScriptedBroker bad(duplicates); }, "拒绝重复脚本编号"
            );
            script.reports[1].delay = 1ms;
            checks.rejects_invalid_argument(
                [&] { ScriptedBroker bad(std::span(&script, 1)); }, "拒绝同单时间倒序脚本"
            );
            script = get_script();
            script.report_count = 5;
            checks.rejects_invalid_argument(
                [&] { ScriptedBroker bad(std::span(&script, 1)); }, "拒绝超出数组容量的回报数量"
            );
            script = get_script();
            script.submit_status = BrokerSubmitStatus::RetryLater;
            checks.rejects_invalid_argument(
                [&] { ScriptedBroker bad(std::span(&script, 1)); },
                "暂忙通过次数配置，不能永久配置为接管结果"
            );
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        checks.check(false, "测试正常完成");
    }
    return checks.finish();
}
