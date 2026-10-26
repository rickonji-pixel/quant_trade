#include "engine.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <stdexcept>

#include "order.h"
#include "order_state.h"
#include "storage_message.h"

// 装配入口（main 第2步调用）：接收已落盘的启动账户，建立双账户快照。
// confirmed_snapshot_/working_account_ 从同一初始快照出发，此后各自演化。
// 校验很严：初始状态必须是无预留的已保存账户，宁可启动失败也不带脏状态开跑。
Engine::Engine(
    StorageRequestsQueue& storage_requests,
    StorageAcksQueue& storage_acks,
    BrokerGateway& broker,
    const StorageSnapshot& initial_state,
    EngineOptions options
)
    : storage_requests_(storage_requests),
      storage_acks_(storage_acks),
      broker_(broker),
      options_(options),
      confirmed_snapshot_(initial_state),
      working_account_(initial_state.account),
      last_requested_sequence_(initial_state.sequence),
      last_accepted_order_id_(std::max(initial_state.max_order_id, initial_state.order.id)) {
    if (options_.storage_ack_timeout.count() <= 0 || options_.broker_submit_timeout.count() <= 0 ||
        options_.broker_retry_interval.count() <= 0 ||
        options_.broker_retry_interval > options_.broker_submit_timeout ||
        !options_.max_active_orders || options_.max_active_orders > OrderPool::capacity ||
        (options_.bought_position_availability != BoughtPositionAvailability::AfterSettlement &&
         options_.bought_position_availability !=
             BoughtPositionAvailability::ImmediatelySellable)) {
        throw std::invalid_argument("invalid engine timeout, retry interval or order capacity");
    }

    const auto& account = initial_state.account;
    const auto& order = initial_state.order;
    if (initial_state.max_order_id < 0 || initial_state.sequence < 0 ||
        initial_state.purpose != StoragePurpose::StateUpdate ||
        !account.valid() || account.reserved_cash != 0 || account.reserved_position != 0 ||
        order.id < 0 || (order.id != 0 && !order.done)) {
        throw std::invalid_argument("Engine requires a saved startup account with no reservations");
    }
}

// 同一个交易线程调用；成功仅表示保存请求入队，不表示已保存或已发单。
// 接受第二单时必须看到第一单已占用的资源，不能等第一单的保存回执才做风控预留。
PlaceResult Engine::place(
    const OrderLimits& limits,
    std::int64_t id,
    Side side,
    std::int64_t quantity,
    std::int64_t limit_price,
    Clock::time_point now
) noexcept {
    if (!check_before_poll(now)) {
        return {PlaceError::Halted};
    }

    if (deferred_broker_report_) {
        return {PlaceError::ReportBackpressure};
    }
    if (id <= last_accepted_order_id_) {
        return {PlaceError::InvalidOrderId};
    }

    if (last_requested_sequence_ == std::numeric_limits<std::int64_t>::max()) {
        halt_reason_ = EngineHaltReason::SequenceExhausted;
        return {PlaceError::SequenceExhausted};
    }

    if (order_pool_.get_size() >= options_.max_active_orders) {
        return {PlaceError::OrderCapacityReached};
    }

    if (pending_saves_.get_full()) {
        return {PlaceError::StorageQueueFull};
    }
    const auto prepared = prepare_with_all_reservations(limits, id, side, quantity, limit_price);
    if (prepared.error != PrepareError::None) {
        return {PlaceError::PreparationRejected, prepared.error};
    }

    // 用户手写的池分配槽位；后续本地队列保存句柄，不搬动这个活动订单。
    const auto handle = order_pool_.acquire(prepared.order);
    if (!handle) {
        halt_reason_ = EngineHaltReason::OrderPoolError;
        return {PlaceError::OrderPoolError};
    }

    // 固定数组索引不分配内存；失败表示内部容量/关联出现不一致。
    if (!order_handles_by_id_.insert(id, *handle)) {
        const bool released = order_pool_.release(*handle);
        halt_reason_ =
            released ? EngineHaltReason::OrderIndexError : EngineHaltReason::OrderPoolError;
        return {released ? PlaceError::OrderIndexError : PlaceError::OrderPoolError};
    }
    return publish_prepared_order(prepared, *handle, now);
}

