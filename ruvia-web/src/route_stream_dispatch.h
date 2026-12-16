#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/write.hpp>
#include <tl/expected.hpp>

#include "connection_lifecycle.h"
#include "connection_scanner.h"
#include "context_access.h"
#include "http_field_snapshot.h"
#include "http_tunnel_session.h"
#include "inline_storage.h"
#include "response_coding_policy.h"
#include "route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/function_ref.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_timer.h"
#include "server_options.h"
#include "server_socket_stream.h"
#include "transport_stream_end.h"
#include "websocket_runtime.h"

namespace ruvia::detail {

// A normal response writer may reject a tunnel but may never establish one.
// Establishment transfers ownership through the protocol's acceptance driver.
inline void validate_response_stream_status(const http_request& request, const http_response& response) {
    if (request.known_method() == http_known_method::connect && response.status().is_successful()) {
        throw std::logic_error("a 2xx response to CONNECT establishes the tunnel; use accept_tunnel()");
    }
    if (response.status() == http_status::switching_protocols) {
        throw std::logic_error("a 101 response requires accept_tunnel() or accept_websocket()");
    }
}

// Plain forwarding functions, not coroutines: each returns the sink's own task,
// so a streamed chunk costs exactly the sink's frame and no wrapper frame.
template <typename sink>
task<stream_commit_result> response_stream_commit_thunk(void* target) {
    return static_cast<sink*>(target)->commit();
}

template <typename sink>
task<void> response_stream_write_thunk(void* target, std::string_view chunk) {
    return static_cast<sink*>(target)->write(chunk);
}

template <typename sink>
task<void> response_stream_end_thunk(void* target, http_field_snapshot&& trailers) {
    return static_cast<sink*>(target)->end(std::move(trailers));
}

template <typename sink>
task<sleep_status> response_stream_sleep_thunk(void* target, timeout_duration duration, const stop_token& stop_token_value) {
    return static_cast<sink*>(target)->sleep(duration, stop_token_value);
}

template <typename sink>
bool response_stream_aborted_thunk(void* target) noexcept {
    return static_cast<sink*>(target)->aborted();
}

template <typename sink>
void response_stream_bind_context_thunk(void* target, context* context_value) {
    static_cast<sink*>(target)->bind_context(context_value);
}

template <typename sink>
void response_stream_release_context_thunk(void* target) noexcept {
    static_cast<sink*>(target)->release_context();
}

template <typename sink>
bool response_stream_committed_thunk(void* target) noexcept {
    return static_cast<sink*>(target)->committed();
}

template <typename sink>
[[nodiscard]] response_stream_writer make_response_stream_writer(sink& sink_value) noexcept {
    return streaming_access::make_response_stream_writer(sink_value.worker(), &sink_value, sink_value.output_interrupts(), &response_stream_commit_thunk<sink>, &response_stream_write_thunk<sink>, &response_stream_end_thunk<sink>, &response_stream_sleep_thunk<sink>, &response_stream_bind_context_thunk<sink>, &response_stream_release_context_thunk<sink>, &response_stream_committed_thunk<sink>, &response_stream_aborted_thunk<sink>);
}

class response_stream_completed final {
public:
    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }

private:
    friend class response_stream_dispatch_result;

    explicit constexpr response_stream_completed(http_status_code status) noexcept :
        status_(status) {}

    http_status_code status_;
};

class response_stream_aborted_before_commit final {
private:
    friend class response_stream_dispatch_result;
    constexpr response_stream_aborted_before_commit() noexcept = default;
};

class response_stream_aborted_after_commit final {
public:
    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }

private:
    friend class response_stream_dispatch_result;
    explicit constexpr response_stream_aborted_after_commit(http_status_code status) noexcept :
        status_(status) {}
    http_status_code status_;
};

// The handler failed after its head was already on the wire. The status is what
// the peer was told; the exception is why it will never receive the rest. The
// status alone cannot be reported to anyone -- it says 200 -- so the exception
// travels with it to the transport, which is the last owner able to report it.
class response_stream_failed_after_commit final {
public:
    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }

    // Never null.
    [[nodiscard]] std::exception_ptr exception() const noexcept {
        return exception_;
    }

