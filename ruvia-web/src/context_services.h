#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

#include <asio/error.hpp>

#include "connection_lifecycle.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_client_ip.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"
#include "server_options.h"
#include "transport_stream_end.h"

namespace ruvia {

class body_reader;
class response_stream_writer;
class websocket;
class http_tunnel;
class http_request_trailers;
class env;

namespace detail {

class context_response_output;
class http_field_snapshot;
class rate_limiter;
class http_interim_response_output;
class route_table;
class tls_served_certificate;
class worker_state_registry;

// A context likewise has exactly one response output. The buffered alternative
// uses the ordinary http_response return path; long-lived outputs borrow one
// non-null runtime facade and cannot coexist in the same context. Every
// alternative but buffered and an uncommitted response stream means the
// response head is on the wire and no HTTP response can follow.
class context_buffered_response_output final {
private:
    friend class context_response_output;
    constexpr context_buffered_response_output() noexcept = default;
};

class context_response_stream_output final {
public:
    [[nodiscard]] constexpr response_stream_writer& writer() const noexcept {
        return *writer_;
    }

private:
    friend class context_response_output;

    explicit constexpr context_response_stream_output(response_stream_writer& writer) noexcept :
        writer_(&writer) {}

    response_stream_writer* writer_;
};

class context_websocket_output final {
public:
    [[nodiscard]] constexpr websocket& get_websocket() const noexcept {
        return *websocket_;
    }

private:
    friend class context_response_output;

    explicit constexpr context_websocket_output(websocket& websocket_value) noexcept :
        websocket_(&websocket_value) {}

    websocket* websocket_;
};

class context_tunnel_output final {
public:
    [[nodiscard]] constexpr http_tunnel& tunnel() const noexcept {
        return *tunnel_;
    }

private:
    friend class context_response_output;
    explicit constexpr context_tunnel_output(http_tunnel& tunnel) noexcept :
        tunnel_(&tunnel) {}
    http_tunnel* tunnel_;
};

// The upgrade or CONNECT handshake head was handed to the transport. Holds
// while no websocket/tunnel facade is bound -- before the session binds one and
// after it restores this output -- so a buffered error built by middleware can
// never be mistaken for a sendable response.
class context_upgraded_response_output final {
private:
    friend class context_response_output;
    constexpr context_upgraded_response_output() noexcept = default;
};

class context_response_output final {
public:
    constexpr context_response_output() noexcept :
        value_(context_buffered_response_output{}) {}

    [[nodiscard]] static constexpr context_response_output response_stream(response_stream_writer& writer) noexcept {
        return context_response_output(context_response_stream_output(writer));
    }

    [[nodiscard]] static constexpr context_response_output websocket_value(websocket& websocket_value) noexcept {
        return context_response_output(context_websocket_output(websocket_value));
    }

    [[nodiscard]] static constexpr context_response_output tunnel(http_tunnel& tunnel) noexcept {
        return context_response_output(context_tunnel_output(tunnel));
    }

    [[nodiscard]] static constexpr context_response_output upgraded() noexcept {
        return context_response_output(context_upgraded_response_output{});
    }

    // Whether the response head already reached the transport.
    [[nodiscard]] bool committed() const noexcept;

    [[nodiscard]] constexpr const context_tunnel_output* tunnel() const& noexcept {
        return std::get_if<context_tunnel_output>(&value_);
    }
    const context_tunnel_output* tunnel() const&& = delete;
    [[nodiscard]] constexpr const context_buffered_response_output* buffered() const& noexcept {
        return std::get_if<context_buffered_response_output>(&value_);
    }
    [[nodiscard]] constexpr const context_buffered_response_output* buffered() const&& = delete;

    [[nodiscard]] constexpr const context_response_stream_output* response_stream() const& noexcept {
        return std::get_if<context_response_stream_output>(&value_);
    }
    [[nodiscard]] constexpr const context_response_stream_output* response_stream() const&& = delete;

    [[nodiscard]] constexpr const context_websocket_output* get_websocket() const& noexcept {
        return std::get_if<context_websocket_output>(&value_);
    }
    [[nodiscard]] constexpr const context_websocket_output* get_websocket() const&& = delete;

private:
    using value_type = std::variant<context_buffered_response_output, context_response_stream_output, context_websocket_output, context_tunnel_output, context_upgraded_response_output>;

    template <typename output_type>
    explicit constexpr context_response_output(output_type output) noexcept :
        value_(output) {}

    value_type value_;
};

using http_error_handler_ref = function_ref<task<http_response>(context&, http_error_view)>;
using http_not_found_handler_ref = function_ref<task<http_response>(context&)>;

struct streaming_access final {
    [[nodiscard]] static body_reader make_body_reader(const worker_ref& worker_value, void* target, body_reader::read_type::invoke_type read) noexcept {
        return body_reader(worker_value, target, read);
    }

