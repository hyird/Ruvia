#pragma once

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <chrono>
#include <cstddef>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include <asio/cancellation_signal.hpp>
#include <tl/expected.hpp>

#include "context/context_access.h"
#include "context/http_exchange_dispatch.h"
#include "context/http_field_snapshot.h"
#include "context/http_request_admission.h"
#include "context/response_coding_policy.h"
#include "context/response_stream_state.h"
#include "file/response_file.h"
#include "host/worker_io_completion.h"
#include "routing/route_stream_dispatch.h"
#include "routing/route_table.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/context.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/websocket_handshake_common.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/connection_scanner.h"
#include "server/multiplexed/multiplexed_stream_state.h"
#include "server/server_options.h"
#include "transport/tcp/server_socket_stream.h"

// Protocol-type-dependent CRTP I/O base classes and request/response dispatch
// templates shared ONLY by HTTP/2 and HTTP/3 session implementation TUs.
namespace ruvia::detail {

// Resetting a deferred request can erase the current entry during traversal.
template <typename stream_table_type, typename cancel_stream_type>
void expire_multiplexed_stream_deadlines(stream_table_type& streams, std::int64_t now_ms, cancel_stream_type&& cancel_stream) noexcept {
    streams.for_each([now_ms, &cancel_stream](http_stream_id stream_id, auto& stream) noexcept {
        if (stream.deadline_expired(now_ms)) {
            cancel_stream(stream_id);
        }
    });
}

// Wakes stream output waiters whose flow-control or acknowledgement budget may
// have opened since the last pass, then clears the codec's progress set.
template <typename codec_type, typename stream_table_type>
void wake_multiplexed_output_waiters(codec_type& codec, stream_table_type& streams, bool force_wake_all = false) noexcept {
    const auto progress = http_multiplex_progress_access::peek(codec);
    if (force_wake_all || progress.wake_all_) {
        streams.for_each([](auto& stream) noexcept {
            stream.wake_output_waiter();
        });
    } else {
        for (const auto stream_id : progress.dirty_streams_) {
            if (auto* stream = streams.find(stream_id)) {
                stream->wake_output_waiter();
            }
        }
    }
    http_multiplex_progress_access::clear(codec);
}

// Shared state and lifecycle for HTTP/2 and HTTP/3 streaming response sinks.
// Derived sinks supply the protocol-specific head submission, encoded DATA
// write, terminal finish, and abort check.
template <typename derived_type, typename stream_type>
class multiplexed_response_stream_sink_base {
public:
    [[nodiscard]] const response_stream_state& state() const& noexcept RUVIA_LIFETIMEBOUND {
        return state_;
    }
    const response_stream_state& state() const&& = delete;

    [[nodiscard]] bool committed() const noexcept {
        return state_.committed();
    }

    [[nodiscard]] const http_response_stream_commit_plan* commit_plan() const& noexcept RUVIA_LIFETIMEBOUND {
        return state_.commit_plan();
    }
    const http_response_stream_commit_plan* commit_plan() const&& = delete;

    [[nodiscard]] bool aborted() const noexcept {
        return state_.aborted() || (!state_.ended() && (derived().stream_aborted() || signal_.terminated()));
    }

    // Traffic routes the interrupt source of output operations; worker() exposes the loop.
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return signal_.worker();
    }
    const worker_ref& worker() const&& = delete;

    // Routes the stop requests of the writer's output operations.
    [[nodiscard]] operation_abort_source& output_interrupts() & noexcept RUVIA_LIFETIMEBOUND {
        return output_interrupts_;
    }
    operation_abort_source& output_interrupts() && = delete;

    task<void> commit() {
        return commit_head(http_response_trailer_intent::none);
    }

