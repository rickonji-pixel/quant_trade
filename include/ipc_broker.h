#pragma once
#include "broker_gateway.h"
#include "broker_report_source.h"
#include "ipc_protocol.h"
#include "local_queue.h"

// C++侧的券商适配器：把订单复制进发送队列，把Python回报解码进接收队列。
// 所有函数均由同一交易线程调用；不创建线程，不访问Python对象，不调用富途SDK。
// socket由构造函数接管，析构时关闭。调用者先完成券商Hello账户核对，再交给本对象；决策计划走独立Unix连接。
class IpcBroker final : public BrokerGateway, public BrokerReportSource {
   public:
    explicit IpcBroker(int socket_fd);
    ~IpcBroker() override;
    IpcBroker(const IpcBroker&) = delete;
    IpcBroker& operator=(const IpcBroker&) = delete;
    // 成功复制到有界队列即Submitted；尚未得到富途确认。
    // 队列满则RetryLater（本次未接管）；连接错误则Unknown，禁止重发猜测。
    [[nodiscard]] BrokerSubmitResult try_submit(const Order& order) noexcept override;
    [[nodiscard]] BrokerSubmitResult try_cancel(std::int64_t order_id) noexcept override;
    // 主循环每轮调用：最多32次系统调用，推进发送及接收，绝不等待socket可读/可写。
    [[nodiscard]] BrokerSourceError poll_reports(Clock::time_point now) noexcept override;
    // 查看接收队列队首的一条券商回报；队列空返回 nullptr。消费后须调用 pop_broker_report 出队。
    [[nodiscard]] const BrokerOrderReport* get_front_broker_report() const noexcept override;
    // 弹出队首回报。Engine 只有把该回报记账落盘后才调用，保证不丢回报。
    [[nodiscard]] bool pop_broker_report() noexcept override;
    // 发送队列里还没发完的订单帧数；退出通知前必须为 0，否则跳过通知避免谎称完成。
    [[nodiscard]] std::size_t get_pending_send_count() const noexcept {
        return outgoing_.get_size();
    }
    // 通道最后一次错误；非 None 后不再收发，主循环据此停止交易。
    [[nodiscard]] BrokerSourceError get_error() const noexcept { return error_; }

   private:
    int socket_fd_;  // 券商辅助进程的 socket，构造接管、析构关闭
    LocalQueue<ipc::Bytes, 64> outgoing_;       // 待发送订单帧；try_submit 生产，flush_one 消费
    LocalQueue<BrokerOrderReport, 64> incoming_;  // 已解码回报；receive_one 生产，Engine 消费
    std::size_t sent_bytes_{};  // 队首帧已发送的字节数；短写后下轮从这里继续
    ipc::Bytes receiving_{};    // 当前正在拼装的接收帧缓冲
    std::size_t received_bytes_{};  // 当前帧累计接收量；不足80字节不能解码
    BrokerSourceError error_{BrokerSourceError::None};  // 粘性错误：一旦置位不再收发
    bool flush_one() noexcept;    // 尽力发送队首帧的一部分；成功推进返回 true
    bool receive_one() noexcept;  // 尽力接收一帧的一部分；收满一帧则解码入队
};
