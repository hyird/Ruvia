#pragma once

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string_view>
#include <utility>

#include "http_client_deadlines.h"
#include "http_client_response_state.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"

namespace ruvia::detail {

struct multiplexed_client_upload_ops final {
    void* context_{nullptr};
    void (*wake_)(void*) noexcept {nullptr};
    bool (*stopped_)(void*){nullptr};
    bool (*release_content_)(void*) noexcept {nullptr};
    task<bool> (*send_chunk_)(void*, std::string_view){nullptr};
    task<bool> (*finish_upload_)(void*){nullptr};
};

[[nodiscard]] task<void> run_multiplexed_client_upload(http_client_response_state& response, worker_signal& stream_signal, multiplexed_client_upload_ops ops);

struct multiplexed_client_informational_callbacks final {
    void* owner_{nullptr};
    http_stream_id stream_id_{0};
    void (*release_)(void*) noexcept {nullptr};
    void (*settle_)(void*, http_stream_id, http_client_response_state&, std::exception_ptr&) noexcept {nullptr};
};

void queue_multiplexed_client_informational(task_group& tasks, http_client_response_state& response, client_exchange_deadline_tracker& deadlines, const operation_deadline& timeout, std::size_t& borrowed_operations, multiplexed_client_informational_callbacks callbacks);

// Shared 1xx settlement logic invoked by H2 and H3 stream callbacks once an
// asynchronous informational callback finishes.
template <typename stream_type, typename resume_read_fn, typename on_failure_fn, typename wake_fn>
void settle_multiplexed_client_informational_stream(stream_type* current, const http_client_response_state& response, bool already_failed, bool retry, std::exception_ptr& failure, resume_read_fn&& resume_read, on_failure_fn&& on_failure, wake_fn&& wake) noexcept {
    if (current == nullptr) {
        failure = {};
        return;
    }
    if (already_failed) {
        failure = {};
    } else if (!failure && !retry && !response.read_inactivity_suppressed()) {
        try {
            resume_read(*current);
        } catch (...) {
            failure = std::current_exception();
        }
    }
    if (failure) {
        on_failure(*current, failure);
    }
    wake(*current);
}

struct multiplexed_client_final_head_context final {
    client_request_policy& policy_;
    client_exchange_deadline_tracker& deadlines_;
    http_client_websocket_handshake* websocket_{nullptr};
    std::optional<std::string_view> origin_target_{};
    http_protocol_version protocol_version_{http_protocol_version::http2};
    std::string_view websocket_error_message_{};
};

void publish_multiplexed_client_final_head(http_client_response_state& response, http_stream_response_head_event& event, const multiplexed_client_final_head_context& context);

enum class http_client_data_receive_status : std::uint8_t {
    progress,
    waiting_for_credit,
    too_large,
};

[[nodiscard]] http_client_data_receive_status receive_multiplexed_client_data(http_client_response_state& response, client_exchange_deadline_tracker& deadlines, http_stream_data_event& event, http_received_data_credit&& credit, std::size_t max_bytes);

template <typename on_progress_fn, typename on_waiting_fn, typename on_too_large_fn>
void dispatch_multiplexed_client_data(http_client_response_state& response, client_exchange_deadline_tracker& deadlines, http_stream_data_event& event, http_received_data_credit&& credit, std::size_t max_bytes, on_progress_fn&& on_progress, on_waiting_fn&& on_waiting, on_too_large_fn&& on_too_large) {
    switch (receive_multiplexed_client_data(response, deadlines, event, std::move(credit), max_bytes)) {
        case http_client_data_receive_status::progress:
            on_progress();
            return;
        case http_client_data_receive_status::waiting_for_credit:
            on_waiting();
            return;
        case http_client_data_receive_status::too_large:
            on_too_large();
            return;
    }
}

void finish_multiplexed_client_body(http_client_response_state& response, client_exchange_deadline_tracker& deadlines, http_stream_message_end_event& end);

void complete_client_websocket_tunnel(http_client_response_state& response) noexcept;

// A stream timeout with no session input since the stream's input mark was
// recorded indicates a blackholed/dead peer: retire the session instead of
// resetting only the stream.
[[nodiscard]] constexpr bool multiplexed_client_peer_stalled(std::uint64_t session_inputs, std::uint64_t stream_input_mark) noexcept {
    return session_inputs == stream_input_mark;
}

template <typename close_session_fn, typename reset_stream_fn>
void handle_multiplexed_client_stream_timeout(std::uint64_t session_inputs, std::uint64_t stream_input_mark, close_session_fn&& close_session, reset_stream_fn&& reset_stream) noexcept(noexcept(close_session()) && noexcept(reset_stream())) {
    if (multiplexed_client_peer_stalled(session_inputs, stream_input_mark)) {
        close_session();
    } else {
        reset_stream();
    }
}

}  // namespace ruvia::detail

#endif
