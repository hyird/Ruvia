#pragma once

#include <cstdint>

namespace ruvia {

// Failure alternative of every value-carrying response-head submission.
enum class http_response_head_error : std::uint8_t {
    // The stream no longer exists or the connection failed.
    closed,
    // A final head was already submitted, or the role or stream cannot take it.
    invalid_state,
    // The response cannot be represented (connection-specific fields, a
    // non-final status, an invalid Content-Length or Transfer-Encoding).
    invalid_message,
    // The write plan does not describe this response.
    response_plan_mismatch,
    // HTTP/2 only: a pushed stream found no slot under the peer's
    // SETTINGS_MAX_CONCURRENT_STREAMS (RFC 9113 §8.4).
    peer_stream_limit_reached,
};

}  // namespace ruvia
