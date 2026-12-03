#pragma once

#include <array>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <asio/buffer.hpp>
#include <asio/cancellation_signal.hpp>

#include "connection_scanner.h"
#include "http1_session_state.h"
#include "http_request_admission.h"
#include "io_operation.h"
#include "response_file.h"
#include "response_stream_state.h"
#include "route_stream_dispatch.h"
#include "route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/suspend_race.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_ref.h"
#include "server_options.h"
#include "server_socket_stream.h"

// Internal declarations shared by the HTTP/1 server session translation units:
//   - http1_body_reader.cpp: connection read buffer, streaming & lazy request
//     body readers, peer EOF monitor
//   - http1_response_writer.cpp: deferred access log, buffered/file/TransmitFile
//     output, interim & streaming response sinks
//   - http1_server_session.cpp: connection loop, keep-alive handoff, and
//     route / upgrade dispatch
namespace ruvia::detail {

class http_server_session_config;

// Connection-private ownership of the Web product's request-count policy.
// HTTP still owns persistence and response framing; this connection state keeps
// an optional saturating remaining-response budget, contributes one typed close
// policy before a streamed head is committed, and records each completed route
// once. A stopping worker (which closes every connection) never allows reuse.
// Once the peer has ended its request direction behind pipelined requests,
// the sequence is those already received: they are served, then the
// connection closes without reading the transport again.
class http1_request_sequence final {
public:
    http1_request_sequence(std::optional<std::size_t> max_requests, const http_server_worker_state& worker_state) :
        requests_until_close_(max_requests),
        worker_state_(worker_state) {
        if (max_requests.has_value() && *max_requests == 0) {
            throw std::invalid_argument("configured requests-per-connection limit must be greater than zero");
        }
    }

    http1_request_sequence(std::size_t, const http_server_worker_state&) = delete;

    http1_request_sequence(const http1_request_sequence&) = delete;
    http1_request_sequence& operator=(const http1_request_sequence&) = delete;
    http1_request_sequence(http1_request_sequence&&) = delete;
    http1_request_sequence& operator=(http1_request_sequence&&) = delete;

    [[nodiscard]] http1_close_policy next_response_close_policy() const noexcept {
        return budget_ends_with_next_response() || !http_server_worker_running(worker_state_) ? http1_close_policy::close_after_response : http1_close_policy::allow_reuse;
    }

    // Buffered response bytes have not been committed yet, so the request
    // budget may still tighten the protocol plan before Connection fields are
    // finalized.
    [[nodiscard]] http1_request_connection_plan complete_uncommitted_response(http1_request_connection_plan connection_plan) noexcept {
        const auto close_policy = next_response_close_policy();
        record_completion();
        return close_policy == http1_close_policy::close_after_response ? connection_plan.require_close() : connection_plan;
    }

    // A streamed head already carries the pre-commit close policy. Once bytes
    // are committed the plan cannot be tightened; fail fast if a caller tries
    // to complete a limit-ending response whose wire plan still permits reuse.
    void complete_committed_response(http1_request_connection_plan connection_plan) noexcept {
        if (budget_ends_with_next_response() && connection_plan.close_policy() != http1_close_policy::close_after_response) {
            std::terminate();
        }
        record_completion();
    }

    // A streamed response observed the peer's request-direction end (RFC 9112
    // section 9.6) behind requests it retained for the session.
    void mark_request_input_ended() noexcept {
        request_input_ended_ = true;
    }

    [[nodiscard]] bool request_input_ended() const noexcept {
        return request_input_ended_;
    }

private:
    [[nodiscard]] bool budget_ends_with_next_response() const noexcept {
        return requests_until_close_.has_value() && *requests_until_close_ == 1;
    }

    void record_completion() noexcept {
        // One is deliberately saturated so an impossible extra completion
        // cannot reopen reuse; absence remains unlimited.
        if (requests_until_close_.has_value() && *requests_until_close_ > 1) {
            --*requests_until_close_;
        }
    }

    std::optional<std::size_t> requests_until_close_;
    const http_server_worker_state& worker_state_;
    bool request_input_ended_{false};
};

// Where a body reader leaves the pipelined suffix -- the bytes of the next
// request that arrived together with this one. The suffix normally still sits
// at the tail of the connection read buffer, where the session compacts it in
// place once the views borrowing that buffer are dead. Only bytes the reader
// over-read into its own buffer, which dies with the route, are copied into
// request-scoped storage.
struct body_pipeline_handover final {
    // Length of the suffix still at the tail of the connection read buffer;
    // zero when `stashed_` holds the pipeline.
    std::size_t read_buffer_suffix_bytes_{};
    std::string_view stashed_;
};

// Advances `decoder` over the framed body in `input` from `cursor`, skipping
// its content without publishing or transfer-decoding it; the decoder
// discards content from then on. True once the body ended there, trailers
// included; false when it needs more input or the framing failed.
[[nodiscard]] bool skip_buffered_body(http1_body_decoder& decoder, std::string_view input, std::size_t& cursor);

// Length of the framed request body when all of it is already in
// `body_and_pipeline`, the input that followed its head, so it is consumed
// without I/O and the connection stays reusable (RFC 9112 section 9.3);
// nullopt when it still needs input or its chunked framing is invalid.
[[nodiscard]] std::optional<std::size_t> buffered_request_body_bytes(const http1_request_body_plan& body_plan, std::string_view body_and_pipeline, protocol_byte_limit body_limit = protocol_byte_limit::unlimited());

// Gather write over server_byte_stream: plain TCP offers the buffers to one
// non-blocking send while its inline budget allows; any remainder, and every
// TLS write, goes through server_byte_stream::async_write_after() compiled in
// server_socket_stream.cpp.
template <std::size_t buffer_count>
class server_byte_stream_gather_write final {
public:
    server_byte_stream_gather_write(server_byte_stream& stream, std::array<asio::const_buffer, buffer_count> buffers) noexcept :
        stream_(&stream),
        buffers_(buffers) {}