private:
    friend class response_stream_dispatch_result;

    response_stream_failed_after_commit(http_status_code status, std::exception_ptr exception) noexcept :
        status_(status),
        exception_(std::move(exception)) {}

    http_status_code status_;
    std::exception_ptr exception_;
};

class response_stream_route_response final {
public:
    [[nodiscard]] http_response take_response() && noexcept {
        return std::move(response_);
    }

private:
    friend class response_stream_dispatch_result;

    explicit response_stream_route_response(http_response response) noexcept :
        response_(std::move(response)) {}

    http_response response_;
};

class response_stream_recovered_failure final {
public:
    [[nodiscard]] http_response take_response() && noexcept {
        return std::move(response_);
    }

private:
    friend class response_stream_dispatch_result;

    explicit response_stream_recovered_failure(http_response response) noexcept :
        response_(std::move(response)) {}

    http_response response_;
};

// Each route terminal is one alternative. Commit-bearing alternatives own the
// exact wire status; response-bearing alternatives own the movable response.
// No separate outcome discriminator is needed.
class response_stream_dispatch_result final {
public:
    [[nodiscard]] static response_stream_dispatch_result make_completed(http_status_code status) noexcept {
        return response_stream_dispatch_result(response_stream_completed(status));
    }

    [[nodiscard]] static response_stream_dispatch_result make_aborted_before_commit() noexcept {
        return response_stream_dispatch_result(response_stream_aborted_before_commit{});
    }

    [[nodiscard]] static response_stream_dispatch_result make_aborted_after_commit(http_status_code status) noexcept {
        return response_stream_dispatch_result(response_stream_aborted_after_commit(status));
    }

    [[nodiscard]] static response_stream_dispatch_result make_failed_after_commit(http_status_code status, std::exception_ptr exception) noexcept {
        return response_stream_dispatch_result(response_stream_failed_after_commit(status, std::move(exception)));
    }

    [[nodiscard]] static response_stream_dispatch_result make_route_response(http_response response) noexcept {
        return response_stream_dispatch_result(response_stream_route_response(std::move(response)));
    }

    [[nodiscard]] static response_stream_dispatch_result make_recovered_failure(http_response response) noexcept {
        return response_stream_dispatch_result(response_stream_recovered_failure(std::move(response)));
    }

    [[nodiscard]] const response_stream_completed* completed() const& noexcept {
        return std::get_if<response_stream_completed>(&value_);
    }
    const response_stream_completed* completed() const&& = delete;

    [[nodiscard]] const response_stream_aborted_before_commit* aborted_before_commit() const& noexcept {
        return std::get_if<response_stream_aborted_before_commit>(&value_);
    }
    const response_stream_aborted_before_commit* aborted_before_commit() const&& = delete;

    [[nodiscard]] const response_stream_aborted_after_commit* aborted_after_commit() const& noexcept {
        return std::get_if<response_stream_aborted_after_commit>(&value_);
    }
    const response_stream_aborted_after_commit* aborted_after_commit() const&& = delete;

    [[nodiscard]] const response_stream_failed_after_commit* failed_after_commit() const& noexcept {
        return std::get_if<response_stream_failed_after_commit>(&value_);
    }
    const response_stream_failed_after_commit* failed_after_commit() const&& = delete;

    [[nodiscard]] response_stream_route_response* route_response() & noexcept {
        return std::get_if<response_stream_route_response>(&value_);
    }
    response_stream_route_response* route_response() && = delete;

    [[nodiscard]] response_stream_recovered_failure* recovered_failure() & noexcept {
        return std::get_if<response_stream_recovered_failure>(&value_);
    }
    response_stream_recovered_failure* recovered_failure() && = delete;

