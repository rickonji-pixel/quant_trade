#pragma once

#include "broker_gateway.h"

#include <array>
#include <initializer_list>
#include <stdexcept>
#include <optional>
#include <thread>

// 测试替身：记录调用线程和订单，模拟接口返回值；不做网络或撮合。
class RecordingBroker final : public BrokerGateway {
public:
  BrokerSubmitResult try_submit(const Order &order) noexcept override {
    if (call_count_ < static_cast<int>(calls_.size())) calls_[call_count_] = order;
    ++call_count_;
    last_order_ = order;
    last_thread_id_ = std::this_thread::get_id();
    const auto result = script_position_ < script_size_ ? script_[script_position_++] : result_;
    if (result.status == BrokerSubmitStatus::Submitted) ++submitted_count_;
    return result;
  }
  void set_result(BrokerSubmitResult result) noexcept { result_ = result; }
  void set_results(std::initializer_list<BrokerSubmitResult> results) {
    if (results.size() > script_.size()) throw std::invalid_argument("broker test script too long");
    script_size_ = results.size();
    script_position_ = 0;
    std::size_t i = 0;
    for (auto result : results) script_[i++] = result;
  }
  [[nodiscard]] std::optional<Order> get_call_order(std::size_t index) const noexcept {
    return index < calls_.size() && index < static_cast<std::size_t>(call_count_)
        ? std::optional<Order>(calls_[index]) : std::nullopt;
  }
  [[nodiscard]] int get_call_count() const noexcept { return call_count_; }
  [[nodiscard]] int get_submitted_count() const noexcept { return submitted_count_; }
  [[nodiscard]] const std::optional<Order> &get_last_order() const noexcept { return last_order_; }
  [[nodiscard]] std::thread::id get_last_thread_id() const noexcept { return last_thread_id_; }

private:
  std::array<Order, 256> calls_{};
  std::array<BrokerSubmitResult, 128> script_{};
  std::size_t script_size_{0};
  std::size_t script_position_{0};
  BrokerSubmitResult result_{BrokerSubmitStatus::Submitted, 0};
  int call_count_{0};
  int submitted_count_{0};
  std::optional<Order> last_order_{};
  std::thread::id last_thread_id_{};
};