// 生成prepare
PrepareResult Engine::prepare_with_all_reservations(
    const OrderLimits& limits,
    std::int64_t id,
    Side side,
    std::int64_t quantity,
    std::int64_t limit_price
) const noexcept {
    // 先让已有纯函数完成参数和金额检查；所有现金/可卖数量均来自工作账户。
    auto prepared = prepare_order(working_account_, limits, id, side, quantity, limit_price);
    if (prepared.error != PrepareError::None || side != Side::Buy) {
        return prepared;
    }

    // prepare_order 已保证 position <= max_position 且 quantity 合法。
    const auto remaining_capacity = limits.max_position - working_account_.position;
    if (pending_buy_quantity_ > remaining_capacity ||
        quantity > remaining_capacity - pending_buy_quantity_) {
        return {PrepareError::PositionLimit};
    }
    return prepared;
}

// 亲写 1：订单被接受时，发布保存请求并推进包含全部预留的工作账户。
PlaceResult Engine::publish_prepared_order(
    const PrepareResult& prepared,
    OrderHandle handle,
    Clock::time_point now
) noexcept {
    const StorageSnapshot storage_snapshot{
        .sequence = last_requested_sequence_ + 1,
        .account = prepared.account,
        .order = prepared.order,
        .purpose = StoragePurpose::PrepareSubmit,
        // 这次事务同时保存本单份额，启动时无需再推算。
        .order_reserved_cash = prepared.account.reserved_cash - working_account_.reserved_cash,
        .order_reserved_position =
            prepared.account.reserved_position - working_account_.reserved_position,
        .max_order_id = prepared.order.id,
    };

    if (!enqueue_prepared_save(storage_snapshot, handle, now)) {
        return reject_unpublished_order(handle);
    }

    auto& entry = *order_pool_.get(handle);

    // 新旧账户快照做差，得到本单占用的现金/持仓：
    // working_account_ 还是下单前的旧快照，包含之前各活动订单的预留；
    // prepared.account 是叠加本单预留后的新快照。两者相减，
    // 就是本单自己贡献的预留量，记在 entry 里，
    // 以后结束订单时只释放它自己的部分，不动其他订单的预留。
    entry.reserved_cash = prepared.account.reserved_cash - working_account_.reserved_cash;
    entry.reserved_position =
        prepared.account.reserved_position - working_account_.reserved_position;

    // 差值已存入 entry，现在把工作账户整体推进到新快照，
    // 让下一笔下单能看到本单已占用的资源。
    working_account_ = prepared.account;
    last_requested_sequence_ = storage_snapshot.sequence;
    last_accepted_order_id_ = prepared.order.id;

    if (prepared.order.side == Side::Buy) {
        pending_buy_quantity_ += prepared.order.quantity;
    }

    return {PlaceError::None};
}

bool Engine::enqueue_prepared_save(
    const StorageSnapshot& storage_snapshot,
    OrderHandle handle,
    Clock::time_point now
) noexcept {
    const auto* entry = order_pool_.get(handle);

    if (!entry || entry->order.id != storage_snapshot.order.id || pending_saves_.get_full()) {
        halt_reason_ = EngineHaltReason::InvalidState;
        return false;
    }

    // pending_saves_ 是本线程的 LocalQueue；storage_requests_ 是跨线程
    // SpscQueue。
    // 本地先记录关联关系，再发布给存储线程。交易线程不会在此函数中重入处理回执。
    if (!pending_saves_.push({storage_snapshot, handle, now})) {
        halt_reason_ = EngineHaltReason::InvalidState;
        return false;
    }
    if (storage_requests_.push(storage_snapshot)) {
        return true;
    }
    (void)pending_saves_.pop_back();  // 确定没有发布，只撤回本次请求。
    return false;
}