    [[nodiscard]] std::optional<http_status_code> committed_status() const noexcept {
        if (const auto* value = completed()) {
            return value->status();
        }
        if (const auto* value = aborted_after_commit()) {
            return value->status();
        }
        if (const auto* value = failed_after_commit()) {
            return value->status();
        }
        return std::nullopt;
    }

private:
    using value_type = std::variant<response_stream_completed, response_stream_aborted_before_commit, response_stream_aborted_after_commit, response_stream_failed_after_commit, response_stream_route_response, response_stream_recovered_failure>;

    template <typename alternative_type>
    explicit response_stream_dispatch_result(alternative_type alternative) noexcept :
        value_(std::move(alternative)) {}

    value_type value_;
};

// Only called once sink_value.committed() holds.
template <typename sink>
[[nodiscard]] http_status_code committed_response_stream_status(const sink& sink_value) {
    return sink_value.commit_plan()->body_plan().response_status();
}

struct response_stream_no_peer_abort final {
    [[nodiscard]] constexpr bool operator()() const noexcept {
        return false;
    }
};

// Drives a response-stream route over an already-constructed sink. Connection
// persistence remains a transport concern when a buffered response is returned.
template <typename sink, typename peer_aborted_type = response_stream_no_peer_abort>
task<response_stream_dispatch_result> dispatch_response_stream_with(sink& sink_value, const route_table& routes_value, const http_request& request, const resolved_route& route, const context_services& services, peer_aborted_type peer_aborted = {}) {
    auto response_stream = make_response_stream_writer(sink_value);

    std::exception_ptr exception;
    try {
        auto result_value = co_await routes_value.dispatch_response_stream(request, route, response_stream, services);
        if (services.connection_aborted() || services.request_reset() || peer_aborted()) {
            if (!sink_value.committed()) {
                co_return response_stream_dispatch_result::make_aborted_before_commit();
            }
            co_return response_stream_dispatch_result::make_aborted_after_commit(committed_response_stream_status(sink_value));
        }
        if (!result_value.has_value()) {
            if (!sink_value.committed()) {
                throw std::logic_error("handled response stream has no committed protocol plan");
            }
            co_return response_stream_dispatch_result::make_completed(committed_response_stream_status(sink_value));
        }
        if (sink_value.committed()) {
            throw std::logic_error("buffered stream result followed a committed response head");
        }
        co_return response_stream_dispatch_result::make_route_response(std::move(*result_value));
    } catch (const inbound_transport_error&) {
        if (!services.request_reset() && (services.connection_aborted() || peer_aborted())) {
            if (!sink_value.committed()) {
                co_return response_stream_dispatch_result::make_aborted_before_commit();
            }
            co_return response_stream_dispatch_result::make_aborted_after_commit(committed_response_stream_status(sink_value));
        }
        exception = std::current_exception();
    } catch (...) {
        exception = std::current_exception();
    }
    if (services.connection_aborted() || services.request_reset()) {
        auto result = sink_value.committed() ? response_stream_dispatch_result::make_aborted_after_commit(committed_response_stream_status(sink_value)) : response_stream_dispatch_result::make_aborted_before_commit();
        // The transport is already closed, but a real callback failure still
        // belongs to its configured outlet. Snapshot before invoking user code.
        if (!is_inbound_request_cancellation(exception, services)) {
            const auto failure = services.connection_failure();
            const auto remote = services.remote_address();
            failure.invoke(remote, exception);
        }
        co_return result;
    }
    rethrow_if_inbound_request_cancellation(exception, services);

    if (sink_value.committed()) {
        // Past the point of no return: the status cannot be changed and no
        // error body can be appended, so the exception is handed to the
        // transport rather than dropped with the connection.
        co_return response_stream_dispatch_result::make_failed_after_commit(committed_response_stream_status(sink_value), std::move(exception));
    }
    auto response = co_await routes_value.respond_exception(request, exception, services);
    co_return response_stream_dispatch_result::make_recovered_failure(std::move(response));
}

// listener_dispatch::request_stream: what a request stream connection resolves
// every request to in place of the route table, and the one run of the
// application's request_stream callback every transport reaches through it.

