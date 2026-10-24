#include "order_preparation.h"

PrepareResult prepare_order(const AccountState &account,
                            const OrderLimits &limits, std::int64_t id,
                            Side side, std::int64_t quantity,
                            std::int64_t limit_price) noexcept {
  if (!limits.valid()) {
    return {PrepareError::InvalidLimits};
  }

  if (!account.valid()) {
    return {PrepareError::InvalidAccount};
  }

  if (id <= 0 || quantity <= 0 || limit_price <= 0 ||
      (side != Side::Buy && side != Side::Sell)) {
    return {PrepareError::InvalidOrder};
  }

  if (quantity > limits.max_order_quantity) {
    return {PrepareError::QuantityLimit};
  }

  if (side == Side::Buy && quantity % limits.buy_quantity_step != 0) {
    return {PrepareError::QuantityStep};
  }

  if (limit_price % limits.price_tick != 0) {
    return {PrepareError::PriceTick};
  }

  constexpr auto max_amount = std::numeric_limits<std::int64_t>::max();
  if (limit_price > max_amount / quantity) {
    return {PrepareError::AmountOverflow};
  }

  const auto order_amount = quantity * limit_price;
  auto cash_to_reserve = limits.fee_reserve;

  if (side == Side::Buy) {
    if (account.position > limits.max_position ||
        quantity > limits.max_position - account.position) {
      return {PrepareError::PositionLimit};
    }

    if (order_amount > max_amount - cash_to_reserve) {
      return {PrepareError::AmountOverflow};
    }
    cash_to_reserve += order_amount;
  } else {
    if (quantity > account.available_position) {
      return {PrepareError::InsufficientPosition};
    }
  }

  const auto avaliable_cash = account.cash - account.reserved_cash;
  if (cash_to_reserve > avaliable_cash) {
    return {PrepareError::InsufficientCash};
  }

  PrepareResult result{PrepareError::None, account, {}};
  result.account.reserved_cash += cash_to_reserve;

  if (side == Side::Sell) {
    result.account.available_position -= quantity;
    result.account.reserved_position += quantity;
  }

  result.order.id = id;
  result.order.side = side;
  result.order.quantity = quantity;
  result.order.limit_price = limit_price;

  return result;
}