    [[nodiscard]] static response_stream_writer make_response_stream_writer(const worker_ref& worker_value, void* target, operation_abort_source& interrupts, response_stream_writer::commit_type commit, response_stream_writer::write_type write, response_stream_writer::end_type end, response_stream_writer::sleep_type sleep, response_stream_writer::bind_context_type bind_context, response_stream_writer::release_context_type release_context, response_stream_writer::committed_type committed, response_stream_writer::aborted_type aborted) noexcept {
        return response_stream_writer(worker_value, target, interrupts, commit, write, end, sleep, bind_context, release_context, committed, aborted);
    }

    [[nodiscard]] static bool& output_lane(response_stream_writer& writer) noexcept {
        return writer.output_active_;
    }

    [[nodiscard]] static ::ruvia::capability_scope& capability_scope(response_stream_writer& writer) noexcept {
        return writer.operation_scope_;
    }

    // The preparation callback borrows its caller until this commit completes.
    // It runs inside the writer's output lane, before native head submission.
    [[nodiscard]] static task<stream_commit_result> commit_prepared(response_stream_writer& writer, function_ref<void()> prepare, operation_options operation);

    // The internal consumer pins immutable bytes until the awaited write finishes.
    // Public write() still takes an owning snapshot before returning its cold task.
    [[nodiscard]] static task<void> write_borrowed(response_stream_writer& writer, borrowed_text chunk, operation_options operation);

    static void abort_committed(response_stream_writer& writer) noexcept;

    static void bind_context(response_stream_writer& writer, context& context_value, stop_token stop_token_value) {
        writer.bind_context(context_value, std::move(stop_token_value));
    }

    static void release_context(response_stream_writer& writer) noexcept {
        writer.release_context();
    }
};

// Borrows the request's connection.
class http_push_output final {
public:
    using submit_type = bool (*)(void*, http_request_head_view);
    http_push_output(void* target, submit_type submit) noexcept :
        target_(target),
        submit_(submit) {}
    // Header-list bounds are enforced by the HTTP/2 submit path.
    [[nodiscard]] bool push(http_request_head_view request) {
        return submit_(target_, request);
    }

private:
    void* target_;
    submit_type submit_;
};

// Request-scoped typed access to the owning connection's advertisement lane.
class http_connection_advertisement_output final {
public:
    using origins_type = bool (*)(void*, std::span<const std::string_view>);
    using alternative_service_type = bool (*)(void*, std::string_view);
    http_connection_advertisement_output(void* target, origins_type origins, alternative_service_type service) noexcept :
        target_(target),
        origins_(origins),
        service_(service) {}
    [[nodiscard]] bool advertise_origins(std::span<const std::string_view> origins);
    [[nodiscard]] bool advertise_alternative_service(std::string_view value);

private:
    void* target_;
    origins_type origins_;
    alternative_service_type service_;
};

// One request's typed interim output lane. The protocol driver outlives this
// object; operations own their fields until completion.
class http_interim_response_output final {
public:
    using write_type = task<void> (*)(void*, const http_interim_response_head&);
    using sync_write_type = void (*)(void*, const http_interim_response_head&);
    http_interim_response_output(void* target, write_type write, const worker_ref& worker_value) noexcept :
        target_(target),
        write_(write),
        scope_(worker_value) {}
    http_interim_response_output(void* target, sync_write_type write_sync, const worker_ref& worker_value) noexcept :
        target_(target),
        write_sync_(write_sync),
        scope_(worker_value) {}