// A request stream route runs no middleware and declares no body limit. A
// tunnel request -- CONNECT, extended CONNECT, or an HTTP/1.1 Upgrade without
// content -- resolves to an upgrade route whose callback commits the tunnel
// itself (accept_tunnel()); any other request to a response stream route with
// a streamed body.
[[nodiscard]] route_resolution resolve_request_stream_route(bool tunnel) noexcept;

// Whether `route` is the tunnel route resolve_request_stream_route() yields.
[[nodiscard]] bool is_request_stream_tunnel_route(const route_entry& route) noexcept;

// Whether an HTTP/1 request of a request stream connection is a tunnel
// request; `content` is whether it carries request content.
[[nodiscard]] bool http1_request_stream_tunnel(const http_request& request, bool content) noexcept;

// Runs the connection's callback for a tunnel request in the context its
// upgrade route built. `accept` commits the success head and establishes the
// tunnel; a refusal writes through the protocol's ordinary response stream,
// which the upgrade driver must bind before dispatching this context.
[[nodiscard]] task<void> serve_request_stream_tunnel(context& context_value, const request_stream_tunnel_accept& accept, const request_stream_websocket_accept* accept_websocket = nullptr);

// The single writer of every HTTP/1 final head that hands the connection to
// another protocol: a WebSocket or CONNECT-UDP 101 and a CONNECT 2xx. RFC 9110
// section 7.8: when the head is 101 (Switching Protocols) and the request
// carried Expect: 100-continue, the HTTP-owned
// http_request_expectations::continue_before_switching_protocols() decision
// puts a 100 (Continue) head before it in the same write, even when no content
// follows. Any other status is written alone. `head` borrows either encoded
// bytes or an owned WebSocket handshake plan through task completion.
template <typename head_type>
[[nodiscard]] task<std::error_code> write_http1_upgrade_response_head(server_byte_stream& stream, const http_request_expectations& expectations, http_status_code status, head_type head, connection_scanner::entry& scanner_entry) {
    constexpr std::size_t continue_head_capacity = 64;
    std::array<char, continue_head_capacity> continue_bytes;
    std::string_view continue_head;
    if (status == http_status::switching_protocols && expectations.continue_before_switching_protocols()) {
        const auto prepared = prepare_http1_interim_response_head(http_interim_response_head(http_status::continue_), std::span<char>(continue_bytes));
        const auto* prepared_head = std::get_if<prepared_http1_interim_response>(&prepared);
        if (prepared_head == nullptr) {
            throw std::logic_error("cannot prepare HTTP/1 100 Continue head");
        }
        continue_head = prepared_head->head();
    }
    constexpr bool contiguous_head = std::is_same_v<head_type, std::string_view>;
    // Keep ordinary handshakes inline; overflow stores descriptors, not bytes.
    std::array<asio::const_buffer, contiguous_head ? 2 : 64> inline_buffers;
    std::conditional_t<contiguous_head, std::monostate, std::vector<asio::const_buffer>> overflow;
    std::span<const asio::const_buffer> buffers;
    if constexpr (contiguous_head) {
        inline_buffers = {asio::buffer(continue_head), asio::buffer(head)};
        buffers = inline_buffers;
    } else {
        std::size_t used = 0;
        const auto append = [&](std::string_view part) {
            if (part.empty()) {
                return;
            }
            if (overflow.empty() && used < inline_buffers.size()) {
                inline_buffers[used++] = asio::buffer(part);
                return;
            }
            if (overflow.empty()) {
                overflow.reserve(inline_buffers.size() * 2);
                overflow.insert(overflow.end(), inline_buffers.begin(), inline_buffers.end());
            }
            overflow.push_back(asio::buffer(part));
        };
        append(continue_head);
        head->for_each_response_part(append);
        buffers = overflow.empty() ? std::span<const asio::const_buffer>(inline_buffers.data(), used) : std::span<const asio::const_buffer>(overflow);
    }
    const connection_scanner::entry::write_scope write_stall_clock(scanner_entry);
    const auto written = co_await stream.write_all(buffers);
    co_return written.code();
}

// The context retains header storage through handshake construction. The
// protocol plan copies the views before this temporary pointer table is freed.
[[nodiscard]] inline inline_http_header_views<> websocket_response_headers(context& context_value) {
    return inline_http_header_views<>(context_access::handshake_headers(context_value));
}

