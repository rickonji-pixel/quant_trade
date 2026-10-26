#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

#include "broker_gateway.h"
#include "local_queue.h"
#include "order_index.h"
#include "order_pool.h"
#include "order_preparation.h"
#include "order_report.h"
#include "storage_message.h"

// place() 的返回状态；None 之外均表示本次下单没有成立，能否重试见各注释。
enum class PlaceError : std::uint8_t {
    None,                  // 保存请求已入队，尚未发单
    Halted,                // 已暂停接受新订单
    OrderCapacityReached,  // 已达到配置的活动订单数量上限，不改变已有订单
    InvalidOrderId,        // 订单编号无效或没有递增
    PreparationRejected,   // 下单准备检查未通过
    StorageQueueFull,      // 存储队列满，本次请求没有入队
    ReportBackpressure,    // 已保留一条未能入队的成交回报，先处理它再接新单
    SequenceExhausted,     // 存储序号已经达到上限
    OrderPoolError,        // 订单池状态与交易核心不一致
    OrderIndexError,       // 编号索引与订单池不一致，暂停并保留诊断
};

struct PlaceResult {
    // 默认值取失败：漏填字段时宁可误报失败，不能误报成功。
    PlaceError error{PlaceError::OrderPoolError};
    // 仅当 error == PreparationRejected 时有效，给出风控拒绝的具体原因。
    PrepareError prepare_error{PrepareError::None};
};

// on_storage_ack() 的返回状态；描述回执与当前候选状态的匹配结果。
enum class StorageAckError : std::uint8_t {
    None,           // 保存已确认；按记录目的待发、更新快照或回收终态订单
    StaleAck,       // 已确认序号的重复/旧回执，没有新的发单动作
    Halted,         // 暂停后到达的回执不能触发发单
    UnexpectedAck,  // 负序号、没有待确认记录、或序号与候选记录不匹配
    StorageFailed,  // 匹配的保存请求返回失败；保留现场
    InvalidState,   // 内部订单、候选记录不一致
};

enum class OrderReportError : std::uint8_t {
    None,          // 已入保存队列，工作状态已更新；尚非保存成功
    Duplicate,     // 已处理的相同累计值，不再记账
    Deferred,      // 队列满：Engine 已保留这条回报，poll 自动重试
    RetryLater,    // 仍有前一条回报待重试：本条未接管，调用方必须保留
    Halted,        // 已暂停：本条未接管，调用方必须保留
    UnknownOrder,  // 不在活动订单/近期终态缓存中；暂停并保留本条
    InvalidOrderState,   // 订单阶段或内部状态不允许记账；暂停并保留本条
    UpdateRejected,      // 记账检查失败；update_error 给出原因，暂停并保留本条
    SequenceExhausted,   // 存储序号用尽，无法再入保存队列；暂停并保留本条
};

struct OrderReportResult {
    OrderReportError error{OrderReportError::Halted};        // 处理结果
    ReportUpdateError update_error{ReportUpdateError::None}; // UpdateRejected 时的记账错误明细
};

