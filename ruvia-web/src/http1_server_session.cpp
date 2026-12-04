#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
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

#include "connection_lifecycle.h"
#include "connection_scanner.h"
#include "context_access.h"
#include "http1_session_internal.h"
#include "http1_session_state.h"
#include "http_exchange_dispatch.h"
#include "http_request_admission.h"
#include "http_tunnel_session.h"
#include "response_coding_policy.h"
#include "response_file.h"
#include "route_stream_dispatch.h"
#include "route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_content_negotiation.h"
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
#include "server_options.h"
#include "server_socket_stream.h"
#include "worker_connections.h"

namespace ruvia::detail {
namespace {

#if defined(RUVIA_ENABLE_HTTP2)
// Reads more of a cleartext connection's first bytes, which so far match the
// prior-knowledge client preface (RFC 9113 §3.4), under the request-header
// deadlines. Returns false when the read ends the connection. Once the preface
// is complete, the HTTP/1 connection hands its pending bytes to the HTTP/2
// session and returns its working memory first.
task<bool> read_more_cleartext_http2_preface(server_byte_stream& stream, connection_scanner::entry& scanner_entry, connection_read_buffer& read_buffer) {
    scanner_entry.read_request_head(connection_scanner::phase::reading_initial);
    const auto space = read_buffer.prepare_read();
    auto read_completion = co_await stream.read_some(space);
    if (read_completion.code()) {
        co_return false;
    }
    read_buffer.commit_read(read_completion.value());
    scanner_entry.touch();
    co_return true;
}
#endif

task<http1_session_request_completion> dispatch_http_stream_body_route(http1_route_dispatch d, std::size_t head_bytes, const route_resolution& route_resolution_value, protocol_byte_limit body_limit, std::string_view request_bytes, std::string& pipeline_stash) {
    const auto body_and_pipeline = http_body_and_pipeline(head_bytes, request_bytes);

    std::exception_ptr exception;
    std::optional<body_reader_binding<stream_body_reader>> body_reader;
    try {
        // The reader's buffers are inbound memory: they count against the
        // connection's and the worker's inbound budgets.
        body_reader.emplace(d.stream_, &d.inbound_buffers_, body_and_pipeline, d.parsed_.body_plan(), body_limit, d.scanner_entry_, *d.base_route_services_.interim_output(), d.base_route_services_.worker());
        auto services = d.base_route_services_;
        services.bind_streaming_request_body(body_reader->facade());
        services.bind_request_trailers(body_reader->reader().trailers());
        co_await d.routes_.dispatch_buffered_response(d.parsed_.request(), route_resolution_value, document_root_binding::none(), services, static_file_selection_mode::identity_only, d.response_);
    } catch (...) {
        exception = std::current_exception();
    }

    if (exception != nullptr) {
        auto exception_services = d.base_route_services_;
        if (body_reader) {
            exception_services.bind_streaming_request_body(body_reader->facade());
            exception_services.bind_request_trailers(body_reader->reader().trailers());
        }
        co_return co_await complete_failed_http_route(d.scanner_entry_, exception, d.parsed_, d.routes_, exception_services, d.response_);
    }

    co_return complete_successful_http_body_route(d.scanner_entry_, d.response_, d.parsed_.connection_plan(), d.request_sequence_, request_bytes.size(), pipeline_stash, body_reader->reader());
}

// Admission already validated a CONNECT-UDP head (`udp`). HTTP/1 framing adds
// one rule of its own: a CONNECT request cannot carry request content. A
// successful handshake is access-logged through `tail` once its head reaches
// the transport; a buffered answer is left to the session's ordinary tail.
[[nodiscard]] std::variant<http1_response_head_plan, http_response_head_error> prepare_http1_tunnel_response_head_plan(const http_response& head_response, http_protocol_version version, bool udp) {
    if (!udp) {
        return prepare_http1_connect_response_head(head_response, version);
    }
    return prepare_http1_connect_udp_response_head(head_response);
}

template <typename concrete_stream_type>
struct http1_tunnel_upgrade_commit final {
    using transport_type = http_socket_tunnel_transport<concrete_stream_type>;

    http1_route_dispatch& dispatch_;
    concrete_stream_type& concrete_stream_;
    http_response_tail& tail_;
    bool udp_;
    std::optional<tls_tunnel_output>& tls_output_;

