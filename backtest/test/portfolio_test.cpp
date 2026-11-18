#include "backtest/portfolio.h"

#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace {
using namespace backtest;
int failures = 0;
void check(bool passed, const char* description) {
    if (!passed) { ++failures; std::cerr << "失败：" << description << '\n'; }
}
void expect_unchanged(Portfolio& account, Fill fill, ApplyFillError expected, const char* name) {
    const auto old_cash = account.get_cash();
    const auto old_fee = account.get_total_fees();
    const auto old_a = account.get_position(0).quantity;
    const auto old_b = account.get_position(1).quantity;
    check(account.apply_fill(fill) == expected, name);
    check(account.get_cash() == old_cash && account.get_total_fees() == old_fee &&
          account.get_position(0).quantity == old_a && account.get_position(1).quantity == old_b,
          "失败时现金、费用以及两只股票的持仓全部不变");
}

void check_guards() {
    Portfolio account(10'000 * money_scale, 2);
    expect_unchanged(account, {2, Side::Buy, 100, money_scale, 0}, ApplyFillError::InvalidSymbol, "拒绝未知标的");
    expect_unchanged(account, {0, static_cast<Side>(9), 100, money_scale, 0}, ApplyFillError::InvalidSide, "拒绝非法方向");
    expect_unchanged(account, {0, Side::Buy, 0, money_scale, 0}, ApplyFillError::InvalidQuantity, "拒绝零数量");
    expect_unchanged(account, {0, Side::Buy, 100, 0, 0}, ApplyFillError::InvalidPrice, "拒绝零价格");
    expect_unchanged(account, {0, Side::Buy, 100, money_scale, -1}, ApplyFillError::InvalidFee, "拒绝负费用");
    expect_unchanged(account, {0, Side::Sell, 100, money_scale, 0}, ApplyFillError::InsufficientPosition, "禁止空仓卖出");
    expect_unchanged(account, {0, Side::Buy, 100, 100 * money_scale, 1}, ApplyFillError::InsufficientCash, "资金检查包含费用");
    constexpr auto maximum = std::numeric_limits<Money>::max();
    expect_unchanged(account, {0, Side::Buy, 2, maximum, 0}, ApplyFillError::ArithmeticOverflow, "乘法溢出不产生状态变动");
    expect_unchanged(account, {0, Side::Buy, 1, maximum, 100}, ApplyFillError::ArithmeticOverflow, "金额加费用溢出");
    bool rejected = false;
    try { Portfolio invalid(-1, 2); } catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "构造时拒绝负现金");
    rejected = false;
    try { Portfolio invalid(0, 0); } catch (const std::invalid_argument&) { rejected = true; }
    check(rejected, "构造时拒绝空标的表");
}

void check_accounting() {
    Portfolio account(10'000 * money_scale, 2);
    const auto first = account.apply_fill({0, Side::Buy, 100, 11 * money_scale, money_scale});
    check(first == ApplyFillError::None && account.get_cash() == 8'899 * money_scale &&
          account.get_position(0).quantity == 100 && account.get_position(1).quantity == 0 &&
          account.get_total_fees() == money_scale, "买入 A：只改 A 持仓，扣除共享现金和费用");
    check(account.apply_fill({1, Side::Buy, 100, 19 * money_scale, money_scale}) == ApplyFillError::None,
          "用剩余现金买入 B");
    check(account.get_cash() == 6'998 * money_scale && account.get_position(0).quantity == 100 &&
          account.get_position(1).quantity == 100 && account.get_total_fees() == 2 * money_scale,
          "两个标的共用一份现金，持仓分别保存");
    expect_unchanged(account, {1, Side::Buy, 400, 19 * money_scale, money_scale},
                     ApplyFillError::InsufficientCash, "第二只股票不能再次花掉初始现金");
    expect_unchanged(account, {0, Side::Sell, 101, 13 * money_scale, money_scale},
                     ApplyFillError::InsufficientPosition, "拒绝超过 A 持仓的卖出");
    check(account.apply_fill({0, Side::Sell, 100, 13 * money_scale, money_scale}) == ApplyFillError::None &&
          account.get_cash() == 8'297 * money_scale && account.get_position(0).quantity == 0 &&
          account.get_position(1).quantity == 100 && account.get_total_fees() == 3 * money_scale,
          "卖出 A，收入扣费后回到账户，可用于买入 B");
    check(account.apply_fill({1, Side::Buy, 100, 17 * money_scale, money_scale}) == ApplyFillError::None &&
          account.get_cash() == 6'596 * money_scale && account.get_position(1).quantity == 200 &&
          account.get_total_fees() == 4 * money_scale, "第三天：现金6596、B持仓200、累计费用4");

    Portfolio exact(101 * money_scale, 2);
    check(exact.apply_fill({0, Side::Buy, 1, 100 * money_scale, money_scale}) == ApplyFillError::None && exact.get_cash() == 0,
          "恰好够成交金额和费用时，允许现金归零");
    expect_unchanged(exact, {0, Side::Sell, 1, money_scale, 2 * money_scale}, ApplyFillError::InsufficientCash,
                     "卖出所得不足支付费用，且账户无现金时拒绝");
    Portfolio small_sale(105 * money_scale, 2);
    check(small_sale.apply_fill({0, Side::Buy, 1, 100 * money_scale, 0}) == ApplyFillError::None,
          "构造手续费高于小额卖出所得的边界场景");
    check(small_sale.apply_fill({0, Side::Sell, 1, money_scale, 2 * money_scale}) == ApplyFillError::None &&
          small_sale.get_cash() == 4 * money_scale && small_sale.get_position(0).quantity == 0,
          "卖出净收入为负但可支付费用时，正确扣减现金");

    Portfolio overflow(100 * money_scale, 2);
    check(overflow.apply_fill({0, Side::Buy, 1, money_scale, 0}) == ApplyFillError::None, "为卖出溢出准备持仓");
    expect_unchanged(overflow, {0, Side::Sell, 1, std::numeric_limits<Money>::max(), 0},
                     ApplyFillError::ArithmeticOverflow, "卖出收入使现金溢出时不改状态");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::string_view mode(argv[1]);
    if (mode == "checks") check_guards();
    else if (mode == "accounting") check_accounting();
    else return 2;
    std::cout << "失败项：" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