    // An interrupted inform() resets the request of `context_value`.
    [[nodiscard]] task<void> inform(const http_interim_response_head& response, operation_options operation, context& context_value);
    // Answers a 100-continue expectation before the body is read, on the same
    // lane as inform() so the two heads never interleave. A final response
    // that has started already answered the expectation, and RFC 9110 §15.2
    // forbids any 1xx after it, so then nothing is written.
    [[nodiscard]] bool try_send_continue_sync() {
        if (write_sync_ == nullptr) {
            return false;
        }
        if (final_committed_) {
            return true;
        }
        auto lease = acquire_lane(output_active_, "interim response output is already active");
        write_sync_(target_, http_interim_response_head(http_status::continue_));
        return true;
    }
    task<void> send_continue();
    void commit_final() {
        if (output_active_) {
            throw std::logic_error("interim response output is still active");
        }
        final_committed_ = true;
    }

private:
    [[nodiscard]] task<void> write_owned(http_status_code status, http_field_snapshot fields, operation_options operation, context& context_value);
    void* target_;
    write_type write_{nullptr};
    sync_write_type write_sync_{nullptr};
    bool final_committed_{};
    bool output_active_{};
    operation_abort_source interrupts_;
    capability_scope scope_;
};

struct context_worker_services final {
    std::reference_wrapper<const worker_ref> worker_;
    worker_client_registry_view clients_{worker_client_registry_view::detached()};
    rate_limiter* rate_limiter_{};
    const ruvia::env* env_{};
    std::size_t max_decoded_body_bytes_{default_max_buffered_body_bytes};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    const worker_state_registry* states_{};
    bool precompressed_static_files_{};
    // Bounds each blocking-pool wait of a file response's open, as the body
    // reads the transport waits on are bounded: the server write_timeout_.
    std::optional<timeout_duration> file_io_timeout_{};
    // Where a file response's real faults (no blocking pool, a stalled open)
    // are reported; the worker's connection failure outlet, never null.
    const connection_failure_sink* connection_failure_{};
    const http_client_ip_extractor* trusted_proxies_{};
};

// The code request_stream::reset() chose; monostate selects the protocol's
// cancellation code (HTTP/2 CANCEL, H3_REQUEST_CANCELLED).
using request_reset_code = std::variant<std::monostate, http2_error_code, http3_error_code>;

// The dispatch coroutine owns both callbacks. On its worker, reset runs
// at most once; each priority() call reads the current value synchronously.
struct request_stream_control final {
    function_ref<void(request_reset_code)> reset_;
    function_ref<std::optional<http_priority>() noexcept> priority_;
    bool reset_requested_{false};
};

// Retains a standalone router's route table and bound capabilities across the
// request's post-dispatch response tail (such as 406 coding recovery or late
// file-open error recovery after context retirement), and lets router-generated
// rejections suppress negotiated response coding on the owning tail.
struct dispatched_router_scope final {
    std::shared_ptr<const void> owner_{};
    const route_table* routes_{nullptr};
    rate_limiter* rate_limiter_{nullptr};
    const borrowed_clients* clients_{nullptr};
    const worker_state_registry* states_{nullptr};
    bool response_coding_disabled_{false};

    [[nodiscard]] bool active() const noexcept {
        return routes_ != nullptr;
    }

    void bind_router(std::shared_ptr<const void> owner, const route_table& routes, rate_limiter* limiter, const borrowed_clients* clients, const worker_state_registry* states) noexcept {
        owner_ = std::move(owner);
        routes_ = &routes;
        rate_limiter_ = limiter;
        clients_ = clients;
        states_ = states;
    }

    void disable_response_coding() noexcept {
        response_coding_disabled_ = true;
    }
};

// Borrowed protocol channels outlive every context for this request.
struct context_request_channels final {
    http_interim_response_output* interim_output_{};
    http_connection_advertisement_output* connection_advertisements_{};
    http_push_output* push_output_{};
};

// Per-request protocol transport handles that live on the request's session
// coroutine frame and outlive every context dispatched for that request.
struct context_request_transport final {
    context_request_channels channels_{};
    request_stream_control* stream_control_{nullptr};
    request_body_state body_state_{};
};

// Per-request wire body reader and trailer handles that live on the request's
// body-dispatch coroutine frame and outlive every context reading that body.
struct context_request_body_binding final {
    using wire_read_all_fn_type = task<std::string_view> (*)(void* target, std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation);

    body_reader* wire_body_reader_{nullptr};
    void* wire_read_all_target_{nullptr};
    wire_read_all_fn_type wire_read_all_fn_{nullptr};
    const http_request_trailers* trailers_{nullptr};
    const bool* trailers_published_{nullptr};
};

// Per-request admission/tail facts owned by http_response_tail on the request
// frame, borrowed by every context_services created for that request.
struct context_request_tail_state final {
    request_io_metrics* io_metrics_{nullptr};
    dispatched_router_scope* router_scope_{nullptr};
    const connection_info* connection_info_{nullptr};
    std::optional<http_response_coding_selection> response_coding_{};
    std::optional<std::chrono::steady_clock::time_point> pinned_arrival_{};
};

// Narrow routing overlay swapped when a standalone router dispatches over a
// borrowed request-stream context, avoiding copies of the full context_services.
struct context_routing_overlay final {
    const route_table* routes_{nullptr};
    detail::rate_limiter* route_rate_limiter_{nullptr};
    const borrowed_clients* router_clients_{nullptr};
    const worker_state_registry* router_states_{nullptr};
    std::size_t route_body_limit_{0};
    bool request_stream_cleared_{false};
};

class context_services;

// Immutable per-connection / per-worker services block. Constructed once per
// connection (or per test_app dispatch) on the session frame that strictly
// outlives every dispatched request coroutine, and borrowed via a single
// pointer by lightweight per-request context_services values.
class connection_context_services final {
public:
    connection_context_services() = delete;

    connection_context_services(const context_worker_services& services_value, const ::ruvia::stop_token& stop_token_value) :
        worker_services_(&services_value),
        worker_stop_token_(stop_token_value) {
        if (!worker_services_->worker_.get().valid()) {
            throw std::invalid_argument("context services require a valid worker");
        }
    }
    connection_context_services(context_worker_services&&, const ::ruvia::stop_token&) = delete;
    connection_context_services(const context_worker_services&, ::ruvia::stop_token&&) = delete;

