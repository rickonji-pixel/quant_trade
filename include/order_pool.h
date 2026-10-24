#pragma once

#include "order.h"

class OrderPool {
  Order order_{};
  bool in_use_{false};

public:
  OrderPool() = default;

  OrderPool(const OrderPool &) = delete;
  OrderPool &operator=(const OrderPool &) = delete;
  OrderPool(OrderPool &&) = delete;
  OrderPool &operator=(OrderPool &&) = delete;

  [[nodiscard]] Order *acquire() noexcept {
    if (in_use_) {
      return nullptr;
    }
    order_ = {};
    in_use_ = true;
    return &order_;
  }

  [[nodiscard]] bool release(Order *order) noexcept {
    if (!in_use_ || order != &order_) {
      return false;
    }

    in_use_ = false;
    return true;
  }
};