PlaceResult Engine::reject_unpublished_order(OrderHandle handle) noexcept {
    const auto* entry = order_pool_.get(handle);
    if (!entry) {
        halt_reason_ = EngineHaltReason::OrderPoolError;
        return {PlaceError::OrderPoolError};
    }

    // 仅撤回尚未发布的订单：索引校验编号与句柄，再归还对应槽位。
    if (!order_handles_by_id_.erase(entry->order.id, handle)) {
        halt_reason_ = EngineHaltReason::OrderIndexError;
        return {PlaceError::OrderIndexError};
    }
    if (!order_pool_.release(handle)) {
        halt_reason_ = EngineHaltReason::OrderPoolError;
        return {PlaceError::OrderPoolError};
    }
    return {get_halted() ? PlaceError::Halted : PlaceError::StorageQueueFull};
}

/**
on_storage_ack
  │ 校验序号、确认保存成功
  │
  ├─ 订单准备记录
  │    → on_order_preparation_storage_confirmed
  │    → 订单进入待发队列，随后提交券商
  │
  └─ 订单回报记录
       → on_order_report_storage_confirmed
       → 确认快照，终态时回收订单
 */
StorageAckError Engine::on_storage_ack(const StorageAck& ack, Clock::time_point now) noexcept {
    if (!check_before_poll(now)) {
        return StorageAckError::Halted;
    }
    if (ack.sequence < 0) {
        halt_reason_ = EngineHaltReason::UnexpectedStorageAck;
        return StorageAckError::UnexpectedAck;
    }
    if (ack.sequence <= confirmed_snapshot_.sequence) {
        return StorageAckError::StaleAck;
    }

    const auto* pending = pending_saves_.get_front();
    // 当前只有一个存储线程且按序保存，因此回执必须对应等待队首，不能跳过失败记录。
    if (!pending || ack.sequence != pending->storage_snapshot.sequence) {
        halt_reason_ = EngineHaltReason::UnexpectedStorageAck;
        return StorageAckError::UnexpectedAck;
    }

    if (ack.error_code != 0) {
        halt_reason_ = EngineHaltReason::StorageFailed;
        return StorageAckError::StorageFailed;
    }

    const auto* entry = order_pool_.get(pending->order_handle);
    const auto& storage_snapshot = pending->storage_snapshot;
    if (!entry || entry->order.id != storage_snapshot.order.id || !storage_snapshot.account.valid()) {
        halt_reason_ = EngineHaltReason::InvalidState;
        return StorageAckError::InvalidState;
    }
    if (storage_snapshot.purpose == StoragePurpose::PrepareSubmit) {
        if (entry->phase != OrderPhase::AwaitingStorage || entry->order.done ||
            ready_submissions_.get_full()) {
            halt_reason_ = EngineHaltReason::InvalidState;
            return StorageAckError::InvalidState;
        }
        return on_order_preparation_storage_confirmed(now) ? StorageAckError::None
                                                           : StorageAckError::InvalidState;
    }

    // 订单内存可能已处理了更晚回报，所以这里只要求保存快照不领先内存。
    if (storage_snapshot.purpose != StoragePurpose::ReportAccounting ||
        (entry->phase != OrderPhase::Submitted &&
         entry->phase != OrderPhase::AwaitingFinalStorage) ||
        storage_snapshot.order.filled_quantity > entry->order.filled_quantity ||
        storage_snapshot.order.filled_amount > entry->order.filled_amount ||
        storage_snapshot.order.fee > entry->order.fee ||
        (storage_snapshot.order.done &&
         (!entry->order.done || entry->phase != OrderPhase::AwaitingFinalStorage ||
          entry->reserved_cash != 0 || entry->reserved_position != 0 ||
          storage_snapshot.order.filled_quantity != entry->order.filled_quantity ||
          storage_snapshot.order.filled_amount != entry->order.filled_amount ||
          storage_snapshot.order.fee != entry->order.fee))) {
        halt_reason_ = EngineHaltReason::InvalidState;
        return StorageAckError::InvalidState;
    }
    return on_order_report_storage_confirmed() ? StorageAckError::None
                                               : StorageAckError::InvalidState;
}

