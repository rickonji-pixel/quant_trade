// cpp_trader 入口：交易服务进程。
// 职责：启动并监管券商辅助进程（Python SDK）、从它读取初始账户，
// 直接加载当前状态、查询券商账户，装配 Engine / 存储线程 / Unix 计划服务，进入主循环。
// 初始资金只来自券商辅助进程的上报，决策服务（quant_lab）不能提供资金，也不控制其生命周期。

#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <charconv>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include "ipc_broker.h"            // 与券商辅助进程的 IPC 编解码与非阻塞收发
#include "process_lock.h"          // 数据库文件独占锁，防止两个交易进程共用同一账本
#include "sqlite_storage.h"        // SQLite 持久化层
#include "storage_worker.h"        // 存储线程：请求/回执队列，唯一写库的线程
#include "stored_trading_state.h"  // 直接读取的账户与订单当前状态
#include "trading_runtime.h"       // Engine 与交易主循环 run_trading_loop
#include "unix_plan_server.h"      // Unix socket 计划服务，接受 quant_lab 的交易计划
extern char** environ;             // posix_spawn 需要显式传环境变量
using namespace std::chrono_literals;

namespace {
// 信号处理只做一件事：置停止标志，由主循环在安全点自行收尾。
std::atomic<bool> stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free);  // 保证信号处理器内原子读写无锁
void request_stop(int) { stop_requested.store(true, std::memory_order_relaxed); }
// 严格解析非负整数参数（如 --timeout-ms），不允许多余字符。
int integer(const char* value) {
    int parsed{};
    const std::string_view text(value);
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || parsed < 0)
        throw std::invalid_argument("invalid nonnegative integer argument");
    return parsed;
}

// 只读取券商辅助进程的启动账户。决策服务不提供初始资金，也不控制此进程生命周期。
// 交易过程中不能复用这个等待式函数，应使用IpcBroker的非阻塞poll。
ipc::Message read_startup_frame(int fd) {
    ipc::Bytes bytes{};
    std::size_t count = 0;
    const auto deadline = Engine::Clock::now() + 30s;

    while (count < bytes.size()) {
        // 收到停止信号或超时（30s）就放弃，绝不无限等待券商进程。
        if (stop_requested.load() || Engine::Clock::now() >= deadline)
            throw std::runtime_error("broker startup stopped/timed out");
        pollfd event{fd, POLLIN, 0};
        const int ready = poll(&event, 1, 50);  // 50ms 轮询，便于响应停止信号
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) throw std::runtime_error("IPC startup poll failed");
        if (ready == 0) continue;
        const auto received = recv(fd, bytes.data() + count, bytes.size() - count, 0);
        if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (received <= 0) throw std::runtime_error("IPC startup disconnected");  // 对端关闭
        count += static_cast<std::size_t>(received);  // 定长帧，循环收满为止
    }
    const auto decoded = ipc::decode(bytes);
    if (!decoded) throw std::runtime_error("invalid IPC startup frame");
    return *decoded;
}

// 保存首次账户或重启时从券商取得的新账户；成功回执到达后才创建Engine。
void save_startup_account(
    StorageWorker& worker,
    StorageRequestsQueue& requests,
    StorageAcksQueue& acks,
    const StorageSnapshot& initial
) {
    if (!requests.push(initial)) throw std::runtime_error("startup account save queue is full");
    const auto deadline = Engine::Clock::now() + 5s;
    for (;;) {
        StorageAck ack{};
        if (acks.pop(ack)) {
            if (ack.sequence != initial.sequence ||
                ack.error_code)  // 必须对应这次账户保存，且无错误
                throw std::runtime_error("initial save failed");
            return;
        }
        // 存储线程提前退出或超时都视为失败，绝不带着未落盘的初始账户启动。
        if (worker.get_finished() || Engine::Clock::now() >= deadline)
            throw std::runtime_error("initial save unconfirmed");
        std::this_thread::sleep_for(50us);
    }
}

// 退出消息是诊断，不参与成交正确性。限时发送，失败时调用者仍保留数据库和日志。
bool send_finished(int fd, const ipc::Message& message) {
    const auto bytes = ipc::encode(message);
    std::size_t offset = 0;
    const auto deadline = Engine::Clock::now() + 1s;  // 退出通知最多等 1 秒
    while (offset < bytes.size() && Engine::Clock::now() < deadline) {
#ifdef MSG_NOSIGNAL
        const int flags = MSG_NOSIGNAL;  // 防止对端已关闭时触发 SIGPIPE 打断收尾
#else
        const int flags = 0;
#endif
        const auto sent = send(fd, bytes.data() + offset, bytes.size() - offset, flags);
        if (sent > 0)
            offset += static_cast<std::size_t>(sent);
        else if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            // 发送缓冲区满就等可写，超时后由上层决定放弃。
            pollfd event{fd, POLLOUT, 0};
            (void)poll(&event, 1, 10);
        } else
            return false;
    }
    return offset == bytes.size();
}