    [[nodiscard]] context_services make_request_services() const& noexcept;
    context_services make_request_services() const&& = delete;

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_services_->worker_.get();
    }

    [[nodiscard]] const ::ruvia::stop_token& worker_stop_token() const noexcept {
        return worker_stop_token_.get();
    }

    [[nodiscard]] const ::ruvia::stop_token& stop_token() const noexcept {
        return worker_stop_token_.get();
    }

    [[nodiscard]] constexpr const connection_info& get_connection_info() const noexcept {
        return info_;
    }

    [[nodiscard]] std::string_view remote_address() const noexcept {
        return info_.remote_text_;
    }

    [[nodiscard]] connection_lifecycle* connection_lifecycle_value() const noexcept {
        return lifecycle_;
    }

    void note_connection_request() const noexcept {
        if (lifecycle_ != nullptr) {
            lifecycle_->note_request();
        }
    }

    void set_connection_close_reason(connection_close_reason reason) const noexcept {
        if (lifecycle_ != nullptr) {
            lifecycle_->set_reason(reason);
        }
    }

    [[nodiscard]] constexpr request_stream_callback_ref request_stream() const noexcept {
        return request_stream_;
    }

    [[nodiscard]] constexpr std::string_view alternative_service() const noexcept {
        return alternative_service_;
    }

    [[nodiscard]] constexpr bool peer_trusted() const noexcept {
        return peer_trusted_;
    }

    [[nodiscard]] constexpr tls_served_certificate* served_certificate() const noexcept {
        return served_certificate_;
    }

    void bind_inbound_buffers(inbound_buffer_account& account) noexcept {
        inbound_buffers_ = &account;
    }
    void bind_inbound_buffers(inbound_buffer_account&&) = delete;

    void bind_routes(const route_table& routes_value) noexcept {
        routes_ = &routes_value;
    }
    void bind_routes(route_table&&) = delete;

    void bind_router_capabilities(const borrowed_clients* clients, const worker_state_registry* states) noexcept {
        router_clients_ = clients;
        router_states_ = states;
    }

    [[nodiscard]] connection_context_services with_inbound_buffers(inbound_buffer_account& account) const noexcept {
        auto copy = *this;
        copy.inbound_buffers_ = &account;
        return copy;
    }
    connection_context_services with_inbound_buffers(inbound_buffer_account&&) const = delete;

    [[nodiscard]] connection_context_services with_connection_lifecycle(connection_lifecycle& lifecycle) const noexcept {
        auto copy = *this;
        copy.lifecycle_ = &lifecycle;
        copy.info_.assign_endpoints(lifecycle.endpoint_snapshot());
        if (lifecycle.forwarding_trust_restricted()) {
            const auto& hop = lifecycle.nearest_hop();
            copy.peer_trusted_ = copy.peer_trusted_ && hop.has_value() && copy.trusts_peer(*hop);
        }
        return copy;
    }

    // Views borrow connection-owned storage and remain valid for every context
    // created while that connection is dispatched. `connection_id` is the
    // worker's connection_info::connection_id() for the connection, zero without one.
    [[nodiscard]] connection_context_services with_plain_transport(std::uint64_t connection_id, std::string_view remote_address, std::uint16_t remote_port) const noexcept {
        auto copy = *this;
        copy.info_ = connection_info::plain(transport_endpoints(connection_id, remote_address, remote_port), remote_address);
        copy.peer_trusted_ = trusts_peer(copy.info_.remote().address());
        copy.served_certificate_ = nullptr;
        return copy;
    }

    template <typename traits_type, typename allocator_type>
    connection_context_services with_plain_transport(std::uint64_t, std::basic_string<char, traits_type, allocator_type>&&, std::uint16_t) const = delete;

    // The transport's views borrow the connection's SSL, which outlives it.
    [[nodiscard]] connection_context_services with_tls_transport(std::uint64_t connection_id, std::string_view remote_address, std::uint16_t remote_port, const tls_connection_transport& transport, tls_served_certificate& served_certificate) const noexcept {
        auto copy = *this;
        copy.info_ = connection_info::tls(transport_endpoints(connection_id, remote_address, remote_port), remote_address, transport);
        copy.peer_trusted_ = trusts_peer(copy.info_.remote().address());
        copy.served_certificate_ = &served_certificate;
        return copy;
    }

    template <typename traits_type, typename allocator_type>
    connection_context_services with_tls_transport(std::uint64_t, std::basic_string<char, traits_type, allocator_type>&&, std::uint16_t, const tls_connection_transport&, tls_served_certificate&) const = delete;