    server_byte_stream_gather_write(const server_byte_stream_gather_write&) = delete;
    server_byte_stream_gather_write& operator=(const server_byte_stream_gather_write&) = delete;
    server_byte_stream_gather_write(server_byte_stream_gather_write&&) = delete;
    server_byte_stream_gather_write& operator=(server_byte_stream_gather_write&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready() noexcept {
        if (stream_->is_tls()) {
            return false;
        }
        if constexpr (buffer_count == 1) {
            return try_plain_tcp_sync_write(stream_->plain(), buffers_[0], buffers_[0].size(), 0, written_.error_, written_.bytes_);
        } else {
            return try_plain_tcp_sync_write(stream_->plain(), buffers_, asio::buffer_size(buffers_), 0, written_.error_, written_.bytes_);
        }
    }

    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        continuation_ = continuation;
        stream_->async_write_after(buffers_, written_.bytes_, server_byte_stream_completion{this, &complete});
        return state_.suspend(continuation);
    }

    [[nodiscard]] connection_write_outcome await_resume() {
        if (continuation_) {
            const auto completion = state_.take_value();
            written_.error_ = completion.code();
            written_.bytes_ += completion.value();
        }
        return written_;
    }

private:
    static void complete(void* raw, std::error_code ec, std::size_t bytes) {
        auto* self = static_cast<server_byte_stream_gather_write*>(raw);
        const auto continuation = self->continuation_;
        if (self->state_.complete(asio_completion<std::size_t>(ec, bytes))) {
            continuation.resume();
        }
    }

    server_byte_stream* stream_;
    std::array<asio::const_buffer, buffer_count> buffers_;
    connection_write_outcome written_;
    std::coroutine_handle<> continuation_{};
    suspend_race_state<asio_completion<std::size_t>> state_;
};

class stream_body_reader final {
public:
    // `interim_output` is the request's interim lane, which carries the 100
    // Continue an expectation asks for.
    stream_body_reader(server_byte_stream& stream, inbound_buffer_account* inbound_buffers, std::string_view initial_body_and_pipeline, http1_request_body_plan body_plan, protocol_byte_limit body_limit_value, connection_scanner::entry& scanner_entry, http_interim_response_output& interim_output, const worker_ref& worker);

    stream_body_reader(const stream_body_reader&) = delete;
    stream_body_reader& operator=(const stream_body_reader&) = delete;

    [[nodiscard]] http1_request_body_consumption consumption() const noexcept {
        return state_ == state_type::finished ? http1_request_body_consumption::complete : http1_request_body_consumption::incomplete;
    }
    [[nodiscard]] const http_request_trailers& trailers() const& noexcept RUVIA_LIFETIMEBOUND {
        return trailers_;
    }
    const http_request_trailers& trailers() const&& = delete;

    // Consumes, without I/O, the rest of a body that arrived in full with
    // its head and that the route left unread or partly read, so the
    // connection stays reusable. A body that still needs input, or whose
    // read failed, stays incomplete.
    void consume_buffered_body();

    // Hands the pipelined suffix over and drops this reader's claim on it. The
    // connection read buffer is deliberately untouched: every view in the
    // request being served still borrows it. `stash` receives bytes when the
    // suffix lives in this reader's own buffer or a later reader supplies
    // `additional_pipeline`; those later bytes follow both existing sources.
    [[nodiscard]] body_pipeline_handover take_pipeline(std::string& stash, std::string_view additional_pipeline = {});
    [[nodiscard]] std::size_t pipeline_size() const noexcept;

    // Runs `observer(target)` once, when a read completes the body, before that
    // read returns; its exception fails the read. Once the body is complete no
    // read touches the transport again, so the observer may start one.
    using completion_observer_type = void (*)(void*);
    void observe_completion(void* target, completion_observer_type observer) noexcept {
        completion_target_ = target;
        completion_observer_ = observer;
    }

