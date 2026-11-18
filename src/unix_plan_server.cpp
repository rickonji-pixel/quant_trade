#include "unix_plan_server.h"

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <stdexcept>

namespace {
void make_nonblocking(int fd) {
    if (fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
        throw std::runtime_error("cannot configure Unix socket");
#ifdef SO_NOSIGPIPE
    int one = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) < 0)
        throw std::runtime_error("cannot suppress socket SIGPIPE");
#endif
}
bool would_block() noexcept { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
}  // namespace
// 装配入口（main 第2步调用）：抢路径锁、清理残留 socket、建监听套接字、装入近期订单回执。
// startup 只用来预装最近 128 笔回执（供断线重连按编号查询），不参与交易热路径。
UnixPlanServer::UnixPlanServer(
    const std::string& path,
    std::int64_t id,
    const StoredTradingState& startup, BrokerGateway* cancellation_gateway
)
    : path_(path), cancellation_gateway_(cancellation_gateway), path_lock_(path), execution_id_(id), highest_id_(startup.max_order_id) {
    // 路径放在当前用户独占目录，防止别的用户替换 socket/向交易服务发单。
    // 锁文件不删除：先拿所有权锁，再清理上一次崩溃遗留的 socket 文件。
    const auto parent = std::filesystem::path(path).parent_path();
    struct stat dir{}, old{};
    if (id <= 0 || parent.empty() || lstat(parent.c_str(), &dir) < 0 || !S_ISDIR(dir.st_mode) ||
        dir.st_uid != getuid() || (dir.st_mode & 0077))
        throw std::runtime_error("socket parent must be an owned private directory (chmod 700)");
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path))
        throw std::runtime_error("Unix socket path too long");
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (lstat(path.c_str(), &old) == 0) {
        if (!S_ISSOCK(old.st_mode) || old.st_uid != getuid())
            throw std::runtime_error("refuse to replace non-socket path");
        if (unlink(path.c_str()) < 0) throw std::runtime_error("cannot remove stale socket");
    } else if (errno != ENOENT)
        throw std::runtime_error("cannot inspect socket path");
    try {
        listener_ = socket(AF_UNIX, SOCK_STREAM, 0);
        if (listener_ < 0) throw std::runtime_error("socket failed");
        make_nonblocking(listener_);
        if (bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0)
            throw std::runtime_error(std::string("Unix bind failed: ") + std::strerror(errno));
        bound_ = true;
        if (chmod(path.c_str(), 0600) < 0 || listen(listener_, 4) < 0)
            throw std::runtime_error("Unix listen failed");
    } catch (...) {
        if (listener_ >= 0) close(listener_);
        if (bound_) unlink(path.c_str());
        throw;
    }
    // 启动只装入orders表提供的近期订单；交易热路径用固定缓存，不扫描历史流水。
    auto first = startup.orders.begin();
    if (startup.orders.size() > receipts_.size())
        std::advance(first, startup.orders.size() - receipts_.size());
    for (; first != startup.orders.end(); ++first) {
        const auto& o = first->second.order;
        auto& r = receipts_[next_receipt_++];
        r.fields = {
            o.id, static_cast<std::int64_t>(o.side), o.quantity, o.limit_price, 0, 0, 0, 0, 0
        };
        r.sequence = startup.account_snapshot.sequence;
        r.processed = true;
        r.restored = true;
        r.result.error = PlaceError::None;
    }
    next_receipt_ %= receipts_.size();
}
void UnixPlanServer::enable_account_endpoint(const StoredTradingState& startup, std::array<std::int64_t, 3> identity) {
    identity_ = identity;
    account_endpoint_ = std::make_unique<UnixPlanServer>(path_ + ".account", execution_id_, startup);
    account_endpoint_->identity_ = identity;
    account_endpoint_->read_only_ = true;
}

