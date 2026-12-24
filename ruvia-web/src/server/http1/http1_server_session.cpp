#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include <asio/buffer.hpp>
#include <asio/error.hpp>

#include "context/context_access.h"
#include "context/http_exchange_dispatch.h"
#include "context/http_request_admission.h"
#include "context/response_coding_policy.h"
#include "file/response_file.h"
#include "realtime/http_tunnel_session.h"
#include "routing/route_stream_dispatch.h"
#include "routing/route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/websocket_handshake.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/connection_scanner.h"
#include "server/connection/worker_connections.h"
#include "server/http1/http1_session_internal.h"
#include "server/http1/http1_session_state.h"
#include "server/server_options.h"
#include "transport/tcp/server_socket_stream.h"

namespace ruvia::detail {
namespace {

task<http1_session_request_completion> dispatch_http1_body_route(http1_route_dispatch d, std::size_t head_bytes, const route_resolution& route_resolution_value, protocol_byte_limit body_limit, std::string_view request_bytes) {
    const auto body_and_pipeline = http_body_and_pipeline(head_bytes, request_bytes);

    std::exception_ptr exception;
    http1_request_body_route_state body_state;
    if (const auto setup_failure = try_prepare_http1_request_body_route(body_state, d, body_limit, body_and_pipeline)) {
        co_return co_await complete_failed_http_route(d.scanner_entry_, setup_failure, d.parsed_, d.routes_, d.base_route_services_, d.response_);
    }
    const auto services = body_state.with_body(d.base_route_services_);
    try {
        co_await d.routes_.dispatch_buffered_response(d.parsed_.request(), route_resolution_value, document_root_binding::none(), services, static_file_selection_mode::identity_only, d.response_);
    } catch (...) {
        exception = std::current_exception();
    }

    if (exception != nullptr) {
        co_return co_await complete_failed_http_route(d.scanner_entry_, exception, d.parsed_, d.routes_, services, d.response_);
    }

    co_return complete_successful_http_body_route(d.scanner_entry_, d.response_, d.parsed_.connection_plan(), d.request_sequence_, request_bytes.size(), body_state.reader());
}

template <typename result_type, typename transport_type, typename make_transport_type>
[[nodiscard]] task<result_type> commit_http1_websocket_upgrade(http1_route_dispatch& dispatch, http_response_tail& tail, context& context_value, const websocket_route_endpoint& endpoint, std::span<const http_header_view> response_headers, make_transport_type make_transport, bool* websocket_rejected = nullptr) {
    if constexpr (!std::is_same_v<result_type, websocket_upgrade_commit<transport_type>>) {
        const auto validation = validate_http1_websocket_handshake(dispatch.parsed_.request(), dispatch.parsed_.body_plan(), endpoint.handshake_validation());
        if (!validation) {
            if (websocket_rejected != nullptr) {
                *websocket_rejected = true;
            }
            co_return tl::unexpected(co_await reject_request_stream_websocket(context_value, validation.error(), tail));
        }
    }
    const auto handshake = prepare_http1_websocket_handshake(dispatch.parsed_.request(), {
                                                                                             .supported_subprotocols_ = endpoint.subprotocols(),
                                                                                             .response_headers_ = response_headers,
                                                                                             .deflate_ = endpoint.deflate(),
                                                                                         });
    context_access::commit_upgrade(context_value);
    if (const auto ec = co_await write_http1_upgrade_response_head(dispatch.stream_, dispatch.parsed_.body_plan().expectations(), http_status::switching_protocols, &handshake, dispatch.scanner_entry_); ec) {
        throw inbound_transport_error(ec, "WebSocket handshake write");
    }
    tail.record_access(dispatch.options_.access_log_, http_status::switching_protocols);
    co_return websocket_upgrade_commit<transport_type>(make_transport(), handshake.compression(), handshake.subprotocol());
}

template <typename concrete_stream_type>
struct http1_tunnel_upgrade_commit final {
    using transport_type = http_socket_tunnel_transport<concrete_stream_type>;

    http1_route_dispatch& dispatch_;
    concrete_stream_type& concrete_stream_;
    http_response_tail& tail_;
    tunnel_request_kind kind_;
    std::optional<tls_tunnel_output>& tls_output_;
    bool& websocket_rejected_;

    // An HTTP/1.1 Upgrade (a request stream's accept_tunnel()) becomes the
    // 101 head; CONNECT and CONNECT-UDP keep their own heads.
    [[nodiscard]] task<transport_type> operator()(context& context_value, http_response& head_response) const {
        const auto& request = dispatch_.parsed_.request();
        const auto plan = [&] {
            switch (kind_) {
                case tunnel_request_kind::protocol_upgrade:
                    return prepare_http1_upgrade_response_head(head_response, request);
                case tunnel_request_kind::connect_udp:
                    return prepare_http1_connect_udp_response_head(head_response);
                case tunnel_request_kind::extended_connect:
                case tunnel_request_kind::connect:
                    return prepare_http1_connect_response_head(head_response, request.protocol_version());
            }
            std::terminate();
        }();
        if (!plan) {
            throw make_http1_response_head_exception(plan.error());
        }
        http_response_head_buffer head;
        if (const auto appended = append_http1_response_head(head_response, head, *plan, detail::current_http_date_seconds()); !appended) {
            throw make_http1_response_head_exception(appended.error());
        }
        context_access::commit_upgrade(context_value);
        if (const auto ec = co_await write_http1_upgrade_response_head(dispatch_.stream_, dispatch_.parsed_.body_plan().expectations(), head_response.status(), head.view(), dispatch_.scanner_entry_); ec) {
            throw inbound_transport_error(ec, "CONNECT head write");
        }
        tail_.record_access(dispatch_.options_.access_log_, head_response.status());
        co_return make_transport();
    }

    [[nodiscard]] transport_type make_transport() const {
        if constexpr (std::is_same_v<concrete_stream_type, server_tls_stream>) {
            tls_output_.emplace(*concrete_stream_.native_handle(), concrete_stream_.lowest_layer(), dispatch_.base_route_services_.worker(), dispatch_.base_route_services_.connection_lifecycle_value());
            tls_output_->start();
        }
        return transport_type(concrete_stream_, tls_output_ ? &*tls_output_ : nullptr, &dispatch_.scanner_entry_);
    }