// 订单准备记录保存成功后的处理：推进已确认账户并转入待发队列。
// 不能覆盖包含后续订单预留的工作账户。
bool Engine::on_order_preparation_storage_confirmed(Clock::time_point now) noexcept {
    const auto pending = pending_saves_.get_front();

    bool res = ready_submissions_.push({pending->order_handle, now, std::nullopt});

    if (!res) {
        halt_reason_ = EngineHaltReason::InvalidState;
        return false;
    }

    confirmed_snapshot_ = pending->storage_snapshot;
    order_pool_.get(pending->order_handle)->phase = OrderPhase::AwaitingBrokerSubmission;

    pending_saves_.pop_front();
    return true;
}

bool Engine::on_storage_timeout(std::int64_t sequence) noexcept {
    const auto* pending = pending_saves_.get_front();
    if (get_halted() || !pending || pending->storage_snapshot.sequence != sequence) {
        return false;
    }
    halt_reason_ = EngineHaltReason::StorageTimeout;
    return true;
}

bool Engine::observe_time(Clock::time_point now) noexcept {
    if (last_observed_time_ && now < *last_observed_time_) {
        halt_reason_ = EngineHaltReason::ClockWentBackwards;
        return false;
    }
    last_observed_time_ = now;
    return true;
}

bool Engine::check_before_poll(Clock::time_point now) noexcept {
    if (get_halted() || !observe_time(now)) {
        return false;
    }

    // 两条本地队列都按进入时间排序，队首就是最早的期限，无需每轮扫描整个订单池。
    if (const auto* pending = pending_saves_.get_front()) {
        if (now - pending->started_at >= options_.storage_ack_timeout) {
            (void)on_storage_timeout(pending->storage_snapshot.sequence);
            return false;
        }
    }

    if (const auto* ready = ready_submissions_.get_front()) {
        if (now - ready->started_at >= options_.broker_submit_timeout) {
            halt_reason_ = EngineHaltReason::BrokerSubmitTimeout;
            return false;
        }
    }
    return true;
}

OrderEntry* Engine::get_next_submission(Clock::time_point now) noexcept {
    if (!check_before_poll(now) || deferred_broker_report_) {
        return nullptr;
    }
    const auto* ready = ready_submissions_.get_front();
    if (!ready) {
        return nullptr;
    }

    auto* entry = order_pool_.get(ready->order_handle);
    if (!entry || entry->phase != OrderPhase::AwaitingBrokerSubmission || entry->order.done) {
        halt_reason_ = EngineHaltReason::InvalidState;
        return nullptr;
    }

    if (ready->last_attempt_at && now - *ready->last_attempt_at < options_.broker_retry_interval) {
        return nullptr;
    }
    return entry;
}

bool Engine::check_submit_result(
    OrderEntry& entry,
    const BrokerSubmitResult& result,
    Clock::time_point now
) noexcept {
    last_broker_submit_result_ = result;
    entry.last_submit_result = result;
    switch (result.status) {
        case BrokerSubmitStatus::Submitted:
            return true;
        case BrokerSubmitStatus::RetryLater:
            // 保留同一队首，按接受顺序提交；暂忙期间不继续调用后面的订单。
            // 只记录这次尝试时间，不延后最初的提交等待期限。
            ready_submissions_.get_front()->last_attempt_at = now;
            return false;
        case BrokerSubmitStatus::Rejected:
            halt_reason_ = EngineHaltReason::BrokerRejected;
            return false;
        case BrokerSubmitStatus::Unknown:
        default:
            halt_reason_ = EngineHaltReason::BrokerOutcomeUnknown;
            return false;
    }
}

// 亲写 3：逐笔提交已经确认保存的订单，成功后只移出待发队列，不释放订单池槽位。
bool Engine::submit_ready_orders(Clock::time_point now) noexcept {
    bool submitted_any = false;
    constexpr int max_submissions_per_poll = 16;

    for (int cnt = 0; cnt < max_submissions_per_poll; ++cnt) {
        auto* entry = get_next_submission(now);
        if (!entry) {
            break;
        }

        const auto result = broker_.try_submit(entry->order);
        if (!check_submit_result(*entry, result, now)) {
            break;
        }

        entry->phase = OrderPhase::Submitted;
        (void)ready_submissions_.pop_front();
        submitted_any = true;
    }

    return submitted_any;
}