UnixPlanServer::~UnixPlanServer() {
    disconnect();
    if (listener_ >= 0) close(listener_);
    if (bound_) unlink(path_.c_str());
}
void UnixPlanServer::disconnect() noexcept {
    if (client_ >= 0) close(client_);
    client_ = -1;
    identified_ = false;
    waiting_id_ = 0;
    received_ = sent_ = 0;
    has_output_ = false;
}
void UnixPlanServer::output(ipc::Message message) noexcept {
    outgoing_ = ipc::encode(message);
    sent_ = 0;
    has_output_ = true;
}
UnixPlanServer::Receipt* UnixPlanServer::find(std::int64_t id) noexcept {
    for (auto& r : receipts_)
        if (r.fields[0] == id) return &r;
    return nullptr;
}
void UnixPlanServer::respond(
    std::int64_t id,
    PlanStatus status,
    PlaceResult result,
    std::int64_t seq
) noexcept {
    output(
        {ipc::Type::PlanResult,
         {id,
          static_cast<std::int64_t>(status),
          static_cast<std::int64_t>(result.error),
          static_cast<std::int64_t>(result.prepare_error),
          seq}}
    );
}
// 消息分发：未核对身份只接受 DecisionHello；之后 GetAccount 查账户，
// Plan/LookupPlan 走查重→StaleId→受理的顺序；其余消息一律断开。
// 受理成功只把计划放进队列并占住回执位，真正结果由 on_plan_processed 回填。
void UnixPlanServer::handle(
    const ipc::Message& m,
    TradePlansQueue& plans,
    const Engine& engine,
    bool accepting
) noexcept {
    const auto& v = m.values;
    if (!identified_) {
        if (m.type != ipc::Type::DecisionHello || v[0] != execution_id_) {
            disconnect();
            return;
        }
        const std::array<std::int64_t, 3> requested{v[1], v[2], v[3]};
        if ((read_only_ || requested != std::array<std::int64_t, 3>{}) && requested != identity_) {
            disconnect();
            return;
        }
        for (std::size_t i = 4; i < v.size(); ++i)
            if (v[i]) {
                disconnect();
                return;
            }
        identified_ = true;
    } else if (read_only_ && m.type != ipc::Type::GetAccount) {
        disconnect();
        return;
    } else if (m.type == ipc::Type::CancelPlan) {
        if (v[0] <= 0) { disconnect(); return; }
        for (std::size_t i = 1; i < v.size(); ++i) if (v[i]) { disconnect(); return; }
        std::int64_t status = 3;
        if (engine.get_completed_order(v[0])) status = 1;
        else if (const auto entry = engine.get_order(v[0])) {
            status = 2;
            if (entry->phase == OrderPhase::Submitted && cancellation_gateway_) {
                const auto result = cancellation_gateway_->try_cancel(v[0]);
                status = result.status == BrokerSubmitStatus::Submitted ? 0
                       : result.status == BrokerSubmitStatus::RetryLater ? 2 : 4;
            }
        }
        output({ipc::Type::CancelResult, {v[0], status}});
        return;
    } else if (m.type == ipc::Type::GetAccount) {
        for (auto value : v)
            if (value) {
                disconnect();
                return;
            }
    } else if (m.type == ipc::Type::Plan || m.type == ipc::Type::LookupPlan) {
        if (v[0] <= 0 || (v[1] != 0 && v[1] != 1)) {
            respond(v[0], PlanStatus::Rejected);
            return;
        }
        if (auto* r = find(v[0])) {
            const std::size_t count = r->restored ? 4 : 9;
            for (std::size_t i = 0; i < count; ++i)
                if (v[i] != r->fields[i]) {
                    respond(v[0], PlanStatus::Conflict);
                    return;
                }
            waiting_id_ = v[0];
            duplicate_wait_ = true;
            return;
        }
        if (v[0] <= highest_id_) {
            respond(v[0], PlanStatus::StaleId);
            return;
        }
        if (m.type == ipc::Type::LookupPlan) {
            respond(v[0], PlanStatus::NotFound);
            return;
        }
        if (!accepting) {
            respond(v[0], PlanStatus::Stopping);
            return;
        }
        auto& r = receipts_[next_receipt_];
        // 不覆盖尚未完成准备保存的回执；暂忙回复明确未接单，可使用相同编号重试。
        if (plans.get_full() ||
            (r.fields[0] && (!r.processed || r.sequence > engine.get_committed_sequence()))) {
            respond(v[0], PlanStatus::RetryLater);
            return;
        }
        TradePlan plan{{v[4], v[5], v[6], v[7], v[8]}, v[0], static_cast<Side>(v[1]), v[2], v[3]};
        if (!plans.push(plan)) {
            respond(v[0], PlanStatus::RetryLater);
            return;
        }
        r = {};
        r.fields = v;
        next_receipt_ = (next_receipt_ + 1) % receipts_.size();
        highest_id_ = v[0];
        waiting_id_ = v[0];
        duplicate_wait_ = false;
        return;
    } else {
        disconnect();
        return;
    }
    const auto& a = read_only_ ? engine.get_account() : engine.get_working_account();
    const bool snapshot_busy = read_only_ && (plans.get_size() || engine.get_committed_sequence() != engine.get_last_requested_sequence());
    output(
        {ipc::Type::AccountState,
         {execution_id_,
          a.cash,
          a.reserved_cash,
          a.position,
          a.available_position,
          a.reserved_position,
          engine.get_committed_sequence(),
          highest_id_,
          accepting ? static_cast<std::int64_t>(engine.get_active_order_count()) + snapshot_busy : -1}}
    );
}
// 主循环 place 完成后的回调：只回填回执记录，不直接发网络消息。
// sequence=0 表示未成功落盘；回执发送仍在 poll_plans 里等保存确认后进行。
void UnixPlanServer::on_plan_processed(
    const TradePlan& plan,
    PlaceResult result,
    std::int64_t seq
) noexcept {
    if (auto* r = find(plan.order_id)) {
        r->processed = true;
        r->result = result;
        r->sequence = result.error == PlaceError::None ? seq : 0;
    }
}
// TradePlanSource 入口，主循环每轮在交易线程调用：收连接、收请求、发回执。
// 全程非阻塞；每类系统调用都有次数上限，慢客户端不会拖住交易线程。
bool UnixPlanServer::poll_plans(
    TradePlansQueue& plans,
    const Engine& engine,
    bool accepting
) noexcept {
    const bool written = poll_client(plans, engine, accepting);
    if (!account_endpoint_) return written;
    account_endpoint_->highest_id_ = highest_id_;
    const bool read = account_endpoint_->poll_client(plans, engine, accepting);
    return written || read;
}