    task<void> send_response(http_response& response, http_buffered_response_write_plan plan) {
        throw_if_terminated();
        throw_if_body_failed();
        const auto written = co_await write_and_wait(response, plan);
        if (written.file_failure_) {
            written.file_failure_->throw_error();
        }
        if (!written.committed_status_) {
            throw_if_terminated();
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), derived_type::reset_error_message);
        }
    }

    // A buffered response with a log needs the same delivery boundary as
    // send(), but can still recover a failed first file read before commit.
    task<multiplexed_buffered_response_write_result> write_and_wait(http_response& response, http_buffered_response_write_plan plan) {
        try {
            auto written = co_await derived().write_response(response, plan);
            if (written.committed_status_) {
                if (written.file_failure_) {
                    state_.mark_aborted();
                } else {
                    // A Windows datagram receipt may still be pending even
                    // after stop. Always settle it before publishing progress.
                    co_await derived().await_response_write();
                    state_.mark_ended();
                }
            }
            co_return written;
        } catch (...) {
            if (state_.committed()) {
                state_.mark_aborted();
            }
            throw;
        }
    }

    // Multiplexed bodies must go through the protocol's DATA frames.
    task<std::size_t> write_file_some(int, std::uint64_t, std::size_t) {
        state_.ensure_body_allowed();
        co_return 0;
    }

    task<std::size_t> wait_writable() {
        throw_if_terminated();
        throw_if_body_failed();
        state_.ensure_body_allowed();
        const auto remaining = state_.remaining();
        if (remaining == 0) {
            co_return std::size_t{0};
        }
        const auto capacity = co_await derived().await_send_capacity();
        co_return remaining && *remaining < capacity ? static_cast<std::size_t>(*remaining) : capacity;
    }

    task<void> writev(std::span<const outbound_bytes> chunks) {
        state_.validate_batch(chunks);
        for (const auto& chunk : chunks) {
            if (!chunk.empty()) {
                co_await write(chunk.text(), chunk.shared());
            }
        }
    }

    void bind_context(context* context_value) {
        state_.bind_context(context_value);
    }

    void release_context() noexcept {
        state_.release_context();
    }

    task<void> write(std::string_view chunk, const shared_bytes* shared) {
        throw_if_terminated();
        throw_if_body_failed();
        state_.ensure_body_allowed();
        if (chunk.empty() || !compression_.active()) {
            return write_encoded(chunk, shared);
        }
        return compression_.write(chunk, state_, [this](std::string_view encoded) {
            return write_encoded(encoded);
        });
    }

    task<void> write_encoded(std::string_view chunk, const shared_bytes* shared = nullptr) {
        if (chunk.empty()) {
            co_return;
        }
        try {
            derived().check_encoded_data_write(co_await derived().write_encoded_data(chunk, shared));
            state_.submitted(chunk.size());
        } catch (...) {
            state_.mark_aborted();
            throw;
        }
    }

    task<sleep_status> sleep(timeout_duration duration, stop_token stop_token_value) {
        state_.ensure_body_allowed();
        // Connection termination wakes the sleep through the combined token and
        // then fails it; the caller's own stop still reports stop_requested.
        const stop_group stop_owner{std::move(stop_token_value), signal_.session_stop_token()};
        const auto result = co_await sleep_for(signal_.worker(), duration, stop_owner.token());
        if (signal_.terminated()) {
            throw inbound_transport_error(signal_.terminal_error(), derived_type::sleep_terminated_error_message);
        }
        if (derived().stream_aborted()) {
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), derived_type::sleep_reset_error_message);
        }
        co_return result;
    }

    task<void> end(http_field_snapshot trailers) {
        const auto step = state_.plan_finish(!trailers.view().empty());
        if (step == response_stream_state::finish_step::complete) {
            co_return;
        }
        throw_if_terminated();
        throw_if_body_failed();

        const auto trailer_section = validate_http_response_trailers(trailers.view());
        if (step == response_stream_state::finish_step::commit_head) {
            co_await commit_head(response_trailer_intent(trailer_section));
            throw_if_body_failed();
            if (state_.ended()) {
                co_return;
            }
        }
        if (compression_.active()) {
            co_await finish_streaming_response_compression(compression_, state_, [this](std::string_view encoded) {
                return write_encoded(encoded);
            });
        }
        try {
            if constexpr (std::is_void_v<decltype(derived().finish_stream_response(trailer_section))>) {
                derived().finish_stream_response(trailer_section);
            } else {
                co_await derived().finish_stream_response(trailer_section);
            }
            co_await derived().await_response_write();
        } catch (...) {
            state_.mark_aborted();
            throw;
        }
        state_.mark_ended();
    }

protected:
    multiplexed_response_stream_sink_base(stream_type& stream, multiplexed_stream_signal& signal, http_known_method request_method, worker_codecs& codecs, http_response_coding_selection response_coding, const compression_config* compression) noexcept :
        stream_(stream),
        signal_(signal),
        state_(signal.tracker()),
        request_method_(request_method),
        compression_(codecs, response_coding, compression) {}

    void throw_if_terminated() const {
        if (signal_.terminated()) {
            throw inbound_transport_error(signal_.terminal_error(), derived_type::terminated_error_message);
        }
    }

    void throw_if_body_failed() {
        if (const auto& body_failure = stream_.body_failure(); body_failure.has_value()) {
            if (state_.committed()) {
                state_.mark_aborted();
            }
            if (*body_failure == http_request_body_failure::buffer_limit) {
                throw inbound_buffer_limit_error{};
            }
            throw make_http_protocol_error(*body_failure);
        }
    }

    stream_type& stream_;
    multiplexed_stream_signal& signal_;
    response_stream_state state_;
    http_known_method request_method_{http_known_method::unknown};
    http_streaming_response_compression compression_;
    operation_abort_source output_interrupts_;

private:
    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
    [[nodiscard]] const derived_type& derived() const noexcept {
        return static_cast<const derived_type&>(*this);
    }

    task<void> commit_head(http_response_trailer_intent trailer_intent) {
        throw_if_terminated();
        throw_if_body_failed();
        co_await commit_streaming_response_head(
            state_, compression_,
            [this] {
            throw_if_terminated();
            throw_if_body_failed();
        },
            [this, trailer_intent](http_response&& response) {
            const auto commit_body_plan = plan_http_response_body(request_method_, response.status());
            compression_.activate(commit_body_plan);
            const auto submitted_head = derived().submit_streaming_head(std::move(response), trailer_intent);
            stream_.mark_response_committed();
            return submitted_head;
        });
        derived().wake_writer();
        if (state_.ended()) {
            try {
                co_await derived().await_response_write();
                state_.mark_ended();
            } catch (...) {
                state_.mark_aborted();
                throw;
            }
        }
    }
};

// Shared streaming request-body reader loop for HTTP/2 and HTTP/3 streams.
// Derived readers supply the reset check and credit-return wakeup. Publish
// the terminal trailer section immediately before reporting EOF.
template <typename derived_type>
class multiplexed_request_body_reader_base {
public:
    static task<std::string_view> read_all_body(void* target, std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation) {
        return static_cast<derived_type*>(target)->read_all(body, reservation, max_bytes, std::move(operation));
    }

