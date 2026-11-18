#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

// IPC = Inter-Process Communication，进程间通信。本协议连接 Python 适配进程与 C++。
// 每帧固定80字节：4字节标识 QTR1，2字节版本，2字节类型，9个64位有符号整数。
// 所有整数使用网络字节序（高字节在前）。逐字段编码，不依赖结构体填充或CPU字节序。
namespace ipc {
constexpr std::size_t frame_size = 80;
using Bytes = std::array<std::uint8_t, frame_size>;
enum class Type : std::uint16_t {
    CancelPlan = 13,     // 决策侧请求撤销本地order_id；其余字段0
    CancelSubmit = 14,   // C++转给券商辅助进程的撤单命令
    CancelResult = 15,   // id,status：0已排队，1已结束，2稍后重试，3未知编号，4失败
    LookupPlan = 12,    // 与Plan相同字段；只核对，不接单。用于断线后先确认上一次结果
    DecisionHello = 8,  // execution_id；仅用于决策连接身份核对
    AccountState =
        9,  // execution_id,账户5字段,committed_sequence,max_order_id,active_orders(-1=停止接单)
    PlanResult = 10,  // order_id,status,place_error,prepare_error,save_sequence
    GetAccount = 11,  // 全0；读取交易服务当前工作账户，包含已接受订单的预留
    Hello = 1,  // 启动：execution_id,cash,reserved_cash,position,available,reserved,plan_count,0,0
    Plan =
        2,  // id,side,quantity,price,max_quantity,max_position,quantity_step,price_tick,fee_reserve
    Submit = 3,          // id,side,quantity,price；剩余字段为0
    Report = 4,          // id,cumulative_quantity,cumulative_amount,cumulative_fee,done
    Failure = 5,         // 错误编号；收到后暂停，不猜测订单是否已发送
    NeverSubmitted = 7,  // 仅用于离线核对：完整账本证明从未调用SDK
    Finished =
        6,  // reason,cash,reserved_cash,position,available,reserved,sequence,accepted,rejected
};
struct Message {
    Type type{};
    std::array<std::int64_t, 9> values{};
};
// 编码只写固定数组，不分配内存；调用者应使用有效Type。
[[nodiscard]] Bytes encode(const Message& message) noexcept;
// 解码验证标识、版本和类型；字段的业务检查由使用它的边界层负责。
[[nodiscard]] std::optional<Message> decode(const Bytes& bytes) noexcept;
}  // namespace ipc