// 保留你写的取回执流程；提交部分改为处理待发订单队列。
bool Engine::poll(Clock::time_point now) noexcept {
    if (!check_before_poll(now)) {
        return false;
    }

    const int max_acks_per_poll = 16;
    for (int i = 0; i < max_acks_per_poll; ++i) {
        StorageAck ack{};
        if (!storage_acks_.pop(ack)) {
            break;
        }

        (void)on_storage_ack(ack, now);
        if (get_halted()) {
            return false;
        }
    }
    // 上次因队列满被推迟的回报：本轮自动重试；处理成功才放行，
    // 仍失败或已暂停则本轮照旧返回 false。
    if (deferred_broker_report_) {
        const auto result = process_order_report(*deferred_broker_report_, now);
        if (result.error == OrderReportError::None || result.error == OrderReportError::Duplicate) {
            deferred_broker_report_.reset();
        }
        if (get_halted() || deferred_broker_report_) {
            return false;
        }
    }
    return submit_ready_orders(now);
}

void Engine::stop() noexcept {
    if (!get_halted()) {
        halt_reason_ = EngineHaltReason::Stopped;
    }
}

std::optional<OrderEntry> Engine::get_order(std::int64_t id) const noexcept {
    const auto handle = order_handles_by_id_.get_handle(id);
    if (!handle) {
        return std::nullopt;
    }
    const auto* entry = order_pool_.get(*handle);
    return entry && entry->order.id == id ? std::optional<OrderEntry>(*entry) : std::nullopt;
}

std::optional<Order> Engine::get_pending_broker_order() const noexcept {
    const auto* ready = ready_submissions_.get_front();
    if (!ready) {
        return std::nullopt;
    }
    const auto* entry = order_pool_.get(ready->order_handle);
    return entry ? std::optional<Order>(entry->order) : std::nullopt;
}

// 回报处理入口；链路全景和返回值约定见 engine.h 的声明注释。
// 做三件事：统一前置检查 → 有积压回报时先让路（RetryLater）→ 交给处理主体。
OrderReportResult
Engine::on_order_report(const BrokerOrderReport& broker_report, Clock::time_point now) noexcept {
    if (!check_before_poll(now)) {
        return {OrderReportError::Halted};
    }
    if (deferred_broker_report_) {
        return {OrderReportError::RetryLater};
    }
    return process_order_report(broker_report, now);
}

// 拒绝路径的共用出口：把这条回报存进 last_unapplied_broker_report_（保留现场），
// 再按失败类型触发暂停；调用方仍持有回报，核对清楚前不能继续交易。
OrderReportResult Engine::reject_order_report(
    const BrokerOrderReport& broker_report,
    OrderReportError error,
    ReportUpdateError detail
) noexcept {
    last_unapplied_broker_report_ = broker_report;
    halt_reason_ = error == OrderReportError::SequenceExhausted
                       ? EngineHaltReason::SequenceExhausted
                       : EngineHaltReason::InvalidOrderReport;
    return {error, detail};
}