    // An interrupted read keeps the reader active: the bytes already buffered
    // and the decoder state wait for the next read. Until then the body clock
    // is paused, and a response that leaves the body incomplete closes the
    // connection after it.
    [[nodiscard]] task<std::optional<std::span<const std::byte>>> read(operation_options operation = {});

    // Like read(), an interruption keeps the bytes already appended to `body`
    // and the decoder state; the next call resumes.
    [[nodiscard]] task<std::string_view> read_all(std::string& body, inbound_buffer_reservation& body_reservation, operation_options operation = {});

private:
    enum class state_type : std::uint8_t { active,
        finished,
        failed };

    static void wake_read(void* raw) noexcept;
    void throw_if_read_interrupted_keeping(std::string& body, std::size_t filled) const;
    void throw_if_read_interrupted() const;
    task<void> send_continue();
    void require_not_failed() const;
    [[nodiscard]] std::string_view initial_pipeline_remainder() const noexcept;
    [[nodiscard]] std::string_view buffered_pipeline_remainder() const noexcept;
    void reset_pipeline_state() noexcept;
    void materialize_initial_remainder(std::size_t extra_reserve = 0);
    task<void> read_more();
    task<std::optional<std::span<const std::byte>>> read_known_length(std::size_t content_length);
    task<std::optional<std::span<const std::byte>>> read_chunked();
    [[nodiscard]] std::span<char> transfer_output();
    [[nodiscard]] bool chunked() const noexcept;
    [[nodiscard]] bool known_length() const noexcept;
    [[nodiscard]] std::size_t declared_length() const noexcept;
    [[nodiscard]] bool exceeds_limit(std::size_t bytes_value) const noexcept;
    void mark_finished();

    server_byte_stream& stream_;
    http_io_buffer buffer_;
    inbound_buffer_reservation buffer_reservation_;
    std::string transfer_output_;
    inbound_buffer_reservation transfer_output_reservation_;
    asio::cancellation_signal read_cancellation_;
    std::string_view initial_body_and_pipeline_;
    http1_request_body_plan body_plan_;
    protocol_byte_limit body_limit_;
    http1_body_decoder body_decoder_;
    http_request_trailers trailers_;
    connection_scanner::entry& scanner_entry_;
    http_interim_response_output& interim_output_;
    const worker_ref& worker_;
    // The running read's interrupt; null between reads.
    const operation_interrupt* read_interrupt_{};
    // Offset of the first unconsumed byte in the active source: the borrowed
    // initial view while it is set, buffer_ otherwise. Consumed buffer_ bytes are
    // dropped only when read_more() needs room for socket input.
    std::size_t read_cursor_{0};
    std::size_t delivered_bytes_{0};
    // A failed read remains terminal and incomplete, including observer failures.
    state_type state_;
    bool continue_pending_{false};
    void* completion_target_{};
    completion_observer_type completion_observer_{};
    operation_interrupt_source interrupts_;
};

class lazy_buffered_body final {
public:
    lazy_buffered_body(server_byte_stream& stream, inbound_buffer_account* inbound_buffers, std::string_view initial_body_and_pipeline, http1_request_body_plan body_plan, protocol_byte_limit body_limit_value, connection_scanner::entry& scanner_entry, http_interim_response_output& interim_output, const worker_ref& worker);

    [[nodiscard]] http1_request_body_consumption consumption() const noexcept {
        return reader_.consumption();
    }
    [[nodiscard]] stream_body_reader& reader() & noexcept RUVIA_LIFETIMEBOUND {
        return reader_;
    }
    stream_body_reader& reader() && = delete;
    [[nodiscard]] const http_request_trailers& trailers() const& noexcept RUVIA_LIFETIMEBOUND {
        return reader_.trailers();
    }
    const http_request_trailers& trailers() const&& = delete;

    [[nodiscard]] std::size_t pipeline_size() const noexcept {
        return reader_.pipeline_size();
    }

    [[nodiscard]] task<std::string_view> read_all(operation_options operation);
    [[nodiscard]] task<void> discard(operation_options operation);

private:
    stream_body_reader reader_;
    std::string body_;
    inbound_buffer_reservation body_reservation_;
};

// HTTP/1 流式响应的读侧终止检测：请求体完整消费后由 route 自动启动（同 Go
// net/http background read）。单独到达的请求遇对端 FIN/RST 请求当前请求的 stop。
// pipeline 内（本请求排在前一请求之后到达，或其后已有后续请求字节）的干净结束
// （TCP FIN、TLS close_notify）是请求方向半关闭：不取消当前响应，并经
// request_input_ended() 交给连接，已收到的请求照常服务、不再读取；RST、TLS 截断
// 与其他错误始终中止。route 负责 cancel/join 后再释放 transport。
class http1_peer_eof_monitor final {
public:
    // `request_stop` is the request's own source; it outlives the monitor.
    // `request_pipelined`: the request itself arrived behind another one.
    http1_peer_eof_monitor(server_byte_stream& stream, const worker_ref& worker, stop_source& request_stop, bool request_pipelined, std::size_t existing_pipeline_bytes);
    http1_peer_eof_monitor(server_byte_stream&, worker_ref&&, stop_source&, bool, std::size_t) = delete;