// Directions without context takeover borrow the worker's codecs, which
// outlive every connection, so they allocate no codec state here.
[[nodiscard]] inline websocket_runtime_options make_server_websocket_session_options(const http_server_options& options, const websocket_route_endpoint& endpoint, websocket_compression negotiated, std::string&& subprotocol, std::string_view initial_bytes, inbound_buffer_account& inbound) {
    const auto server_limit = options.server_.max_websocket_message_bytes_;
    return websocket_runtime_options{
        .protocol_ = {
            .message_limit_ = protocol_byte_limit::limited(server_limit),
            .receive_message_limit_ = endpoint.message_limit(server_limit),
            .compression_ = negotiated,
            .deflater_ = endpoint.deflate().deflater_,
            .shared_deflate_ = &options.codecs_->websocket_deflate(),
        },
        .subprotocol_ = std::move(subprotocol),
        .lifecycle_ = endpoint.lifecycle(),
        .initial_bytes_ = initial_bytes,
        .inbound_ = &inbound,
    };
}

// Selects the refusal response the server sends after the callback returns.
[[nodiscard]] inline websocket_rejection reject_request_stream_websocket(context& context_value, websocket_handshake_error failure) {
    const auto error = make_http_protocol_error(failure);
    auto response = context_value.error_response(borrow_http_protocol_error_info(error));
    apply_websocket_handshake_error_headers(failure, response);
    const websocket_rejection rejection{response.status(), error.code()};
    context_access::set_response(context_value, std::move(response));
    return rejection;
}

struct websocket_accept_access final {
    [[nodiscard]] static websocket_accept_result accepted(websocket& session) noexcept {
        return websocket_accept_result(session);
    }
    [[nodiscard]] static websocket_accept_result rejected(websocket_rejection rejection) noexcept {
        return websocket_accept_result(rejection);
    }
};

[[nodiscard]] inline http_response prepare_tunnel_upgrade_response_head(context& context_value, http_protocol_version version, tunnel_request_kind kind, const http_tunnel_route_config& config) {
    auto head_response = context_access::streaming_head(context_value);
    if (kind == tunnel_request_kind::connect_udp) {
        auto negotiated = prepare_http_connect_udp_response(std::move(head_response), version);
        if (!negotiated) {
            throw std::invalid_argument("invalid CONNECT-UDP response metadata");
        }
        head_response = std::move(*negotiated);
    } else if (config.datagrams_ && head_response.status().is_successful()) {
        // RFC 9297 section 3.4: the route's protocol uses the Capsule Protocol,
        // so its successful response says so with exactly one ?1.
        head_response.header("Capsule-Protocol", "?1");
    }
    return head_response;
}

// The factory and optional session live in this frame; the operation may
// borrow both until its completion callback has finished.
// The shared shape of every upgrade-capable route (CONNECT / CONNECT-UDP
// tunnels and WebSocket upgrades) across HTTP/1 and HTTP/2: run the
// application chain with a terminal that commits the upgrade and
// owns the resulting session; once a session exists it is always finished,
// otherwise a handler failure propagates and an uncommitted response falls
// back to the ordinary buffered tail.
// operation(context&) commits the upgrade and runs its stream handler.
// operation(session&, exception_ptr) always finishes an established session
// before any handler exception is surfaced.
// Returns a buffered response only when the application answered without
// upgrading; an established or abandoned upgrade returns std::nullopt.
template <typename operation_type, typename factory_type>
[[nodiscard]] task<std::optional<http_response>> run_http_upgrade_route(const route_table& routes, const http_request& request, const resolved_route& resolved, const context_services& services, factory_type make_operation) {
    std::optional<typename operation_type::session_type> session;
    auto operation = make_operation(session);
    const route_stream_handler terminal(operation);
    std::optional<http_response> buffered;
    std::exception_ptr failure;
    try {
        buffered = co_await routes.dispatch_upgrade(request, resolved, terminal, services);
    } catch (...) {
        failure = std::current_exception();
    }
    if (session.has_value()) {
        co_await operation(*session, failure);
        co_return std::nullopt;
    }
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
    co_return buffered;
}

