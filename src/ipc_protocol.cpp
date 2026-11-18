#include "ipc_protocol.h"

#include <bit>
namespace ipc {
Bytes encode(const Message& message) noexcept {
    Bytes bytes{'Q', 'T', 'R', '1', 0, 1, 0, static_cast<std::uint8_t>(message.type)};
    for (std::size_t field = 0; field < message.values.size(); ++field) {
        const auto value = std::bit_cast<std::uint64_t>(message.values[field]);
        for (std::size_t byte = 0; byte < 8; ++byte) {
            bytes[8 + field * 8 + byte] = static_cast<std::uint8_t>(value >> (56 - byte * 8));
        }
    }
    return bytes;
}
std::optional<Message> decode(const Bytes& bytes) noexcept {
    if (bytes[0] != 'Q' || bytes[1] != 'T' || bytes[2] != 'R' || bytes[3] != '1' || bytes[4] != 0 ||
        bytes[5] != 1 || bytes[6] != 0 || bytes[7] < 1 || bytes[7] > 15)
        return {};
    Message message{static_cast<Type>(bytes[7]), {}};
    for (std::size_t field = 0; field < message.values.size(); ++field) {
        std::uint64_t value = 0;
        for (std::size_t byte = 0; byte < 8; ++byte)
            value = (value << 8) | bytes[8 + field * 8 + byte];
        message.values[field] = std::bit_cast<std::int64_t>(value);
    }
    return message;
}
}  // namespace ipc