// 这是交易服务内部的券商辅助进程，不是 quant_lab 决策服务。
// 用 posix_spawn 启动 Python SDK；只继承一个 socket 描述符，退出时回收子进程。
// 同步 SDK 和 Python SQLite 账本不会阻塞 C++ 交易线程。
class BrokerProcess {
   public:
    explicit BrokerProcess(const std::map<std::string, std::string>& args) {
        // socketpair 建立父子进程间的双向 IPC 通道。
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0)
            throw std::runtime_error("broker socketpair failed");
        fd_ = pair[0];                              // 父进程保留端
        if (fcntl(fd_, F_SETFD, FD_CLOEXEC) < 0) {  // 父端也不泄漏给将来的孙进程
            close(pair[0]);
            close(pair[1]);
            throw std::runtime_error("broker fd failed");
        }
        // 子进程命令行：python3 -B -m quant_bridge.runner --fd 3 ...（-B 禁止写 .pyc）
        std::vector<std::string> words{
            args.contains("--python") ? args.at("--python") : "python3",
            "-B",
            "-m",
            "quant_bridge.runner",
            "--fd",
            "3"
        };
        // 只转发券商进程需要的参数，其余（如 --socket/--timeout-ms）不传给 SDK。
        for (const auto* key :
             {"--database", "--journal", "--config", "--mode", "--account-id", "--receipts"}) {
            if (args.contains(key)) {
                words.push_back(key);
                words.push_back(args.at(key));
            }
        }
        if (args.contains("--resume")) words.push_back("--resume");
        // posix_spawn 要求 char* 数组；word.data() 在 C++17 起保证以 '\0' 结尾。
        std::vector<char*> argv;
        for (auto& word : words) argv.push_back(word.data());
        argv.push_back(nullptr);  // 以空指针结尾
        posix_spawn_file_actions_t actions;
        int rc = posix_spawn_file_actions_init(&actions);
        if (rc) {
            close(pair[0]);
            close(pair[1]);
            throw std::runtime_error("spawn actions failed");
        }
        // 先关父端，再把子端放到3号。其余C++资源使用CLOEXEC，不泄漏给SDK进程。
        rc = posix_spawn_file_actions_addclose(&actions, pair[0]);
        if (!rc) rc = posix_spawn_file_actions_adddup2(&actions, pair[1], 3);
        if (!rc && pair[1] != 3) rc = posix_spawn_file_actions_addclose(&actions, pair[1]);
        // 子进程单独进程组：终端Ctrl+C先让C++收尾，不能同时杀掉仍需处理回报的SDK。
        posix_spawnattr_t attributes;
        const int attr_result = posix_spawnattr_init(&attributes);
        if (!rc) rc = attr_result;
        if (!rc) rc = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
        if (!rc) rc = posix_spawnattr_setpgroup(&attributes, 0);
        if (!rc) rc = posix_spawnp(&pid_, argv[0], &actions, &attributes, argv.data(), environ);
        if (!attr_result) posix_spawnattr_destroy(&attributes);
        posix_spawn_file_actions_destroy(&actions);
        close(pair[1]);  // 父进程不再需要子端
        if (rc) {
            close(fd_);  // 启动失败：回收 fd，析构时不再处理子进程
            fd_ = -1;
            throw std::runtime_error("cannot start Python broker helper");
        }
    }
    int get_fd() const noexcept { return fd_; }
    // 交给IpcBroker接管后，不再由本对象关闭，避免重复close了复用的描述符。
    int release_fd() noexcept {
        const int fd = fd_;
        fd_ = -1;
        return fd;
    }
    // 析构：先等子进程自然退出，逐步升级到 SIGTERM / SIGKILL，保证不留僵尸进程。
    ~BrokerProcess() {
        if (fd_ >= 0) close(fd_);
        if (pid_ <= 0) return;
        int status{};
        for (int attempt = 0; attempt < 100; ++attempt) {  // 最多等约 1 秒
            const auto result = waitpid(pid_, &status, WNOHANG);
            if (result == pid_ || (result < 0 && errno == ECHILD)) return;
            if (attempt == 20) kill(pid_, SIGTERM);  // 0.2 秒后温和终止
            std::this_thread::sleep_for(10ms);
        }
        kill(pid_, SIGKILL);  // 1 秒后强制终止
        while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
        }
    }

   private:
    int fd_{-1};
    pid_t pid_{-1};
};
}  // namespace