    // An interrupted read leaves queued chunks and flow-control credit for the
    // next read.
    [[nodiscard]] task<std::optional<std::span<const std::byte>>> read(operation_options operation = {}) {
        operation_abort_guard interrupt(interrupts_, signal_.worker(), operation, &signal_, &wake_signal, "request body read");
        throw_if_body_failed();
        if (auto* continue_output = take_async_continue_output()) {
            co_await continue_output->send_continue();
        }
        auto& queue = state_.body_queue();
        for (;;) {
            check_read_ready(interrupt);
            // Return the previous view's credit before waiting for a peer
            // that may itself be blocked on that window.
            if (queue.release_active()) {
                derived().on_credit_returned();
            }
            const auto chunk = queue.pop();
            if (!chunk.empty()) {
                co_return ::ruvia::as_bytes(chunk);
            }
            if (queue.ended()) {
                state_.publish_trailers();
                co_return std::nullopt;
            }
            co_await signal_.wait();
        }
    }

    // Transfers queued chunks directly into `body`/`reservation` without
    // double-charging `inbound_buffer_account`. An interruption retains bytes
    // already moved into `body` and leaves remaining chunks queued.
    [[nodiscard]] task<std::string_view> read_all(std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation = {}) {
        operation_abort_guard interrupt(interrupts_, signal_.worker(), operation, &signal_, &wake_signal, "request body read");
        throw_if_body_failed();
        if (body.size() > max_bytes) {
            throw make_http_protocol_error(http_request_body_failure::too_large);
        }
        if (auto* continue_output = take_async_continue_output()) {
            co_await continue_output->send_continue();
        }
        auto& queue = state_.body_queue();
        const auto on_credit_returned = [this]() noexcept {
            derived().on_credit_returned();
        };
        for (;;) {
            check_read_ready(interrupt);
            const auto queued_bytes = queue.queued_bytes();
            if (queued_bytes != 0) {
                if (queued_bytes > max_bytes - body.size()) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
                (void)queue.transfer_queued(body, reservation, on_credit_returned);
                continue;
            }
            if (queue.release_active()) {
                derived().on_credit_returned();
            }
            if (queue.ended()) {
                state_.publish_trailers();
                co_return std::string_view(body);
            }
            co_await signal_.wait();
        }
    }

protected:
    multiplexed_request_body_reader_base(multiplexed_request_stream_state& state, multiplexed_stream_signal& signal, http_interim_response_output* continue_output) noexcept :
        state_(state),
        signal_(signal),
        continue_output_(continue_output) {}

    multiplexed_request_stream_state& state_;
    multiplexed_stream_signal& signal_;
    http_interim_response_output* continue_output_;
    operation_abort_source interrupts_;

private:
    static void wake_signal(void* raw) noexcept {
        static_cast<multiplexed_stream_signal*>(raw)->wake();
    }
    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
    [[nodiscard]] const derived_type& derived() const noexcept {
        return static_cast<const derived_type&>(*this);
    }
    void throw_if_body_failed() const {
        if (const auto& failure = state_.body_failure(); failure.has_value()) {
            if (*failure == http_request_body_failure::buffer_limit) {
                throw inbound_buffer_limit_error{};
            }
            throw make_http_protocol_error(*failure);
        }
    }
    [[nodiscard]] http_interim_response_output* take_async_continue_output() {
        if (auto* continue_output = std::exchange(continue_output_, nullptr); continue_output != nullptr && !continue_output->try_send_continue_sync()) {
            return continue_output;
        }
        return nullptr;
    }
    void check_read_ready(const operation_abort_guard& interrupt) const {
        interrupt.throw_if_interrupted();
        throw_if_body_failed();
        if (signal_.terminated()) {
            throw inbound_transport_error(signal_.terminal_error(), derived_type::terminated_error_message);
        }
        if (signal_.stopped() || derived().stream_aborted()) {
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), derived_type::reset_error_message);
        }
    }
};

// Shared duplex CONNECT tunnel read loop and WebSocket write disposition
// forwarding for HTTP/2 and HTTP/3 streams.
template <typename derived_type>
class multiplexed_tunnel_transport_base {
public:
    [[nodiscard]] task<bool> read_more(http_io_buffer& buffer) {
        return read_more(buffer, []() noexcept {}, asio::cancellation_slot{});
    }

    // A cancellation emitted on `slot` wakes the wait; `check` runs before
    // every wait and may throw to abandon it. Input that has not been
    // consumed stays queued for the next read_more().
    template <typename check_type>
    [[nodiscard]] task<bool> read_more(http_io_buffer& buffer, check_type check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation = nullptr) {
        const wake_assignment assignment(signal_, slot);
        const auto wake_writer = [this]() noexcept {
            derived().wake_writer();
        };
        for (;;) {
            derived().require_live();
            // Return any prior view's credit before an append can throw or
            // the reader can wait for more input.
            if (body_queue_.release_active()) {
                derived().wake_writer();
            }
            if (body_queue_.append_queued(buffer, reservation, wake_writer)) {
                co_return true;
            }
            if (derived().receive_ended()) {
                co_return false;
            }
            derived().require_live();
            check();
            co_await signal_.wait();
        }
    }

protected:
    multiplexed_tunnel_transport_base(multiplexed_stream_signal& signal, multiplexed_request_body_queue& body_queue) noexcept :
        signal_(signal),
        body_queue_(body_queue) {}