    void start();

    [[nodiscard]] bool peer_aborted() const noexcept {
        return peer_aborted_;
    }

    // The peer ended its request direction behind pipelined bytes. The
    // transport holds no more input; reading it again would only report the
    // same end. Final once join() has returned.
    [[nodiscard]] bool request_input_ended() const noexcept {
        return request_input_ended_;
    }

    [[nodiscard]] std::string_view pipeline() const noexcept {
        return input_.view();
    }

    void ensure_writable() const;

    // The sink requests the request stop itself on every write failure.
    void write_failed(const std::error_code& error) noexcept;
    void cancel() noexcept;
    [[nodiscard]] task<void> join();

private:
    task<void> read_peer();

    server_byte_stream& stream_;
    stop_source& request_stop_;
    task_scope tasks_;
    http_io_buffer input_;
    asio::cancellation_signal cancellation_;
    std::size_t allowance_;
    std::exception_ptr failure_;
    bool pipelined_;
    bool closing_{};
    bool peer_aborted_{};
    bool request_input_ended_{};
    bool joined_{};
};

// What every HTTP/1 route dispatch needs from the session that owns the
// request: the transport, the scanner entry, the parsed head, the route table
// and services to run the handler with, the options, the response being built,
// and the keep-alive sequence. Each dispatcher takes this and adds only what
// its own kind of route needs.
//
// Passed by value, as its members were as separate arguments: the references
// cost nothing to copy and context_services is copied per dispatch either way.
struct http1_route_dispatch final {
    server_byte_stream& stream_;
    connection_scanner::entry& scanner_entry_;
    const http1_server_request_parser& parsed_;
    http_response_coding_selection response_coding_;
    // Admission's CORS policy for this request; null when none applies.
    const http_cors_policy* cors_;
    const route_table& routes_;
    context_services base_route_services_;
    const http_server_options& options_;
    http_response& response_;
    http1_request_sequence& request_sequence_;
    inbound_buffer_account& inbound_buffers_;
    // The request was already buffered behind the previous one when the
    // session started it: the client sent it before that response finished.
    bool request_pipelined_;
};

// What every request of one connection shares: the resident state run_stream
// keeps for the connection's whole life. serve_requests borrows it while the
// connection is active.
struct http1_connection_session final {
    http_server_session_config& listener_;
    server_byte_stream& stream_;
    connection_scanner::entry& scanner_entry_;
    // The connection's route services, bound to its inbound buffer budget.
    context_services& route_services_;
    inbound_buffer_account& inbound_buffers_;
    http1_request_sequence& request_sequence_;
    const http_request_admission_policy& admission_policy_;
    const response_file_io& file_output_;
    std::string_view remote_address_;
    // nginx-aligned wait semantics. The first request on a connection, and any
    // partially-received request header, are bounded by request_header_timeout
    // (reading_initial). The idle wait for the *next* request on a reused
    // keep-alive connection -- no bytes of it received yet -- is bounded by
    // idle_timeout (idle), matching nginx keepalive_timeout. Flips true
    // once a request has been served so later idle waits use the keepalive
    // deadline instead of the header deadline.
    bool served_keepalive_request_{false};
};

// Commits a framework response that ends the connection: a rejection, a
// failed route, or a route response the connection cannot outlive. The
// response is the framework's own (an error or exception handler's output):
// failing to commit it leaves no response to fall back to.
[[nodiscard]] inline http1_session_request_completion close_with_framework_response(http_response& response, http1_request_connection_plan connection_plan) {
    const auto committed = commit_http1_final_response(response, connection_plan.require_close());
    if (const auto* error = std::get_if<http_response_head_error>(&committed)) {
        throw make_http1_response_head_exception(*error);
    }
    return http1_session_request_completion::make_buffered_closing(std::get<http1_request_connection_plan>(committed));
}

// Commits a route's buffered response. A response that breaks the HTTP/1
// final-response rules becomes a rejected completion that the session answers
// through the exception handler instead of the route response.
template <typename make_completion_type>
[[nodiscard]] inline http1_session_request_completion commit_http1_route_response(http_response& response, http1_request_connection_plan connection_plan, make_completion_type make_completion) {
    const auto committed = commit_http1_final_response(response, connection_plan);
    if (const auto* error = std::get_if<http_response_head_error>(&committed)) {
        return http1_session_request_completion::make_rejected_final_response(connection_plan, *error);
    }
    return make_completion(std::get<http1_request_connection_plan>(committed));
}

[[nodiscard]] inline http1_session_request_completion finalize_buffered_route_response(http_response& response, http1_request_connection_plan connection_plan, http1_request_sequence& request_sequence, std::size_t consumed_bytes) {
    connection_plan = request_sequence.complete_uncommitted_response(connection_plan);
    return commit_http1_route_response(response, connection_plan, [consumed_bytes](http1_request_connection_plan committed) {
        return http1_session_request_completion::make_buffered_unrestored(committed, consumed_bytes);
    });
}

// Route responses for an upgrade request always close the connection.
[[nodiscard]] inline http1_session_request_completion finalize_closing_route_response(http_response& response, http1_request_connection_plan connection_plan) {
    return commit_http1_route_response(response, connection_plan.require_close(), [](http1_request_connection_plan committed) {
        return http1_session_request_completion::make_buffered_closing(committed);
    });
}

struct http_lazy_buffered_body_route_state final {
    std::optional<request_body_loader_binding<lazy_buffered_body>> body_;