struct EngineOptions {
    // 等待保存回执的上限（毫秒）；超过按 StorageTimeout 暂停。
    std::chrono::milliseconds storage_ack_timeout{2'000};
    // 等待券商接口接管的上限（毫秒）；超过按 BrokerSubmitTimeout
    // 暂停，不是成交超时。
    std::chrono::milliseconds broker_submit_timeout{1'000};
    // 活动订单数量上限；达到时 place() 返回 OrderCapacityReached，不动已有订单。
    std::size_t max_active_orders{OrderPool::capacity};
    // 暂忙后至少间隔这么久（毫秒）再尝试；不是交易线程 sleep。
    std::chrono::milliseconds broker_retry_interval{1};
    BoughtPositionAvailability bought_position_availability{
        BoughtPositionAvailability::AfterSettlement};
};

// 暂停原因；None 之外的值既表示已暂停，也保留触发原因供核对。
enum class EngineHaltReason : std::uint8_t {
    None,                  // 正常运行
    SequenceExhausted,     // 存储序号达到上限
    OrderPoolError,        // 订单池状态与交易核心不一致
    UnexpectedStorageAck,  // 回执与候选记录不匹配
    StorageFailed,         // 保存请求返回失败，现场已保留
    InvalidState,          // 内部状态不一致
    StorageTimeout,        // 等待保存回执超时
    BrokerSubmitTimeout,   // 等待券商提交结果超时
    BrokerRejected,        // 提交接口明确拒绝，尚非异步拒单回报
    BrokerOutcomeUnknown,  // 提交动作结果无法确认
    ClockWentBackwards,    // 观测到时间倒流（防御性检查，steady_clock 理论上单调）
    Stopped,               // 外部调用 stop() 主动暂停
    OrderIndexError,       // 编号索引与订单池不一致
    InvalidOrderReport,    // 无法安全记账，保留回报待核对
};

// 状态处理和每轮调度统一在一个 Engine 中，只由交易线程访问。
// Engine 不创建线程；存储线程通过队列交接，券商提交在当前线程直接调用。
class Engine {
   public:
    // 单调时钟，用于超时判断，不受系统时间调整影响。
    // time_point 的刻度单位由 Clock::duration
    // 决定：本机（AppleClang/libc++）为纳秒， 标准不保证；对外读数前用
    // duration_cast 显式换算。
    using Clock = std::chrono::steady_clock;

    // 只接受已经保存、完成启动核对且没有未完成订单的状态。
    // 两条存储队列及券商接口必须比本对象活得更久。
    // 请求队列唯一生产者、回执队列唯一消费者均为本对象所在的交易线程。
    Engine(StorageRequestsQueue& storage_requests, StorageAcksQueue& storage_acks,
           BrokerGateway& broker, const StorageSnapshot& initial_state, EngineOptions options = {});

    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
    Engine(Engine&&) = delete;
    Engine& operator=(Engine&&) = delete;

    // 准备订单并申请保存。返回成功只表示请求入队，尚未发往券商。
    [[nodiscard]] PlaceResult place(const OrderLimits& limits, std::int64_t id, Side side,
                                    std::int64_t quantity, std::int64_t limit_price,
                                    Clock::time_point now = Clock::now()) noexcept;

    // 交易线程从回执队列取出消息后调用；Ack 是 acknowledgement（确认回执）。
    // 回执可能成功或失败；匹配的成功回执才提交候选状态，并标记订单待发。
    // 失败/错配：暂停执行，保留候选记录、活动订单和等待状态，供后续核对。
    // 旧回执：sequence>=0 且 <= confirmed_snapshot_.sequence，忽略，不重复发单。
    [[nodiscard]] StorageAckError on_storage_ack(const StorageAck& ack,
                                                 Clock::time_point now = Clock::now()) noexcept;

    // 成交回报入口，必须由交易线程调用；券商的其他线程只能向适配层队列投递，
    // 不能直接调用。回报必须是同一订单有序的累计值；done 还要求最终费用已经完整。
    //
    // 内部链路：本函数 → process_order_report（找订单+前置检查）
    //   → prepare_order_report_update（纯函数校验并算出候选状态）
    //   → publish_order_update（亲写 2：入保存队列，更新工作状态）
    //   → 保存回执到达后 on_order_report_storage_confirmed（亲写 3：推进已确认状态）。
    //
    // 返回值决定调用方要不要保留这条回报：
    // - None / Duplicate：已接管并处理完，调用方无需再管。
    // - Deferred：队列满，Engine 已接管并保留这条回报，poll() 自动重试；
    //   重试完成前 place() 会被拒（ReportBackpressure）。
    // - RetryLater / Halted / 其他错误：本条【未接管】，引擎已暂停或被占用，
    //   调用方必须自己保留这条回报，核对后重试，绝不能丢弃。
    [[nodiscard]] OrderReportResult on_order_report(const BrokerOrderReport& broker_report,
                                                    Clock::time_point now = Clock::now()) noexcept;

    [[nodiscard]] bool get_has_deferred_broker_report() const noexcept {
        return deferred_broker_report_.has_value();
    }

    [[nodiscard]] const std::optional<BrokerOrderReport>& get_last_unapplied_broker_report() const noexcept {
        return last_unapplied_broker_report_;
    }

    // 仅保留最近64笔终态，供迟到重复回报核对；不代替完整历史查询。
    [[nodiscard]] std::optional<Order> get_completed_order(std::int64_t id) const noexcept;

    // 交易线程的事件循环用 steady_clock 判断超时后传入等待中的序号。
    // 仅匹配当前候选记录时暂停；不清理现场。陈旧计时事件不能影响新状态。
    [[nodiscard]] bool on_storage_timeout(std::int64_t sequence) noexcept;

    // 每轮最多处理16条保存回执、尝试16次提交；暂忙时停止本轮提交，不阻塞。
    // true 表示本轮至少一笔请求被接口接管；仍需用 get_halted 检查后续是否暂停。
    [[nodiscard]] bool poll(Clock::time_point now = Clock::now()) noexcept;
    // 暂停整个Engine：place、poll和回报处理都会停止，保留现有现场。
    // 优雅收尾时先在主循环停止接新计划，等回报与保存处理完，最后才调用stop。
    void stop() noexcept;

    // 已收到保存成功确认的账户。不能据此判断下一单的可用余额。
    [[nodiscard]] const AccountState& get_account() const noexcept {
        return confirmed_snapshot_.account;
    }

    // 下单检查使用这份账户：包含所有已接受订单的预留，即使保存回执尚未回来。
    [[nodiscard]] const AccountState& get_working_account() const noexcept {
        return working_account_;
    }

    // 未成交买单占用的待买数量预算；诊断/查询用。
    [[nodiscard]] std::int64_t get_pending_buy_quantity() const noexcept {
        return pending_buy_quantity_;
    }

    // 已落盘的保存序号。回执只有保存序号 <= 它才算确认；回执应答也用它做进度标记。
    [[nodiscard]] std::int64_t get_committed_sequence() const noexcept {
        return confirmed_snapshot_.sequence;
    }

    [[nodiscard]] std::int64_t get_last_requested_sequence() const noexcept {
        return last_requested_sequence_;
    }

    [[nodiscard]] std::size_t get_active_order_count() const noexcept {
        return order_pool_.get_size();
    }

    [[nodiscard]] bool get_has_active_order() const noexcept {
        return get_active_order_count() != 0;
    }

    [[nodiscard]] std::size_t get_pending_storage_count() const noexcept {
        return pending_saves_.get_size();
    }

    [[nodiscard]] bool get_awaiting_storage_ack() const noexcept {
        return get_pending_storage_count() != 0;
    }

    [[nodiscard]] std::size_t get_pending_broker_count() const noexcept {
        return ready_submissions_.get_size();
    }

    [[nodiscard]] bool get_awaiting_broker_submission() const noexcept {
        return get_pending_broker_count() != 0;
    }

    // 只允许交易线程查询；返回副本，不把池内对象借给其他线程。
    [[nodiscard]] std::optional<OrderEntry> get_order(std::int64_t id) const noexcept;
    // 兼容已有查询语义：返回等待提交队列的第一笔订单，而不是任意一笔活动订单。
    [[nodiscard]] std::optional<Order> get_pending_broker_order() const noexcept;

    [[nodiscard]] bool get_halted() const noexcept {
        return halt_reason_ != EngineHaltReason::None;
    }

    [[nodiscard]] EngineHaltReason get_halt_reason() const noexcept { return halt_reason_; }

    [[nodiscard]] const std::optional<BrokerSubmitResult>& get_last_broker_submit_result()
        const noexcept {
        return last_broker_submit_result_;
    }

   private:
    struct PendingSave {
        StorageSnapshot storage_snapshot{};  // 该序号对应的账户快照和订单；不是最新工作账户。
        // 对应订单在池中的句柄；保存确认后据此转移订单状态。
        OrderHandle order_handle{};
        // 入队时刻（纳秒刻度的时刻点）；保存等待超时的判断基准。
        Clock::time_point started_at{};
    };

    struct ReadySubmission {
        // 待发订单在池中的句柄；订单本体不随队列复制，仍留在池中。
        OrderHandle order_handle{};
        // 进入待发队列的时刻（纳秒刻度的时刻点）；提交等待超时的判断基准。
        Clock::time_point started_at{};
        // 最近一次提交尝试的时刻（纳秒刻度的时刻点）；暂忙后须间隔
        // broker_retry_interval 再试。
        std::optional<Clock::time_point> last_attempt_at{};
    };

    StorageRequestsQueue& storage_requests_;
    StorageAcksQueue& storage_acks_;
    BrokerGateway& broker_;
    EngineOptions options_;
    // 直接使用 include/order_pool.h 中的实现；保存所有尚未结束的订单。
    OrderPool order_pool_;

    // 固定容量编号索引：64项、128桶；运行中不扩容、不逐单分配。
    // 编号查找属于交易核心，池只提供槽位与有效期检查。
    OrderIndex<OrderPool::capacity> order_handles_by_id_;

    StorageSnapshot confirmed_snapshot_{};

    // [当前]工作账户：含全部已接受订单的预留（回执未到也计入），下单检查只用这份。
    AccountState working_account_{};

    // 最近一次申请保存的序号；可能仍在等待回执，尚未推进到 confirmed_snapshot_。
    std::int64_t last_requested_sequence_{0};

    // 最近一次接受的订单编号；新订单 id 必须大于它，挡住重复/过期计划。
    std::int64_t last_accepted_order_id_{0};

    // 所有未结束买单尚未成交的数量；成交扣增量，结束扣剩余量。
    std::int64_t pending_buy_quantity_{0};

    // 等待保存：记录哪些订单正在等保存确认。
    LocalQueue<PendingSave, OrderPool::capacity> pending_saves_;
    // 等待发单：记录哪些订单已经保存、等待发给券商。
    LocalQueue<ReadySubmission, OrderPool::capacity> ready_submissions_;

    // 只保留一条暂时无法发布的回报；存在时停止接单/发单，交还上游背压。
    std::optional<BrokerOrderReport> deferred_broker_report_{};

    std::optional<BrokerOrderReport> last_unapplied_broker_report_{};

    // 近期终态环形缓存：retire_completed_order 写入，get_completed_order 查询；
    // 写满后按 next_completed_slot_ 覆盖最旧一笔，只保最近 OrderPool::capacity 笔。
    std::array<Order, OrderPool::capacity> completed_orders_{};
    std::size_t next_completed_slot_{0}; // 环形缓存下一个写入槽位

    EngineHaltReason halt_reason_{EngineHaltReason::None};

    // 上次观测到的时间点（纳秒刻度的时刻点）；用于检测时间倒流。
    std::optional<Clock::time_point> last_observed_time_{};
    std::optional<BrokerSubmitResult> last_broker_submit_result_{};

    // 这三个函数是本单元亲写部分；完整实现和逐步说明见
    // docs/04-multiple-orders.md。
    // 把已准备订单正式发布：登记待保存记录并投递保存请求；成功返回 None。
    [[nodiscard]] PlaceResult publish_prepared_order(const PrepareResult& prepared,
                                                     OrderHandle handle,
                                                     Clock::time_point now) noexcept;
    // 订单准备记录保存成功后调用：推进已确认快照，把订单转入待发队列。
    // on_storage_ack 已检查序号、保存成功和记录目的。
    [[nodiscard]] bool on_order_preparation_storage_confirmed(Clock::time_point now) noexcept;
    // 从等待发单队列逐笔尝试向券商提交；暂忙按 broker_retry_interval 退避。
    [[nodiscard]] bool submit_ready_orders(Clock::time_point now) noexcept;

    // 亲写 2：回报记账成功后发布候选状态——登记待保存记录并投递保存请求，
    // 入队成功才把 next_* 推进为工作状态（保存确认还没到，已确认状态不动）。
    [[nodiscard]] bool publish_order_update(const ReportUpdateResult& updated, OrderHandle handle,
                                            Clock::time_point now) noexcept;
    // 亲写 3：订单回报记录保存成功后调用；只推进已确认快照，不能覆盖
    // 可能已包含后续成交的工作账户；订单终态确认后回收槽位。
    [[nodiscard]] bool on_order_report_storage_confirmed() noexcept;
    // 以下是配套检查/队列/诊断；完整说明见 docs/05-order-reports.md。
    // 回报处理主体：定位订单、调用纯函数算候选状态、再发布保存。
    [[nodiscard]] OrderReportResult process_order_report(const BrokerOrderReport& broker_report,
                                                         Clock::time_point now) noexcept;
    [[nodiscard]] bool enqueue_order_update(const StorageSnapshot& storage_snapshot, OrderHandle handle,
                                            Clock::time_point now) noexcept;
    // 回收已确认终态的订单：校验预留清零 → 删编号索引 → 归还池槽位 → 存近期终态缓存。
    [[nodiscard]] bool retire_completed_order(OrderHandle handle) noexcept;
    [[nodiscard]] OrderReportResult reject_order_report(
        const BrokerOrderReport& broker_report, OrderReportError error,
        ReportUpdateError detail = ReportUpdateError::None) noexcept;

    // 观测时间前进是否正常；检测到回拨返回 false（触发 ClockWentBackwards
    // 暂停）。
    [[nodiscard]] bool observe_time(Clock::time_point now) noexcept;

    // poll() 处理业务前的统一前置检查（时间观测、等待超时判定）。
    [[nodiscard]] bool check_before_poll(Clock::time_point now) noexcept;

    // 下单准备：以工作账户（含全部预留）为基准做风控检查并计算预留变更。
    [[nodiscard]] PrepareResult prepare_with_all_reservations(
        const OrderLimits& limits, std::int64_t id, Side side, std::int64_t quantity,
        std::int64_t limit_price) const noexcept;
    // 把保存快照排入待保存队列并投递到存储请求队列；入队失败返回 false。
    [[nodiscard]] bool enqueue_prepared_save(const StorageSnapshot& storage_snapshot, OrderHandle handle,
                                             Clock::time_point now) noexcept;
    // 发布失败时回收本次订单：释放池位、撤销预留，返回对应的失败结果。
    [[nodiscard]] PlaceResult reject_unpublished_order(OrderHandle handle) noexcept;
    // 取出下一笔可提交的待发订单（跳过暂忙退避期）；没有可提交的返回 nullptr。
    [[nodiscard]] OrderEntry* get_next_submission(Clock::time_point now) noexcept;
    // 处理券商提交结果：接受则结束该单等待，暂忙记录重试时刻，异常按原因暂停。
    [[nodiscard]] bool check_submit_result(OrderEntry& entry, const BrokerSubmitResult& result,
                                           Clock::time_point now) noexcept;
};
