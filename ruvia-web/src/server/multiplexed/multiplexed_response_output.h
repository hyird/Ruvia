#pragma once

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include "context/response_stream_state.h"
#include "file/response_file.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_head_error.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/task.h"
#include "server/connection/connection_lifecycle.h"
#include "server/multiplexed/multiplexed_stream_state.h"

namespace ruvia::detail {

// The caller owns the response, segment or application chunk until submission
// completes. Only an untouched contiguous response can transfer its allocation.
struct multiplexed_data final {
    std::string_view bytes_;
    const shared_bytes* shared_{};
    http_stream_end end_{http_stream_end::keep_open};
    http_response* whole_{};
};

[[noreturn]] void throw_multiplexed_reset(const multiplexed_stream_signal& signal);

template <typename io_type>
[[nodiscard]] http_data_submit_status submit_multiplexed_data(io_type& io, multiplexed_data& data) {
    if (io.stream_aborted()) {
        return http_data_submit_status::closed;
    }
    const auto result = io.submit_data(data);
    switch (result.status_) {
        case http_data_submit_status::complete:
            if (http_stream_ends(data.end_)) {
                io.stream_.mark_response_ended();
            }
            break;
        case http_data_submit_status::backpressured:
            if (result.consumed_bytes_ != 0) {
                data.bytes_.remove_prefix(result.consumed_bytes_);
                data.whole_ = nullptr;
            }
            break;
        case http_data_submit_status::closed:
            // A failed codec resume need not publish a separate reset event.
            // No pending delivery receipt can complete in that case.
            io.reset_stream(io_type::error_type::internal_error);
            break;
        case http_data_submit_status::invalid_message:
            throw std::length_error("response DATA does not match Content-Length");
        case http_data_submit_status::expectation_pending:
            throw std::logic_error("a server response cannot wait for 100 Continue");
    }
    return result.status_;
}

// Only a stalled submission needs a frame. A wake retries the same suffix;
// the completion deadline spans every capacity wait of this write.
template <typename io_type>
[[nodiscard]] task<bool> resume_multiplexed_data(io_type& io, multiplexed_data data) {
    const multiplexed_stream_signal::output_operation_guard operation(*io.stream_.signal());
    while (co_await io.await_send_capacity(!data.bytes_.empty())) {
        const auto status = submit_multiplexed_data(io, data);
        if (status != http_data_submit_status::backpressured) {
            co_return status == http_data_submit_status::complete;
        }
    }
    co_return false;
}

template <typename io_type>
void commit_multiplexed_head(io_type& io, bool ended, bool observed) noexcept {
    io.stream_.mark_response_committed();
    if (ended) {
        io.stream_.mark_response_ended();
    }
    if constexpr (requires { io.stream_.begin_response_write(); }) {
        // FIN can leave while the producer is still suspended in a body read.
        if (observed) {
            io.stream_.begin_response_write();
        }
    }
    io.engine_.wake_writer();
}

// The stream records rejection or completion. Only the committed head can
// authorize further payload, regardless of the plan used for file preflight.
template <typename io_type>
[[nodiscard]] std::uint64_t submit_multiplexed_buffered_head(io_type& io, const http_response& response, response_stream_state* state) {
    if constexpr (requires { io.prepare_response_write(); }) {
        if (state) {
            io.prepare_response_write();
        }
    }
    const auto head = io.codec().submit_response_head(io.stream_.id(), response, current_http_date_seconds());
    if (!head) {
        if (state && head.error() == http_response_head_error::invalid_message) {
            throw std::invalid_argument("invalid buffered response head");
        }
        if (head.error() != http_response_head_error::closed) {
            // A promised push over the peer's concurrency limit is cancelled,
            // not a protocol failure of the parent request or connection.
            io.reset_stream(head.error() == http_response_head_error::peer_stream_limit_reached ? io_type::cancel_code : io_type::error_type::internal_error);
        }
        return 0;
    }
    commit_multiplexed_head(io, !head->send_body(), state != nullptr);
    if (state) {
        state->mark_committed(plan_http_response_stream_commit(http_multiplexed_frames{}, head->body_plan().request_method(), head->body_plan().response_status(), http_response_trailer_intent::none));
    }
    return head->send_body() ? head->content_length() : 0;
}

// Open before HEADERS. Wait for credit before taking a read slot, then check
// again: another stream may have consumed the connection window in the meantime.
template <typename io_type>
[[nodiscard]] task<std::optional<response_file_failure>> write_multiplexed_segments(io_type& io, const http_response& response, bool send_body, response_stream_state* state) {
    auto& signal = *io.stream_.signal();
    auto& reads = signal.file_reads();
    auto source = reads.source(response, signal);
    if (response.has_external_body()) {
        const bool had_body_failure = io.stream_.body_failure().has_value();
        const bool opened = co_await reads.open_file_body(source, send_body, signal);
        if (io.stream_aborted()) {
            co_return std::nullopt;
        }
        if (!opened) {
            co_return *source.failure();
        }
        // Request DATA can arrive while waiting for a read slot or opening
        // the file. Leave HEADERS uncommitted so dispatch can reject the
        // upload. A file serving the rejection itself is still allowed.
        if (!had_body_failure && io.stream_.body_failure()) {
            co_return std::nullopt;
        }
    }
    auto remaining = submit_multiplexed_buffered_head(io, response, state);
    while (remaining != 0) {
        std::optional<multiplexed_file_read_limiter::slot> slot;
        auto max_bytes = response_file_read_ahead_bytes;
        const bool file_io = source.file_io_pending();
        const bool file_payload = file_io && source.file_bytes_pending();
        if (file_io) {
            if (file_payload && !(co_await io.await_send_capacity())) {
                break;
            }
            auto acquired = co_await reads.acquire(signal);
            if (!acquired || io.stream_aborted()) {
                break;
            }
            slot.emplace(std::move(*acquired));
            if (file_payload) {
                max_bytes = io.available_send_capacity();
                if (max_bytes == 0) {
                    continue;
                }
            }
        }
        auto chunk = response_body_chunk::end();
        {
            const auto reading = signal.tracker().file_io(slot.has_value());
            chunk = co_await source.next(max_bytes);
        }
        if (chunk.kind() == response_body_chunk::kind_type::failed) {
            break;
        }
        if (chunk.kind() == response_body_chunk::kind_type::end) {
            throw std::logic_error("response source ended before Content-Length");
        }
        remaining -= chunk.bytes().size();
        // A trailing empty file still has a snapshot to validate. Hold back
        // the final payload so even an exact-window write can carry END_STREAM.
        if (remaining == 0 && source.file_io_pending()) {
            if (!slot) {
                auto acquired = co_await reads.acquire(signal);
                if (!acquired) {
                    break;
                }
                slot.emplace(std::move(*acquired));
            }
            const auto reading = signal.tracker().file_io();
            if (!(co_await source.validate_empty_tail())) {
                break;
            }
        }
        if (!file_payload) {
            // next() may have skipped empty file slices to return memory.
            slot.reset();
        }
        multiplexed_data data{chunk.bytes(), chunk.shared(), remaining == 0 ? http_stream_end::end_stream : http_stream_end::keep_open};
        const auto status = submit_multiplexed_data(io, data);
        if (status == http_data_submit_status::closed || (status == http_data_submit_status::backpressured && !(co_await resume_multiplexed_data(io, data)))) {
            break;
        }
        source.release_buffer();
    }
    if (const auto* failure = source.failure()) {
        io.reset_stream(io_type::error_type::internal_error);
        co_return *failure;
    }
    co_return std::nullopt;
}

struct multiplexed_segments final {
    const http_response& response_;
    bool send_body_;
};

// The stream itself records commitment and END_STREAM. Only the unsubmitted
// suffix or a segmented source needs to survive a suspension.
using multiplexed_response_write = std::variant<std::monostate, multiplexed_data, multiplexed_segments>;

template <typename io_type>
[[nodiscard]] multiplexed_response_write start_multiplexed_response(io_type& io, http_response& response, const http_buffered_response_write_plan& plan, response_stream_state* state) {
    if (io.stream_aborted()) {
        return {};
    }
    if (!plan.body_plan().body_suppressed() && response.has_segmented_body()) {
        return multiplexed_segments{response, plan.send_body()};
    }
    if (submit_multiplexed_buffered_head(io, response, state) == 0) {
        return {};
    }
    multiplexed_data data{response.body(), response.shared_body(), http_stream_end::end_stream, &response};
    try {
        if (submit_multiplexed_data(io, data) == http_data_submit_status::backpressured) {
            return data;
        }
    } catch (...) {
        // No handoff can have run between HEADERS and this first DATA on the
        // same worker. Stop output before the caller can observe the failure.
        io.reset_stream(io_type::error_type::internal_error);
        if (state) {
            state->mark_aborted();
        }
        throw;
    }
    return {};
}

// Only a deferred source, a blocked DATA submission or an observed delivery
// comes here. A small unobserved response completes entirely in its caller.
template <typename io_type>
[[nodiscard]] task<std::optional<response_file_failure>> finish_multiplexed_response(io_type& io, multiplexed_response_write write, response_stream_state* state) {
    std::optional<response_file_failure> file_failure;
    std::exception_ptr failure;
    try {
        std::optional<multiplexed_stream_signal::output_operation_guard> operation;
        if (const auto* source = std::get_if<multiplexed_segments>(&write)) {
            // All memory segments and their final handoff share one deadline.
            // File responses keep their independent per-slice budgets.
            if (!source->response_.has_external_body()) {
                operation.emplace(*io.stream_.signal());
            }
            file_failure = co_await write_multiplexed_segments(io, source->response_, source->send_body_, state);
        } else if (const auto* data = std::get_if<multiplexed_data>(&write)) {
            // The unsent suffix and its final handoff are one buffered
            // response write, not two independent completion budgets.
            operation.emplace(*io.stream_.signal());
            (void)co_await resume_multiplexed_data(io, *data);
        }
        if (state && state->committed() && !file_failure) {
            if (!io.stream_.response_ended()) {
                throw_multiplexed_reset(*io.stream_.signal());
            }
            co_await io.await_response_write();
            state->mark_ended();
        }
    } catch (...) {
        failure = std::current_exception();
    }
    if (state && state->committed() && (failure || file_failure)) {
        if constexpr (requires { io.settle_aborted_response(); }) {
            co_await io.settle_aborted_response();
        }
        state->mark_aborted();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    co_return file_failure;
}

}  // namespace ruvia::detail

#endif