// 沪深市场 09:30 是 UTC 01:30。常驻服务在下一次开盘前排空并重新查询券商，
// 同一数据库延续订单序号；上一会话未能安全排空时沿用已有恢复流程。
static auto next_open_sync(std::chrono::system_clock::time_point now) {
    using namespace std::chrono;
    auto cut = floor<days>(now) + hours(1) + minutes(30);
    return cut > now ? cut : cut + days(1);
}

static int run_session(int argc, char** argv) {
    try {
        // 命令行解析：选项不重复，取值型选项必须带参数。
        std::map<std::string, std::string> args;
        for (int i = 1; i < argc; ++i) {
            const std::string key = argv[i];
            if (args.contains(key)) throw std::invalid_argument("duplicate option");
            if (key == "--resume") {  // 唯一的无值开关
                args[key] = "true";
                continue;
            }

            if (key != "--socket" && key != "--database" && key != "--journal" &&
                key != "--config" && key != "--python" && key != "--mode" &&
                key != "--account-id" && key != "--receipts" && key != "--timeout-ms")
                throw std::invalid_argument("unknown option: " + key);

            if (++i >= argc) throw std::invalid_argument("missing option value");
            args[key] = argv[i];
        }

        // 必填：计划服务地址、账本、日志、配置和运行模式。
        for (const auto* key : {"--socket", "--database", "--journal", "--config", "--mode"})
            if (!args.contains(key))
                throw std::invalid_argument(
                    "Usage: cpp_trader --socket PATH --database PATH --journal PATH --config "
                    "JSON [--resume]"
                );
        const std::string database = args.at("--database");
        ProcessLock lock(database);  // 独占锁直到进程退出，防止并发写同一账本
        const bool existing_database = std::filesystem::exists(database);

        // 数据库存在即按重启处理。--resume保留为兼容参数，不要求日常重启手动加。
        if (existing_database)
            args["--resume"] = "true";
        else if (args.contains("--resume"))
            throw std::runtime_error("resume database does not exist");

        StoredTradingState startup;
        std::optional<std::int64_t> stored_execution_id;
        if (existing_database) {
            SqliteStorage saved(database);
            startup = saved.get_current_state();  // 直接读当前账户与订单表，没有历史复算。
            stored_execution_id = saved.get_execution_id();
            if (!startup.has_account) throw std::runtime_error("stored account is missing");
            for (const auto& [id, entry] : startup.orders) {
                (void)id;
                if (!entry.order.done)
                    throw std::runtime_error(
                        "unfinished local orders: reconcile with broker before accepting new trades"
                    );
            }
            if (startup.account_snapshot.account.reserved_cash ||
                startup.account_snapshot.account.reserved_position)
                throw std::runtime_error("stored account still has reservations; reconcile first");
        }
        if (std::signal(SIGINT, request_stop) == SIG_ERR ||
            std::signal(SIGTERM, request_stop) == SIG_ERR)
            throw std::runtime_error("cannot install signal handlers");

        // 1. 连接券商辅助进程，核对账户；此时还没开始接受 quant_lab 的计划。
        const auto refresh_at = next_open_sync(std::chrono::system_clock::now());
        BrokerProcess helper(args);
        const auto hello = read_startup_frame(helper.get_fd());
        const auto& v = hello.values;
        // Hello 携带执行编号、账户余额以及券商确认的环境、账户编号和标的。
        // 富途辅助进程查询账户时已检查是否有外部活动订单。
        if (hello.type != ipc::Type::Hello || v[0] <= 0 ||
            (args.at("--mode") == "futu" ? ((v[6] != 1 && v[6] != 2) || v[7] <= 0 || v[8] <= 0)
                                          : (v[6] || v[7] || v[8])))
            throw std::runtime_error("invalid broker hello");

        // 组装券商上报的启动账户：保存序号暂为0，账户五字段取自 Hello，订单为空。
        StorageSnapshot initial{0, {v[1], v[2], v[3], v[4], v[5]}, {}, StoragePurpose::StateUpdate};
        if (!initial.account.valid() || initial.account.reserved_cash ||
            initial.account.reserved_position)
            throw std::runtime_error("broker account must be reconciled and idle");
        bool save_account = !existing_database;  // 新库必存账户；旧库看账户是否变化（见下）
        if (existing_database) {
            if (stored_execution_id != v[0])
                throw std::runtime_error("database execution identity differs");
            // 历史订单全已结束：用券商这次返回的账户作为启动账户。
            // 例如隔日可卖数量增加，也只保存一条账户同步，不复算旧成交、不修改历史订单。
            const auto& old = startup.account_snapshot.account;
            const auto& fresh = initial.account;
            save_account = old.cash != fresh.cash || old.position != fresh.position ||
                           old.available_position != fresh.available_position;
            initial.sequence = startup.account_snapshot.sequence;
            initial.max_order_id = startup.max_order_id;
            if (save_account) {
                if (initial.sequence == std::numeric_limits<std::int64_t>::max())
                    throw std::runtime_error("storage sequence exhausted");
                ++initial.sequence;
            }
        } else {
            SqliteStorage saved(database);
            saved.bind_execution_id(v[0]);
        }
        startup.account_snapshot = initial;
        startup.has_account = true;

        // 2. 装配：交易主线程唯一拥有 Engine；只有 SQLite 写入在存储线程执行。
        const int broker_fd = helper.release_fd();  // fd 所有权移交 IpcBroker
        IpcBroker broker(broker_fd);
        StorageRequestsQueue requests;
        StorageAcksQueue acks;
        StorageWorker storage(requests, acks, database);
        if (save_account) save_startup_account(storage, requests, acks, initial);
        Engine engine(requests, acks, broker, initial);

        TradePlansQueue plans;
        UnixPlanServer input(args.at("--socket"), v[0], startup, &broker);  // 下单和撤单共用单线程入口
        input.enable_account_endpoint(startup, {v[6], v[7], v[8]});
        TradingRunOptions options;
        if (args.at("--mode") == "futu") options.refresh_at = refresh_at;
        options.finish_when_idle = false;  // 没计划≠服务结束，继续等待下一条。
        options.max_run_time =
            args.contains("--timeout-ms")
                ? std::chrono::milliseconds(integer(args.at("--timeout-ms").c_str()))
                : 0ms;  // 0 表示不限时
        std::cout << "交易服务就绪，等待决策连接：" << args.at("--socket") << std::endl;

        // 3. 你亲写的主循环。输入连接断开可重连；券商通道异常则保留现场停止。
        const auto result =
            run_trading_loop(engine, broker, plans, stop_requested, options, &input);
        const bool clean =
            result.reason == TradingRunReason::StoppedAfterDrain;  // 只有排空后停止算干净退出
        if (clean)
            storage.close_requests();  // 干净退出：等存储线程把剩余请求写完
        else
            storage.request_abort();  // 异常退出：让存储线程尽快停下，保留现场
        const auto deadline = Engine::Clock::now() + 5s;
        while (!storage.get_finished() && Engine::Clock::now() < deadline)
            std::this_thread::sleep_for(50us);
        if (!storage.get_finished()) storage.request_abort();  // 5 秒没写完就强制收尾
        const auto storage_exit = storage.join();
        const auto& a = engine.get_account();
        const auto sequence = engine.get_committed_sequence();

        // 4. 账户和每单状态在每次保存时已原子更新；退出不追加检查点，不重新打开数据库。
        // 退出通知只是诊断信息：有待发订单时跳过，发送失败也不影响退出码之外的现场。
        bool notified = false;
        if (broker.get_pending_send_count() == 0)
            notified = send_finished(
                broker_fd,
                {ipc::Type::Finished,
                 {static_cast<std::int64_t>(result.reason),
                  a.cash,
                  a.reserved_cash,
                  a.position,
                  a.available_position,
                  a.reserved_position,
                  sequence,
                  static_cast<std::int64_t>(result.stats.accepted_plans),
                  static_cast<std::int64_t>(result.stats.rejected_plans)}}
            );
        std::cout << "reason=" << static_cast<int>(result.reason)
                  << " accepted=" << result.stats.accepted_plans
                  << " reports=" << result.stats.consumed_reports << " cash=" << a.cash
                  << " position=" << a.position << '\n';
        // 只有干净退出 + 通知成功 + 存储排空才返回 0，否则返回 1 便于外部告警。
        if (!clean || !notified || storage_exit.reason != StorageWorkerExitReason::Drained) return 1;
        return options.refresh_at && std::chrono::system_clock::now() >= *options.refresh_at && !stop_requested.load() ? 2 : 0;
    } catch (const std::exception& error) {
        // 任何异常都不删除数据库和日志，现场保留供人工核对。
        std::cerr << "交易服务停止：" << error.what() << "；保留数据库和适配器日志。\n";
        return 1;
    }
}

int main(int argc, char** argv) {
    while (!stop_requested.load()) {
        const int status = run_session(argc, argv);
        if (status != 2) return status;
    }
    return 0;
}