    // While assigned, a cancellation emitted on the slot wakes this stream's waits.
    class wake_assignment final {
    public:
        wake_assignment(multiplexed_stream_signal& signal, asio::cancellation_slot slot) :
            slot_(slot) {
            if (slot_.is_connected()) {
                slot_.assign([&signal](asio::cancellation_type) noexcept {
                    signal.wake();
                });
            }
        }
        ~wake_assignment() {
            if (slot_.is_connected()) {
                slot_.clear();
            }
        }
        wake_assignment(const wake_assignment&) = delete;
        wake_assignment& operator=(const wake_assignment&) = delete;

    private:
        asio::cancellation_slot slot_;
    };

    multiplexed_stream_signal& signal_;
    multiplexed_request_body_queue& body_queue_;

private:
    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
    [[nodiscard]] const derived_type& derived() const noexcept {
        return static_cast<const derived_type&>(*this);
    }
};

struct multiplexed_sync_finish_state final {
    std::optional<http_response_preparation> first_{};
    std::optional<std::string_view> remaining_body_{};
    std::optional<http_status_code> committed_status_{};
};

template <typename writer_type, typename reset_type>
[[nodiscard]] bool try_finish_multiplexed_buffered_response_sync(http_stream_id stream_id, const std::optional<http_request_body_failure>& body_failure, http_response& response, const context_services& request_services, const http_server_options& options, http_response_tail& tail, writer_type& writer, reset_type& reset_stream, multiplexed_sync_finish_state& deferred) {
    if (body_failure.has_value() || response.has_segmented_body()) {
        return false;
    }
    deferred.first_.emplace(tail.prepare(response, options, request_services.worker()));
    const auto* first_ready = deferred.first_->ready();
    if (first_ready == nullptr) {
        return false;
    }
    if (request_services.stop_token().stop_requested()) {
        reset_stream(true);
        return true;
    }
    if (!writer.try_write_prepared_sync(stream_id, response, first_ready->write_plan_, deferred.remaining_body_, deferred.committed_status_)) {
        return false;
    }
    if (deferred.committed_status_) {
        tail.record_access(options.access_log_, *deferred.committed_status_);
    }
    return true;
}

template <typename adapter_type, typename reset_type>
[[nodiscard]] task<void> finish_multiplexed_buffered_response(adapter_type& adapter, const std::optional<http_request_body_failure>& body_failure, bool body_failure_handled, http_response& response, const http_request& request, const route_table& routes, const context_services& request_services, const http_server_options& options, std::string_view remote_address, http_response_tail& tail, reset_type reset_stream, multiplexed_sync_finish_state deferred) {
    const auto stream_id = adapter.stream_.id();
    auto& writer = adapter.writer();
    if (deferred.remaining_body_.has_value()) {
        const auto written = co_await writer.finish_remaining_body(stream_id, *deferred.remaining_body_, *deferred.committed_status_);
        if (written.committed_status_) {
            tail.record_access(options.access_log_, *written.committed_status_);
        }
        co_return;
    }
    std::optional<typename adapter_type::response_sink_type> observed;
    if (options.access_log_.callback_) {
        tail.send_tracker().begin();
        const auto* selection = tail.coding_policy().selection();
        adapter.emplace_response_sink(observed, request.known_method(), *options.codecs_, selection ? *selection : http_response_coding_selection::from_qualities({}), options.compression());
    }
    std::optional<http_response_preparation> staging;
    bool retried_file_failure = false;
    multiplexed_buffered_response_write_result written{};
    for (;;) {
        if (!retried_file_failure && body_failure.has_value() && !body_failure_handled) {
            body_failure_handled = true;
            response = co_await respond_http_request_body_failure(tail.effective_routes(routes), request, *body_failure, tail.effective_services(request_services), tail);
            deferred.first_.reset();
        }
        if (deferred.first_.has_value()) {
            staging.emplace(std::move(*deferred.first_));
            deferred.first_.reset();
        } else {
            staging.emplace(tail.prepare(response, options, request_services.worker()));
        }
        const auto* ready = staging->ready();
        const auto preparation = ready != nullptr ? *ready : co_await tail.finish_prepare(*staging, response, options, routes, request_services);
        if (!retried_file_failure && body_failure.has_value() && !body_failure_handled) {
            continue;
        }
        if (!retried_file_failure && request_services.stop_token().stop_requested()) {
            reset_stream(true);
            co_return;
        }
        if (observed) {
            const auto plan = preparation.write_plan_;
            tail.send_tracker().sending(plan.send_body() ? plan.content_length() : 0);
            try {
                written = co_await observed->write_and_wait(response, plan);
            } catch (...) {
                if (observed->committed()) {
                    tail.record_access(options.access_log_, committed_response_stream_status(*observed));
                }
                throw;
            }
        } else {
            written = co_await writer.write(stream_id, response, preparation.write_plan_);
        }
        if (written.file_failure_ && !written.committed_status_) {
            if (!retried_file_failure) {
                // Nothing of the response was sent: the stream gets the error
                // response instead of a reset.
                retried_file_failure = true;
                if (observed) {
                    tail.send_tracker().begin();
                }
                options.connection_failure_.invoke(remote_address, written.file_failure_->fault());
                tail.disable_response_coding();
                response = co_await tail.effective_routes(routes).respond_error(request, written.file_failure_->response_error(), tail.effective_services(request_services));
                continue;
            }
            reset_stream(false);
        }
        break;
    }
    if (written.file_failure_) {
        options.connection_failure_.invoke(remote_address, written.file_failure_->fault());
    }
    if (written.committed_status_) {
        tail.record_access(options.access_log_, *written.committed_status_);
    }
}

