#pragma once

#include <iostream>
#include <stdexcept>
#include <utility>

// 不依赖 assert，Release 构建也执行所有检查。
class TestChecks {
public:
  bool check(bool passed, const char *name) {
    ++checks_;
    if (!passed) {
      ++failures_;
      std::cerr << "失败：" << name << '\n';
    }
    return passed;
  }

  template <class Function>
  void rejects_invalid_argument(Function &&function, const char *name) {
    bool rejected = false;
    try {
      std::forward<Function>(function)();
    } catch (const std::invalid_argument &) {
      rejected = true;
    } catch (...) {
      // 其他异常不算通过。
    }
    check(rejected, name);
  }

  int finish() const {
    std::cout << checks_ << " 项检查，" << failures_ << " 项失败\n";
    return failures_ == 0 ? 0 : 1;
  }

private:
  int checks_{0};
  int failures_{0};
};