    [[nodiscard]] connection_context_services with_request_stream(request_stream_callback_ref callback) const noexcept {
        auto copy = *this;
        copy.request_stream_ = callback;
        return copy;
    }

    // `value` borrows listener-owned storage that outlives the connection.
    [[nodiscard]] connection_context_services with_alternative_service(std::string_view value) const noexcept {
        auto copy = *this;
        copy.alternative_service_ = value;
        return copy;
    }

    template <typename traits_type, typename allocator_type>
    connection_context_services with_alternative_service(std::basic_string<char, traits_type, allocator_type>&&) const = delete;

private:
    friend class context_services;

    [[nodiscard]] bool trusts_peer(const ip_address& remote_address) const noexcept {
        return worker_services_->trusted_proxies_ != nullptr && worker_services_->trusted_proxies_->is_trusted_proxy(remote_address);
    }

    // Provisional until with_connection_lifecycle() supplies the local side.
    [[nodiscard]] static connection_endpoints transport_endpoints(std::uint64_t connection_id, std::string_view remote_address, std::uint16_t remote_port) noexcept {
        return connection_endpoints(connection_id, {}, ip_endpoint(ip_address::try_parse(remote_address).value_or(ip_address{}), remote_port));
    }

    const context_worker_services* worker_services_;
    std::reference_wrapper<const ::ruvia::stop_token> worker_stop_token_;
    connection_info info_{connection_info::plain({}, {})};
    inbound_buffer_account* inbound_buffers_{nullptr};
    const route_table* routes_{nullptr};
    bool peer_trusted_{false};
    tls_served_certificate* served_certificate_{nullptr};
    std::string_view alternative_service_{};
    request_stream_callback_ref request_stream_{};
    connection_lifecycle* lifecycle_{nullptr};
    const borrowed_clients* router_clients_{nullptr};
    const worker_state_registry* router_states_{nullptr};
};

// Lightweight per-request services view: borrows the immutable per-connection
// block via a single pointer and carries only small per-request/per-dispatch
// overrides so copying into request coroutine frames stays compact.
class context_services final {
public:
    using lazy_stop_token_fn_type = const ::ruvia::stop_token* (*)(void*, const ::ruvia::stop_token&) noexcept;
    using wire_read_all_fn_type = context_request_body_binding::wire_read_all_fn_type;

    context_services() = delete;

    explicit context_services(const connection_context_services& connection) noexcept :
        connection_(&connection),
        routes_(connection.routes_),
        router_clients_(connection.router_clients_),
        router_states_(connection.router_states_),
        stop_token_(connection.worker_stop_token_) {}
    context_services(connection_context_services&&) = delete;

    [[nodiscard]] constexpr worker_client_registry_view client_registries() const noexcept {
        return connection_->worker_services_->clients_.with_overlay(router_clients_);
    }

    [[nodiscard]] constexpr worker_client_registry_view base_client_registries() const noexcept {
        return connection_->worker_services_->clients_;
    }

    [[nodiscard]] constexpr const borrowed_clients* router_clients() const noexcept {
        return router_clients_;
    }

    [[nodiscard]] const worker_state_registry* base_worker_states() const noexcept {
        return connection_->worker_services_->states_;
    }

    [[nodiscard]] constexpr const worker_state_registry* router_states() const noexcept {
        return router_states_;
    }

    // Either argument may be null to keep the worker's own capability.
    void bind_router_capabilities(const borrowed_clients* clients, const worker_state_registry* states) noexcept {
        router_clients_ = clients;
        router_states_ = states;
    }

    [[nodiscard]] detail::rate_limiter* rate_limiter() const noexcept {
        return route_rate_limiter_ != nullptr ? route_rate_limiter_ : connection_->worker_services_->rate_limiter_;
    }

    [[nodiscard]] const ruvia::env* env() const noexcept {
        return connection_->worker_services_->env_;
    }

    [[nodiscard]] inbound_buffer_account* inbound_buffers() const noexcept {
        return connection_->inbound_buffers_;
    }

    [[nodiscard]] constexpr std::size_t max_decoded_body_bytes() const noexcept {
        return connection_->worker_services_->max_decoded_body_bytes_;
    }

    [[nodiscard]] constexpr http_request_target_policy request_target_policy() const noexcept {
        return connection_->worker_services_->request_target_policy_;
    }

    // Ceiling for this request's decoded Content-Encoding representation. A
    // route's body_limit bounds what the route reads, not only the wire
    // bytes: a small compressed body must not inflate past it up to the
    // worker-wide bound.
    [[nodiscard]] constexpr std::size_t max_decoded_request_body_bytes() const noexcept {
        const auto max_worker = connection_->worker_services_->max_decoded_body_bytes_;
        return route_body_limit_ != 0 && route_body_limit_ < max_worker ? route_body_limit_ : max_worker;
    }

    void bind_route_body_limit(std::size_t limit) noexcept {
        route_body_limit_ = limit;
    }