// Runs a tunnel route over one multiplexed stream. A request stream
// listener's tunnel route may refuse through `refusal_sink`, the stream's
// ordinary response stream, instead of establishing the tunnel. Returns the
// buffered response still to finish; none when the stream is answered -- the
// tunnel ran, or the refusal was committed on the sink.
template <typename transport_type, typename sink_type, typename commit_upgrade_type, typename commit_websocket_type>
[[nodiscard]] task<std::optional<http_response>> execute_multiplexed_tunnel_endpoint(sink_type& refusal_sink, const route_table& routes, const http_request& request, const resolved_route& resolved, const context_services& dispatch_services, const http_server_options& options, connection_scanner::entry& scanner_entry, inbound_buffer_account& inbound, tunnel_request_kind kind, http_response_tail& tail, commit_upgrade_type commit_upgrade, commit_websocket_type commit_websocket) {
    auto refusal_writer = make_response_stream_channel(refusal_sink, tail, options, routes);
    auto upgrade_services = dispatch_services;
    if (is_request_stream_tunnel_route(resolved.route())) {
        upgrade_services.bind_response_stream(refusal_writer);
    }
    auto buffered = co_await execute_tunnel_upgrade_session<transport_type>(routes, request, resolved, upgrade_services, options, scanner_entry, inbound, kind, std::string_view{}, std::move(commit_upgrade), std::move(commit_websocket));
    if (refusal_sink.committed()) {
        tail.record_access(options.access_log_, committed_response_stream_status(refusal_sink));
        co_return std::nullopt;
    }
    co_return buffered;
}

// Committed head metadata returned by a multiplexed buffered-response adapter.
struct multiplexed_committed_head final {
    http_status_code status_{http_status::ok};
    bool send_body_{false};
};

// Shared file-body streaming loop for HTTP/2 and HTTP/3 buffered response
// writers. Reads each chunk only after protocol send capacity is available and
// a bounded file-read slot is held; releases the read buffer right after each
// chunk submission.
template <typename adapter_type>
[[nodiscard]] task<multiplexed_buffered_response_write_result> write_multiplexed_file_body(adapter_type adapter, multiplexed_file_read_limiter& file_reads, response_file_source& source, http_status_code committed_status) {
    adapter.on_file_body_start();
    auto& signal = adapter.file_signal();
    for (;;) {
        std::optional<multiplexed_file_read_limiter::slot> slot;
        std::size_t max_bytes = response_file_read_ahead_bytes;
        if (source.file_io_pending()) {
            const bool payload = source.file_bytes_pending();
            if (payload && !(co_await adapter.await_send_capacity())) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            auto acquired = co_await file_reads.acquire(signal);
            if (!acquired) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            slot.emplace(std::move(*acquired));
            if (adapter.stream_ended()) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            if (payload) {
                const auto capacity = adapter.available_send_capacity();
                if (!capacity.has_value()) {
                    co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
                }
                if (*capacity == 0) {
                    continue;
                }
                max_bytes = *capacity;
            }
        }
        auto chunk = response_body_chunk::end();
        {
            const auto reading = signal.tracker().file_io(slot.has_value());
            chunk = co_await source.next(max_bytes);
        }
        if (chunk.kind() == response_body_chunk::kind_type::failed) {
            adapter.reset_internal_error();
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status, .file_failure_ = *source.failure()};
        }
        if (chunk.kind() == response_body_chunk::kind_type::end) {
            if constexpr (std::is_void_v<decltype(adapter.finish_file_body())>) {
                adapter.finish_file_body();
            } else {
                co_await adapter.finish_file_body();
            }
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
        }
        if (adapter.stream_aborted_before_chunk()) {
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
        }
        const auto status = co_await adapter.write_file_chunk(chunk.bytes(), chunk.shared());
        const bool ok = adapter.file_chunk_written(status);
        source.release_buffer();
        if (!ok) {
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
        }
    }
}

// Shared synchronous fast path for HTTP/2 and HTTP/3 buffered response writers.
template <typename adapter_type>
[[nodiscard]] bool try_write_multiplexed_prepared_sync(adapter_type adapter, http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::string_view>& remaining_body, std::optional<http_status_code>& committed_status) {
    if (adapter.stream_ended()) {
        return true;
    }
    if (!write_plan.body_plan().body_suppressed() && response.has_segmented_body()) {
        return false;
    }
    const auto head_commit = adapter.submit_head(response, std::move(write_plan));
    if (!head_commit) {
        return true;
    }
    committed_status = head_commit->status_;
    if (!head_commit->send_body_) {
        adapter.on_bodyless_committed();
        return true;
    }
    return adapter.try_write_memory_body_sync(response, remaining_body);
}