template <typename stream_type>
class websocket_upgrade_commit final {
public:
    static constexpr bool native_stream = websocket_session_connection<stream_type>::native_stream;
    using stream_argument_type = typename websocket_session_connection<stream_type>::stream_argument_type;

    websocket_upgrade_commit(stream_argument_type stream, websocket_compression compression, std::string_view subprotocol) :
        stream_(hold_stream(std::forward<stream_argument_type>(stream))),
        compression_(compression) {
        try {
            subprotocol_.assign(subprotocol);
        } catch (...) {
            abort();
            throw;
        }
    }
    [[nodiscard]] stream_argument_type take_stream() noexcept {
        if constexpr (native_stream) {
            return *stream_;
        } else {
            return std::move(stream_);
        }
    }

    [[nodiscard]] websocket_compression compression() const noexcept {
        return compression_;
    }

    [[nodiscard]] std::string_view subprotocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return subprotocol_;
    }
    std::string_view subprotocol() const&& = delete;

    [[nodiscard]] std::string&& take_subprotocol() noexcept {
        return std::move(subprotocol_);
    }

    void abort() noexcept {
        if constexpr (native_stream) {
            websocket_session_connection<stream_type>::close_stream(*stream_);
        } else {
            stream_.abort();
        }
    }

private:
    using held_stream_type = std::conditional_t<native_stream, stream_type*, stream_type>;

    [[nodiscard]] static held_stream_type hold_stream(stream_argument_type stream) noexcept(native_stream) {
        if constexpr (native_stream) {
            return &stream;
        } else {
            return std::move(stream);
        }
    }

    held_stream_type stream_;
    websocket_compression compression_{};
    std::string subprotocol_;
};

// A committed upgrade, or the refusal its handshake check selected.
template <typename stream_type>
using websocket_upgrade_attempt = tl::expected<websocket_upgrade_commit<stream_type>, websocket_rejection>;

// Opens a route's session over the committed upgrade stream; the server
// connection's scanner drives its liveness.
template <typename stream_type>
void open_server_websocket_session(std::optional<websocket_session_connection<stream_type>>& session, websocket_upgrade_commit<stream_type>& committed, const context_services& services, const http_server_options& options, const websocket_route_endpoint& endpoint, connection_scanner::entry& scanner_entry, inbound_buffer_account& inbound, std::string_view initial_bytes) {
    try {
        session.emplace(committed.take_stream(), services.worker(), make_server_websocket_session_options(options, endpoint, committed.compression(), committed.take_subprotocol(), initial_bytes, inbound));
    } catch (...) {
        committed.abort();
        throw;
    }
    websocket_runtime_access::core(session->session()).bind_scanner(scanner_entry);
}

template <typename transport_type, typename commit_upgrade_type, typename commit_websocket_type>
struct tunnel_upgrade_session_operation final {
    using session_type = http_tunnel_session<transport_type>;

    http_protocol_version version_;
    const resolved_route& resolved_;
    const tunnel_route_endpoint& endpoint_;
    const context_services& services_;
    const http_server_options& options_;
    connection_scanner::entry& scanner_entry_;
    inbound_buffer_account& inbound_;
    tunnel_request_kind kind_;
    std::string_view pending_;
    commit_upgrade_type& commit_upgrade_;
    commit_websocket_type& commit_websocket_;
    std::optional<session_type>& session_;
    http_tunnel_route_config config_{endpoint_.config()};
    std::optional<websocket_session_connection<transport_type>> websocket_session_{};
    struct websocket_borrow final {
        explicit websocket_borrow(websocket_session_connection<transport_type>& connection) :
            value_(connection.session().open()) {}
        websocket value_;
    };
    std::optional<websocket_borrow> websocket_{};