// 回报处理主体，按顺序四步走：
// 1) 查编号索引找活动订单；查不到就去近期终态缓存找——
//    完全相同的迟到回报认作 Duplicate，其余一律拒绝并留现场。
// 2) 校验订单阶段（必须已交给券商），再调纯函数算出记账候选状态。
// 3) 记账失败拒绝留现场；成功还要查序号余量、核对买入挂量守恒。
// 4) 发布候选状态；队列满不丢单——回报存进 deferred_broker_report_ 等 poll 重试。
OrderReportResult
Engine::process_order_report(const BrokerOrderReport& broker_report, Clock::time_point now) noexcept {
    const auto handle = order_handles_by_id_.get_handle(broker_report.order_id);

    if (!handle) {
        const auto completed = get_completed_order(broker_report.order_id);
        if (!completed) {
            return reject_order_report(broker_report, OrderReportError::UnknownOrder);
        }

        if (broker_report.done && broker_report.cumulative_filled_quantity == completed->filled_quantity &&
            broker_report.cumulative_filled_amount == completed->filled_amount &&
            broker_report.cumulative_fee == completed->fee) {
            return {OrderReportError::Duplicate};
        }

        return reject_order_report(
            broker_report, OrderReportError::UpdateRejected, ReportUpdateError::OrderAlreadyDone
        );
    }

    const auto* entry = order_pool_.get(*handle);
    if (!entry || entry->order.id != broker_report.order_id ||
        (entry->phase != OrderPhase::Submitted &&
         entry->phase != OrderPhase::AwaitingFinalStorage)) {
        return reject_order_report(broker_report, OrderReportError::InvalidOrderState);
    }
    const auto updated = check_prepare_order_report_update(
        working_account_, *entry, broker_report, options_.bought_position_availability
    );
    if (updated.error == ReportUpdateError::Duplicate) {
        return {OrderReportError::Duplicate};
    }
    if (updated.error != ReportUpdateError::None) {
        return reject_order_report(broker_report, OrderReportError::UpdateRejected, updated.error);
    }
    if (last_requested_sequence_ == std::numeric_limits<std::int64_t>::max()) {
        return reject_order_report(broker_report, OrderReportError::SequenceExhausted);
    }
    if (entry->order.side == Side::Buy) {
        const auto old_remaining = entry->order.quantity - entry->order.filled_quantity;
        const auto new_remaining =
            broker_report.done ? 0 : entry->order.quantity - broker_report.cumulative_filled_quantity;
        if (pending_buy_quantity_ < old_remaining - new_remaining) {
            return reject_order_report(broker_report, OrderReportError::InvalidOrderState);
        }
    }

    if (!publish_order_update(updated, *handle, now)) {
        // 本地队列满或跨线程队列满：保留真实发生的回报，禁止拿旧账户继续交易。
        deferred_broker_report_ = broker_report;
        return {OrderReportError::Deferred};
    }
    return {OrderReportError::None};
}

// 两段式提交：先在本地队列登记“保存请求 ↔ 订单槽位”的关联，再发布给存储线程。
// 本地先行是必须的：跨线程队列一旦 push 成功，存储线程随时会处理并回发回执，
// 关联记录必须赶在它前面就位；本地队列是交易线程独占的，先行登记绝对安全。
bool Engine::enqueue_order_update(
    const StorageSnapshot& storage_snapshot,
    OrderHandle handle,
    Clock::time_point now
) noexcept {
    // 第 1 步：本地登记。失败（队列满）则什么都没发生，直接失败。
    if (!pending_saves_.push({storage_snapshot, handle, now})) {
        return false;
    }
    // 第 2 步：发布给存储线程；成功则两段都完成。
    if (storage_requests_.push(storage_snapshot)) {
        return true;
    }
    // 第 2 步失败：撤回第 1 步刚登记的那条（它必在队尾，LIFO 撤销只动它自己）。
    // 必须撤：否则交易线程会永远等一条从未发布的保存回执，必然超时。
    // 注意这里 pop_back 是“事务回滚”，与消费回执时 pop_front（按序取队首）不同。
    (void)pending_saves_.pop_back();
    return false;
}

// 亲写 2：入队成功后推进工作账户及本单状态，保存确认还未到来。
// 两步：1) 按 updated 生成保存记录，登记待保存并投递存储线程
//      （复用 enqueue_order_update；入队失败返回 false，调用方转 Deferred）；
//      2) 成功后把 next_account/next_entry 推进为工作状态，
//      已确认状态留给亲写 3 处理。
bool Engine::publish_order_update(
    const ReportUpdateResult& updated,
    OrderHandle handle,
    Clock::time_point now
) noexcept {
    const StorageSnapshot storage_snapshot{
        .sequence = last_requested_sequence_ + 1,
        .account = updated.next_account,
        .order = updated.next_entry.order,
        .purpose = StoragePurpose::ReportAccounting,
        .order_reserved_cash = updated.next_entry.reserved_cash,
        .order_reserved_position = updated.next_entry.reserved_position,
        .max_order_id = last_accepted_order_id_,
    };

    if (!enqueue_order_update(storage_snapshot, handle, now)) {
        return false;
    }

    auto& entry = *order_pool_.get(handle);

    if (entry.order.side == Side::Buy) {
        const auto old_remaining = entry.order.quantity - entry.order.filled_quantity;
        const auto& next_order = updated.next_entry.order;
        const auto new_remaining =
            next_order.done ? 0 : next_order.quantity - next_order.filled_quantity;

        pending_buy_quantity_ -= old_remaining - new_remaining;
    }

    // 应用最新的上去
    working_account_ = updated.next_account;
    entry = updated.next_entry;

    if (entry.order.done) {
        entry.phase = OrderPhase::AwaitingFinalStorage;
    }

    last_requested_sequence_ = storage_snapshot.sequence;
    return true;
}