// Shared asynchronous buffered/file response writer for HTTP/2 and HTTP/3.
template <typename adapter_type>
[[nodiscard]] task<multiplexed_buffered_response_write_result> write_multiplexed_buffered_response(adapter_type adapter, multiplexed_file_read_limiter& file_reads, const response_file_io& file_io, http_response& response, http_buffered_response_write_plan write_plan, response_stream_state* state) {
    if (adapter.stream_ended()) {
        co_return multiplexed_buffered_response_write_result{};
    }
    std::optional<response_file_source> source;
    if (!write_plan.body_plan().body_suppressed() && response.has_segmented_body()) {
        if (!response.has_file_representation()) {
            source.emplace(response, file_io);
        } else if (const auto open_failure = co_await file_reads.open_file_body(source, response, write_plan.send_body(), file_io, adapter.file_signal())) {
            co_return *open_failure;
        }
    }
    const auto head_commit = adapter.submit_head(response, write_plan);
    if (!head_commit) {
        co_return multiplexed_buffered_response_write_result{};
    }
    const auto committed_status = head_commit->status_;
    if (state != nullptr) {
        state->mark_committed(plan_http_response_stream_commit(http_multiplexed_frames{}, write_plan.body_plan().request_method(), committed_status, http_response_trailer_intent::none));
    }
    if (!head_commit->send_body_) {
        adapter.on_bodyless_committed();
        co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
    }
    if (source) {
        co_return co_await write_multiplexed_file_body(std::move(adapter), file_reads, *source, committed_status);
    }
    co_await adapter.write_memory_body(response);
    co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
}

template <typename adapter_type>
[[nodiscard]] auto commit_multiplexed_upgrade(adapter_type& adapter, context& context_value, http_response_tail& tail, const access_log_sink& access_log, http_status_code status) {
    adapter.stream_.mark_tunnel();
    adapter.stream_.mark_response_committed();
    adapter.engine_.set_inactivity_phase();
    context_access::commit_upgrade(context_value);
    adapter.engine_.wake_writer();
    tail.record_access(access_log, status);
    return adapter.make_tunnel_transport();
}

template <typename adapter_type>
[[nodiscard]] auto submit_multiplexed_websocket(adapter_type& adapter, const http_request& request, http_response_tail& tail, const access_log_sink& access_log, context& context_value, const websocket_route_endpoint& endpoint, const websocket_handshake_validation_result& validation, std::span<const http_header_view> headers) {
    const auto handshake = adapter.codec().submit_websocket_handshake(adapter.stream_.id(), request, validation, {.supported_subprotocols_ = endpoint.subprotocols(), .response_headers_ = headers, .deflate_ = endpoint.deflate()}, current_http_date_seconds());
    if (!handshake) {
        throw std::invalid_argument("WebSocket handshake rejected");
    }
    return websocket_upgrade_commit<typename adapter_type::tunnel_transport_type>(commit_multiplexed_upgrade(adapter, context_value, tail, access_log, http_status::ok), handshake->compression(), handshake->subprotocol());
}

template <typename adapter_type>
[[nodiscard]] task<websocket_upgrade_attempt<typename adapter_type::tunnel_transport_type>> commit_multiplexed_websocket_upgrade(adapter_type& adapter, const http_request& request, http_response_tail& tail, const access_log_sink& access_log, context& context_value, const websocket_route_endpoint& endpoint, std::span<const http_header_view> headers) {
    const auto validation = adapter.codec().validate_websocket_handshake(adapter.stream_.id(), request, endpoint.handshake_validation());
    if (!validation) {
        co_return tl::unexpected(co_await reject_request_stream_websocket(context_value, validation.error(), tail));
    }
    co_return submit_multiplexed_websocket(adapter, request, tail, access_log, context_value, endpoint, validation, headers);
}

// Completes a multiplexed response-stream route result. Returns true when the
// stream already terminated (peer abort before commit or committed head), or
// false when `response` holds a buffered route/recovered response to finish.
[[nodiscard]] bool complete_multiplexed_response_stream_dispatch(response_stream_dispatch_result& result_value, bool request_body_failed, const http_server_options& options, std::string_view remote_address, http_response_tail& tail, http_response& response, bool& body_failure_handled, function_ref<void(bool) noexcept> reset_stream);

// The request-local services borrow the transport and body binding, which in
// turn borrow these channels. None of those addresses may change on suspension.
template <typename adapter_type>
class multiplexed_request_io final {
public:
    multiplexed_request_io(adapter_type& adapter, const connection_context_services& connection, request_stream_control& control) :
        interim_(&adapter, &write_interim, connection.worker()),
        advertisements_(&adapter, &advertise_origins, alternative_service()),
        body_{.trailers_ = &adapter.stream_.trailers(), .trailers_published_ = &adapter.stream_.trailers_published()},
        services_(connection.make_request_services()) {
        const auto& head = adapter.stream_.head();
        const auto& initial = head.snapshot();
        transport_.channels_.interim_output_ = &interim_;
        transport_.channels_.connection_advertisements_ = &advertisements_;
        transport_.stream_control_ = &control;
        transport_.body_state_ = {
            .framing_ = initial.body_open_ ? request_body_framing::multiplexed : request_body_framing::none,
            .content_length_ = initial.declared_content_length_,
            .initial_end_stream_ = initial.initial_end_stream_,
        };
        if constexpr (requires { adapter_type::submit_push; }) {
            transport_.channels_.push_output_ = &push_.emplace(&adapter, &adapter_type::submit_push);
            // A push promise has no inbound HEADERS frame.
            if (adapter.stream_.push_parent() != 0) {
                transport_.body_state_.initial_end_stream_.reset();
            }
        }
        services_.io().bind_request_transport(transport_);
        services_.io().bind_request_body_binding(body_);
        services_.bind_early_data(head.early_data());
    }
    multiplexed_request_io(const multiplexed_request_io&) = delete;
    multiplexed_request_io& operator=(const multiplexed_request_io&) = delete;

