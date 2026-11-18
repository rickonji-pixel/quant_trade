#include "backtest/python_strategy.h"

#include <cerrno>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace backtest {
namespace {

void send_request(int fd, std::string_view request) {
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    while (!request.empty()) {
        const auto sent = send(fd, request.data(), request.size(), flags);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) throw std::runtime_error("发送Python策略请求失败");
        request.remove_prefix(static_cast<std::size_t>(sent));
    }
}

char receive_action(int fd) {
    char action{};
    ssize_t size;
    do {
        size = recv(fd, &action, 1, 0);
    } while (size < 0 && errno == EINTR);
    if (size != 1) throw std::runtime_error("Python策略连接断开或等待决策超时");
    return action;
}

}  // namespace

PythonStrategy::PythonStrategy(int socket_fd, TradingDay start_day, const TradingRules& rules, int timeout_seconds)
    : socket_fd_(socket_fd), start_day_(start_day), rules_(rules) {
    sockaddr_storage peer{};
    socklen_t peer_size = sizeof(peer);
    int type{};
    socklen_t type_size = sizeof(type);
    if (getsockopt(socket_fd_, SOL_SOCKET, SO_TYPE, &type, &type_size) != 0 || type != SOCK_STREAM ||
        getpeername(socket_fd_, reinterpret_cast<sockaddr*>(&peer), &peer_size) != 0 || peer.ss_family != AF_UNIX) {
        throw std::invalid_argument("Python策略需要已连接的Unix流式套接字");
    }
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    if (setsockopt(socket_fd_, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) != 0) {
        throw std::runtime_error("设置Python策略套接字失败");
    }
#endif
    const timeval timeout{timeout_seconds, 0};
    if (setsockopt(socket_fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        setsockopt(socket_fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
        throw std::runtime_error("设置Python策略套接字超时失败");
    }
}

PythonStrategy::~PythonStrategy() {
    close(socket_fd_);
}

void PythonStrategy::on_close(HistoryView history, const Portfolio& account, std::vector<OrderRequest>& output) {
    output.clear();
    const auto& today = history.get_days().back();
    if (today.day < start_day_) return;  // Python回测的预热日只进历史，不调用策略。

    const auto& position = account.get_position(0);
    const auto available = position.quantity - position.locked_quantity;
    // D1 日期 现金(万分之一元) 持股数 可卖股数\n
    const auto request = "D1 " + std::to_string(today.day) + ' ' + std::to_string(account.get_cash()) + ' ' +
        std::to_string(position.quantity) + ' ' + std::to_string(available) + '\n';
    send_request(socket_fd_, request);

    switch (receive_action(socket_fd_)) {
    case 'H':
        return;
    case 'B': {
        const bool size_at_execution = (rules_.execution_model == ExecutionModel::OpeningBookV3 || rules_.execution_model == ExecutionModel::OpeningWindowV4);
        const auto quantity = size_at_execution ? 0 : calculate_buy_quantity(account.get_cash(), today.bars[0].close, rules_);
        output.push_back({0, Side::Buy, quantity, 0, size_at_execution});
        return;
    }
    case 'S':
        if (available > 0) output.push_back({0, Side::Sell, available});
        return;
    default:
        throw std::runtime_error("Python策略返回了无效的套接字动作");
    }
}

}  // namespace backtest
