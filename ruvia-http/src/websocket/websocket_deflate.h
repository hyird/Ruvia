#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/byte_view.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_protocol.h"
#include "ruvia/websocket_protocol.h"

namespace ruvia::detail {

class zlib_deflate_stream;
class zlib_inflate_stream;

// Both receive strings grow and release capacity here. Their capacities are
// authoritative; only the total already reported to the owner needs tracking.
class websocket_receive_storage final {
public:
    explicit websocket_receive_storage(websocket_receive_storage_budget budget) noexcept :
        budget_(budget) {}

    ~websocket_receive_storage() {
        if (charged_ != 0) {
            settle(0);
        }
    }

    websocket_receive_storage(const websocket_receive_storage&) = delete;
    websocket_receive_storage& operator=(const websocket_receive_storage&) = delete;

    // Grows `target` geometrically to hold `needed` bytes, keeping its
    // contents. false: the budget refused the growth, or the allocator's
    // rounding exceeded the budget and the grown storage was discarded.
    [[nodiscard]] bool reserve(std::string& target, std::size_t needed) {
        if (needed <= target.capacity()) {
            return true;
        }
        const auto doubled = target.capacity() > target.max_size() / 2 ? target.max_size() : target.capacity() * 2;
        const auto capacity = (std::max)(needed, doubled);
        if (budget_.resize_ == nullptr) {
            target.reserve(capacity);
            return true;
        }
        const auto other = charged_ - heap_bytes(target);
        if (!budget_.resize_(budget_.context_, other + capacity)) {
            return false;
        }
        try {
            target.reserve(capacity);
        } catch (...) {
            settle(charged_);
            throw;
        }
        const auto actual = other + heap_bytes(target);
        if (!budget_.resize_(budget_.context_, actual)) {
            std::string{}.swap(target);
            settle(other);
            return false;
        }
        charged_ = actual;
        return true;
    }

    void clear(std::string& target, std::size_t retained_bytes) noexcept {
        const auto previous = target.capacity();
        http_clear_string_retaining_small(target, retained_bytes);
        if (budget_.resize_ != nullptr && target.capacity() != previous) {
            settle(charged_ - previous);
        }
    }

private:
    [[nodiscard]] static std::size_t heap_bytes(const std::string& value) noexcept {
        static const std::size_t sso_capacity = std::string{}.capacity();
        return value.capacity() > sso_capacity ? value.capacity() : 0;
    }

    // Rolling back a reservation or releasing storage cannot grow the charge.
    void settle(std::size_t total) noexcept {
        charged_ = total;
        static_cast<void>(budget_.resize_(budget_.context_, total));
    }

    websocket_receive_storage_budget budget_;
    std::size_t charged_{0};
};

// Only the first data frame carries the opcode and only the last sets FIN.
// RFC 6455 §5.4.
enum class websocket_fragment_position : std::uint8_t {
    whole,
    first,
    middle,
    last,
};

// A shared deflater is checked out for one message, not one frame. Only a
// direction with context takeover can carry history across messages.
class websocket_deflate final {
public:
    static constexpr int min_window_bits = 8;
    static constexpr int max_window_bits = 15;
    static constexpr std::size_t max_history_bytes = std::size_t{1} << max_window_bits;

    [[nodiscard]] static constexpr bool valid_window_bits(int bits) noexcept {
        return bits >= min_window_bits && bits <= max_window_bits;
    }

    [[nodiscard]] static constexpr bool valid_windows(const websocket_compression& compression) noexcept {
        return valid_window_bits(compression.server_max_window_bits_.value_or(max_window_bits)) && valid_window_bits(compression.client_max_window_bits_.value_or(max_window_bits));
    }

    struct direction_options final {
        bool context_takeover_{true};
        int window_bits_{max_window_bits};
    };

    struct options final {
        websocket_deflate_codec_provider shared_{};
        websocket_zlib_options deflater_{};
        direction_options send_{};
        direction_options receive_{};
    };

    explicit websocket_deflate(options config) noexcept;
    ~websocket_deflate();

    websocket_deflate(const websocket_deflate&) = delete;
    websocket_deflate& operator=(const websocket_deflate&) = delete;

    using output_block = std::array<char, 4096>;

    [[nodiscard]] bool can_shrink(std::size_t bytes) const noexcept {
        return bytes > 4 && options_.deflater_.compression_level_ != 0;
    }

    // Borrows scratch or the initially empty spill until its next mutation.
    // No result means the trial failed or the whole message did not shrink.
    [[nodiscard]] std::optional<std::string_view> compress(std::string_view input, websocket_fragment_position position, output_block& scratch RUVIA_LIFETIMEBOUND, std::string& spill RUVIA_LIFETIMEBOUND);

    [[nodiscard]] websocket_inflate_status decompress(std::string_view input, std::string& out, protocol_byte_limit message_limit, websocket_receive_storage& storage);

    [[nodiscard]] bool has_compression_history() const noexcept {
        return options_.send_.context_takeover_ && deflater_ != nullptr;
    }
    [[nodiscard]] byte_view save_compression_history(std::span<std::byte, max_history_bytes> storage);
    // Return a clean shared stream or roll back a takeover trial. Private
    // streams without takeover start fresh on their next use.
    [[nodiscard]] bool reset_deflater(byte_view history) noexcept;

private:
    [[nodiscard]] bool shares_encoder() const noexcept {
        return !options_.send_.context_takeover_ && options_.shared_.acquire_encoder_ != nullptr && options_.shared_.release_encoder_ != nullptr;
    }

    options options_;
    std::unique_ptr<websocket_deflate_encoder> deflater_;
    std::unique_ptr<websocket_deflate_decoder> inflater_;
};

}  // namespace ruvia::detail