    [[nodiscard]] constexpr std::size_t route_body_limit() const noexcept {
        return route_body_limit_;
    }

    void bind_request_tail(context_request_tail_state& tail) noexcept {
        tail_ = &tail;
    }
    void bind_request_tail(context_request_tail_state&&) = delete;

    void bind_request_transport(const context_request_transport& transport) noexcept {
        transport_ = &transport;
    }
    void bind_request_transport(context_request_transport&&) = delete;

    void bind_request_body_binding(const context_request_body_binding& binding) noexcept {
        body_binding_ = &binding;
    }
    void bind_request_body_binding(context_request_body_binding&&) = delete;

    [[nodiscard]] request_io_metrics* io_metrics() const noexcept {
        return tail_ != nullptr ? tail_->io_metrics_ : nullptr;
    }

    [[nodiscard]] dispatched_router_scope* router_scope() const noexcept {
        return tail_ != nullptr ? tail_->router_scope_ : nullptr;
    }

    void disable_response_coding() const noexcept {
        if (auto* const scope = router_scope()) {
            scope->disable_response_coding();
        }
    }

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return connection_->worker_services_->worker_.get();
    }

    [[nodiscard]] const ::ruvia::stop_token& stop_token() const noexcept {
        if (lazy_stop_token_fn_ != nullptr) {
            return *lazy_stop_token_fn_(lazy_stop_target_, stop_token_.get());
        }
        return stop_token_.get();
    }

    [[nodiscard]] const ::ruvia::stop_token& worker_stop_token() const noexcept {
        return connection_->worker_stop_token_.get();
    }

    // A transport that can observe the client leaving binds a request stop
    // that also fires then, on a request-local copy; `token` must observe the previous one and
    // outlive every context dispatched with these services.
    void bind_stop_token(const ::ruvia::stop_token& token) noexcept {
        stop_token_ = token;
        lazy_stop_token_fn_ = nullptr;
        lazy_stop_target_ = nullptr;
    }
    void bind_stop_token(::ruvia::stop_token&&) = delete;

    void bind_lazy_stop_token(void* target, lazy_stop_token_fn_type resolve) noexcept {
        lazy_stop_target_ = target;
        lazy_stop_token_fn_ = resolve;
    }

    void bind_early_data(bool value) noexcept {
        early_data_ = value;
    }
    [[nodiscard]] bool early_data() const noexcept {
        return early_data_;
    }

    [[nodiscard]] request_body_state body_state() const noexcept {
        return transport_ != nullptr ? transport_->body_state_ : request_body_state{};
    }

    [[nodiscard]] std::optional<http_priority> request_priority() const noexcept {
        const auto* control = transport_ != nullptr ? transport_->stream_control_ : nullptr;
        return control != nullptr ? control->priority_() : std::nullopt;
    }
    [[nodiscard]] bool request_reset() const noexcept {
        const auto* control = transport_ != nullptr ? transport_->stream_control_ : nullptr;
        return control != nullptr && control->reset_requested_;
    }
    void reset_request(request_reset_code error) const {
        if (auto* control = transport_ != nullptr ? transport_->stream_control_ : nullptr) {
            if (!control->reset_requested_) {
                control->reset_requested_ = true;
                control->reset_(error);
            }
        } else {
            abort_connection();
        }
    }

    [[nodiscard]] const route_table* routes() const noexcept {
        return routes_;
    }

    // Every dispatch path hands the context the table it may re-enter, which
    // also selects the not-found handler for the request path when the
    // handler asks for one. The route table is server-owned and outlives every
    // dispatched request.
    void bind_routes(const route_table& routes_value) noexcept {
        routes_ = &routes_value;
    }
    void bind_routes(route_table&&) = delete;
    void bind_route_rate_limiter(detail::rate_limiter& limiter) noexcept {
        route_rate_limiter_ = &limiter;
    }

    void clear_request_stream() noexcept {
        request_stream_cleared_ = true;
    }

    [[nodiscard]] context_routing_overlay save_routing_overlay() const noexcept {
        return {
            .routes_ = routes_,
            .route_rate_limiter_ = route_rate_limiter_,
            .router_clients_ = router_clients_,
            .router_states_ = router_states_,
            .route_body_limit_ = route_body_limit_,
            .request_stream_cleared_ = request_stream_cleared_,
        };
    }

    void restore_routing_overlay(const context_routing_overlay& overlay) noexcept {
        routes_ = overlay.routes_;
        route_rate_limiter_ = overlay.route_rate_limiter_;
        router_clients_ = overlay.router_clients_;
        router_states_ = overlay.router_states_;
        route_body_limit_ = overlay.route_body_limit_;
        request_stream_cleared_ = overlay.request_stream_cleared_;
    }

    [[nodiscard]] constexpr body_reader* wire_request_body() const noexcept {
        return body_binding_ != nullptr ? body_binding_->wire_body_reader_ : nullptr;
    }