// 亲写 3：订单回报记录保存成功后的处理；终态确认后才回收槽位。
// 确认较早快照，不能覆盖可能已处理后续成交的工作账户。
// 保存回执确认的只是当时的候选状态：把已确认状态推进到该快照，
// 订单到终态且预留清零后回收订单池槽位。
bool Engine::on_order_report_storage_confirmed() noexcept {
    const auto* pending = pending_saves_.get_front();
    confirmed_snapshot_ = pending->storage_snapshot;

    if (pending->storage_snapshot.order.done && !retire_completed_order(pending->order_handle)) {
        return false;
    }

    (void)pending_saves_.pop_front();
    return true;
}

// 回收一笔已确认终态的订单。上下游位置：
//   保存回执 → on_storage_ack → on_order_report_storage_confirmed（亲写 3）
//     → 本函数（终态确认后回收）→ 存入 completed_orders_ 近期终态缓存
//   之后迟到的重复回报 → process_order_report 在活动索引查不到
//     → get_completed_order 查该缓存，认作 Duplicate。
// 做四步，任何一步不一致都暂停（宁可停也不回收错）：
// 校验 → 删编号索引 → 归还池槽位 → 存近期终态缓存。
bool Engine::retire_completed_order(OrderHandle handle) noexcept {
    // 1) 校验回收时机：必须是“已终态 + 等待终态保存确认 + 预留已清零”的订单。
    //    任一不满足说明回收得太早或状态已乱，暂停而不是强行回收。
    const auto* entry = order_pool_.get(handle);
    if (!entry || !entry->order.done || entry->phase != OrderPhase::AwaitingFinalStorage ||
        entry->reserved_cash != 0 || entry->reserved_position != 0) {
        halt_reason_ = EngineHaltReason::InvalidState;
        return false;
    }

    // 先拷出订单快照：后面归还槽位后 entry 指针就失效了。
    const Order completed = entry->order;
    // 2) 删编号索引：带上句柄核对，防止误删同编号新订单的关联。
    if (!order_handles_by_id_.erase(completed.id, handle)) {
        halt_reason_ = EngineHaltReason::OrderIndexError;
        return false;
    }
    // 3) 归还订单池槽位；归还后该句柄失效，不能再拿它访问订单。
    if (!order_pool_.release(handle)) {
        halt_reason_ = EngineHaltReason::OrderPoolError;
        return false;
    }

    // 4) 终态快照写入环形缓存：写满后从头覆盖最旧的一笔。
    completed_orders_[next_completed_slot_] = completed;
    next_completed_slot_ = (next_completed_slot_ + 1) % completed_orders_.size();
    return true;
}

// 近期终态缓存的查询接口。
// 写入方：retire_completed_order（订单回收时存入）；
// 读取方：process_order_report（活动索引查不到时来认迟到重复回报）、
// 以及外部诊断/测试。仅保留最近 64 笔，不代替完整历史查询。
std::optional<Order> Engine::get_completed_order(std::int64_t id) const noexcept {
    if (id <= 0) {
        return std::nullopt;
    }
    // 只有活动索引没找到时才查近期终态；64项有界扫描，不分配内存。
    for (const auto& order : completed_orders_) {
        if (order.id == id) {
            return order;
        }
    }
    return std::nullopt;
}