    // An HTTP/1.1 Upgrade (a request stream's accept_tunnel()) becomes the
    // 101 head; CONNECT and CONNECT-UDP keep their own heads.
    [[nodiscard]] task<transport_type> operator()(context& context_value, http_response& head_response) const {
        const auto& request = dispatch_.parsed_.request();
        const auto plan = !udp_ && request.known_method() != http_known_method::connect ? prepare_http1_upgrade_response_head(head_response, request) : prepare_http1_tunnel_response_head_plan(head_response, request.protocol_version(), udp_);
        if (const auto* error = std::get_if<http_response_head_error>(&plan)) {
            throw make_http1_response_head_exception(*error);
        }
        http_response_head_buffer head;
        if (const auto appended = append_http1_response_head(head_response, head, std::get<http1_response_head_plan>(plan)); const auto* error = std::get_if<http_response_head_error>(&appended)) {
            throw make_http1_response_head_exception(*error);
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
        const auto validation = validate_http1_websocket_handshake(dispatch_.parsed_.request(), dispatch_.parsed_.body_plan(), endpoint.handshake_validation());
        if (const auto* failure = std::get_if<websocket_handshake_error>(&validation)) {
            co_return reject_request_stream_websocket(context_value, *failure);
        }
        const auto handshake = prepare_http1_websocket_handshake(dispatch_.parsed_.request(), {.supported_subprotocols_ = endpoint.subprotocols(), .response_headers_ = headers, .deflate_ = endpoint.deflate()});
        context_access::commit_upgrade(context_value);
        if (const auto error = co_await write_http1_upgrade_response_head(dispatch_.stream_, dispatch_.parsed_.body_plan().expectations(), http_status::switching_protocols, &handshake, dispatch_.scanner_entry_)) {
            throw inbound_transport_error(error, "WebSocket handshake write");
        }
        tail_.record_access(dispatch_.options_.access_log_, http_status::switching_protocols);
        co_return websocket_upgrade_commit<transport_type>(make_transport(), handshake.compression(), handshake.subprotocol());
    }
};

template <typename concrete_stream_type>
[[nodiscard]] task<std::optional<http_response>> start_http1_tunnel_upgrade(http1_route_dispatch& d, concrete_stream_type& concrete_stream, http_response_tail& tail, const resolved_route& resolved, bool udp, std::string_view pending, std::optional<tls_tunnel_output>& tls_output) {
    const http1_tunnel_upgrade_commit<concrete_stream_type> commit{
        .dispatch_ = d,
        .concrete_stream_ = concrete_stream,
        .tail_ = tail,
        .udp_ = udp,
        .tls_output_ = tls_output,
    };
    auto commit_websocket = [commit](context& context_value, const websocket_route_endpoint& endpoint, std::span<const http_header_view> headers) {
        return commit.accept_websocket(context_value, endpoint, headers);
    };
    return execute_tunnel_upgrade_session<http_socket_tunnel_transport<concrete_stream_type>>(d.routes_, d.parsed_.request(), resolved, d.base_route_services_, d.options_, d.scanner_entry_, d.inbound_buffers_, udp, pending, commit, std::move(commit_websocket));
}

[[nodiscard]] task<std::optional<http1_session_request_completion>> dispatch_http_tunnel_route(http1_route_dispatch d, http_response_tail& tail, const resolved_route& resolved, bool udp, std::string_view pending) {
    if (d.parsed_.body_plan().framing().requires_consumption()) {
        // A generated rejection does not inherit the negotiated coding promise.
        tail.disable_response_coding();
        d.response_ = co_await d.routes_.respond_error(d.parsed_.request(), http_error_info({.status_ = http_status::bad_request, .message_ = "CONNECT route does not accept HTTP request content"}), d.base_route_services_);
        co_return close_with_framework_response(d.response_, d.parsed_.connection_plan());
    }
    // The pending bytes remain owned by the HTTP input budget until acceptance
    // hands them to the tunnel. A refusal uses the ordinary framed sink; its
    // peer monitor starts only when that refusal is actually committed.
    http_lazy_buffered_body_route_state body_state;
    if (const auto setup_failure = try_prepare_http_lazy_buffered_body_route(body_state, d, protocol_byte_limit::unlimited(), pending)) {
        std::rethrow_exception(setup_failure);
    }
    stop_source peer_stop;
    const stop_group request_stop{d.base_route_services_.get_stop_token(), peer_stop.token()};
    const auto request_stop_token = request_stop.token();
    d.base_route_services_.bind_stop_token(request_stop_token);
    http_response_head_buffer refusal_head;
    const auto refusal_plan = plan_http1_response_stream(d.parsed_, http1_close_policy::close_after_response, http1_request_body_consumption::complete);
    response_stream_sink refusal_sink(d.stream_, *d.options_.codecs_, refusal_head, d.scanner_entry_, d.base_route_services_.worker(), d.cors_, refusal_plan, refusal_plan, body_state.body(), d.response_coding_, d.options_.compression_ ? &*d.options_.compression_ : nullptr, peer_stop, d.request_pipelined_);
    auto refusal_writer = make_response_stream_writer(refusal_sink);
    if (is_request_stream_tunnel_route(resolved.route())) {
        d.base_route_services_.bind_response_stream(refusal_writer);
    }
    std::optional<tls_tunnel_output> tls_output;
    // The TLS output pump must be stopped and joined on every exit, including
    // a handler failure that execute_tunnel_upgrade_session surfaces.
    std::optional<http_response> buffered;
    std::exception_ptr failure;
    try {
        auto upgrade_task = d.stream_.is_tls() ? start_http1_tunnel_upgrade<server_tls_stream>(d, d.stream_.tls(), tail, resolved, udp, pending, tls_output) : start_http1_tunnel_upgrade<inbound_socket_stream>(d, d.stream_.plain(), tail, resolved, udp, pending, tls_output);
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
        const auto handshake = prepare_http1_websocket_handshake(dispatch_.parsed_.request(), {.supported_subprotocols_ = websocket_endpoint_.subprotocols(), .response_headers_ = response_headers_value, .deflate_ = websocket_endpoint_.deflate()});
        context_access::commit_upgrade(context_value);
        if (const auto ec = co_await write_http1_upgrade_response_head(dispatch_.stream_, dispatch_.parsed_.body_plan().expectations(), http_status::switching_protocols, &handshake, dispatch_.scanner_entry_); ec) {
            throw inbound_transport_error(ec, "WebSocket handshake write");
        }
        tail_.record_access(dispatch_.options_.access_log_, http_status::switching_protocols);
        co_return websocket_upgrade_commit<concrete_stream_type>(concrete_stream_, handshake.compression(), handshake.subprotocol());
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
    if (const auto* failure = std::get_if<websocket_handshake_error>(&handshake_validation)) {
        d.response_ = co_await respond_websocket_handshake_failure(d.routes_, d.parsed_.request(), *failure, d.base_route_services_, tail);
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
    const auto* buffered = resolved->route().endpoint().buffered();
    return buffered != nullptr && buffered->request_body_mode() == request_body_mode::buffered;
}

// How a failed request-head read closes. A clean peer end (FIN, or TLS
// close_notify), or a timeout that the scanner signalled by cancelling the
// read, ends a connection that owes no response: TLS answers with
// close_notify. Any other failure closes at once.
[[nodiscard]] http_connection_close http1_request_head_read_close(const std::error_code& error, const connection_scanner::entry& scanner_entry) noexcept {
    return error == asio::error::eof || scanner_entry.close_requested() ? http_connection_close::notify : http_connection_close::abort;
}

[[nodiscard]] http1_route_dispatch make_http1_route_dispatch(http1_connection_session& session, const http1_server_request_parser& parsed_value, http_request_admission& admission, const route_table& routes_value, const http_server_options& options, http_response& response, bool request_pipelined) {
    return http1_route_dispatch{
        .stream_ = session.stream_,
        .scanner_entry_ = session.scanner_entry_,
        .parsed_ = parsed_value,
        .response_coding_ = *admission.tail().coding_policy().selection(),
        .cors_ = admission.tail().cors(options),
        .routes_ = routes_value,
        .base_route_services_ = admission.services(),
        .options_ = options,
        .response_ = response,
        .request_sequence_ = session.request_sequence_,
        .inbound_buffers_ = session.inbound_buffers_,
        .request_pipelined_ = request_pipelined,
    };
}

[[nodiscard]] task<http1_session_request_completion> dispatch_http1_lazy_body_route(http1_route_dispatch dispatch, const resolved_route& resolved, protocol_byte_limit body_limit, std::size_t request_bytes, std::string_view body_and_pipeline, std::string& pipeline_stash) {
    http_lazy_buffered_body_route_state body_state;
    if (const auto body_setup_exception = try_prepare_http_lazy_buffered_body_route(body_state, dispatch, body_limit, body_and_pipeline)) {
        co_return co_await complete_failed_http_route(dispatch.scanner_entry_, body_setup_exception, dispatch.parsed_, dispatch.routes_, dispatch.base_route_services_, dispatch.response_);
    }
    const auto route_services = body_state.with_loader(dispatch.base_route_services_);
    (void)co_await dispatch_resolved_buffered_route(dispatch.routes_, dispatch.parsed_.request(), resolved, route_services, nullptr, dispatch.response_);
    co_return complete_successful_http_body_route(dispatch.scanner_entry_, dispatch.response_, dispatch.parsed_.connection_plan(), dispatch.request_sequence_, request_bytes, pipeline_stash, body_state.body().reader());
}

using http1_unbuffered_dispatch_outcome = std::variant<http1_session_request_completion, http_connection_close>;

[[nodiscard]] task<http1_unbuffered_dispatch_outcome> dispatch_http1_unbuffered_request(http1_connection_session& session, connection_work_set& work_set, const route_table& routes_value, const http_server_options& options, http_request_admission& admission, http_response& response, std::string& pipeline_stash, std::string_view buffer_view, std::size_t request_head_bytes, bool request_pipelined) {
    const auto& parsed_value = work_set.parsed_;
    const auto* resolved = admission.resolved();
    if (resolved == nullptr) {
        co_await routes_value.dispatch_buffered_response(parsed_value.request(), work_set.route_resolution_, options.document_root_.binding(), admission.services(), admission.static_file_mode(), response);
        // An unresolved request never reads its body, whether the shared Web
        // dispatch selected a document-root file, 404, 405, or OPTIONS response.
        auto completion = finalize_unread_body_response(response, parsed_value, request_head_bytes, buffer_view, session.request_sequence_, admission.body_limit());
        session.scanner_entry_.touch();
        co_return completion;
    }

    auto route_dispatch = make_http1_route_dispatch(session, parsed_value, admission, routes_value, options, response, request_pipelined);
    const auto endpoint_kind = admission.endpoint();
    if (endpoint_kind == http_request_endpoint::tunnel || endpoint_kind == http_request_endpoint::websocket) {
        const auto pending = buffer_view.substr(request_head_bytes);
        auto completion = endpoint_kind == http_request_endpoint::tunnel ? co_await dispatch_http_tunnel_route(std::move(route_dispatch), admission.tail(), *resolved, admission.udp_tunnel(), pending) : co_await dispatch_http_websocket_route(std::move(route_dispatch), admission.tail(), *resolved, pending);
        if (!completion) {
            co_return endpoint_kind == http_request_endpoint::websocket&& session.stream_.raw_socket().is_open() ? http_connection_close::linger : http_connection_close::abort;
        }
        co_return std::move(*completion);
    }
    if (endpoint_kind == http_request_endpoint::response_stream) {
        auto completion = co_await dispatch_http_response_stream_route(std::move(route_dispatch), work_set.response_head_, request_head_bytes, *resolved, buffer_view, admission.body_limit(), pipeline_stash);
        // The stream serialized its own head into the (then empty) output
        // buffer; it is not response output to keep.
        work_set.response_head_.reset();
        co_return completion;
    }
    if (endpoint_kind == http_request_endpoint::stream_body) {
        co_return co_await dispatch_http_stream_body_route(std::move(route_dispatch), request_head_bytes, work_set.route_resolution_, admission.body_limit(), buffer_view, pipeline_stash);
    }
    co_return co_await dispatch_http1_lazy_body_route(std::move(route_dispatch), *resolved, admission.body_limit(), buffer_view.size(), http_body_and_pipeline(request_head_bytes, buffer_view), pipeline_stash);
}

[[nodiscard]] task<http1_session_request_completion> recover_http1_request_failure(http1_connection_session& session, connection_work_set& work_set, const route_table& routes_value, std::optional<http_request_admission>& admission, const std::optional<http_request_rejection>& request_rejection, std::optional<http1_session_request_completion>& request_completion, std::size_t request_head_bytes, http_response& response) {
    if (request_rejection) {
        if (admission) {
            admission->tail().disable_response_coding();
        }
        response = co_await respond_http_request_rejection(routes_value, work_set.parsed_.request(), *request_rejection, admission ? admission->services() : session.route_services_);
        request_completion.emplace(request_rejection->rate_limit() != nullptr && request_head_bytes != 0 ? finalize_unread_body_response(response, work_set.parsed_, request_head_bytes, work_set.read_buffer_.pending(), session.request_sequence_, admission->body_limit()) : close_with_framework_response(response, work_set.parsed_.connection_plan()));
    }
    if (!request_completion) {
        throw std::logic_error("HTTP/1 request dispatch returned no terminal completion");
    }
    if (const auto* rejected = request_completion->rejected_final_response()) {
        co_return co_await complete_failed_http_route(session.scanner_entry_, std::make_exception_ptr(rejected->exception()), work_set.parsed_, routes_value, admission ? admission->services() : session.route_services_, response);
    }
    co_return std::move(*request_completion);
}

struct fast_http1_buffered_write final {
    http1_response_head_plan plan_;
    http1_response_write_start start_;
};

struct slow_http1_buffered_write final {
    std::optional<http_response_preparation> preparation_{};
    std::exception_ptr head_failure_{};
};

[[nodiscard]] std::variant<fast_http1_buffered_write, slow_http1_buffered_write> prepare_http1_buffered_response_write(connection_work_set& work_set, const http_server_options& options, const http_server_worker_state& worker_state, std::optional<http_request_admission>& admission, http_response& response, const http1_session_request_completion& request_completion, const http1_request_connection_plan& connection_plan, bool plain_tcp) {
    if (!admission || response.file_body() || response.has_multipart_file_body()) {
        return slow_http1_buffered_write{};
    }
    auto& tail = admission->tail();
    auto preparation = tail.prepare(response, options, admission->services().worker());
    const auto* ready = preparation.ready();
    if (ready == nullptr || ready->recovered_) {
        return slow_http1_buffered_write{.preparation_ = std::move(preparation)};
    }
    const auto planned_response = plan_http1_buffered_response_head(ready->write_plan_, connection_plan);
    const auto* const compaction = request_completion.buffer_completion().compaction();
    const bool next_request_buffered = connection_plan.close_policy() == http1_close_policy::allow_reuse && compaction != nullptr && compaction->consumed_bytes() < work_set.read_buffer_.pending().size() && http_server_worker_running(worker_state);
    std::optional<http1_response_write_start> started_write;
    if (auto head_failure = try_start_buffered_response_write(work_set.response_head_, response, planned_response, next_request_buffered, started_write, !plain_tcp)) {
        return slow_http1_buffered_write{.head_failure_ = std::move(head_failure)};
    }
    return fast_http1_buffered_write{
        .plan_ = planned_response,
        .start_ = *started_write,
    };
}

// Handles buffered responses that require asynchronous preparation (offloaded
// compression or 406/500 error recovery), file I/O, head-serialization error
// recovery, or a pre-admission parse-rejection fallback tail.
[[nodiscard]] task<bool> write_slow_http1_buffered_response(http1_connection_session& session, connection_work_set& work_set, const route_table& routes_value, const http_server_options& options, const http_server_worker_state& worker_state, const stop_token& stop_token_value, http1_response_output& response_output, std::optional<http_request_admission>& admission, std::chrono::steady_clock::time_point request_start, slow_http1_buffered_write slow_write, http_response& response, std::optional<http1_session_request_completion>& request_completion, http1_request_connection_plan& connection_plan) {
    auto& stream = session.stream_;
    auto& scanner_entry = session.scanner_entry_;
    auto& response_head = work_set.response_head_;
    const bool plain_tcp = !stream.is_tls();
    std::optional<http_response_tail> fallback_tail;
    if (!admission) {
        const auto peer_ip = session.route_services_.get_connection_info().remote().address();
        fallback_tail.emplace(work_set.parsed_.request(), http_response_coding_policy::disabled(), peer_ip, peer_ip, request_start);
    }
    auto& tail = admission ? admission->tail() : *fallback_tail;
    const auto& services = admission ? admission->services() : session.route_services_;

    std::optional<http1_response_head_plan> planned_response;
    std::optional<http1_response_write_start> started_write;
    bool file_response = false;
    bool head_failure_recovered = false;
    std::optional<http1_file_response_body> file_body;
    for (;;) {
        std::exception_ptr head_failure;
        if (slow_write.head_failure_ != nullptr) {
            head_failure = std::exchange(slow_write.head_failure_, nullptr);
        } else {
            const auto preparation = slow_write.preparation_ ? std::move(*std::exchange(slow_write.preparation_, std::nullopt)) : tail.prepare(response, options, services.worker());
            const auto* ready = preparation.ready();
            const auto prepared = ready != nullptr ? *ready : co_await tail.finish_prepare(preparation, response, options, routes_value, services);
            if (prepared.recovered_) {
                const auto committed = commit_http1_final_response(response, connection_plan);
                if (const auto* error = std::get_if<http_response_head_error>(&committed)) {
                    throw make_http1_response_head_exception(*error);
                }
                connection_plan = std::get<http1_request_connection_plan>(committed);
                request_completion.emplace(request_completion->with_buffered_connection_plan(connection_plan));
                connection_plan = request_completion->connection_plan();
            }
            planned_response.emplace(plan_http1_buffered_response_head(prepared.write_plan_, connection_plan));
            file_response = response.file_body() || response.has_multipart_file_body();
            if (file_response && !response_output.empty()) {
                if (co_await response_output.flush()) {
                    co_return false;
                }
            }
            const auto* const compaction = request_completion->buffer_completion().compaction();
            const bool next_request_buffered = connection_plan.close_policy() == http1_close_policy::allow_reuse && compaction != nullptr && compaction->consumed_bytes() < work_set.read_buffer_.pending().size() && http_server_worker_running(worker_state);
            head_failure = try_start_buffered_response_write(response_head, response, *planned_response, next_request_buffered, started_write, !plain_tcp);
            if (head_failure == nullptr && file_response) {
                file_body.emplace(response, session.file_output_, !plain_tcp);
                if (!(co_await file_body->start(*planned_response))) {
                    const auto& file_failure = *file_body->failure();
                    options.connection_failure_.invoke(session.remote_address_, file_failure.fault());
                    head_failure = file_failure.response_error();
                    file_body.reset();
                    response_head.reset();
                }
            }
            if (head_failure == nullptr) {
                break;
            }
        }
        if (head_failure_recovered) {
            std::rethrow_exception(head_failure);
        }
        if (co_await response_output.flush()) {
            co_return false;
        }
        tail.disable_response_coding();
        request_completion.emplace(co_await complete_failed_http_route(scanner_entry, head_failure, work_set.parsed_, tail.effective_routes(routes_value), tail.effective_services(services), response));
        connection_plan = request_completion->connection_plan();
        head_failure_recovered = true;
    }

    const auto& response_plan = *planned_response;
    const auto& write_start = *started_write;
    if (write_start.held_) {
        tail.defer_access(options.access_log_, work_set.deferred_access_, write_start.head_bytes_, response_plan.body_plan().response_status());
        scanner_entry.set_phase(connection_scanner::phase::idle);
        co_return true;
    }
    std::optional<http1_buffered_response_write_result> write_result;
    if (file_response) {
        scanner_entry.set_phase(connection_scanner::phase::writing);
        write_result.emplace(co_await file_body->finish(stream, response_head, response_plan, write_start, scanner_entry));
        response_head.reset();
        if (const auto* file_failure = file_body->failure()) {
            options.connection_failure_.invoke(session.remote_address_, file_failure->fault());
        }
    } else {
        if (!response_output.start(write_start.body_, connection_plan.close_policy() == http1_close_policy::close_after_response && !stop_token_value.stop_requested())) {
            const auto completion = co_await response_output.async_write_remaining();
            response_output.finish(completion.code(), completion.value());
        }
        const auto written = response_output.complete();
        write_result.emplace(classify_http1_buffered_response_write(response_plan, write_start.head_bytes_, written.error_, written.bytes_));
    }
    scanner_entry.set_phase(connection_scanner::phase::idle);
    if (const auto committed_status = write_result->committed_status_) {
        tail.record_access(options.access_log_, *committed_status);
    }
    co_return write_result->completed_;
}

}  // namespace

task<http_connection_close> worker_connections::run_stream(http_server_session_config& listener_value, server_byte_stream& stream, tcp_socket_type& socket, context_services base_route_services) {
    // Resident connection identity (held for the whole connection): the scanner
    // entry, the keep-alive request sequence, the remote address, and the
    // inbound buffer budget. Everything a request needs beyond that is held
    // only while the connection is actively serving and given back the moment
    // it goes idle, so an idle keep-alive connection holds none of it: the
    // heavy working set (read buffer, request arena, parse result, response
    // head) is allocated from the worker heap, and the request state lives in
    // the frame of serve_requests.
    connection_scanner::entry scanner_entry;
    scanner_entry.bind_lifecycle(base_route_services.connection_lifecycle_value());
    connection_scanner::guard scanner_guard(scanner_, scanner_entry, connection_transport::tcp(socket));
    const auto admission_policy = http_request_admission_policy::server(options_);
    const response_file_io file_output{
        .worker_ = worker_,
        .stop_ = stop_token_,
        .timeout_ = options_.server_.write_timeout_,
    };
    inbound_buffer_account connection_buffers(*options_.inbound_budget_, options_.server_.max_inbound_buffer_bytes_per_connection_);
    base_route_services = base_route_services.with_inbound_buffers(connection_buffers);
    base_route_services.bind_routes(routes_);
    http1_request_sequence request_sequence(options_.server_.max_requests_per_connection_, state_);
    http1_connection_session session{
        .listener_ = listener_value,
        .stream_ = stream,
        .scanner_entry_ = scanner_entry,
        .route_services_ = base_route_services,
        .inbound_buffers_ = connection_buffers,
        .request_sequence_ = request_sequence,
        .admission_policy_ = admission_policy,
        .file_output_ = file_output,
        .remote_address_ = base_route_services.remote_address(),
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
        const auto idle_bytes = idle_completion.value();
        // A clean peer end or timeout is answered as in the request read loop.
        if (idle_ec) {
            co_return http1_request_head_read_close(idle_ec, scanner_entry);
        }
        auto work_set = make_connection_work_set(options_.server_.request_target_policy_);
        static_assert(idle_resident_read_bytes <= initial_read_buffer_bytes);
        work_set->read_buffer_.assign(std::string_view(idle_read_buffer.data(), idle_bytes));
        if (idle_bytes == idle_read_buffer.size()) {
            auto prepare = [&] {
                return work_set->read_buffer_.prepare_read();
            };
            auto commit = [&](std::size_t extra_bytes) noexcept {
                work_set->read_buffer_.commit_read(extra_bytes);
            };
            if (!stream.is_tls()) {
                (void)stream.drain_non_blocking_into(prepare, commit);
            } else {
                (void)stream.drain_buffered_into(prepare, commit);
            }
        }
        scanner_entry.touch();
        const auto served = co_await serve_requests(session, *work_set);
        if (const auto* close_mode = std::get_if<http_connection_close>(&served)) {
            co_return *close_mode;
        }
#if defined(RUVIA_ENABLE_HTTP2)
        if (std::get<http1_serve_handoff>(served) == http1_serve_handoff::cleartext_http2) {
            // The session consumes the buffered input in its first feed, before
            // it suspends, and reads into its own buffer afterwards: the HTTP/1
            // working memory is released before entering the HTTP/2 session.
            const std::string pending_input(work_set->read_buffer_.pending());
            work_set.reset();
            // The HTTP/1 request channels pointed into serve_requests' frame.
            auto http2_services = base_route_services;
            http2_services.bind_request_channels({});
            co_return co_await run_http2_sans_io_session(stream.plain(), routes_, http2_sans_io_session_context(std::move(http2_services), options_, scanner_entry), pending_input);
        }
#endif
    }
}

// Serves the connection's requests while it has input, and returns
// await_request once it holds no buffered bytes (run_stream then destroys the
// work set and waits for the next request), cleartext_http2 on a complete
// prior-knowledge preface, or how the connection closes. One frame per active
// period: a pipelined burst stays in it.
task<std::variant<http1_serve_handoff, http_connection_close>> worker_connections::serve_requests(http1_connection_session& session, connection_work_set& work_set) {
    auto& stream = session.stream_;
    auto& listener_value = session.listener_;
    auto& scanner_entry = session.scanner_entry_;
    auto& request_sequence = session.request_sequence_;
    const auto& routes_value = routes_;
    auto& base_route_services = session.route_services_;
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
    bool release_after_idle_request = false;
    for (;;) {
        // Pipelined responses held back for one coalesced write. Bound to the
        // work set, which keeps any held output until it is written.
        http1_response_output response_output(stream, response_head, work_set.deferred_access_, options_.access_log_, base_route_services.get_connection_info().remote().address(), scanner_entry);

        // Work-set storage outlives this arena. Reset the parser for the next
        // request, releasing its descriptor block, on every exit (including
        // exceptions/cancellation) before the arena dies.
        struct request_header_lifetime final {
            http1_server_request_parser& parsed_;
            ~request_header_lifetime() {
                parsed_.reset();
            }
        } header_lifetime{parsed_value};
        http_response response;
        // Holds the next pipelined request when a body reader over-read it into
        // its own buffer, which dies with the route, until the read buffer is
        // cleaned up below. Declared before request_completion, which borrows
        // it; a suffix still in the read buffer is compacted in place instead.
        std::string pipeline_stash;
        http1_interim_response_sink interim_sink(stream, parsed_value.request(), response_output, scanner_entry);
        base_route_services.bind_interim_output(interim_sink.output());
        std::optional<http_request_admission> admission;
        std::optional<http1_session_request_completion> request_completion;
        // Rejections funnel through one co_await site after the read loop:
        // every co_await expression in a coroutine reserves its own frame
        // slots for the call's temporaries (GCC does not overlap them), so
        // inlining respond_error at each rejection site costs ~660 resident
        // bytes per site in every active connection's frame.
        std::optional<http_request_rejection> request_rejection;
        // Size of the request head once it is complete; zero until then.
        std::size_t request_head_bytes = 0;
        // Request timing starts with the request's first bytes: buffered bytes
        // are already present; an empty keepalive wait samples once bytes arrive.
        auto request_start = (!read_buffer.empty() && options_.access_log_.callback_) ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        for (;;) {
            if (!read_buffer.empty()) {
#if defined(RUVIA_ENABLE_HTTP2)
                if (plain_tcp) {
                    // The client preface must be the first bytes of the connection
                    // (RFC 9113 section 3.4). auto_https reserves the cleartext
                    // listener for HTTP/1 redirects, and a connection that already
                    // completed an HTTP/1 exchange stays HTTP/1, so both refuse
                    // prior-knowledge HTTP/2.
                    const auto preface_probe = session.served_keepalive_request_ || redirect != nullptr ? http2_cleartext_preface_probe::http1 : probe_http2_cleartext_preface(read_buffer.pending());
                    if (preface_probe == http2_cleartext_preface_probe::complete_preface) {
                        co_return http1_serve_handoff::cleartext_http2;
                    }
                    if (preface_probe == http2_cleartext_preface_probe::drop_connection) {
                        base_route_services.set_connection_close_reason(connection_close_reason::protocol_error);
                        co_return http_connection_close::abort;
                    }
                    if (preface_probe == http2_cleartext_preface_probe::need_input) {
                        if (!co_await read_more_cleartext_http2_preface(stream, scanner_entry, read_buffer)) {
                            co_return http_connection_close::abort;
                        }
                        continue;
                    }
                }
#endif
                const auto buffer_view = read_buffer.pending();
                const auto head = parsed_value.parse(buffer_view);
                const bool head_ready = head.holds<decode_complete>();
                if (head_ready) {
                    request_head_bytes = head.consumed_bytes();
                    route_resolution_value = base_route_services.request_stream() ? resolve_request_stream_route(http1_request_stream_tunnel(parsed_value.request(), parsed_value.body_plan().framing().requires_consumption())) : routes_value.resolve(parsed_value.request());
                }
                // Held-back pipelined responses leave before anything that could
                // make the peer wait for them or reach the stream ahead of them:
                // a socket read, a rejection that closes, request content, or a
                // streamed, tunnelled or upgraded response.
                if (!response_output.empty() && (!head_ready || !http1_request_follows_held_output(parsed_value, route_resolution_value))) {
                    if (co_await response_output.flush()) {
                        co_return http_connection_close::abort;
                    }
                    scanner_entry.set_phase(connection_scanner::phase::idle);
                }
                if (head_ready) {
                    base_route_services.note_connection_request();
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
                    base_route_services.bind_body_state(initial_body);
                    admission.emplace(admit_http_request(
                        {
                            .request_ = parsed_value.request(),
                            .resolution_ = route_resolution_value,
                            .coding_ = http_response_coding_selection_for(parsed_value.request()),
                            .expectation_ = &expectation_plan,
                            .start_ = request_start,
                        },
                        admission_policy, base_route_services));

                    if (redirect != nullptr) {
                        if (admission->endpoint() == http_request_endpoint::rejection) {
                            request_rejection = *admission->rejection();
                            break;
                        }
                        if (auto_https_redirect_authority(parsed_value.request()).empty()) {
                            request_rejection = http_request_rejection::error(ruvia::http_status::bad_request, {}, "missing Host header");
                            break;
                        }
                        response = make_auto_https_redirect_response(parsed_value.request(), redirect->https_port_);
                        if (http_response_needs_not_acceptable(admission->tail().coding_policy(), parsed_value.request(), response)) {
                            constexpr auto not_acceptable = http_not_acceptable_coding_error();
                            request_rejection = http_request_rejection::error(not_acceptable.status_, static_text{not_acceptable.code_.view()}, not_acceptable.message_.view());
                            break;
                        }
                        request_completion.emplace(close_with_framework_response(response, parsed_value.connection_plan()));
                        scanner_entry.touch();
                        break;
                    }
                    if (const auto* rejection = admission->rejection()) {
                        request_rejection = *rejection;
                        break;
                    }
                    if (const auto body_failure = content_length_limit_failure(parsed_value.body_plan(), admission->body_limit())) {
                        request_rejection = http_request_rejection::error(make_http_protocol_error(*body_failure));
                        break;
                    }

                    const auto* resolved = admission->resolved();
                    const auto& framing = parsed_value.body_plan().framing();
                    const bool has_body = framing.requires_consumption();
                    bool preread_known_body = false;
                    std::size_t preread_body_bytes = 0;
                    if (resolved != nullptr && admission->endpoint() == http_request_endpoint::buffered && has_body && framing.kind() == http1_framing_kind::known_length) {
                        const auto body_and_pipeline = http_body_and_pipeline(request_head_bytes, buffer_view);
                        const auto content_length = static_cast<std::size_t>(framing.content_length());
                        if (!admission->body_limit().exceeds(content_length) && body_and_pipeline.size() >= content_length) {
                            preread_known_body = true;
                            preread_body_bytes = content_length;
                        }
                    }

                    if (resolved == nullptr || admission->endpoint() != http_request_endpoint::buffered || (has_body && !preread_known_body)) {
                        auto outcome = co_await dispatch_http1_unbuffered_request(session, work_set, routes_value, options_, *admission, response, pipeline_stash, buffer_view, request_head_bytes, request_pipelined);
                        if (const auto* close_mode = std::get_if<http_connection_close>(&outcome)) {
                            co_return *close_mode;
                        }
                        request_completion.emplace(std::move(std::get<http1_session_request_completion>(outcome)));
                        break;
                    }

                    {
                        std::optional<request_body_loader> preread_loader;
                        std::optional<context_services> preread_services;
                        if (preread_known_body) {
                            preread_loader.emplace(request_body_loader::preread_tag{}, http_body_and_pipeline(request_head_bytes, buffer_view).substr(0, preread_body_bytes));
                            auto services = admission->services();
                            services.bind_lazy_request_body(*preread_loader);
                            preread_services.emplace(services);
                        }
                        const auto& route_services = preread_services ? *preread_services : admission->services();
                        (void)co_await dispatch_resolved_buffered_route(routes_value, parsed_value.request(), *resolved, route_services, nullptr, response);
                        const auto plan = preread_known_body ? apply_request_body_consumption(parsed_value.connection_plan(), http1_request_body_consumption::complete) : parsed_value.connection_plan();
                        request_completion.emplace(finalize_buffered_route_response(response, plan, request_sequence, request_head_bytes + preread_body_bytes));
                        break;
                    }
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

            // With no request bytes yet on a reused connection this read is the
            // keepalive idle wait (idle_timeout); once any header bytes are
            // buffered, or on the first request, request_header_timeout governs.
            // Either way no request is admitted yet, and a stopping worker
            // (which already closed the connection) starts no read for one.
            if (!http_server_worker_running(state_)) {
                co_return http_connection_close::notify;
            }
            // The peer ended its request direction behind the requests already
            // buffered: nothing more arrives, as a clean peer end would report.
            if (request_sequence.request_input_ended()) {
                co_return http_connection_close::notify;
            }
            const bool keepalive_idle_wait = read_buffer.empty() && session.served_keepalive_request_;
            const auto idle_wait_started_ms = keepalive_idle_wait ? scanner_entry.last_active_ms() : std::int64_t{0};
            if (keepalive_idle_wait) {
                scanner_entry.begin_keepalive_head_read();
            } else {
                scanner_entry.read_request_head(connection_scanner::phase::reading_initial);
            }
            const auto read_space = read_buffer.prepare_read();
            if (read_space.empty()) {
                // The buffer only fills at max_http_header_bytes, where
                // parse() has already classified and rejected the head.
                throw std::logic_error("HTTP/1 request head filled the read buffer unrejected");
            }

            auto read_completion = co_await stream.read_some(read_space);
            const auto ec = read_completion.code();
            const auto bytes_read = read_completion.value();
            if (ec) {
                // A clean peer end, or a timeout that cancelled the read, is
                // answered with this side's close alert; anything else closes
                // immediately, as does a stopping worker.
                co_return http1_request_head_read_close(ec, scanner_entry);
            }
            read_buffer.commit_read(bytes_read);
            scanner_entry.touch();
            if (keepalive_idle_wait) {
                if (options_.access_log_.callback_) {
                    request_start = std::chrono::steady_clock::now();
                }
                if (scanner_entry.last_active_ms() - idle_wait_started_ms >= 1000) {
                    release_after_idle_request = true;
                }
            }
        }

        if (request_rejection || !request_completion || request_completion->rejected_final_response() != nullptr) [[unlikely]] {
            request_completion.emplace(co_await recover_http1_request_failure(session, work_set, routes_value, admission, request_rejection, request_completion, request_head_bytes, response));
        }

        auto connection_plan = request_completion->connection_plan();
        if (request_completion->buffered_response() != nullptr) {
            auto write_step = prepare_http1_buffered_response_write(work_set, options_, state_, admission, response, *request_completion, connection_plan, plain_tcp);
            if (auto* slow = std::get_if<slow_http1_buffered_write>(&write_step)) {
                if (!co_await write_slow_http1_buffered_response(session, work_set, routes_value, options_, state_, stop_token_, response_output, admission, request_start, std::move(*slow), response, request_completion, connection_plan)) {
                    co_return http_connection_close::abort;
                }
            } else {
                const auto& fast = std::get<fast_http1_buffered_write>(write_step);
                auto& tail = admission->tail();
                if (fast.start_.held_) {
                    // Logged once the write that carries its head commits it.
                    tail.defer_access(options_.access_log_, work_set.deferred_access_, fast.start_.head_bytes_, fast.plan_.body_plan().response_status());
                    scanner_entry.set_phase(connection_scanner::phase::idle);
                } else {
                    if (!response_output.start(fast.start_.body_, connection_plan.close_policy() == http1_close_policy::close_after_response && !stop_token_.stop_requested())) {
                        const auto completion = co_await response_output.async_write_remaining();
                        response_output.finish(completion.code(), completion.value());
                    }
                    const auto written = response_output.complete();
                    const auto write_result = classify_http1_buffered_response_write(fast.plan_, fast.start_.head_bytes_, written.error_, written.bytes_);
                    scanner_entry.set_phase(connection_scanner::phase::idle);
                    if (const auto committed_status = write_result.committed_status_) {
                        tail.record_access(options_.access_log_, *committed_status);
                    }
                    if (!write_result.completed_) {
                        co_return http_connection_close::abort;
                    }
                }
            }
        } else if (const auto* committed = request_completion->committed_stream()) {
            scanner_entry.set_phase(connection_scanner::phase::idle);
            admission->tail().record_access(options_.access_log_, committed->status());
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
        read_buffer.complete_request(request_completion->buffer_completion());
        read_buffer.trim();
        // A request completed and the connection is being reused: the next
        // wait with no buffered bytes is a keepalive idle wait.
        session.served_keepalive_request_ = true;
        if (read_buffer.empty()) {
            if (!request_sequence.request_input_ended()) {
                const auto drained = stream.drain_buffered_into([&] {
                    return read_buffer.prepare_read();
                }, [&](std::size_t extra_bytes) noexcept {
                    read_buffer.commit_read(extra_bytes);
                });
                if (drained != 0) {
                    scanner_entry.touch();
                    release_after_idle_request = false;
                    request_pipelined = false;
                    continue;
                }
            }
            if (release_after_idle_request) {
                co_return http1_serve_handoff::await_request;
            }
            request_pipelined = false;
            continue;
        }
        release_after_idle_request = false;
        request_pipelined = true;
    }
}

}  // namespace ruvia::detail
