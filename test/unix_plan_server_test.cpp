#include "unix_plan_server.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>

#include "broker_test_support.h"

namespace {
void require(bool value) {
    if (!value) throw std::runtime_error("Unix plan contract failed");
}
struct Directory {
    char path[32] = "/tmp/qt-plan-XXXXXX";
    Directory() {
        if (!mkdtemp(path)) throw std::runtime_error("mkdtemp failed");
    }
    ~Directory() { std::filesystem::remove_all(path); }
};
struct Client {
    int fd{-1};
    explicit Client(const std::string& path) {
        fd = socket(AF_UNIX, SOCK_STREAM, 0);
        require(fd >= 0);
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        std::strcpy(address.sun_path, path.c_str());
        require(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    }
    ~Client() {
        if (fd >= 0) close(fd);
    }
    void send(ipc::Message m) {
        const auto bytes = ipc::encode(m);
        require(::send(fd, bytes.data(), bytes.size(), 0) == static_cast<ssize_t>(bytes.size()));
    }
    ipc::Message get() {
        ipc::Bytes bytes{};
        require(
            recv(fd, bytes.data(), bytes.size(), MSG_DONTWAIT) == static_cast<ssize_t>(bytes.size())
        );
        auto m = ipc::decode(bytes);
        require(m.has_value());
        return *m;
    }
    bool empty() {
        char byte{};
        const auto n = recv(fd, &byte, 1, MSG_DONTWAIT);
        return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
    }
};
}  // namespace
int main() {
    try {
        Directory directory;
        const auto path = std::string(directory.path) + "/trade.sock";
        StorageRequestsQueue requests;
        StorageAcksQueue acks;
        RecordingBroker broker;
        StorageSnapshot initial{0, {100000000, 0, 1000, 800, 0}, {}, StoragePurpose::StateUpdate};
        Engine engine(requests, acks, broker, initial);
        TradePlansQueue plans;
        StoredTradingState startup;
        startup.account_snapshot = initial;
        struct CancelGateway final : BrokerGateway {
            int cancellations{};
            BrokerSubmitResult try_submit(const Order&) noexcept override {return {BrokerSubmitStatus::Rejected,0};}
            BrokerSubmitResult try_cancel(std::int64_t id) noexcept override {if(id==1)++cancellations;return {BrokerSubmitStatus::Submitted,0};}
        } cancel_gateway;
        UnixPlanServer source(path, 10, startup,&cancel_gateway);
        source.enable_account_endpoint(startup, {1, 123, 1600036});
        bool refused = false;
        try {
            UnixPlanServer other(path, 10, startup);
        } catch (const std::exception&) {
            refused = true;
        }
        require(refused && std::filesystem::exists(path));
        Client client(path);
        auto pump = [&](bool accepting = true) {
            for (int i = 0; i < 10; ++i) (void)source.poll_plans(plans, engine, accepting);
        };
        client.send({ipc::Type::DecisionHello, {10}});
        pump();
        require(client.get().type == ipc::Type::AccountState);
        ipc::Message message{ipc::Type::Plan, {1, 0, 100, 200000, 1000, 2000, 100, 100, 100000}};
        const auto read_path = path + ".account";
        {
            Client wrong(read_path);
            wrong.send({ipc::Type::DecisionHello, {10, 2, 123, 1600036}});
            pump();
            char byte{};
            require(recv(wrong.fd, &byte, 1, MSG_DONTWAIT) == 0);
        }
        Client reader(read_path);
        reader.send({ipc::Type::DecisionHello, {10, 1, 123, 1600036}});
        pump();
        require(reader.get().type == ipc::Type::AccountState);
        client.send(message);
        pump();
        require(plans.get_size() == 1 && client.empty());
        reader.send({ipc::Type::GetAccount, {}});
        pump();
        const auto busy = reader.get();
        require(busy.values[7] == 1 && busy.values[8] > 0);
        reader.send({ipc::Type::CancelPlan, {1}});
        pump();
        char byte{};
        require(recv(reader.fd, &byte, 1, MSG_DONTWAIT) == 0 && !cancel_gateway.cancellations);
        const auto plan = *plans.get_front();
        const auto now = Engine::Clock::now();
        const auto result = engine.place(
            plan.limits, plan.order_id, plan.side, plan.quantity, plan.limit_price, now
        );
        require(result.error == PlaceError::None);
        source.on_plan_processed(plan, result, engine.get_last_requested_sequence());
        require(plans.pop_front());
        pump();
        require(client.empty());  // place成功仍不许提前回复。
        require(acks.push({1, 0}));
        (void)engine.poll(now);
        pump();
        auto response = client.get();
        require(
            response.type == ipc::Type::PlanResult && response.values[1] == 1 &&
            response.values[4] == 1
        );
        client.send({ipc::Type::CancelPlan,{1}});pump();
        const auto cancellation=client.get();
        require(cancellation.type==ipc::Type::CancelResult && cancellation.values[1]==0 && cancel_gateway.cancellations==1);
        require(engine.get_order(1).has_value()); // 排队回执不结束订单、不释放预留。
        client.send({ipc::Type::CancelPlan,{999}});pump();require(client.get().values[1]==3);
        client.send(message);
        pump();
        require(client.get().values[1] == 4 && broker.get_submitted_count() == 1);
        message.values[2] = 200;
        client.send(message);
        pump();
        require(client.get().values[1] == 6);
        for (int i = 0; i < 64; ++i) require(plans.push({}));
        message.values[0] = 2;
        client.send(message);
        pump();
        require(client.get().values[1] == 3);
        while (plans.pop_front()) {
        }
        client.send(message);
        pump(false);
        require(client.get().values[1] == 7);
        message.type = ipc::Type::LookupPlan;
        client.send(message);
        pump();
        require(client.get().values[1] == 8 && plans.get_size() == 0);
        std::cout << "Unix接单：持久化确认、重复核对、冲突、容量背压、收尾及路径独占通过\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
