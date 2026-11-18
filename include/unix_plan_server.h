#pragma once
#include <array>
#include <string>
#include <memory>

#include "ipc_protocol.h"
#include "process_lock.h"
#include "stored_trading_state.h"
#include "trading_runtime.h"

// 接单回执≠成交回报。Accepted/Duplicate 表示这笔订单的准备状态已确定落盘。
// StaleId 表示编号已用过但超出最近128笔缓存，不能猜测成功，也不会再次下单。
enum class PlanStatus : std::int64_t {
    Accepted = 1,
    Rejected = 2,
    RetryLater = 3,
    Duplicate = 4,
    StaleId = 5,
    Conflict = 6,
    Stopping = 7,
    NotFound = 8
};

// 决策服务的 Unix 域 socket 入口。唯一调用者是交易线程；不另起接收线程。
// 一次服务一个决策连接，每连接最多一笔等待接单回执；已接下的订单可有多笔同时运行。
// 客户端断开只丢连接字节，不丢 plans/receipt/Engine 状态；重连按同一个订单编号查询。
class UnixPlanServer final : public TradePlanSource {
   public:
    UnixPlanServer(
        const std::string& path,
        std::int64_t execution_id,
        const StoredTradingState& startup, BrokerGateway* cancellation_gateway = nullptr
    );
    ~UnixPlanServer() override;
    // 独立只读连接供每日计划查询；交易路径仍只允许一个写入者。
    void enable_account_endpoint(const StoredTradingState&, std::array<std::int64_t, 3> identity);
    // 每轮由主循环在交易线程调用：收连接、收消息、发回执，全程非阻塞、系统调用次数有上限。
    // 成功投递一条计划或推进一次收发即返回 true，供主循环判断是否有进展。
    bool poll_plans(TradePlansQueue&, const Engine&, bool accepting) noexcept override;
    // 主循环处理完一条计划后回调：把 PlaceResult 与保存序号记入对应回执。
    // 回执发出仍在 poll_plans 里完成，等到该单的保存序号被确认后才回 Accepted。
    void on_plan_processed(const TradePlan&, PlaceResult, std::int64_t sequence) noexcept override;

   private:
    // 一笔计划的接单回执记录，留在环形缓存里供客户端断线后按编号查询。
    struct Receipt {
        std::array<std::int64_t, 9> fields{};  // 客户端原始字段：0=编号 1=方向 2=数量 3=价格 4..8=风控约束
        std::int64_t sequence{};   // 准备保存序号；保存被确认后才算 Accepted。0=未成功落盘
        PlaceResult result{};      // Engine 的下单结果，重复查询时原样返回
        bool processed{};          // 主循环已给出结果；false 时不能覆盖这条回执
        bool restored{};  // 数据库直接提供原始订单字段；不把新的风控参数再次应用于历史订单
    };
    std::unique_ptr<UnixPlanServer> account_endpoint_;
    std::array<std::int64_t, 3> identity_{};
    bool read_only_{};
    bool poll_client(TradePlansQueue&, const Engine&, bool accepting) noexcept;
    std::string path_;             // Unix socket 路径；启动时校验父目录为当前用户私有目录
    BrokerGateway* cancellation_gateway_{}; // main提供；只投递撤单，不改Engine资金状态。
    ProcessLock path_lock_;        // 同一路径只允许一个服务进程监听
    int listener_{-1}, client_{-1};  // 监听套接字；当前决策连接（同时最多一个）
    bool bound_{false}, identified_{false};  // socket 文件已创建（析构时要 unlink）；连接已通过 Hello 身份核对
    std::int64_t execution_id_{};   // 启动时绑定的执行 ID，Hello 必须一致，防连错账本
    std::int64_t highest_id_{};     // 已受理过的最大计划编号；低于它的新编号只能是 StaleId
    std::int64_t waiting_id_{};     // 正在等待接单回执的计划编号；0=没有等待
    bool duplicate_wait_{};         // 本次等待来自重复查询（Duplicate）而非新受理（Accepted）
    std::array<Receipt, 128> receipts_{};  // 最近 128 笔回执环形缓存；更早的只能回 StaleId
    std::size_t next_receipt_{};    // 回执缓存下一个写入位置，环形推进
    ipc::Bytes incoming_{}, outgoing_{};   // 收/发各复用一块定长帧缓冲，不为每条消息分配内存
    std::size_t received_{}, sent_{};      // 当前帧已收/已发字节数；短读短写下轮续传
    bool has_output_{};             // outgoing_ 里有一帧待发完；发完才收下一帧请求
    // 断开当前决策连接：只清连接相关状态，plans/回执/Engine 状态全部保留。
    void disconnect() noexcept;
    // 把一条消息编码进 outgoing_ 作为待发回执帧。
    void output(ipc::Message message) noexcept;
    // 按计划编号在回执缓存里查找；找不到返回 nullptr。
    Receipt* find(std::int64_t id) noexcept;
    // 组装一条 PlanResult 回执：编号 + 状态 + 下单结果 + 保存序号。
    void respond(
        std::int64_t id,
        PlanStatus status,
        PlaceResult result = {},
        std::int64_t sequence = 0
    ) noexcept;
    // 处理一帧已收全的请求：先身份核对，再分发到查账户 / 提交或查询计划。
    // 任何协议违规都直接 disconnect，不给违规客户端继续发单的机会。
    void handle(const ipc::Message&, TradePlansQueue&, const Engine&, bool accepting) noexcept;
};