    void emplace(server_byte_stream& stream, inbound_buffer_account* inbound_buffers, std::string_view body_and_pipeline, http1_request_body_plan body_plan, protocol_byte_limit body_limit_value, connection_scanner::entry& scanner_entry, http_interim_response_output& interim_output, const worker_ref& worker) {
        body_.emplace(stream, inbound_buffers, body_and_pipeline, body_plan, body_limit_value, scanner_entry, interim_output, worker);
    }

    [[nodiscard]] context_services with_loader(const context_services& base_services) noexcept {
        auto services = base_services;
        services.bind_lazy_request_body(body_->facade());
        services.bind_request_trailers(body_->loader().trailers());
        return services;
    }

    [[nodiscard]] const lazy_buffered_body& body() const noexcept {
        return body_->loader();
    }

    [[nodiscard]] lazy_buffered_body& body() noexcept {
        return body_->loader();
    }
};

// Returns the setup failure (allocation included) so the caller answers it
// through the route failure path instead of unwinding the session.
[[nodiscard]] inline std::exception_ptr try_prepare_http_lazy_buffered_body_route(http_lazy_buffered_body_route_state& state_value, const http1_route_dispatch& d, protocol_byte_limit body_limit_value, std::string_view body_and_pipeline) {
    try {
        // Every HTTP/1 request's services carry its session's interim lane.
        state_value.emplace(d.stream_, &d.inbound_buffers_, body_and_pipeline, d.parsed_.body_plan(), body_limit_value, d.scanner_entry_, *d.base_route_services_.interim_output(), d.base_route_services_.worker());
        return nullptr;
    } catch (...) {
        return std::current_exception();
    }
}

// `request_bytes` is the connection's buffered input from the start of this
// request: its head, then whatever body and pipelined bytes followed it.
[[nodiscard]] inline std::string_view http_body_and_pipeline(std::size_t head_bytes, std::string_view request_bytes) noexcept {
    return request_bytes.substr(head_bytes);
}

inline task<http1_session_request_completion> complete_failed_http_route(connection_scanner::entry& scanner_entry, std::exception_ptr exception, const http1_server_request_parser& parsed_value, const route_table& routes_value, const context_services& exception_services, http_response& response) {
    if (auto* lifecycle = exception_services.connection_lifecycle_value()) {
        lifecycle->note_exception(exception);
    }
    response = co_await routes_value.respond_exception(parsed_value.request(), exception, exception_services);
    scanner_entry.touch();
    co_return close_with_framework_response(response, parsed_value.connection_plan());
}

// `request_bytes` is the connection's buffered input at dispatch, from the
// start of this request, the suffix included. A suffix still in that buffer
// becomes a consumed prefix; only bytes the body reader over-read go through
// `pipeline_stash`, request-scoped storage that outlives the returned
// completion. The read buffer is not touched here -- the response has not been
// written and the access log not recorded yet, and both still read views that
// borrow it.
template <typename take_pipeline_type>
[[nodiscard]] inline http1_session_request_completion complete_successful_http_body_route(connection_scanner::entry& scanner_entry, http_response& response, http1_request_connection_plan connection_plan, http1_request_sequence& request_sequence, http1_request_body_consumption body_consumption, std::size_t request_bytes, std::string& pipeline_stash, take_pipeline_type take_pipeline) {
    connection_plan = apply_request_body_consumption(connection_plan, body_consumption);
    connection_plan = request_sequence.complete_uncommitted_response(connection_plan);
    scanner_entry.touch();
    return commit_http1_route_response(response, connection_plan, [&](http1_request_connection_plan committed) {
        if (committed.close_policy() == http1_close_policy::allow_reuse) {
            const auto pipeline = take_pipeline(pipeline_stash);
            if (!pipeline.stashed_.empty()) {
                return http1_session_request_completion::make_buffered_pipeline_restore(committed, pipeline.stashed_);
            }
            return http1_session_request_completion::make_buffered_unrestored(committed, request_bytes - pipeline.read_buffer_suffix_bytes_);
        }
        return http1_session_request_completion::make_buffered_closing(committed);
    });
}

// A body the route left unread costs no reuse when it arrived in full with
// its head: it is consumed here without I/O.
[[nodiscard]] inline http1_session_request_completion complete_successful_http_body_route(connection_scanner::entry& scanner_entry, http_response& response, http1_request_connection_plan connection_plan, http1_request_sequence& request_sequence, std::size_t request_bytes, std::string& pipeline_stash, stream_body_reader& reader) {
    reader.consume_buffered_body();
    return complete_successful_http_body_route(scanner_entry, response, connection_plan, request_sequence, reader.consumption(), request_bytes, pipeline_stash, [&reader](std::string& stash) {
        return reader.take_pipeline(stash);
    });
}

// Completes a response produced without reading the request body (an
// unresolved route or a rate-limit rejection). `request_bytes` is the
// connection's buffered input from the start of this request. A body that
// arrived in full with the head is consumed without I/O and the connection
// stays reusable; any other unread body closes it after the response.
[[nodiscard]] inline http1_session_request_completion finalize_unread_body_response(http_response& response, const http1_server_request_parser& parsed_value, std::size_t head_bytes, std::string_view request_bytes, http1_request_sequence& request_sequence, protocol_byte_limit body_limit = protocol_byte_limit::unlimited()) {
    const auto body_bytes = buffered_request_body_bytes(parsed_value.body_plan(), http_body_and_pipeline(head_bytes, request_bytes), body_limit);
    const auto connection_plan = apply_request_body_consumption(parsed_value.connection_plan(), body_bytes ? http1_request_body_consumption::complete : http1_request_body_consumption::incomplete);
    return finalize_buffered_route_response(response, connection_plan, request_sequence, head_bytes + body_bytes.value_or(0));
}

// Serialized output still bounded by one coalesced write. A pipelined
// connection holds small buffered responses back while their successors are
// already buffered, then sends them with the response that ends the run.
inline constexpr std::size_t pipelined_output_batch_bytes = std::size_t{16} * 1024;

// A write commits the final status only once the entire head is out; it
// completes only when it also ends without error.
struct http1_buffered_response_write_result final {
    std::optional<http_status_code> committed_status_;
    bool completed_{false};
};

// `bytes_transferred` is the composed async-write prefix accepted before `error`.
[[nodiscard]] inline http1_buffered_response_write_result classify_http1_buffered_response_write(const http1_response_head_plan& plan, std::size_t response_head_bytes, std::error_code error, std::size_t bytes_transferred) noexcept {
    if (response_head_bytes == 0 || bytes_transferred < response_head_bytes) {
        return {};
    }
    return {plan.body_plan().response_status(), !error};
}

// A buffered response serialized into the connection's output.
struct http1_response_write_start final {
    // Output offset at which this response's head is complete. Responses held
    // back before it precede it; without them this is the head's length.
    std::size_t head_bytes_{};
    // In-memory body bytes not coalesced into the output.
    std::string_view body_;
    // The response stays in the output for a later coalesced write.
    bool held_{false};
};

// Appends the response head to `output`, after any pipelined responses held
// back there, and coalesces an in-memory body that fits the inline head
// storage.
[[nodiscard]] http1_response_write_start start_response_write(http_response_head_buffer& output, const http_response& response, const http1_response_head_plan& response_plan, std::size_t hold_limit, bool coalesce_for_tls = false);

[[nodiscard]] std::exception_ptr try_start_buffered_response_write(http_response_head_buffer& response_head, const http_response& response, const http1_response_head_plan& planned_response, bool next_request_buffered, std::optional<http1_response_write_start>& started_write, bool coalesce_for_tls = false);

// The body of a file or multipart/byteranges response. start() runs before
// any byte of the head leaves: it reads the first chunk, which validates the
// first file range, or for a kernel transfer validates the response's
// handle. finish() writes the head with the first chunk in the same send,
// then the rest of the body.
class http1_file_response_body final {
public:
    // `response` is borrowed until finish() completes.
    http1_file_response_body(const http_response& response, const response_file_io& file_io, bool is_tls);