bool UnixPlanServer::poll_client(TradePlansQueue& plans, const Engine& engine, bool accepting) noexcept {
    bool progress = false;
    // 每轮系统调用都有固定上限。对端慢读时留住一帧回执，停止接下一帧，不无限堆内存。
    for (int budget = 0; budget < 8; ++budget) {
        int fd = accept(listener_, nullptr, nullptr);
        if (fd < 0) break;
        if (client_ >= 0) {
            close(fd);
            continue;
        }
        try {
            make_nonblocking(fd);
        } catch (...) {
            close(fd);
            continue;
        }
        client_ = fd;
        progress = true;
    }
    for (int budget = 0; client_ >= 0 && budget < 16; ++budget) {
        if (waiting_id_ && !has_output_) {
            auto* r = find(waiting_id_);
            if (!r || !r->processed) break;
            if (r->result.error == PlaceError::None &&
                engine.get_committed_sequence() < r->sequence)
                break;
            respond(
                waiting_id_,
                r->result.error == PlaceError::None
                    ? (duplicate_wait_ ? PlanStatus::Duplicate : PlanStatus::Accepted)
                    : PlanStatus::Rejected,
                r->result,
                r->sequence
            );
            waiting_id_ = 0;
        }
        if (has_output_) {
#ifdef MSG_NOSIGNAL
            const int flags = MSG_NOSIGNAL;
#else
            const int flags = 0;
#endif
            auto n = send(client_, outgoing_.data() + sent_, outgoing_.size() - sent_, flags);
            if (n < 0 && would_block()) break;
            if (n <= 0) {
                disconnect();
                break;
            }
            sent_ += static_cast<std::size_t>(n);
            progress = true;
            if (sent_ != outgoing_.size()) break;
            has_output_ = false;
        }
        auto n = recv(client_, incoming_.data() + received_, incoming_.size() - received_, 0);
        if (n < 0 && would_block()) break;
        if (n <= 0) {
            disconnect();
            break;
        }
        received_ += static_cast<std::size_t>(n);
        progress = true;
        if (received_ == incoming_.size()) {
            received_ = 0;
            const auto message = ipc::decode(incoming_);
            if (!message) {
                disconnect();
                break;
            }
            handle(*message, plans, engine, accepting);
        }
    }
    return progress;
}