    [[nodiscard]] constexpr bool has_wire_read_all() const noexcept {
        return body_binding_ != nullptr && body_binding_->wire_read_all_fn_ != nullptr;
    }

    [[nodiscard]] constexpr void* wire_read_all_target() const noexcept {
        return body_binding_ != nullptr ? body_binding_->wire_read_all_target_ : nullptr;
    }

    [[nodiscard]] constexpr wire_read_all_fn_type wire_read_all_fn() const noexcept {
        return body_binding_ != nullptr ? body_binding_->wire_read_all_fn_ : nullptr;
    }

    [[nodiscard]] task<std::string_view> read_all_wire_request_body(std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation = {}) const {
        if (body_binding_ == nullptr || body_binding_->wire_read_all_fn_ == nullptr) {
            throw std::logic_error("wire request body does not support read_all");
        }
        return body_binding_->wire_read_all_fn_(body_binding_->wire_read_all_target_, body, reservation, max_bytes, std::move(operation));
    }

    [[nodiscard]] const http_request_trailers* request_trailers() const noexcept {
        if (body_binding_ == nullptr) {
            return nullptr;
        }
        if (body_binding_->trailers_published_ != nullptr && !*body_binding_->trailers_published_) {
            return nullptr;
        }
        return body_binding_->trailers_;
    }

    [[nodiscard]] http_interim_response_output* interim_output() const noexcept {
        return transport_ != nullptr ? transport_->channels_.interim_output_ : nullptr;
    }

    [[nodiscard]] http_connection_advertisement_output* connection_advertisements() const noexcept {
        return transport_ != nullptr ? transport_->channels_.connection_advertisements_ : nullptr;
    }

    [[nodiscard]] http_push_output* push_output() const noexcept {
        return transport_ != nullptr ? transport_->channels_.push_output_ : nullptr;
    }

    [[nodiscard]] constexpr context_response_output& response_output() noexcept {
        return response_output_;
    }

    [[nodiscard]] constexpr const context_response_output& response_output() const noexcept {
        return response_output_;
    }

    void bind_response_stream(response_stream_writer& value) noexcept {
        response_output_ = context_response_output::response_stream(value);
    }

    [[nodiscard]] std::size_t dispatch_depth() const noexcept {
        return dispatch_depth_;
    }

    // Subrequests inherit the parent connection identity, one dispatch level deeper.
    // The parent context and its tail outlive the subrequest coroutine.
    [[nodiscard]] context_services for_subrequest(const ::ruvia::stop_token& stop_token_value) const noexcept {
        context_services services(*connection_);
        services.bind_stop_token(stop_token_value);
        services.routes_ = routes_;
        services.route_rate_limiter_ = route_rate_limiter_;
        services.router_clients_ = router_clients_;
        services.router_states_ = router_states_;
        services.tail_ = tail_;
        services.dispatch_depth_ = static_cast<std::uint8_t>(dispatch_depth_ + 1U);
        services.early_data_ = early_data_;
        services.request_stream_cleared_ = true;
        return services;
    }
    context_services for_subrequest(::ruvia::stop_token&&) const = delete;

    // Server-owned static-file policy. When response compression is enabled,
    // static_file() may negotiate an indexed precompressed variant. It never
    // performs request-time file compression.
    [[nodiscard]] constexpr bool precompressed_static_files() const noexcept {
        return connection_->worker_services_->precompressed_static_files_;
    }

    [[nodiscard]] constexpr std::optional<timeout_duration> file_io_timeout() const noexcept {
        return connection_->worker_services_->file_io_timeout_;
    }

    [[nodiscard]] const connection_failure_sink& connection_failure() const noexcept {
        return *connection_->worker_services_->connection_failure_;
    }

    // The request's Accept-Encoding selection as admission folded it, or
    // null for a context created outside admission. A failed negotiation is a
    // selection whose acceptable() is false.
    [[nodiscard]] const http_response_coding_selection* response_coding() const noexcept {
        return (tail_ != nullptr && tail_->response_coding_) ? &*tail_->response_coding_ : nullptr;
    }

    [[nodiscard]] const std::optional<std::chrono::steady_clock::time_point>& pinned_arrival() const noexcept {
        static constexpr std::optional<std::chrono::steady_clock::time_point> none{};
        return tail_ != nullptr ? tail_->pinned_arrival_ : none;
    }

    [[nodiscard]] const worker_state_registry* worker_states() const noexcept {
        return router_states_ != nullptr ? router_states_ : connection_->worker_services_->states_;
    }

    [[nodiscard]] constexpr const connection_info* resolved_connection_info() const noexcept {
        return tail_ != nullptr ? tail_->connection_info_ : nullptr;
    }