    http1_file_response_body(const http1_file_response_body&) = delete;
    http1_file_response_body& operator=(const http1_file_response_body&) = delete;
    http1_file_response_body(http1_file_response_body&&) = delete;
    http1_file_response_body& operator=(http1_file_response_body&&) = delete;

    // False when the body failed with nothing sent; failure() says why.
    [[nodiscard]] task<bool> start(const http1_response_head_plan& response_plan);
    [[nodiscard]] task<http1_buffered_response_write_result> finish(server_byte_stream& stream, http_response_head_buffer& head, const http1_response_head_plan& response_plan, const http1_response_write_start& start, connection_scanner::entry& progress);

    // Why start() or finish() could not produce the body from the file.
    [[nodiscard]] const response_file_failure* failure() const noexcept;

private:
#if defined(_WIN32)
    [[nodiscard]] static std::optional<http_response_file_view> transmit_candidate(const http_response& response, bool is_tls) noexcept;
#endif

    response_file_source source_;
    response_body_chunk first_{response_body_chunk::end()};
#if defined(_WIN32)
    std::optional<http_response_file_view> transmit_file_;
    std::optional<response_file_failure> transmit_failure_;
    bool transmit_{false};
#endif
};

// One write of a connection's serialized response output, optionally followed
// by a borrowed body.
class http1_response_output final {
public:
    class write_remaining_awaiter final {
    public:
        explicit write_remaining_awaiter(http1_response_output& owner) noexcept :
            owner_(&owner) {}
        write_remaining_awaiter(const write_remaining_awaiter&) = delete;
        write_remaining_awaiter& operator=(const write_remaining_awaiter&) = delete;
        write_remaining_awaiter(write_remaining_awaiter&&) = delete;
        write_remaining_awaiter& operator=(write_remaining_awaiter&&) = delete;
        void operator&() const = delete;