    [[nodiscard]] task<websocket_upgrade_attempt<transport_type>> accept_websocket(context& context_value, const websocket_route_endpoint& endpoint, std::span<const http_header_view> headers) const {
        return commit_http1_websocket_upgrade<websocket_upgrade_attempt<transport_type>, transport_type>(
            dispatch_,
            tail_,
            context_value,
            endpoint,
            headers,
            [self = *this]() {
            return self.make_transport();
        },
            &websocket_rejected_);
    }
};

template <typename concrete_stream_type>
[[nodiscard]] task<std::optional<http_response>> start_http1_tunnel_upgrade(http1_route_dispatch& d, concrete_stream_type& concrete_stream, http_response_tail& tail, const resolved_route& resolved, tunnel_request_kind kind, std::string_view pending, std::optional<tls_tunnel_output>& tls_output, bool& websocket_rejected) {
    const http1_tunnel_upgrade_commit<concrete_stream_type> commit{
        .dispatch_ = d,
        .concrete_stream_ = concrete_stream,
        .tail_ = tail,
        .kind_ = kind,
        .tls_output_ = tls_output,
        .websocket_rejected_ = websocket_rejected,
    };
    auto commit_websocket = [commit](context& context_value, const websocket_route_endpoint& endpoint, std::span<const http_header_view> headers) {
        return commit.accept_websocket(context_value, endpoint, headers);
    };
    return execute_tunnel_upgrade_session<http_socket_tunnel_transport<concrete_stream_type>>(d.routes_, d.parsed_.request(), resolved, d.base_route_services_, d.options_, d.scanner_entry_, d.inbound_buffers_, kind, pending, commit, std::move(commit_websocket));
}

[[nodiscard]] task<std::optional<http1_session_request_completion>> dispatch_http_tunnel_route(http1_route_dispatch d, http_response_tail& tail, const resolved_route& resolved, tunnel_request_kind kind, std::size_t request_head_bytes, std::string_view pending) {
    // HTTP/1 framing adds one rule: a tunnel cannot carry request content.
    if (d.parsed_.body_plan().framing().requires_consumption()) {
        // A generated rejection does not inherit the negotiated coding promise.
        tail.disable_response_coding();
        d.response_ = co_await d.routes_.respond_error(d.parsed_.request(), http_error_view{.status_ = http_status::bad_request, .message_ = "CONNECT route does not accept HTTP request content"}, d.base_route_services_);
        co_return close_with_framework_response(d.response_, d.parsed_.connection_plan());
    }
    // The pending bytes remain owned by the HTTP input budget until acceptance
    // hands them to the tunnel. A refusal uses the ordinary framed sink; its
    // peer monitor starts only when that refusal is actually committed.
    http1_request_body_route_state body_state;
    if (const auto setup_failure = try_prepare_http1_request_body_route(body_state, d, protocol_byte_limit::unlimited(), pending)) {
        std::rethrow_exception(setup_failure);
    }
    stop_source peer_stop;
    const stop_group request_stop{d.base_route_services_.stop_token(), peer_stop.token()};
    const auto request_stop_token = request_stop.token();
    d.base_route_services_.io().bind_stop_token(request_stop_token, peer_stop);
    http_response_head_buffer refusal_head;
    const auto refusal_plan = plan_http1_response_stream(d.parsed_, http1_close_policy::close_after_response, http1_request_body_consumption::complete);
    response_stream_sink refusal_sink(d.stream_, *d.options_.codecs_, refusal_head, d.scanner_entry_, d.base_route_services_.worker(), tail.cors(d.options_), refusal_plan, refusal_plan, body_state.reader(), *tail.coding_policy().selection(), d.options_.compression(), peer_stop, d.request_pipelined_, tail.send_tracker());
    auto refusal_writer = make_response_stream_channel(refusal_sink, tail, d.options_, d.routes_);
    if (is_request_stream_tunnel_route(resolved.route())) {
        d.base_route_services_.bind_response_stream(refusal_writer);
    }
    std::optional<tls_tunnel_output> tls_output;
    bool websocket_rejected = false;
    // The TLS output pump must be stopped and joined on every exit, including
    // a handler failure that execute_tunnel_upgrade_session surfaces.
    std::optional<http_response> buffered;
    std::exception_ptr failure;
    try {
        auto upgrade_task = d.stream_.is_tls() ? start_http1_tunnel_upgrade<server_tls_stream>(d, d.stream_.tls(), tail, resolved, kind, pending, tls_output, websocket_rejected) : start_http1_tunnel_upgrade<inbound_socket_stream>(d, d.stream_.plain(), tail, resolved, kind, pending, tls_output, websocket_rejected);
        buffered = co_await std::move(upgrade_task);
    } catch (...) {
        failure = std::current_exception();
    }
    refusal_sink.retire_peer_monitor();
    if (refusal_sink.peer_eof_monitoring()) {
        try {
            co_await refusal_sink.join_peer_monitor();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
    }
    if (tls_output) {
        if (failure) {
            tls_output->abort();
        }
        co_await tls_output->join();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    if (refusal_sink.committed()) {
        co_return http1_session_request_completion::make_committed_stream(refusal_sink.connection_plan().require_close(), committed_response_stream_status(refusal_sink), 0);
    }
    if (buffered) {
        d.response_ = std::move(*buffered);
        // RFC 9110 §7.8: when a request stream ignores an HTTP/1.1 Upgrade
        // header on a non-CONNECT request (no body, no rejected WebSocket
        // handshake) and answers with a normal buffered response, keep-alive
        // continues under the request's connection plan.
        if (is_request_stream_tunnel_route(resolved.route()) && d.parsed_.request().known_method() != http_known_method::connect && !websocket_rejected) {
            co_return finalize_buffered_route_response(d.response_, d.parsed_.connection_plan(), d.request_sequence_, request_head_bytes);
        }
        co_return finalize_closing_route_response(d.response_, d.parsed_.connection_plan());
    }
    co_return std::nullopt;
}

// A rejected upgrade returns the exact HTTP/1 request completion that the
// session must write and clean up. A successful upgrade is access-logged
// through `tail` once its handshake reaches the transport, then transfers
// transport ownership to the websocket session, so no HTTP request completion
// remains.
template <typename concrete_stream_type>
struct http1_websocket_upgrade_commit final {
    http1_route_dispatch& dispatch_;
    concrete_stream_type& concrete_stream_;
    http_response_tail& tail_;
    const websocket_route_endpoint& websocket_endpoint_;

    [[nodiscard]] task<websocket_upgrade_commit<concrete_stream_type>> operator()(context& context_value, std::span<const http_header_view> response_headers_value) const {
        return commit_http1_websocket_upgrade<websocket_upgrade_commit<concrete_stream_type>, concrete_stream_type>(dispatch_, tail_, context_value, websocket_endpoint_, response_headers_value, [&stream = concrete_stream_]() noexcept -> concrete_stream_type& {
            return stream;
        });
    }
};

template <typename concrete_stream_type>
[[nodiscard]] task<std::optional<http_response>> start_http1_websocket_upgrade(http1_route_dispatch& d, concrete_stream_type& concrete_stream, http_response_tail& tail, const resolved_route& resolved, const websocket_route_endpoint& websocket_endpoint, std::string_view pending_frames) {
    return execute_websocket_upgrade_session<concrete_stream_type>(d.routes_, d.parsed_.request(), resolved, d.base_route_services_, d.options_, d.scanner_entry_, d.inbound_buffers_, pending_frames,
        http1_websocket_upgrade_commit<concrete_stream_type>{
            .dispatch_ = d,
            .concrete_stream_ = concrete_stream,
            .tail_ = tail,
            .websocket_endpoint_ = websocket_endpoint,
        });
}

task<std::optional<http1_session_request_completion>> dispatch_http_websocket_route(http1_route_dispatch d, http_response_tail& tail, const resolved_route& resolved, std::string_view pending_frames) {
    const auto& websocket_endpoint = *resolved.route().endpoint().websocket();
    const auto handshake_validation = validate_http1_websocket_handshake(d.parsed_.request(), d.parsed_.body_plan(), websocket_endpoint.handshake_validation());
    if (!handshake_validation) {
        d.response_ = co_await respond_websocket_handshake_failure(d.routes_, d.parsed_.request(), handshake_validation.error(), d.base_route_services_, tail);
        co_return close_with_framework_response(d.response_, d.parsed_.connection_plan());
    }
    auto upgrade_task = d.stream_.is_tls() ? start_http1_websocket_upgrade<server_tls_stream>(d, d.stream_.tls(), tail, resolved, websocket_endpoint, pending_frames) : start_http1_websocket_upgrade<inbound_socket_stream>(d, d.stream_.plain(), tail, resolved, websocket_endpoint, pending_frames);
    auto buffered = co_await std::move(upgrade_task);
    if (buffered) {
        d.response_ = std::move(*buffered);
        co_return finalize_closing_route_response(d.response_, d.parsed_.connection_plan());
    }
    co_return std::nullopt;
}

// RFC 9112 §3.2.2: an absolute-form target's authority is the request's host,
// and an HTTP/1.0 request may carry it without any Host field.
[[nodiscard]] std::string_view auto_https_redirect_authority(const http_request& request) noexcept {
    if (!request.authority().empty()) {
        return request.authority();
    }
    return request.header("Host").value_or(std::string_view{});
}

http_response make_auto_https_redirect_response(const http_request& request, std::uint16_t https_port) {
    http_response response;
    response.status(ruvia::http_status::permanent_redirect);

    const auto authority = parse_http_authority(auto_https_redirect_authority(request));
    const auto host = authority ? authority->host() : std::string_view{};
    auto path = request.path();
    if (path.empty() || path.front() != '/') {
        path = "/";
    }

    // The raw target retains the distinction between an absent query and an
    // empty query ("/x" versus "/x?"); query_string() alone cannot express it.
    const bool has_query = (request.target().find('?') != std::string_view::npos);
    const auto query = request.query_string();
    std::array<char, max_decimal_size> port_buffer{};
    const auto port_digits = https_port == 443 ? std::string_view{} : format_decimal(port_buffer, https_port);
    static constexpr std::string_view scheme_prefix = "https://";
    const std::size_t total_size = scheme_prefix.size() + host.size() + (port_digits.empty() ? 0U : 1U + port_digits.size()) + path.size() + (has_query ? 1U + query.size() : 0U);
    std::string location;
    location.reserve(total_size);
    location.append(scheme_prefix);
    location.append(host);
    if (!port_digits.empty()) {
        location.push_back(':');
        location.append(port_digits);
    }
    location.append(path);
    if (has_query) {
        location.push_back('?');
        location.append(query);
    }
    response.header("Location", location);
    // The Location is derived from the request's Host header, so this redirect
    // varies by Host. Mark it private so a shared cache never stores one Host's
    // redirect and serves it for another (a Host-header cache-poisoning open
    // redirect); a browser still caches it per-origin, keeping the HTTPS memory.
    response.header("Cache-Control", "private");
    return response;
}

[[nodiscard]] std::optional<http_request_body_failure> content_length_limit_failure(const http1_request_body_plan& body_plan, protocol_byte_limit limit) noexcept {
    const auto& framing = body_plan.framing();
    return framing.kind() != http1_framing_kind::known_length ? std::nullopt : http_request_body_size_failure(static_cast<std::size_t>(framing.content_length()), limit);
}

// Whether a pipelined request can be served while earlier responses wait in
// the connection's output: its handling neither reads the socket (no request
// content, hence no 100 Continue) nor writes to it ahead of its own buffered
// response (no stream, tunnel or upgrade). Interim heads flush the output
// themselves.
[[nodiscard]] bool http1_request_follows_held_output(const http1_server_request_parser& parsed_value, const route_resolution& resolution) noexcept {
    if (parsed_value.body_plan().framing().requires_consumption()) {
        return false;
    }
    const auto* resolved = resolution.resolved();
    if (resolved == nullptr) {
        return true;
    }
    return resolved->route().endpoint().buffered() != nullptr;
}

// How a failed request-head read closes. A clean peer end (FIN, or TLS
// close_notify), or a timeout that the scanner signalled by cancelling the
// read, ends a connection that owes no response: TLS answers with
// close_notify. Any other failure closes at once.
[[nodiscard]] http_connection_close http1_request_head_read_close(const std::error_code& error, const connection_scanner::entry& scanner_entry) noexcept {
    return error == asio::error::eof || scanner_entry.close_requested() ? http_connection_close::notify : http_connection_close::abort;
}

[[nodiscard]] http1_route_dispatch make_http1_route_dispatch(http1_connection_session& session, const http1_server_request_parser& parsed_value, const context_services& services, http_response_tail& tail, const route_table& routes_value, const http_server_options& options, http_response& response, bool request_pipelined) {
    return http1_route_dispatch{
        .stream_ = session.stream_,
        .scanner_entry_ = session.scanner_entry_,
        .parsed_ = parsed_value,
        .tail_ = tail,
        .routes_ = routes_value,
        .base_route_services_ = services,
        .options_ = options,
        .response_ = response,
        .request_sequence_ = session.request_sequence_,
        .inbound_buffers_ = session.inbound_buffers_,
        .request_pipelined_ = request_pipelined,
    };
}

using http1_unbuffered_dispatch_outcome = std::variant<http1_session_request_completion, http_connection_close>;

[[nodiscard]] task<http1_unbuffered_dispatch_outcome> dispatch_http1_unbuffered_request(http1_connection_session& session, connection_work_set& work_set, const route_table& routes_value, const http_server_options& options, const http_request_admission& admission, const context_services& services, http_response_tail& tail, http_response& response, std::string_view buffer_view, std::size_t request_head_bytes, bool request_pipelined) {
    const auto& parsed_value = work_set.parsed_;
    const auto* resolved = admission.resolved();
    if (resolved == nullptr) {
        co_await routes_value.dispatch_buffered_response(parsed_value.request(), work_set.route_resolution_, options.document_root_.binding(), services, admission.static_file_mode(), response);
        // An unresolved request never reads its body, whether the shared Web
        // dispatch selected a document-root file, 404, 405, or OPTIONS response.
        auto completion = finalize_unread_body_response(response, parsed_value, request_head_bytes, buffer_view, session.request_sequence_, admission.body_limit());
        session.scanner_entry_.touch();
        co_return std::move(completion);
    }

    auto route_dispatch = make_http1_route_dispatch(session, parsed_value, services, tail, routes_value, options, response, request_pipelined);
    const auto endpoint_kind = admission.endpoint();
    if (endpoint_kind == http_request_endpoint::tunnel || endpoint_kind == http_request_endpoint::websocket) {
        const auto pending = buffer_view.substr(request_head_bytes);
        auto completion = endpoint_kind == http_request_endpoint::tunnel ? co_await dispatch_http_tunnel_route(std::move(route_dispatch), tail, *resolved, admission.tunnel_kind(), request_head_bytes, pending) : co_await dispatch_http_websocket_route(std::move(route_dispatch), tail, *resolved, pending);
        if (!completion) {
            co_return endpoint_kind == http_request_endpoint::websocket&& session.stream_.raw_socket().is_open() ? http_connection_close::linger : http_connection_close::abort;
        }
        co_return std::move(*completion);
    }
    if (endpoint_kind == http_request_endpoint::response_stream) {
        auto completion = co_await dispatch_http_response_stream_route(std::move(route_dispatch), work_set.response_head_, request_head_bytes, *resolved, buffer_view, admission.body_limit());
        // The stream serialized its own head into the (then empty) output
        // buffer; it is not response output to keep.
        work_set.response_head_.reset();
        co_return std::move(completion);
    }
    co_return co_await dispatch_http1_body_route(std::move(route_dispatch), request_head_bytes, work_set.route_resolution_, admission.body_limit(), buffer_view);
}

[[nodiscard]] task<http1_session_request_completion> recover_http1_request_failure(http1_connection_session& session, connection_work_set& work_set, const route_table& routes_value, const context_services& services, http_response_tail& tail, protocol_byte_limit body_limit, const std::optional<http_request_rejection>& request_rejection, std::optional<http1_session_request_completion>& request_completion, std::size_t request_head_bytes, http_response& response) {
    if (request_rejection) {
        tail.disable_response_coding();
        response = co_await respond_http_request_rejection(routes_value, work_set.parsed_.request(), *request_rejection, services);
        request_completion.emplace(request_rejection->rate_limit() != nullptr && request_head_bytes != 0 ? finalize_unread_body_response(response, work_set.parsed_, request_head_bytes, work_set.read_buffer_.pending(), session.request_sequence_, body_limit) : close_with_framework_response(response, work_set.parsed_.connection_plan()));
    }
    if (!request_completion) {
        throw std::logic_error("HTTP/1 request dispatch returned no terminal completion");
    }
    if (const auto* rejected = request_completion->rejected_final_response()) {
        tail.disable_response_coding();
        co_return co_await complete_failed_http_route(session.scanner_entry_, std::make_exception_ptr(rejected->exception()), work_set.parsed_, tail.effective_routes(routes_value), tail.effective_services(services), response);
    }
    co_return std::move(*request_completion);
}

struct fast_http1_buffered_write final {
    http1_response_head_plan plan_;
    http1_response_write_start start_;
};

struct http1_head_failure final {
    std::exception_ptr exception_{};
    std::optional<http_error_view> error_{};

    [[nodiscard]] explicit operator bool() const noexcept {
        return exception_ != nullptr || error_.has_value();
    }
};

struct slow_http1_buffered_write final {
    std::optional<http_response_preparation> preparation_{};
    http1_head_failure head_failure_{};
};

[[nodiscard]] std::variant<fast_http1_buffered_write, slow_http1_buffered_write> prepare_http1_buffered_response_write(connection_work_set& work_set, const http_server_options& options, const http_server_worker_state& worker_state, const context_services& services, const http_response_tail& tail, http_response& response, const http1_session_request_completion& request_completion, const http1_request_connection_plan& connection_plan, bool plain_tcp) {
    if (response.has_segmented_body()) {
        return slow_http1_buffered_write{};
    }
    auto preparation = tail.prepare(response, options, services.worker());
    const auto* ready = preparation.ready();
    if (ready == nullptr || ready->recovered_) {
        return slow_http1_buffered_write{.preparation_ = std::move(preparation)};
    }
    const auto planned_response = plan_http1_buffered_response_head(ready->write_plan_, connection_plan);
    const auto* const compaction = request_completion.buffer_completion().compaction();
    const bool next_request_buffered = connection_plan.close_policy() == http1_close_policy::allow_reuse && compaction != nullptr && compaction->consumed_bytes() < work_set.read_buffer_.pending().size() && http_server_worker_running(worker_state);
    std::optional<http1_response_write_start> started_write;
    if (auto head_failure = try_start_buffered_response_write(work_set.response_head_, response, planned_response, next_request_buffered, started_write, !plain_tcp)) {
        return slow_http1_buffered_write{.head_failure_ = {.exception_ = std::move(head_failure)}};
    }
    return fast_http1_buffered_write{
        .plan_ = planned_response,
        .start_ = *started_write,
    };
}

void defer_held_http1_response(http_response_tail& tail, const access_log_sink& access_log, http1_deferred_access_log& deferred_access, connection_scanner::entry& scanner_entry, const http1_response_head_plan& plan, const http1_response_write_start& start) {
    // Logged once the write that carries its head commits it.
    tail.defer_access(access_log, deferred_access, start.head_bytes_, plan.body_plan().response_status());
    scanner_entry.set_phase(connection_scanner::phase::idle);
}

[[nodiscard]] bool start_http1_response_output(http1_response_output& response_output, std::string_view body, const http1_request_connection_plan& connection_plan, const stop_token& stop_token_value) noexcept {
    return response_output.start(body, connection_plan.close_policy() == http1_close_policy::close_after_response && !stop_token_value.stop_requested());
}

[[nodiscard]] bool finish_http1_buffered_write(http_response_tail& tail, const access_log_sink& access_log, connection_scanner::entry& scanner_entry, http1_buffered_response_write_result write_result) noexcept {
    scanner_entry.set_phase(connection_scanner::phase::idle);
    tail.send_tracker().finish(!write_result.error_);
    if (const auto committed_status = write_result.committed_status_) {
        tail.record_access(access_log, *committed_status);
    }
    return write_result.committed_status_.has_value() && !write_result.error_;
}

[[nodiscard]] bool complete_http1_response_output(http1_response_output& response_output, http_response_tail& tail, const access_log_sink& access_log, connection_scanner::entry& scanner_entry, const http1_response_head_plan& plan, std::size_t head_bytes) noexcept {
    const auto written = response_output.complete();
    if (written.bytes_ > head_bytes) {
        tail.send_tracker().written(written.bytes_ - head_bytes);
    }
    return finish_http1_buffered_write(tail, access_log, scanner_entry, classify_http1_buffered_response_write(plan, head_bytes, written.error_, written.bytes_));
}

// Handles buffered responses that require asynchronous preparation (offloaded
// compression or 406/500 error recovery), file I/O or head-serialization error recovery.
[[nodiscard]] task<bool> write_slow_http1_buffered_response(http1_connection_session& session, connection_work_set& work_set, const route_table& routes_value, const http_server_options& options, const http_server_worker_state& worker_state, const stop_token& stop_token_value, http1_response_output& response_output, const context_services& services, http_response_tail& tail, slow_http1_buffered_write slow_write, http_response& response, std::optional<http1_session_request_completion>& request_completion, http1_request_connection_plan& connection_plan) {
    auto& stream = session.stream_;
    auto& scanner_entry = session.scanner_entry_;
    auto& response_head = work_set.response_head_;
    const bool plain_tcp = !stream.is_tls();

    std::optional<http1_response_head_plan> planned_response;
    std::optional<http1_response_write_start> started_write;
    bool file_response = false;
    bool head_failure_recovered = false;
    std::optional<http1_file_response_body> file_body;
    for (;;) {
        http1_head_failure head_failure;
        if (slow_write.head_failure_) {
            head_failure = std::exchange(slow_write.head_failure_, http1_head_failure{});
        } else {
            const auto preparation = slow_write.preparation_ ? std::move(*std::exchange(slow_write.preparation_, std::nullopt)) : tail.prepare(response, options, services.worker());
            const auto* ready = preparation.ready();
            const auto prepared = ready != nullptr ? *ready : co_await tail.finish_prepare(preparation, response, options, routes_value, services);
            if (prepared.recovered_) {
                const auto committed = commit_http1_final_response(response, connection_plan);
                if (!committed) {
                    throw make_http1_response_head_exception(committed.error());
                }
                connection_plan = *committed;
                request_completion.emplace(std::move(*request_completion).with_buffered_connection_plan(connection_plan));
                connection_plan = request_completion->connection_plan();
            }
            planned_response.emplace(plan_http1_buffered_response_head(prepared.write_plan_, connection_plan));
            file_response = response.has_segmented_body();
            if (file_response && !response_output.empty()) {
                if (co_await response_output.flush()) {
                    co_return false;
                }
            }
            const auto* const compaction = request_completion->buffer_completion().compaction();
            const bool next_request_buffered = connection_plan.close_policy() == http1_close_policy::allow_reuse && compaction != nullptr && compaction->consumed_bytes() < work_set.read_buffer_.pending().size() && http_server_worker_running(worker_state);
            head_failure.exception_ = try_start_buffered_response_write(response_head, response, *planned_response, next_request_buffered, started_write, !plain_tcp);
            if (!head_failure && file_response) {
                file_body.emplace(response, session.file_output_, !plain_tcp, tail.send_tracker());
                if (!(co_await file_body->start(*planned_response))) {
                    const auto& file_failure = *file_body->failure();
                    options.connection_failure_.invoke(session.remote_address_, file_failure.fault());
                    head_failure.error_ = file_failure.response_error();
                    file_body.reset();
                    response_head.reset();
                }
            }
            if (!head_failure) {
                break;
            }
        }
        if (head_failure_recovered) {
            if (head_failure.exception_ != nullptr) {
                std::rethrow_exception(head_failure.exception_);
            }
            const auto code_token = head_failure.error_->code() == "file_read_unavailable" ? static_text{"file_read_unavailable"} : (head_failure.error_->code() == "file_read_failed" ? static_text{"file_read_failed"} : static_text{"http_error"});
            throw http_protocol_error(head_failure.error_->status(), code_token, head_failure.error_->message());
        }
        if (co_await response_output.flush()) {
            co_return false;
        }
        tail.disable_response_coding();
        if (head_failure.exception_ != nullptr) {
            request_completion.emplace(co_await complete_failed_http_route(scanner_entry, head_failure.exception_, work_set.parsed_, tail.effective_routes(routes_value), tail.effective_services(services), response));
        } else {
            response = co_await tail.effective_routes(routes_value).respond_error(work_set.parsed_.request(), *head_failure.error_, tail.effective_services(services));
            scanner_entry.touch();
            request_completion.emplace(close_with_framework_response(response, work_set.parsed_.connection_plan()));
        }
        connection_plan = request_completion->connection_plan();
        head_failure_recovered = true;
    }

    const auto& response_plan = *planned_response;
    const auto& write_start = *started_write;
    tail.send_tracker().sending(response_plan.send_body() ? response_plan.framing().content_length() : 0);
    if (write_start.held_) {
        defer_held_http1_response(tail, options.access_log_, work_set.deferred_access_, scanner_entry, response_plan, write_start);
        co_return true;
    }
    if (file_response) {
        scanner_entry.set_phase(connection_scanner::phase::writing);
        const auto write_result = co_await file_body->finish(stream, response_head, response_plan, write_start, scanner_entry);
        response_head.reset();
        if (const auto* file_failure = file_body->failure()) {
            options.connection_failure_.invoke(session.remote_address_, file_failure->fault());
        }
        co_return finish_http1_buffered_write(tail, options.access_log_, scanner_entry, write_result);
    }
    if (!start_http1_response_output(response_output, write_start.body_, connection_plan, stop_token_value)) {
        const auto waiting = tail.send_tracker().backpressure();
        const auto completion = co_await response_output.async_write_remaining();
        response_output.finish(completion.code(), completion.value());
    }
    co_return complete_http1_response_output(response_output, tail, options.access_log_, scanner_entry, response_plan, write_start.head_bytes_);
}

struct http1_request_header_lifetime final {
    http1_server_request_parser& parsed_;
    ~http1_request_header_lifetime() {
        parsed_.reset();
    }
};

[[nodiscard]] bool seed_http1_read_buffer(connection_read_buffer& read_buffer, server_byte_stream& stream, std::string_view initial_input, bool plain_tcp) {
    try {
        read_buffer.assign_initial(initial_input);
    } catch (const inbound_buffer_limit_error&) {
        return true;
    }
    if (initial_input.size() == idle_resident_read_bytes) {
        auto prepare = [&]() noexcept {
            return read_buffer.prepare_spare();
        };
        auto commit = [&](std::size_t extra_bytes) noexcept {
            read_buffer.commit_read(extra_bytes);
        };
        if (plain_tcp) {
            (void)stream.drain_non_blocking_into(prepare, commit);
        } else {
            (void)stream.drain_buffered_into(prepare, commit);
        }
    }
    return false;
}

[[nodiscard]] http_request_admission admit_http1_request_head(http1_server_request_parser& parsed_value, const route_resolution& route_resolution_value, const http_request_admission_policy& admission_policy, http_response_tail& tail, context_services& request_services, context_request_transport& request_transport, connection_scanner::entry& scanner_entry) {
    // Reset phase so request_header_timeout stops counting against dispatch
    // time. Body readers will set reading_payload on their own; upgraded
    // sessions enter long_lived; a response stream's sink times its own
    // writes; the buffered write path sets writing before responding.
    // Until one of those transitions, idle_timeout governs as the
    // deadman switch for hung handlers.
    scanner_entry.set_phase(connection_scanner::phase::idle);
    const auto expectation_plan = parsed_value.body_plan().expectation_plan(http_unsupported_expectation_policy::reject);
    request_body_state initial_body;
    const auto& request_framing = parsed_value.body_plan().framing();
    if (request_framing.kind() == http1_framing_kind::known_length) {
        initial_body.framing_ = request_body_framing::known_length;
        initial_body.content_length_ = static_cast<std::size_t>(request_framing.content_length());
    } else if (request_framing.kind() == http1_framing_kind::chunked) {
        initial_body.framing_ = request_body_framing::chunked;
    }
    request_transport.body_state_ = initial_body;
    return tail.admit(
        {
            .resolution_ = route_resolution_value,
            .expectation_ = &expectation_plan,
        },
        admission_policy, request_services);
}

void evaluate_http1_auto_https_redirect(const http1_server_request_parser& parsed_value, const http_request_admission& admission, const http_response_tail& tail, std::uint16_t https_port, http_response& response, std::optional<http1_session_request_completion>& request_completion, std::optional<http_request_rejection>& request_rejection, connection_scanner::entry& scanner_entry) {
    if (admission.endpoint() == http_request_endpoint::rejection) {
        request_rejection = *admission.rejection();
        return;
    }
    if (auto_https_redirect_authority(parsed_value.request()).empty()) {
        request_rejection = http_request_rejection::error(ruvia::http_status::bad_request, {}, "missing Host header");
        return;
    }
    response = make_auto_https_redirect_response(parsed_value.request(), https_port);
    if (http_response_needs_not_acceptable(tail.coding_policy(), parsed_value.request(), response)) {
        static constexpr auto not_acceptable = http_not_acceptable_coding_error();
        request_rejection = http_request_rejection::error(not_acceptable.status_, static_text{not_acceptable.code_.view()}, not_acceptable.message_.view());
        return;
    }
    request_completion.emplace(close_with_framework_response(response, parsed_value.connection_plan()));
    scanner_entry.touch();
}

// Cold path: only entered when the first read did not contain a complete HTTP/1 request head.
[[nodiscard]] task<std::optional<http_connection_close>> read_more_http1_head_bytes(connection_read_buffer& read_buffer, server_byte_stream& stream, const http_server_worker_state& state_value, const http1_request_sequence& request_sequence, connection_scanner::entry& scanner_entry, std::optional<http_request_rejection>& request_rejection) {
    // With no bytes buffered, the outer session waits in its resident landing
    // pad. Here a partial request is waiting for its head. Either way no
    // request is admitted yet, and a stopping worker starts no read for one.
    if (!http_server_worker_running(state_value) || request_sequence.request_input_ended()) {
        co_return http_connection_close::notify;
    }
    scanner_entry.read_request_head(connection_scanner::phase::reading_initial);
    std::span<char> read_space;
    try {
        read_space = read_buffer.prepare_read();
    } catch (const inbound_buffer_limit_error&) {
        request_rejection = http_request_rejection::error(make_http_protocol_error(http_request_body_failure::buffer_limit));
        co_return std::nullopt;
    }
    if (read_space.empty()) {
        // The buffer only fills at max_http_header_bytes, where parse() has
        // already classified and rejected the head.
        throw std::logic_error("HTTP/1 request head filled the read buffer unrejected");
    }
    auto read_completion = co_await stream.read_some(read_space);
    if (const auto ec = read_completion.code()) {
        co_return http1_request_head_read_close(ec, scanner_entry);
    }
    read_buffer.commit_read(read_completion.value());
    scanner_entry.touch();
    co_return std::nullopt;
}

// Returns true when another request is already buffered (or input-limited) and
// should stay in the active serve_requests loop; false to return to idle wait.
[[nodiscard]] bool prepare_next_http1_request_buffer(connection_read_buffer& read_buffer, http1_session_request_completion& request_completion, server_byte_stream& stream, const http1_request_sequence& request_sequence, connection_scanner::entry& scanner_entry, bool& input_limited, bool& request_pipelined) {
    try {
        read_buffer.complete_request(request_completion.buffer_completion());
    } catch (const inbound_buffer_limit_error&) {
        // The prior response was already delivered. Reject the next request
        // rather than parsing an incomplete pipeline.
        input_limited = true;
        return true;
    }
    if (read_buffer.empty()) {
        if (!request_sequence.request_input_ended()) {
            const auto drained = stream.drain_buffered_into([&] {
                return read_buffer.prepare_spare();
            }, [&](std::size_t extra_bytes) noexcept {
                read_buffer.commit_read(extra_bytes);
            });
            if (drained != 0) {
                scanner_entry.touch();
                request_pipelined = false;
                return true;
            }
        }
        return false;
    }
    read_buffer.trim();
    request_pipelined = true;
    return true;
}

}  // namespace

task<http_connection_close> worker_connections::run_stream(http_server_session_config& listener_value, server_byte_stream& stream, tcp_socket_type& socket, connection_context_services base_connection_services) {
    // Resident connection identity (held for the whole connection): the scanner
    // entry, the keep-alive request sequence, the remote address, and the
    // inbound buffer budget. Everything a request needs beyond that is held
    // only while the connection is actively serving and given back the moment
    // it goes idle, so an idle keep-alive connection holds none of it: the
    // heavy working set (read buffer, request arena, parse result, response
    // head) is allocated from the worker heap, and the request state lives in
    // the frame of serve_requests.
    connection_scanner::entry scanner_entry;
    scanner_entry.bind_lifecycle(base_connection_services.connection_lifecycle_value());
    connection_scanner::guard scanner_guard(scanner_, scanner_entry, connection_transport::tcp(socket));
    const auto admission_policy = http_request_admission_policy::server(options_);
    const response_file_io file_output{
        .worker_ = worker_,
        .stop_ = stop_token_,
        .timeout_ = options_.server_.write_timeout_,
    };
    inbound_buffer_account connection_buffers(*options_.inbound_budget_, options_.server_.max_inbound_buffer_bytes_per_connection_);
    const adopted_prefix_account_scope prefix_scope(stream, connection_buffers);
    base_connection_services.bind_inbound_buffers(connection_buffers);
    base_connection_services.bind_routes(routes_);
    http1_request_sequence request_sequence(options_.server_.max_requests_per_connection_, state_);
    http1_connection_session session{
        .listener_ = listener_value,
        .stream_ = stream,
        .scanner_entry_ = scanner_entry,
        .connection_services_ = base_connection_services,
        .inbound_buffers_ = connection_buffers,
        .request_sequence_ = request_sequence,
        .admission_policy_ = admission_policy,
        .file_output_ = file_output,
        .remote_address_ = base_connection_services.remote_address(),
    };
    // Connection-resident landing pad for the first bytes of a request that
    // arrives while the connection holds no work set (see the idle wait below).
    std::array<char, idle_resident_read_bytes> idle_read_buffer;

    if (!stream.is_tls()) {
        enable_plain_tcp_sync_write(socket);
    }
    for (;;) {
        if (!http_server_worker_running(state_)) {
            co_return http_connection_close::notify;
        }
        // Every request received before the peer ended its request direction
        // has been served; the transport only repeats that end.
        if (request_sequence.request_input_ended()) {
            co_return http_connection_close::notify;
        }
        // Idle wait for the next keep-alive request uses idle_timeout;
        // the connection's first request uses request_header_timeout.
        scanner_entry.read_request_head(session.served_keepalive_request_ ? connection_scanner::phase::idle : connection_scanner::phase::reading_initial);
        auto idle_completion = co_await stream.read_some(idle_read_buffer);
        const auto idle_ec = idle_completion.code();
        auto idle_bytes = idle_completion.value();
        // A clean peer end or timeout is answered as in the request read loop.
        if (idle_ec) {
            co_return http1_request_head_read_close(idle_ec, scanner_entry);
        }
        scanner_entry.touch();
#if defined(RUVIA_ENABLE_HTTP2)
        if (!stream.is_tls() && !session.served_keepalive_request_ && listener_value.redirect() == nullptr) {
            // Prior knowledge is decided in the landing pad before charging an
            // HTTP/1 head window. More preface bytes cannot outgrow this pad.
            static_assert(http2_client_preface.size() <= idle_resident_read_bytes);
            auto probe = probe_http2_cleartext_preface(std::string_view(idle_read_buffer.data(), idle_bytes));
            while (probe == http2_cleartext_preface_probe::need_input) {
                scanner_entry.read_request_head(connection_scanner::phase::reading_initial);
                const auto completion = co_await stream.read_some(std::span<char>(idle_read_buffer).subspan(idle_bytes, http2_client_preface.size() - idle_bytes));
                if (completion.code() || completion.value() == 0) {
                    co_return http_connection_close::abort;
                }
                idle_bytes += completion.value();
                scanner_entry.touch();
                probe = probe_http2_cleartext_preface(std::string_view(idle_read_buffer.data(), idle_bytes));
            }
            if (probe == http2_cleartext_preface_probe::complete_preface) {
                co_return co_await run_http2_sans_io_session(stream.plain(), routes_, http2_sans_io_session_context(std::move(base_connection_services), options_, scanner_entry), std::string_view(idle_read_buffer.data(), idle_bytes));
            }
            if (probe == http2_cleartext_preface_probe::drop_connection) {
                base_connection_services.set_connection_close_reason(connection_close_reason::protocol_error);
                co_return http_connection_close::abort;
            }
        }
#endif
        auto work_set = std::make_unique<connection_work_set>(connection_buffers, options_.server_.request_target_policy_);
        if (const auto close_mode = co_await serve_requests(session, *work_set, std::string_view(idle_read_buffer.data(), idle_bytes))) {
            co_return *close_mode;
        }
    }
}

// One frame per active period: a pipelined burst stays in it. With no input
// buffered, return no close mode so run_stream releases the work set and waits.
task<std::optional<http_connection_close>> worker_connections::serve_requests(http1_connection_session& session, connection_work_set& work_set, std::string_view initial_input) {
    auto& stream = session.stream_;
    auto& listener_value = session.listener_;
    auto& scanner_entry = session.scanner_entry_;
    auto& request_sequence = session.request_sequence_;
    const auto& routes_value = routes_;
    const auto& base_route_services = session.connection_services_;
    const auto& admission_policy = session.admission_policy_;
    const bool plain_tcp = !stream.is_tls();
    const auto* redirect = plain_tcp ? listener_value.redirect() : nullptr;
    auto& read_buffer = work_set.read_buffer_;
    auto& parsed_value = work_set.parsed_;
    auto& response_head = work_set.response_head_;
    auto& route_resolution_value = work_set.route_resolution_;
    // The first request of an active period arrived alone; every later one was
    // already (at least partly) buffered behind its predecessor: pipelined.
    bool request_pipelined = false;
    bool input_limited = seed_http1_read_buffer(read_buffer, stream, initial_input, plain_tcp);
    for (;;) {
        // Pipelined responses held back for one coalesced write. Bound to the
        // work set, which keeps any held output until it is written.
        http1_response_output response_output(stream, response_head, work_set.deferred_access_, options_.access_log_, base_route_services.get_connection_info().remote().address(), scanner_entry);

        // Work-set storage outlives this arena. Reset the parser for the next
        // request, releasing its descriptor block, on every exit (including
        // exceptions/cancellation) before the arena dies.
        const http1_request_header_lifetime header_lifetime{parsed_value};
        // The active request's first bytes have arrived, even if reserving
        // space to retain them failed.
        const auto request_start = options_.access_log_.callback_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        http_response_tail tail(parsed_value.request(), request_start);
        auto request_services = base_route_services.make_request_services();
        tail.bind_services(request_services);
        http_response response;
        http1_interim_response_sink interim_sink(stream, parsed_value.request(), response_output, scanner_entry, base_route_services.worker());
        context_request_transport request_transport{
            .channels_ = {.interim_output_ = &interim_sink.output()},
        };
        request_services.io().bind_request_transport(request_transport);
        auto body_limit = protocol_byte_limit::unlimited();
        std::optional<http1_session_request_completion> request_completion;
        // Rejections funnel through one co_await site after the read loop:
        // every co_await expression in a coroutine reserves its own frame
        // slots for the call's temporaries (GCC does not overlap them), so
        // inlining respond_error at each rejection site costs ~660 resident
        // bytes per site in every active connection's frame.
        std::optional<http_request_rejection> request_rejection;
        std::size_t request_head_bytes = 0;
        for (;;) {
            if (std::exchange(input_limited, false)) {
                request_rejection = http_request_rejection::error(make_http_protocol_error(http_request_body_failure::buffer_limit));
                break;
            }
            if (!read_buffer.empty()) {
                const auto buffer_view = read_buffer.pending();
                const auto head = parsed_value.parse(buffer_view);
                const bool head_ready = head.holds<decode_complete>();
                if (head_ready) {
                    request_head_bytes = head.consumed_bytes();
                    route_resolution_value = base_route_services.request_stream() ? resolve_request_stream_route(http1_request_stream_tunnel(parsed_value.request(), parsed_value.body_plan().framing().requires_consumption())) : routes_value.resolve(parsed_value.request());
                }
                if (!response_output.empty() && (!head_ready || !http1_request_follows_held_output(parsed_value, route_resolution_value))) {
                    if (co_await response_output.flush()) {
                        co_return http_connection_close::abort;
                    }
                    scanner_entry.set_phase(connection_scanner::phase::idle);
                }
                if (head_ready) {
                    base_route_services.note_connection_request();
                    const auto admission = admit_http1_request_head(parsed_value, route_resolution_value, admission_policy, tail, request_services, request_transport, scanner_entry);
                    body_limit = admission.body_limit();
                    if (redirect != nullptr) {
                        evaluate_http1_auto_https_redirect(parsed_value, admission, tail, redirect->https_port_, response, request_completion, request_rejection, scanner_entry);
                        break;
                    }
                    if (const auto* rejection = admission.rejection()) {
                        request_rejection = *rejection;
                        break;
                    }
                    if (const auto body_failure = content_length_limit_failure(parsed_value.body_plan(), body_limit)) {
                        request_rejection = http_request_rejection::error(make_http_protocol_error(*body_failure));
                        break;
                    }
                    const auto* resolved = admission.resolved();
                    const bool has_body = parsed_value.body_plan().framing().requires_consumption();
                    if (resolved == nullptr || admission.endpoint() != http_request_endpoint::buffered || has_body) {
                        auto outcome = co_await dispatch_http1_unbuffered_request(session, work_set, routes_value, options_, admission, request_services, tail, response, buffer_view, request_head_bytes, request_pipelined);
                        if (const auto* close_mode = std::get_if<http_connection_close>(&outcome)) {
                            co_return *close_mode;
                        }
                        request_completion.emplace(std::move(std::get<http1_session_request_completion>(outcome)));
                        break;
                    }
                    (void)co_await routes_value.dispatch_resolved_route(parsed_value.request(), *resolved, request_services, nullptr, response);
                    request_completion.emplace(finalize_buffered_route_response(response, parsed_value.connection_plan(), request_sequence, request_head_bytes));
                    break;
                }
                if (const auto* failure = head.get_if<http1_server_request_parse_failure>()) {
                    base_route_services.set_connection_close_reason(connection_close_reason::protocol_error);
                    if (plain_tcp && redirect == nullptr && ruvia::should_drop_invalid_cleartext_http1_input(buffer_view, failure->error())) {
                        co_return http_connection_close::abort;
                    }
                    request_rejection = http_request_rejection::error(make_http_protocol_error(failure->error()));
                    break;
                }
            }
            if (const auto close_mode = co_await read_more_http1_head_bytes(read_buffer, stream, state_, request_sequence, scanner_entry, request_rejection)) {
                co_return *close_mode;
            }
            if (request_rejection) {
                break;
            }
        }

        if (request_rejection || !request_completion || request_completion->rejected_final_response() != nullptr) [[unlikely]] {
            request_completion.emplace(co_await recover_http1_request_failure(session, work_set, routes_value, request_services, tail, body_limit, request_rejection, request_completion, request_head_bytes, response));
        }

        auto connection_plan = request_completion->connection_plan();
        if (request_completion->buffered_response() != nullptr) {
            if (options_.access_log_.callback_) {
                tail.send_tracker().begin();
            }
            auto write_step = prepare_http1_buffered_response_write(work_set, options_, state_, request_services, tail, response, *request_completion, connection_plan, plain_tcp);
            if (auto* slow = std::get_if<slow_http1_buffered_write>(&write_step)) {
                if (!co_await write_slow_http1_buffered_response(session, work_set, routes_value, options_, state_, stop_token_, response_output, request_services, tail, std::move(*slow), response, request_completion, connection_plan)) {
                    co_return http_connection_close::abort;
                }
            } else {
                const auto& fast = std::get<fast_http1_buffered_write>(write_step);
                tail.send_tracker().sending(fast.plan_.send_body() ? fast.plan_.framing().content_length() : 0);
                if (fast.start_.held_) {
                    defer_held_http1_response(tail, options_.access_log_, work_set.deferred_access_, scanner_entry, fast.plan_, fast.start_);
                } else {
                    if (!start_http1_response_output(response_output, fast.start_.body_, connection_plan, stop_token_)) {
                        const auto waiting = tail.send_tracker().backpressure();
                        const auto completion = co_await response_output.async_write_remaining();
                        response_output.finish(completion.code(), completion.value());
                    }
                    if (!complete_http1_response_output(response_output, tail, options_.access_log_, scanner_entry, fast.plan_, fast.start_.head_bytes_)) {
                        co_return http_connection_close::abort;
                    }
                }
            }
        } else if (const auto* committed = request_completion->committed_stream()) {
            scanner_entry.set_phase(connection_scanner::phase::idle);
            tail.send_tracker().finish(!committed->truncated());
            tail.record_access(options_.access_log_, committed->status());
            if (committed->truncated()) {
                co_return http_connection_close::abort;
            }
        } else {
            throw std::logic_error("HTTP/1 request completion has no wire alternative");
        }

        // A stopping worker ends the connection after the response.
        if (connection_plan.close_policy() == http1_close_policy::close_after_response || !http_server_worker_running(state_)) {
            co_return http_connection_close::linger;
        }
        // A request completed and the connection is being reused: the next
        // wait with no buffered bytes is a keepalive idle wait.
        session.served_keepalive_request_ = true;
        if (!prepare_next_http1_request_buffer(read_buffer, *request_completion, stream, request_sequence, scanner_entry, input_limited, request_pipelined)) {
            co_return std::nullopt;
        }
    }
}

}  // namespace ruvia::detail