    // Commits the upgrade head the context stages (accepted status plus
    // policy) and opens the session over the transport that head hands over.
    [[nodiscard]] task<void> establish(context& context_value) {
        auto head_response = prepare_tunnel_upgrade_response_head(context_value, version_, kind_, config_);
        std::optional<transport_type> transport;
        if constexpr (requires { commit_upgrade_(context_value, head_response).operator co_await(); }) {
            transport.emplace(co_await commit_upgrade_(context_value, head_response));
        } else {
            transport.emplace(commit_upgrade_(context_value, head_response));
        }
        try {
            session_.emplace(std::move(*transport), services_.worker(), &inbound_, config_.datagrams_, pending_);
        } catch (...) {
            transport->abort();
            throw;
        }
        session_->core().watch_idle(scanner_entry_, config_.idle_timeout_);
        // A synchronous commit leaves no co_await in this instantiation;
        // co_return keeps the body a coroutine for every transport.
        co_return;
    }

    [[nodiscard]] task<http_tunnel*> accept_request_stream_tunnel(context& context_value, http_tunnel_route_config config) {
        config_ = route_endpoint::validate_tunnel_config(kind_, config);
        co_await establish(context_value);
        scanner_entry_.enter_long_lived();
        co_return &session_->tunnel();
    }

    [[nodiscard]] websocket_accept_result accept_websocket_attempt(const websocket_route_endpoint& websocket_endpoint, websocket_upgrade_attempt<transport_type>&& attempt) {
        if (!attempt) {
            return websocket_accept_access::rejected(attempt.error());
        }
        auto& committed = *attempt;
        open_server_websocket_session(websocket_session_, committed, services_, options_, websocket_endpoint, scanner_entry_, inbound_, pending_);
        websocket_.emplace(*websocket_session_);
        scanner_entry_.enter_long_lived();
        return websocket_accept_access::accepted(websocket_->value_);
    }

    [[nodiscard]] task<websocket_accept_result> accept_request_stream_websocket(context& context_value, const websocket_route_endpoint& websocket_endpoint) {
        const auto headers = websocket_response_headers(context_value);
        if constexpr (requires { commit_websocket_(context_value, websocket_endpoint, headers).operator co_await(); }) {
            co_return accept_websocket_attempt(websocket_endpoint, co_await commit_websocket_(context_value, websocket_endpoint, headers));
        } else {
            co_return accept_websocket_attempt(websocket_endpoint, commit_websocket_(context_value, websocket_endpoint, headers));
        }
    }

    [[nodiscard]] task<void> operator()(context& context_value) {
        if (is_request_stream_tunnel_route(resolved_.route())) {
            auto accept = [this, &context_value](http_status_code, http_tunnel_route_config config) {
                return accept_request_stream_tunnel(context_value, config);
            };
            const request_stream_tunnel_accept accept_ref(accept);
            auto accept_websocket = [this, &context_value](const websocket_route_endpoint& endpoint) {
                return accept_request_stream_websocket(context_value, endpoint);
            };
            const request_stream_websocket_accept websocket_accept_ref(accept_websocket);
            std::exception_ptr failure;
            try {
                co_await serve_request_stream_tunnel(context_value, accept_ref, &websocket_accept_ref);
            } catch (...) {
                failure = std::current_exception();
            }
            // Retire borrowed operations before draining the owned connection,
            // exactly as the route handler's stack facade does.
            websocket_.reset();
            if (websocket_session_) {
                co_await finish_websocket_session(websocket_session_->session(), failure, options_.connection_failure_, services_.remote_address());
            } else if (failure) {
                std::rethrow_exception(failure);
            }
            co_return;
        }
        co_await establish(context_value);
        context_tunnel_binding binding(context_value, session_->tunnel());
        scanner_entry_.enter_long_lived();
        co_await resolved_.stream_handler()(context_value);
    }

    [[nodiscard]] task<void> operator()(session_type& session_value, std::exception_ptr failure) const {
        return finish_tunnel_session(session_value.core(), std::move(failure), options_.connection_failure_, services_.remote_address(), scanner_entry_, config_.peer_transport_fin_timeout_);
    }
};

