#pragma once

#include "backtest/backtest_engine.h"

namespace backtest {

// Python uses the same validated history bundle as this run. This adapter sends
// the current decision date and the account snapshot over a Unix stream socket.
class PythonStrategy final : public Strategy {
public:
    PythonStrategy(int socket_fd, TradingDay start_day, const TradingRules& rules, int timeout_seconds);
    ~PythonStrategy() override;
    PythonStrategy(const PythonStrategy&) = delete;
    PythonStrategy& operator=(const PythonStrategy&) = delete;
    void on_close(HistoryView, const Portfolio&, std::vector<OrderRequest>& output) override;

private:
    int socket_fd_;
    TradingDay start_day_;
    TradingRules rules_;
};

}  // namespace backtest