        [[nodiscard]] bool await_ready() const noexcept {
            return false;
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
            continuation_ = continuation;
            owner_->write_remaining(server_byte_stream_completion{this, &complete});
            return state_.suspend(continuation);
        }

        [[nodiscard]] asio_completion<std::size_t> await_resume() {
            return state_.take_value();
        }

    private:
        static void complete(void* raw, std::error_code ec, std::size_t bytes) {
            auto* self = static_cast<write_remaining_awaiter*>(raw);
            const auto continuation = self->continuation_;
            if (self->state_.complete(asio_completion<std::size_t>(ec, bytes))) {
                continuation.resume();
            }
        }

        http1_response_output* owner_;
        std::coroutine_handle<> continuation_{};
        suspend_race_state<asio_completion<std::size_t>> state_;
    };

    http1_response_output(server_byte_stream& stream, http_response_head_buffer& output, http1_deferred_access_log& deferred_access, const access_log_sink& access_log, ip_address remote_address, connection_scanner::entry& progress) noexcept :
        stream_(&stream),
        output_(&output),
        deferred_access_(&deferred_access),
        access_log_(&access_log),
        remote_address_(remote_address),
        progress_(&progress) {}

    http1_response_output(const http1_response_output&) = delete;
    http1_response_output& operator=(const http1_response_output&) = delete;

    [[nodiscard]] bool empty() const noexcept {
        return output_->view().empty();
    }

    // Begins writing the output followed by `body`, which stays borrowed until
    // complete(). Returns true when the write already settled.
    // MSVC 19.51 can lose a required coroutine tail call when this synchronous
    // path is inlined into its caller.
    [[nodiscard]]
#if defined(_MSC_VER) && !defined(__clang__)
    __declspec(noinline)
#endif
    bool start(std::string_view body = {}, bool finish_connection = false) noexcept;

    // Initiates what start() left; the native stream reports each actual
    // transport write, keeping inactivity separate from completion time.
    void write_remaining(server_byte_stream_completion completion) {
        progress_->set_phase(connection_scanner::phase::writing);
        stream_->async_write_after(std::array<asio::const_buffer, 2>{asio::buffer(output_->view()), asio::buffer(body_)}, written_.bytes_, completion);
    }

    [[nodiscard]] write_remaining_awaiter async_write_remaining() & noexcept {
        return write_remaining_awaiter(*this);
    }
    write_remaining_awaiter async_write_remaining() && = delete;

    // Records the asynchronous remainder's outcome.
    void finish(std::error_code error, std::size_t bytes) noexcept {
        written_.error_ = error;
        written_.bytes_ += bytes;
    }

    // Reports the held-back responses whose heads were written, empties the
    // output and returns the write's outcome.
    [[nodiscard]] connection_write_outcome complete() noexcept;

    // Writes held-back output through a coroutine, for the rare writers
    // (interim heads, file responses) that need the output empty first.
    [[nodiscard]] task<std::error_code> flush();

private:
    server_byte_stream* stream_;
    http_response_head_buffer* output_;
    http1_deferred_access_log* deferred_access_;
    const access_log_sink* access_log_;
    ip_address remote_address_{};
    connection_scanner::entry* progress_;
    std::string_view body_;
    connection_write_outcome written_;
};

class http1_interim_response_sink final {
public:
    http1_interim_response_sink(server_byte_stream& stream, const http_request& request, http1_response_output& pending, connection_scanner::entry& scanner_entry);
    [[nodiscard]] http_interim_response_output& output() noexcept {
        return output_;
    }

private:
    static task<void> write(void* raw, const http_interim_response_head& response);

    server_byte_stream& stream_;
    const http_request& request_;
    http1_response_output& pending_;
    connection_scanner::entry& scanner_entry_;
    http_interim_response_output output_;
};

// Writes a response stream to the connection. The handler runs in the
// session's idle deadman phase (idle_timeout, like a buffered handler); only
// the sink's own socket writes count as `writing`, so write_timeout measures a
// slow reader and not the time a handler spends waiting for its next event.
class response_stream_sink final {
public:
    response_stream_sink(server_byte_stream& stream, worker_codecs& codecs, http_response_head_buffer& head, connection_scanner::entry& scanner_entry, const worker_ref& worker_value, const http_cors_policy* cors, http1_response_stream_plan plan, http1_response_stream_plan consumed_plan, lazy_buffered_body& request_body, http_response_coding_selection response_coding, const compression_config* compression, stop_source& request_stop, bool request_pipelined) noexcept;