    [[nodiscard]] constexpr const connection_info& get_connection_info() const noexcept {
        return (tail_ != nullptr && tail_->connection_info_ != nullptr) ? *tail_->connection_info_ : connection_->info_;
    }

    // The connection metadata one request sees. Identical to get_connection_info() unless
    // the peer is a configured trusted proxy, in which case its forwarding
    // headers name the client. Resolved per request rather than per connection:
    // each keep-alive request may carry different forwarding headers. Admission
    // resolves it once and stores it on http_response_tail, so every context
    // created for the request reads get_connection_info().
    [[nodiscard]] connection_info resolve_connection_info(const http_request& request) const noexcept;

    // The RFC 9110 §7.4 facts of the transport connection, never of a
    // forwarded hop: whether its peer is a trusted gateway, and the
    // certificate it presented (null for cleartext and for subrequests).
    [[nodiscard]] constexpr bool peer_trusted() const noexcept {
        return dispatch_depth_ == 0 && connection_->peer_trusted_;
    }

    [[nodiscard]] constexpr tls_served_certificate* served_certificate() const noexcept {
        return dispatch_depth_ == 0 ? connection_->served_certificate_ : nullptr;
    }
    [[nodiscard]] connection_lifecycle* connection_lifecycle_value() const noexcept {
        return connection_->lifecycle_;
    }
    void note_connection_request() const noexcept {
        connection_->note_connection_request();
    }
    void set_connection_close_reason(connection_close_reason reason) const noexcept {
        connection_->set_connection_close_reason(reason);
    }
    [[nodiscard]] std::shared_ptr<void> connection_state() const noexcept {
        const auto* lifecycle = connection_->lifecycle_;
        return lifecycle == nullptr ? std::shared_ptr<void>{} : lifecycle->state();
    }
    void abort_connection() const noexcept {
        if (auto* lifecycle = connection_->lifecycle_) {
            lifecycle->abort();
        }
    }
    [[nodiscard]] bool connection_aborted() const noexcept {
        const auto* lifecycle = connection_->lifecycle_;
        return lifecycle != nullptr && lifecycle->aborted();
    }
    [[nodiscard]] std::string_view remote_address() const noexcept {
        return get_connection_info().remote_text_;
    }

    [[nodiscard]] constexpr std::string_view alternative_service() const noexcept {
        return dispatch_depth_ == 0 ? connection_->alternative_service_ : std::string_view{};
    }

    // Empty unless the connection's listener is a listener_dispatch::request_stream one.
    [[nodiscard]] constexpr request_stream_callback_ref request_stream() const noexcept {
        return request_stream_cleared_ ? request_stream_callback_ref{} : connection_->request_stream_;
    }

private:
    const connection_context_services* connection_;
    const context_request_transport* transport_{nullptr};
    const context_request_body_binding* body_binding_{nullptr};
    context_request_tail_state* tail_{nullptr};
    const route_table* routes_{nullptr};
    detail::rate_limiter* route_rate_limiter_{nullptr};
    const borrowed_clients* router_clients_{nullptr};
    const worker_state_registry* router_states_{nullptr};
    std::size_t route_body_limit_{0};
    std::reference_wrapper<const ::ruvia::stop_token> stop_token_;
    lazy_stop_token_fn_type lazy_stop_token_fn_{nullptr};
    void* lazy_stop_target_{nullptr};
    context_response_output response_output_{};
    std::uint8_t dispatch_depth_{0};
    bool early_data_{false};
    bool request_stream_cleared_{false};
};

inline context_services connection_context_services::make_request_services() const& noexcept {
    return context_services(*this);
}

// Adds the listener's Alt-Svc advertisement (RFC 7838 §3) to a final
// response. An application that set its own Alt-Svc field keeps it: the
// advertisement is a default, never a second, conflicting field.
inline void apply_alternative_service(http_response& response, std::string_view value) {
    if (!value.empty() && !response.header("Alt-Svc").has_value()) {
        response.header("Alt-Svc", value);
    }
}

[[nodiscard]] inline bool is_inbound_request_cancellation(const std::exception_ptr& exception, const context_services& services) noexcept {
    if (exception == nullptr || (!services.connection_aborted() && !services.request_reset() && !services.worker_stop_token().stop_requested())) {
        return false;
    }
    try {
        std::rethrow_exception(exception);
    } catch (const inbound_transport_error&) {
        return false;
    } catch (const std::system_error& error) {
        const auto& code = error.code();
        return code == std::errc::operation_canceled || code == asio::error::operation_aborted || code == make_error_code(http_client_errc::closing);
    } catch (...) {
        return false;
    }
}

inline void rethrow_if_inbound_request_cancellation(const std::exception_ptr& exception, const context_services& services) {
    if (is_inbound_request_cancellation(exception, services)) {
        throw inbound_transport_error(asio::error::operation_aborted, "inbound request cancelled");
    }
}

}  // namespace detail
}  // namespace ruvia
