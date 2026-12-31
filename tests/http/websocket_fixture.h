#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "ruvia/http_io_buffer.h"
#include "ruvia/websocket_frame.h"
#include "ruvia/websocket_protocol.h"

namespace ruvia::test::ws {

inline bool zero_mask(void*, websocket_mask_key& key) noexcept {
    key = {};
    return true;
}

struct client_endpoint final {
    explicit client_endpoint(websocket_compression compression) :
        protocol_(input_, {.receive_message_limit_ = protocol_byte_limit::unlimited(), .send_message_limit_ = protocol_byte_limit::unlimited(), .compression_ = compression, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &zero_mask}) {}

    http_io_buffer input_;
    websocket_protocol protocol_;
};

struct mask_source final {
    unsigned calls_{0};
    bool fail_{false};
    static bool generate(void* context_value, websocket_mask_key& key) noexcept {
        auto& self = *static_cast<mask_source*>(context_value);
        ++self.calls_;
        key = {static_cast<std::byte>(self.calls_), std::byte{0x23}, std::byte{0x45}, std::byte{0x67}};
        return !self.fail_;
    }
};

[[nodiscard]] inline websocket_protocol client(http_io_buffer& input, mask_source& source_value, protocol_byte_limit limit = protocol_byte_limit::unlimited(), websocket_compression compression = {}) {
    return websocket_protocol(input, {.receive_message_limit_ = limit, .send_message_limit_ = limit, .compression_ = compression, .role_ = websocket_protocol_role::client, .mask_key_generator_ = &mask_source::generate, .mask_key_context_ = &source_value});
}

[[nodiscard]] inline std::string drain(websocket_protocol& connection) {
    const auto plan = connection.output_plan();
    std::string bytes_value(plan.frame_text());
    bytes_value.append(plan.borrowed_payload_text());
    if (connection.consume_output(bytes_value.size()) != websocket_output_consume_status::drained) {
        throw std::runtime_error("output did not drain");
    }
    return bytes_value;
}

[[nodiscard]] inline std::string window_probe_prefix(std::size_t size) {
    std::string prefix(size, '\0');
    std::uint64_t random = 0x9e3779b97f4a7c15ULL;
    for (auto& byte : prefix) {
        random ^= random << 13;
        random ^= random >> 7;
        random ^= random << 17;
        byte = static_cast<char>(random);
    }
    return prefix;
}

inline void expect_message(websocket_protocol& protocol, std::string_view expected, std::optional<websocket_opcode> opcode = std::nullopt) {
    const auto ev = protocol.next_event();
    ASSERT_TRUE(ev && ev->message() && (!opcode || ev->message()->opcode() == *opcode));
    EXPECT_EQ(ev->message()->text(), expected);
}

inline void expect_close(websocket_protocol& protocol, std::optional<websocket_close_code> code, std::string_view reason = {}) {
    const auto ev = protocol.next_event();
    ASSERT_TRUE(ev && ev->close() && ev->close()->close_code() == code);
    EXPECT_EQ(ev->close()->reason(), reason);
}

inline void expect_error(websocket_protocol& protocol, std::uint16_t code, std::optional<websocket_termination> termination = std::nullopt) {
    const auto ev = protocol.next_event();
    ASSERT_TRUE(ev && ev->protocol_error() && ev->protocol_error()->close_code() == websocket_close_code(code) && (!termination || protocol.termination() == *termination));
}

}  // namespace ruvia::test::ws