    response_stream_sink(server_byte_stream&, worker_codecs&, http_response_head_buffer&, connection_scanner::entry&, worker_ref&&, const http_cors_policy*, http1_response_stream_plan, http1_response_stream_plan, lazy_buffered_body&, http_response_coding_selection, const compression_config*, stop_source&, bool) = delete;

    response_stream_sink(const response_stream_sink&) = delete;
    response_stream_sink& operator=(const response_stream_sink&) = delete;

    [[nodiscard]] bool committed() const noexcept {
        return state_.committed();
    }

    [[nodiscard]] const http_response_stream_commit_plan* commit_plan() const& noexcept {
        return state_.commit_plan();
    }
    const http_response_stream_commit_plan* commit_plan() const&& = delete;

    [[nodiscard]] bool aborted() const noexcept {
        return state_.aborted() || (!state_.ended() && peer_aborted());
    }

    [[nodiscard]] http1_request_connection_plan connection_plan() const noexcept {
        return connection_plan_;
    }

    [[nodiscard]] operation_interrupt_source& output_interrupts() & noexcept RUVIA_LIFETIMEBOUND {
        return output_interrupts_;
    }
    operation_interrupt_source& output_interrupts() && = delete;

    void arm_peer_monitor();
    void retire_peer_monitor() noexcept;

    [[nodiscard]] bool peer_aborted() const noexcept {
        return peer_monitor_ && peer_monitor_->peer_aborted();
    }

    [[nodiscard]] bool request_input_ended() const noexcept {
        return peer_monitor_ && peer_monitor_->request_input_ended();
    }

    [[nodiscard]] bool peer_eof_monitoring() const noexcept {
        return peer_monitor_.has_value();
    }

    [[nodiscard]] task<void> join_peer_monitor();

    [[nodiscard]] std::string_view monitored_pipeline() const noexcept {
        return peer_monitor_ ? peer_monitor_->pipeline() : std::string_view{};
    }

    [[nodiscard]] task<stream_commit_result> commit();

    template <typename sink>
    friend task<void> response_stream_write_thunk(void*, std::string_view);
    template <typename sink>
    friend task<void> response_stream_end_thunk(void*, std::span<const http_header_view>);
    template <typename sink>
    friend task<sleep_status> response_stream_sleep_thunk(void*, timeout_duration, const stop_token&);
    template <typename sink>
    friend void response_stream_bind_context_thunk(void*, context*);
    template <typename sink>
    friend void response_stream_release_context_thunk(void*) noexcept;

private:
    void ensure_peer_writable() const;
    void mark_write_failure(const std::error_code& error) noexcept;
    [[noreturn]] void fail_write(const std::error_code& error, const char* what);
    void bind_context(context* context_value);
    void release_context() noexcept;
    template <std::size_t buffer_count>
    [[nodiscard]] server_byte_stream_gather_write<buffer_count> write_to_stream(std::array<asio::const_buffer, buffer_count> buffers);
    void coalesce_tls_frame(std::array<asio::const_buffer, 3>& buffers, std::string_view first, std::string_view second, std::string_view third) noexcept;
    static void arm_peer_monitor_on_body_completion(void* target);
    task<void> commit_head(http_response_trailer_intent trailer_intent);
    task<sleep_status> sleep(timeout_duration duration, const stop_token& stop_token_value);
    task<void> write(std::string_view chunk);
    task<void> write_encoded(std::string_view chunk);
    task<void> end(std::span<const http_header_view> trailers);

    server_byte_stream& stream_;
    http_response_head_buffer& head_;
    std::string trailers_;
    // Large TLS framing scratch lives only until this response completes; stays
    // empty with zero heap allocation on plain TCP connections.
    std::string tls_frame_;
    connection_scanner::entry& scanner_entry_;
    // The connection/server owns an address-stable handle for the complete
    // route dispatch. Streaming must not acquire shared ownership per request.
    const worker_ref& worker_;
    const http_cors_policy* cors_;
    http1_response_stream_plan plan_;
    http1_response_stream_plan consumed_plan_;
    // The committed head's framing, and the bytes its Content-Length still
    // admits when that length delimits the stream.
    http1_framing_kind framing_{http1_framing_kind::chunked};
    std::uint64_t remaining_content_length_{0};
    lazy_buffered_body& request_body_;
    http1_request_connection_plan connection_plan_;
    http_streaming_response_compression compression_;
    response_stream_state state_;
    stop_source& request_stop_;
    bool request_pipelined_;
    std::optional<http1_peer_eof_monitor> peer_monitor_;
    bool peer_monitor_retired_{false};
    operation_interrupt_source output_interrupts_;
};

[[nodiscard]] task<http1_session_request_completion> dispatch_http_response_stream_route(http1_route_dispatch d, http_response_head_buffer& response_head, std::size_t head_bytes, const resolved_route& resolved, std::string_view request_bytes, protocol_byte_limit body_limit_value, std::string& pipeline_stash);

}  // namespace ruvia::detail