    http_interim_response_output interim_;

private:
    static void write_interim(void* raw, const http_interim_response_head& interim) {
        auto& target = *static_cast<adapter_type*>(raw);
        if (target.codec().submit_interim_response_head(target.stream_.id(), interim) != http_submit_status::accepted) {
            throw std::invalid_argument("interim response rejected");
        }
        target.engine_.wake_writer();
    }
    static bool advertise_origins(void* raw, std::span<const std::string_view> origins) {
        auto& target = *static_cast<adapter_type*>(raw);
        const auto notify = [&target]() noexcept {
            target.engine_.wake_writer();
        };
        return finish_multiplexed_advertisement_submit(target.codec().submit_origin_advertisement(origins), "ORIGIN advertisement rejected", notify);
    }
    static constexpr http_connection_advertisement_output::alternative_service_type alternative_service() noexcept {
        if constexpr (requires { adapter_type::advertise_service; }) {
            return &adapter_type::advertise_service;
        }
        return nullptr;
    }

    http_connection_advertisement_output advertisements_;
    std::optional<http_push_output> push_;
    context_request_transport transport_;

public:
    const context_request_body_binding body_;
    context_services services_;
};

// The signal and every borrowed channel live in the one admitted frame.
// spawn() starts it inline, but no application code runs inside a codec pass.
template <typename adapter_type>
[[nodiscard]] task<void> dispatch_multiplexed_request_stream(multiplexed_session& session, adapter_type adapter, const connection_context_services& services) {
    using body_reader_type = typename adapter_type::body_reader_type;
    using response_sink_type = typename adapter_type::response_sink_type;
    using tunnel_transport_type = typename adapter_type::tunnel_transport_type;
    using error_type = typename adapter_type::error_type;

    auto& stream = adapter.stream_;
    const auto& options = session.options_;
    const auto remote_address = services.remote_address();
    multiplexed_stream_signal signal(services.worker(), session);
    stream.bind_dispatch(signal);
    struct stream_cleanup final {
        adapter_type& adapter_;
        ~stream_cleanup() {
            adapter_.finish();
        }
    } cleanup{adapter};

    try {
        const auto request_start = options.access_log_.callback_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        co_await worker_turn{services.worker()};
        if (signal.stopped() || adapter.stream_aborted()) {
            co_return;
        }

        const auto& routes = session.routes_;
        const auto& head = stream.head();
        const auto request = head.build_request();
        const auto expectation_plan = head.expectation_plan(http_unsupported_expectation_policy::reject);
        const auto reset_request = [&adapter](request_reset_code error) noexcept {
            const auto* code = std::get_if<error_type>(&error);
            adapter.reset_stream(code ? *code : adapter_type::cancel_code);
        };
        const auto request_priority = [&adapter]() noexcept {
            auto& current = adapter.stream_;
            // HTTP/3's codec applies PRIORITY_UPDATE. Retain the last value
            // if QUIC retired the stream before its handler returned.
            if constexpr (requires { adapter.codec().stream_priority(current.id()); }) {
                if (const auto priority = adapter.codec().stream_priority(current.id())) {
                    current.set_priority(priority);
                }
            }
            return current.priority();
        };
        request_stream_control stream_control{.reset_ = reset_request, .priority_ = request_priority};
        const auto& resolution = stream.resolution();
        http_response_tail tail(request, request_start, options.cors());
        const multiplexed_stream_signal::observation_scope observation(signal, tail.send_tracker());
        multiplexed_request_io io(adapter, services, stream_control);
        auto& request_services = io.services_;
        tail.bind_services(request_services);
        const auto admission = tail.admit(
            {
                .resolution_ = resolution,
                .expectation_ = &expectation_plan,
                .reject_unsafe_early_data_ = stream.reject_unsafe_early_data(),
            },
            session.admission_policy_, request_services);
        const auto* resolved = admission.resolved();

        std::optional<body_reader_binding<body_reader_type>> body_reader_storage;
        if (!head.connect() && !stream.body_failure().has_value()) {
            const bool continue_on_read = expectation_plan == http_server_expectation_plan::send_continue && resolved != nullptr;
            adapter.emplace_body_reader(body_reader_storage, continue_on_read ? &io.interim_ : nullptr);
        }
        auto dispatch_services = request_services;
        auto body_binding = io.body_;
        if (body_reader_storage) {
            body_binding.wire_body_reader_ = &body_reader_storage->facade();
            body_binding.wire_read_all_target_ = &body_reader_storage->reader();
            body_binding.wire_read_all_fn_ = &body_reader_type::read_all_body;
            dispatch_services.io().bind_request_body_binding(body_binding);
        }
        dispatch_services.io().bind_lazy_stop_token(&signal, &multiplexed_stream_signal::resolve_combined_stop_token);

        const auto reset_dispatch_stream = [&adapter](bool cancelled) noexcept {
            if (!adapter.stream_aborted()) {
                adapter.reset_stream(cancelled ? adapter_type::cancel_code : error_type::internal_error);
            }
        };
        http_response response;
        bool body_failure_handled = false;
        if (const auto& body_failure = stream.body_failure(); body_failure.has_value() && admission.endpoint() != http_request_endpoint::rejection && admission.endpoint() != http_request_endpoint::too_early) {
            body_failure_handled = true;
            response = co_await respond_http_request_body_failure(routes, request, *body_failure, request_services, tail);
        } else {
            switch (admission.endpoint()) {
                case http_request_endpoint::rejection:
                    tail.disable_response_coding();
                    response = co_await respond_http_request_rejection(routes, request, *admission.rejection(), request_services);
                    break;
                case http_request_endpoint::too_early:
                    tail.disable_response_coding();
                    // Replay rejection bypasses application and error handlers alike.
                    response.status(http_status::too_early);
                    response.static_body(static_text{"Replay-unsafe request requires a completed handshake"});
                    body_failure_handled = true;
                    break;
                case http_request_endpoint::tunnel: {
                    auto commit = [&adapter, &tail, &options](context& context_value, const http_response& head_response) {
                        if (adapter.codec().submit_connect_response_head(adapter.stream_.id(), head_response, current_http_date_seconds()) != http_submit_status::accepted) {
                            throw std::invalid_argument("CONNECT response head rejected");
                        }
                        return commit_multiplexed_upgrade(adapter, context_value, tail, options.access_log_, head_response.status());
                    };
                    auto commit_websocket = [&adapter, &request, &tail, &options](context& context_value, const websocket_route_endpoint& endpoint, std::span<const http_header_view> headers) {
                        return commit_multiplexed_websocket_upgrade(adapter, request, tail, options.access_log_, context_value, endpoint, headers);
                    };
                    std::optional<response_sink_type> refusal_sink;
                    adapter.emplace_response_sink(refusal_sink, request.known_method(), *options.codecs_, *tail.coding_policy().selection(), options.compression());
                    auto buffered = co_await execute_multiplexed_tunnel_endpoint<tunnel_transport_type>(*refusal_sink, routes, request, *resolved, dispatch_services, options, session.scanner_entry_, session.inbound_buffers_, admission.tunnel_kind(), tail, commit, commit_websocket);
                    if (!buffered) {
                        co_return;
                    }
                    response = std::move(*buffered);
                    break;
                }
                case http_request_endpoint::websocket: {
                    const auto& endpoint = *resolved->route().endpoint().websocket();
                    const auto validation = adapter.codec().validate_websocket_handshake(stream.id(), request, endpoint.handshake_validation());
                    if (!validation) {
                        response = co_await respond_websocket_handshake_failure(routes, request, validation.error(), request_services, tail);
                        break;
                    }
                    auto commit = [&adapter, &request, &validation, &endpoint, &tail, &options](context& context_value, std::span<const http_header_view> headers) {
                        return submit_multiplexed_websocket(adapter, request, tail, options.access_log_, context_value, endpoint, validation, headers);
                    };
                    auto buffered = co_await execute_websocket_upgrade_session<tunnel_transport_type>(routes, request, *resolved, dispatch_services, options, session.scanner_entry_, session.inbound_buffers_, std::string_view{}, commit);
                    if (!buffered) {
                        co_return;
                    }
                    response = std::move(*buffered);
                    break;
                }
                case http_request_endpoint::response_stream: {
                    std::optional<response_sink_type> sink_value;
                    adapter.emplace_response_sink(sink_value, request.known_method(), *options.codecs_, *tail.coding_policy().selection(), options.compression());
                    auto response_stream = make_response_stream_channel(*sink_value, tail, options, routes);
                    const auto peer_aborted = [&adapter]() noexcept {
                        return adapter.stream_aborted();
                    };
                    auto result_value = co_await dispatch_response_stream_with(response_stream, sink_value->state(), routes, request, *resolved, dispatch_services, peer_aborted);
                    if (sink_value->committed() && !sink_value->state().ended()) {
                        if constexpr (requires { sink_value->settle_aborted_response(); }) {
                            co_await sink_value->settle_aborted_response();
                        }
                        tail.send_tracker().finish(false);
                    }
                    if (complete_multiplexed_response_stream_dispatch(result_value, stream.body_failure().has_value(), options, remote_address, tail, response, body_failure_handled, reset_dispatch_stream)) {
                        co_return;
                    }
                    break;
                }
                case http_request_endpoint::buffered:
                    if (resolved == nullptr) {
                        co_await routes.dispatch_buffered_response(request, resolution, options.document_root_.binding(), dispatch_services, admission.static_file_mode(), response);
                        break;
                    }
                    body_failure_handled = co_await routes.dispatch_resolved_route(request, *resolved, dispatch_services, &stream.body_failure(), response);
                    break;
            }
        }

        if (!request_services.finish_handler()) {
            co_return;
        }
        multiplexed_sync_finish_state sync_finish;
        if (options.access_log_.callback_ || !try_finish_multiplexed_buffered_response_sync(stream.id(), stream.body_failure(), response, request_services, options, tail, adapter.writer(), reset_dispatch_stream, sync_finish)) {
            co_await finish_multiplexed_buffered_response(adapter, stream.body_failure(), body_failure_handled, response, request, routes, request_services, options, remote_address, tail, reset_dispatch_stream, std::move(sync_finish));
        }
    } catch (...) {
        const auto failure = std::current_exception();
        if (!adapter.stream_aborted()) {
            adapter.reset_stream(error_type::internal_error);
        }
        options.connection_failure_.invoke(remote_address, failure);
    }
}

template <typename adapter_type>
bool multiplexed_session::dispatch(adapter_type adapter, const connection_context_services& services) noexcept {
    if (terminated()) {
        return false;
    }
    try {
        tasks_.spawn(dispatch_multiplexed_request_stream(*this, adapter, services));
        return true;
    } catch (...) {
        // No frame started: the caller still owns the undispatched entry.
        options_.connection_failure_.invoke(services.remote_address(), std::current_exception());
        return false;
    }
}

}  // namespace ruvia::detail

#endif
