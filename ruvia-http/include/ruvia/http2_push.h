#pragma once

#ifdef RUVIA_ENABLE_HTTP2

#include <cstdint>
#include <string>

#include "ruvia/http_header.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia {

// Detached promise metadata owns its decoded bytes independently of feed input.
// The promise a server submits is described by an http_request_head_view.
// Accepting a promise does
// not establish transport authority: the driver validates the URI origin using
// its authenticated connection before consuming the pushed response.
struct http2_push_request final {
    http2_push_request() noexcept = default;
    http2_push_request(const http2_push_request&) = delete;
    http2_push_request& operator=(const http2_push_request&) = delete;
    http2_push_request(http2_push_request&&) noexcept = default;
    http2_push_request& operator=(http2_push_request&&) = delete;
    std::string method_;
    std::string scheme_;
    std::string authority_;
    std::string target_;
    http_header_block headers_;
};

struct http2_push_promise_event final {
    http_stream_id associated_stream_id_;
    http_stream_id promised_stream_id_;
    http2_push_request request_;
};

enum class http2_push_submit_error : std::uint8_t {
    invalid_state,
    push_disabled,
    stream_limit,
    invalid_request,
};
}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP2
