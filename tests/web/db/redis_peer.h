#pragma once

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/awaitable.hpp>
#include <asio/buffer.hpp>
#include <asio/use_awaitable.hpp>

#include "ruvia/redis_config.h"

namespace ruvia::test {

[[nodiscard]] inline redis_config redis_peer_config(std::uint16_t port, std::optional<redis_protocol_version> protocol = {}) {
    return {.host_ = "127.0.0.1", .port_ = port, .tls_ = {.mode_ = client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .protocol_version_ = protocol};
}

[[nodiscard]] inline std::string redis_bulk_reply(std::string_view value) {
    auto reply = "$" + std::to_string(value.size()) + "\r\n";
    reply.append(value);
    reply.append("\r\n");
    return reply;
}

// One reader per connection. Keep pipelined bytes and partially decoded arguments
// across reads, including binary payloads split anywhere in a bulk string.
class redis_command_reader final {
public:
    void append(std::string_view bytes) {
        input_.erase(0, position_);
        position_ = 0;
        input_.append(bytes);
    }

    [[nodiscard]] std::optional<std::vector<std::string>> take_command() {
        if (!count_) {
            count_ = read_size('*');
            if (!count_) {
                return std::nullopt;
            }
            if (*count_ == 0) {
                throw std::runtime_error("empty RESP command");
            }
        }
        while (arguments_.size() < *count_) {
            if (!length_) {
                length_ = read_size('$');
                if (!length_) {
                    return std::nullopt;
                }
            }
            const auto available = input_.size() - position_;
            if (available < 2 || *length_ > available - 2) {
                return std::nullopt;
            }
            if (input_.compare(position_ + *length_, 2, "\r\n") != 0) {
                throw std::runtime_error("invalid RESP bulk ending");
            }
            arguments_.emplace_back(input_, position_, *length_);
            position_ += *length_ + 2;
            length_.reset();
        }
        count_.reset();
        return std::exchange(arguments_, {});
    }

    template <typename stream_type>
    asio::awaitable<std::vector<std::string>> read(stream_type& stream) {
        for (;;) {
            if (auto command = take_command()) {
                co_return std::move(*command);
            }
            std::array<char, 1024> buffer;
            const auto bytes = co_await stream.async_read_some(asio::buffer(buffer), asio::use_awaitable);
            append({buffer.data(), bytes});
        }
    }

private:
    [[nodiscard]] std::optional<std::size_t> read_size(char marker) {
        const auto end = input_.find("\r\n", position_);
        if (end == std::string::npos) {
            return std::nullopt;
        }
        if (input_[position_] != marker) {
            throw std::runtime_error("invalid RESP command marker");
        }
        const auto* first = input_.data() + position_ + 1;
        const auto* last = input_.data() + end;
        std::size_t size = 0;
        const auto [ptr, error] = std::from_chars(first, last, size);
        if (error != std::errc{} || ptr != last || (last - first > 1 && *first == '0')) {
            throw std::runtime_error("invalid RESP command length");
        }
        position_ = end + 2;
        return size;
    }

    std::string input_;
    std::size_t position_{};
    std::optional<std::size_t> count_;
    std::optional<std::size_t> length_;
    std::vector<std::string> arguments_;
};

}  // namespace ruvia::test
