#include "ipc_broker.h"

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <stdexcept>

// 接管 main 里 BrokerProcess 移交的 socket：设为非阻塞并抑制 SIGPIPE。
// 非阻塞保证 poll_reports 绝不卡住交易线程；任一步失败都关闭 fd 再抛出。
IpcBroker::IpcBroker(int socket_fd) : socket_fd_(socket_fd) {
    const int flags = fcntl(socket_fd_, F_GETFL, 0);
    if (flags < 0 || fcntl(socket_fd_, F_SETFL, flags | O_NONBLOCK) < 0) {
        if (socket_fd_ >= 0) close(socket_fd_);
        throw std::runtime_error("cannot configure nonblocking IPC socket");
    }
#ifdef SO_NOSIGPIPE
    const int enabled = 1;
    if (setsockopt(socket_fd_, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) < 0) {
        close(socket_fd_);
        throw std::runtime_error("cannot disable SIGPIPE");
    }
#endif
}
IpcBroker::~IpcBroker() { close(socket_fd_); }
BrokerSubmitResult IpcBroker::try_submit(const Order& order) noexcept {
    if (error_ != BrokerSourceError::None) return {BrokerSubmitStatus::Unknown, -1};
    if (order.id <= 0 || order.quantity <= 0 || order.limit_price <= 0 ||
        (order.side != Side::Buy && order.side != Side::Sell) || order.done ||
        order.filled_quantity || order.filled_amount || order.fee) {
        return {BrokerSubmitStatus::Rejected, -2};
    }
    const auto bytes = ipc::encode(
        {ipc::Type::Submit,
         {order.id, static_cast<std::int64_t>(order.side), order.quantity, order.limit_price}}
    );
    return {
        outgoing_.push(bytes) ? BrokerSubmitStatus::Submitted : BrokerSubmitStatus::RetryLater, 0
    };
}
BrokerSubmitResult IpcBroker::try_cancel(std::int64_t id) noexcept {
    if (error_ != BrokerSourceError::None) return {BrokerSubmitStatus::Unknown, -1};
    if (id <= 0) return {BrokerSubmitStatus::Rejected, -2};
    return {outgoing_.push(ipc::encode({ipc::Type::CancelSubmit, {id}}))
                ? BrokerSubmitStatus::Submitted : BrokerSubmitStatus::RetryLater, 0};
}
// 发送一部分队首帧。EAGAIN（现在发不了）保留队首及偏移，绝不把半帧当作成功。
bool IpcBroker::flush_one() noexcept {
    const auto* frame = outgoing_.get_front();
    if (!frame) return false;
#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    const auto count =
        send(socket_fd_, frame->data() + sent_bytes_, ipc::frame_size - sent_bytes_, flags);
    if (count > 0) {
        sent_bytes_ += static_cast<std::size_t>(count);
        if (sent_bytes_ == ipc::frame_size) {
            (void)outgoing_.pop_front();
            sent_bytes_ = 0;
        }
        return true;
    }
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return false;
    error_ = BrokerSourceError::Disconnected;
    return false;
}
// 回报队列满时不再recv，让操作系统的socket缓冲自然产生背压，不覆盖未消费回报。
bool IpcBroker::receive_one() noexcept {
    if (incoming_.get_full()) return false;
    const auto count =
        recv(socket_fd_, receiving_.data() + received_bytes_, ipc::frame_size - received_bytes_, 0);
    if (count > 0) {
        received_bytes_ += static_cast<std::size_t>(count);
        if (received_bytes_ != ipc::frame_size) return true;
        received_bytes_ = 0;
        const auto decoded = ipc::decode(receiving_);
        if (!decoded) {
            error_ = BrokerSourceError::InvalidMessage;
            return false;
        }
        if (decoded->type == ipc::Type::Failure) {
            error_ = BrokerSourceError::OutcomeUnknown;
            return false;
        }
        const auto& v = decoded->values;
        if (decoded->type != ipc::Type::Report || v[0] <= 0 || v[1] < 0 || v[2] < 0 || v[3] < 0 ||
            (v[4] != 0 && v[4] != 1) || v[5] || v[6] || v[7] || v[8]) {
            error_ = BrokerSourceError::InvalidMessage;
            return false;
        }
        if (!incoming_.push({v[0], v[1], v[2], v[3], v[4] != 0})) {
            error_ = BrokerSourceError::InvalidMessage;
            return false;
        }
        return true;
    }
    if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return false;
    error_ = BrokerSourceError::Disconnected;  // EOF含半帧也不能当成正常结束
    return false;
}
BrokerSourceError IpcBroker::poll_reports(Clock::time_point) noexcept {
    if (error_ != BrokerSourceError::None) return error_;
    for (unsigned i = 0; i < 16 && error_ == BrokerSourceError::None; ++i) {
        const bool sent = flush_one();
        if (error_ != BrokerSourceError::None) break;
        const bool received = receive_one();
        if (!sent && !received) break;
    }
    return error_;
}
const BrokerOrderReport* IpcBroker::get_front_broker_report() const noexcept {
    return incoming_.get_front();
}
bool IpcBroker::pop_broker_report() noexcept { return incoming_.pop_front(); }
