#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include "context/http_request_admission.h"
#include "file/response_file.h"
#include "routing/route_stream_dispatch.h"
#include "routing/route_table.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_error.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/task.h"
#include "server/connection/connection_scanner.h"
#include "server/connection/worker_connections.h"
#include "server/http1/http1_request_dispatch.h"
#include "server/http1/http1_session_internal.h"
#include "server/http1/http1_session_state.h"
#include "transport/tcp/server_socket_stream.h"

namespace ruvia::detail {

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
    std::optional<inbound_buffer_account> fallback_buffers;
    auto* lifecycle_buffers = base_connection_services.connection_lifecycle_value() != nullptr ? base_connection_services.connection_lifecycle_value()->inbound_buffers() : nullptr;
    if (lifecycle_buffers == nullptr) {
        fallback_buffers.emplace(*options_.inbound_budget_, options_.server_.max_inbound_buffer_bytes_per_connection_);
        lifecycle_buffers = &*fallback_buffers;
    }
    auto& connection_buffers = *lifecycle_buffers;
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
        http_response_tail tail(parsed_value.request(), request_start, options_.cors());
        auto request_services = base_route_services.make_request_services();
        tail.bind_services(request_services);
        http_response response;
        http1_interim_response_sink interim_sink(stream, parsed_value.request(), response_output, scanner_entry, base_route_services.worker());
        context_request_transport request_transport{
            .channels_ = {.interim_output_ = &interim_sink.output()},
        };
        request_sequence.bind_close_policy(request_transport);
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
                    if (admission.endpoint() == http_request_endpoint::too_early) {
                        tail.respond_too_early(response);
                        request_completion.emplace(close_with_framework_response(response, parsed_value.connection_plan()));
                        break;
                    }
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

        if (!request_services.finish_handler()) {
            co_return http_connection_close::abort;
        }
        auto connection_plan = request_completion->connection_plan();
        if (request_completion->buffered_response() != nullptr) {
            if (options_.access_log_.callback_) {
                tail.send_tracker().begin();
            }
            auto write_step = prepare_http1_buffered_response_write(work_set, options_, state_, request_services, tail, response, *request_completion, connection_plan, !plain_tcp && !stream.ktls_send());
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
