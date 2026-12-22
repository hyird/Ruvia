#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

#include <nghttp3/nghttp3.h>

#include "http3/http3_output_queue.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

// Only dynamic ORIGIN frames bypass nghttp3. Record their wire intervals
// when QUIC first accepts bytes, not when they are queued or offered.
class http3_control_extension_output final {
    struct origin_run final : http3_output_chunk {
        std::uint64_t wire_begin_{0};
    };

public:
    http3_control_extension_output() = default;
    http3_control_extension_output(const http3_control_extension_output&) = delete;
    http3_control_extension_output& operator=(const http3_control_extension_output&) = delete;
    http3_control_extension_output(http3_control_extension_output&&) = delete;
    http3_control_extension_output& operator=(http3_control_extension_output&&) = delete;

    [[nodiscard]] http_submit_status queue(std::span<const std::string_view> origins, std::size_t limit);
    [[nodiscard]] byte_view peek(const nghttp3_conn* connection, std::int64_t control_id) noexcept;
    void commit(std::size_t bytes, std::uint64_t committed_unacked) noexcept;
    [[nodiscard]] int acknowledge(nghttp3_conn* connection, std::int64_t id, std::uint64_t bytes) noexcept;

    void block() noexcept {
        blocked_ = true;
    }

    void unblock() noexcept {
        blocked_ = false;
    }

    [[nodiscard]] bool flushed() const noexcept {
        return !runs_ || (!writing_ && !runs_->has_unprovided());
    }

private:
    // Clients and servers using only the initial ORIGIN never queue an extension.
    std::unique_ptr<http3_output_queue<origin_run>> runs_;
    origin_run* writing_{nullptr};
    std::uint64_t ack_offset_{0};
    std::size_t pending_bytes_{0};
    std::size_t written_{0};
    bool blocked_{false};
    bool writing_batch_{false};
};

}  // namespace ruvia::detail
