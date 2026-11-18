#include "ipc_broker.h"

#include <sys/socket.h>
#include <unistd.h>

#include <bit>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>
namespace {
int checks = 0;
void expect(bool ok, const char* message) {
    ++checks;
    if (!ok) throw std::runtime_error(message);
}
struct Pair {
    int sockets[2];
    Pair() {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets)) throw std::runtime_error("socketpair");
    }
    ~Pair() {
        if (sockets[1] >= 0) close(sockets[1]);
    }  // 第一端由IpcBroker管理
};
void write_all(int fd, const std::uint8_t* bytes, std::size_t size) {
    while (size) {
        const auto n = send(fd, bytes, size, 0);
        if (n <= 0) throw std::runtime_error("test send");
        bytes += n;
        size -= n;
    }
}
}  // namespace
int main() {
    try {
        const ipc::Message original{
            ipc::Type::Report,
            {1,
             std::numeric_limits<std::int64_t>::min(),
             std::numeric_limits<std::int64_t>::max(),
             -1,
             0}
        };
        auto bytes = ipc::encode(original);
        const auto decoded = ipc::decode(bytes);
        expect(decoded && decoded->values == original.values, "signed network byte order");
        bytes[0] = 'X';
        expect(!ipc::decode(bytes), "bad magic");
        bytes = ipc::encode(original);
        bytes[5] = 2;
        expect(!ipc::decode(bytes), "bad version");
        {
            Pair pair;
            IpcBroker broker(pair.sockets[0]);
            const auto now = BrokerReportSource::Clock::now();
            const auto report = ipc::encode({ipc::Type::Report, {1, 20, 400, 3, 0}});
            write_all(pair.sockets[1], report.data(), 17);
            expect(
                broker.poll_reports(now) == BrokerSourceError::None &&
                    !broker.get_front_broker_report(),
                "partial frame retained"
            );
            write_all(pair.sockets[1], report.data() + 17, report.size() - 17);
            expect(broker.poll_reports(now) == BrokerSourceError::None, "complete partial frame");
            const auto* value = broker.get_front_broker_report();
            expect(
                value && value->order_id == 1 && value->cumulative_fee == 3,
                "decoded report matches"
            );
            expect(
                broker.get_front_broker_report() == value && broker.pop_broker_report(),
                "peek before consume"
            );
            for (int i = 1; i <= 64; ++i)
                expect(
                    broker.try_submit({.id = i, .quantity = 1, .limit_price = 10}).status ==
                        BrokerSubmitStatus::Submitted,
                    "queue copy accepted"
                );
            expect(
                broker.try_submit({.id = 65, .quantity = 1, .limit_price = 10}).status ==
                    BrokerSubmitStatus::RetryLater,
                "full queue never takes ownership"
            );
            expect(broker.try_cancel(1).status == BrokerSubmitStatus::RetryLater,"cancel obeys backpressure");
            expect(broker.get_pending_send_count() == 64, "queue size preserved");
            for (int i = 0; i < 4; ++i)
                expect(broker.poll_reports(now) == BrokerSourceError::None, "bounded sends");
            for (int id = 1; id <= 64; ++id) {
                ipc::Bytes frame{};
                std::size_t received = 0;
                while (received < frame.size()) {
                    auto n =
                        recv(pair.sockets[1], frame.data() + received, frame.size() - received, 0);
                    expect(n > 0, "wire read");
                    received += n;
                }
                auto message = ipc::decode(frame);
                expect(
                    message && message->type == ipc::Type::Submit && message->values[0] == id,
                    "wire order preserved"
                );
            }
            expect(broker.get_pending_send_count() == 0, "send queue drained");
            expect(broker.try_cancel(1).status==BrokerSubmitStatus::Submitted,"cancel queued");
            expect(broker.poll_reports(now)==BrokerSourceError::None,"cancel sent");
            ipc::Bytes cancel_bytes{};
            expect(recv(pair.sockets[1],cancel_bytes.data(),cancel_bytes.size(),MSG_WAITALL)==static_cast<ssize_t>(cancel_bytes.size()),"cancel frame read");
            const auto cancel_message=ipc::decode(cancel_bytes);
            expect(cancel_message && cancel_message->type==ipc::Type::CancelSubmit && cancel_message->values[0]==1,"cancel retains original order id");
            close(pair.sockets[1]);
            pair.sockets[1] = -1;
            expect(
                broker.poll_reports(now) == BrokerSourceError::Disconnected, "EOF stops channel"
            );
            expect(
                broker.try_submit({.id = 65, .quantity = 1, .limit_price = 10}).status ==
                    BrokerSubmitStatus::Unknown,
                "disconnect is not retry permission"
            );
        }
        {
            Pair pair;
            IpcBroker broker(pair.sockets[0]);
            const auto now = BrokerReportSource::Clock::now();
            for (int i = 1; i <= 80; ++i) {
                const auto b = ipc::encode({ipc::Type::Report, {i, 0, 0, 0, 1}});
                write_all(pair.sockets[1], b.data(), b.size());
            }
            for (int i = 0; i < 8; ++i)
                expect(broker.poll_reports(now) == BrokerSourceError::None, "receive backpressure");
            for (int id = 1; id <= 80; ++id) {
                if (!broker.get_front_broker_report())
                    expect(
                        broker.poll_reports(now) == BrokerSourceError::None,
                        "resume reading after pop"
                    );
                expect(
                    broker.get_front_broker_report() &&
                        broker.get_front_broker_report()->order_id == id,
                    "no overwritten report"
                );
                expect(broker.pop_broker_report(), "consume");
            }
        }
        {
            Pair pair;
            IpcBroker broker(pair.sockets[0]);
            const auto bad = ipc::encode({ipc::Type::Report, {1, 0, 0, 0, 2}});
            write_all(pair.sockets[1], bad.data(), bad.size());
            expect(
                broker.poll_reports(BrokerReportSource::Clock::now()) ==
                    BrokerSourceError::InvalidMessage,
                "invalid boolean rejected"
            );
        }
        std::cout << checks << " IPC检查通过\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