template <typename transport_type, typename commit_upgrade_type, typename commit_websocket_type>
[[nodiscard]] task<std::optional<http_response>> execute_tunnel_upgrade_session(const route_table& routes, const http_request& request, const resolved_route& resolved, const context_services& services, const http_server_options& options, connection_scanner::entry& scanner_entry, inbound_buffer_account& inbound, tunnel_request_kind kind, std::string_view pending, commit_upgrade_type commit_upgrade, commit_websocket_type commit_websocket) {
    using operation_type = tunnel_upgrade_session_operation<transport_type, commit_upgrade_type, commit_websocket_type>;
    return run_http_upgrade_route<operation_type>(routes, request, resolved, services, [&request, &resolved, &services, &options, &scanner_entry, &inbound, kind, pending, commit_upgrade = std::move(commit_upgrade), commit_websocket = std::move(commit_websocket)](auto& session) mutable {
        return operation_type{
            .version_ = request.protocol_version(),
            .resolved_ = resolved,
            .endpoint_ = *resolved.route().endpoint().tunnel(),
            .services_ = services,
            .options_ = options,
            .scanner_entry_ = scanner_entry,
            .inbound_ = inbound,
            .kind_ = kind,
            .pending_ = pending,
            .commit_upgrade_ = commit_upgrade,
            .commit_websocket_ = commit_websocket,
            .session_ = session,
        };
    });
}

template <typename stream_type, typename commit_upgrade_type>
struct websocket_upgrade_session_operation final {
    using session_type = websocket_session_connection<stream_type>;

    const resolved_route& resolved_;
    const websocket_route_endpoint& websocket_endpoint_;
    const context_services& services_;
    const http_server_options& options_;
    connection_scanner::entry& scanner_entry_;
    inbound_buffer_account& inbound_;
    std::string_view pending_frames_;
    commit_upgrade_type& commit_upgrade_;
    std::optional<session_type>& session_;

    [[nodiscard]] task<void> operator()(context& context_value) {
        const auto response_headers_value = websocket_response_headers(context_value);
        std::optional<websocket_upgrade_commit<stream_type>> committed;
        if constexpr (requires { commit_upgrade_(context_value, response_headers_value).operator co_await(); }) {
            committed.emplace(co_await commit_upgrade_(context_value, response_headers_value));
        } else {
            committed.emplace(commit_upgrade_(context_value, response_headers_value));
        }
        open_server_websocket_session(session_, *committed, services_, options_, websocket_endpoint_, scanner_entry_, inbound_, pending_frames_);
        auto websocket_value = session_->session().open();
        context_websocket_binding websocket_binding(context_value, websocket_value);
        scanner_entry_.enter_long_lived();
        co_await resolved_.stream_handler()(context_value);
    }

    [[nodiscard]] task<void> operator()(session_type& session_value, std::exception_ptr failure) const {
        return finish_websocket_session(session_value.session(), std::move(failure), options_.connection_failure_, services_.remote_address());
    }
};

template <typename stream_type, typename commit_upgrade_type>
[[nodiscard]] task<std::optional<http_response>> execute_websocket_upgrade_session(const route_table& routes, const http_request& request, const resolved_route& resolved, const context_services& services, const http_server_options& options, connection_scanner::entry& scanner_entry, inbound_buffer_account& inbound, std::string_view pending_frames, commit_upgrade_type commit_upgrade) {
    using operation_type = websocket_upgrade_session_operation<stream_type, commit_upgrade_type>;
    return run_http_upgrade_route<operation_type>(routes, request, resolved, services, [&resolved, &services, &options, &scanner_entry, &inbound, pending_frames, commit_upgrade = std::move(commit_upgrade)](auto& session) mutable {
        return operation_type{
            .resolved_ = resolved,
            .websocket_endpoint_ = *resolved.route().endpoint().websocket(),
            .services_ = services,
            .options_ = options,
            .scanner_entry_ = scanner_entry,
            .inbound_ = inbound,
            .pending_frames_ = pending_frames,
            .commit_upgrade_ = commit_upgrade,
            .session_ = session,
        };
    });
}

}  // namespace ruvia::detail
