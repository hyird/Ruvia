#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "capability/worker_state.h"
#include "context/context_access.h"
#include "file/static_root_index.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/detail/route_registration.h"
#include "ruvia/http_error.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/middleware.h"
#include "ruvia/move_only_function.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_handshake_common.h"

namespace ruvia::detail {

// What a registered route runs, as one closed set of alternatives. Each
// alternative carries the handler's invoke thunk together with the route
// metadata only that shape may have, so a route cannot claim a streaming or
// websocket mode while holding a buffered handler. The handler's target is
// worker-bound and lives in each worker's route_table, never here.

class route_endpoint;

class buffered_route_endpoint final {
public:
    [[nodiscard]] route_handler::invoke_type invoke() const noexcept {
        return invoke_;
    }

private:
    friend class route_endpoint;

    explicit buffered_route_endpoint(route_handler::invoke_type invoke) noexcept :
        invoke_(invoke) {}

    route_handler::invoke_type invoke_;
};

class response_stream_route_endpoint final {
public:
    [[nodiscard]] route_stream_handler::invoke_type invoke() const noexcept {
        return invoke_;
    }

private:
    friend class route_endpoint;

    explicit response_stream_route_endpoint(route_stream_handler::invoke_type invoke) noexcept :
        invoke_(invoke) {}

    route_stream_handler::invoke_type invoke_;
};

enum class tunnel_request_kind : std::uint8_t {
    connect,
    extended_connect,
    protocol_upgrade,
    connect_udp,
};

[[nodiscard]] inline tunnel_request_kind classify_connect_tunnel(std::string_view protocol) noexcept {
    if (protocol.empty()) {
        return tunnel_request_kind::connect;
    }
    return protocol == "connect-udp" ? tunnel_request_kind::connect_udp : tunnel_request_kind::extended_connect;
}

class tunnel_route_endpoint final {
public:
    [[nodiscard]] route_stream_handler::invoke_type invoke() const noexcept {
        return invoke_;
    }
    [[nodiscard]] std::string_view protocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return protocol_;
    }
    std::string_view protocol() const&& = delete;
    [[nodiscard]] tunnel_request_kind kind() const noexcept {
        return kind_;
    }
    [[nodiscard]] const http_tunnel_route_config& config() const& noexcept RUVIA_LIFETIMEBOUND {
        return config_;
    }
    const http_tunnel_route_config& config() const&& = delete;

private:
    friend class route_endpoint;
    tunnel_route_endpoint(route_stream_handler::invoke_type invoke, std::string_view protocol, tunnel_request_kind kind, http_tunnel_route_config config) :
        invoke_(invoke),
        protocol_(protocol),
        kind_(kind),
        config_(config) {}
    route_stream_handler::invoke_type invoke_;
    std::string protocol_;
    tunnel_request_kind kind_;
    http_tunnel_route_config config_;
};

class websocket_route_endpoint final {
public:
    websocket_route_endpoint(route_stream_handler::invoke_type invoke, websocket_route_config&& config);
    ~websocket_route_endpoint() = default;
    websocket_route_endpoint(const websocket_route_endpoint&) = delete;
    websocket_route_endpoint& operator=(const websocket_route_endpoint&) = delete;
    websocket_route_endpoint(websocket_route_endpoint&&) noexcept = default;
    websocket_route_endpoint& operator=(websocket_route_endpoint&&) = delete;

    [[nodiscard]] route_stream_handler::invoke_type invoke() const noexcept {
        return invoke_;
    }

    [[nodiscard]] std::span<const std::string_view> subprotocols() const& noexcept RUVIA_LIFETIMEBOUND {
        return subprotocols_;
    }
    std::span<const std::string_view> subprotocols() const&& = delete;

    [[nodiscard]] websocket_handshake_validation_options handshake_validation() const& noexcept RUVIA_LIFETIMEBOUND {
        return {.supported_subprotocols_ = subprotocols_, .require_subprotocol_ = config_.require_subprotocol_};
    }
    websocket_handshake_validation_options handshake_validation() const&& = delete;

    [[nodiscard]] const websocket_lifecycle_options& lifecycle() const& noexcept RUVIA_LIFETIMEBOUND {
        return config_.lifecycle_;
    }
    const websocket_lifecycle_options& lifecycle() const&& = delete;

    [[nodiscard]] const websocket_server_deflate_options& deflate() const& noexcept RUVIA_LIFETIMEBOUND {
        return config_.deflate_;
    }
    const websocket_server_deflate_options& deflate() const&& = delete;

    [[nodiscard]] protocol_byte_limit message_limit(std::size_t server_limit) const {
        const auto local = config_.max_message_bytes_.maximum();
        return protocol_byte_limit::limited(local && *local < server_limit ? *local : server_limit);
    }

    [[nodiscard]] protocol_byte_limit send_message_limit(std::size_t server_limit) const {
        const auto local = config_.max_send_message_bytes_.maximum();
        return local ? protocol_byte_limit::limited(*local) : protocol_byte_limit::limited(server_limit);
    }

private:
    route_stream_handler::invoke_type invoke_;
    websocket_route_config config_;
    // Moving the vector preserves its string elements, including inline text.
    // Copying the views would instead leave them pointing into the source.
    std::vector<std::string_view> subprotocols_;
};

// Startup-built endpoint contract, validated once when the process route plan
// is compiled. The handler shape and its only legal route metadata live in the
// same alternative.
class route_endpoint final {
public:
    route_endpoint(const route_endpoint&) = delete;
    route_endpoint& operator=(const route_endpoint&) = delete;
    route_endpoint(route_endpoint&&) noexcept = default;
    route_endpoint& operator=(route_endpoint&&) = delete;

    [[nodiscard]] static route_endpoint buffered(route_handler::invoke_type invoke) {
        return route_endpoint(buffered_route_endpoint(invoke));
    }

    [[nodiscard]] static route_endpoint response_stream(route_stream_handler::invoke_type invoke) {
        return route_endpoint(response_stream_route_endpoint(invoke));
    }

    [[nodiscard]] static route_endpoint websocket(route_stream_handler::invoke_type invoke, websocket_route_config config) {
        return route_endpoint(websocket_route_endpoint(invoke, std::move(config)));
    }

    [[nodiscard]] static http_tunnel_route_config validate_tunnel_config(tunnel_request_kind kind, http_tunnel_route_config config) {
        if (kind == tunnel_request_kind::connect_udp) {
            config.datagrams_ = true;
        }
        if (config.datagrams_ && kind == tunnel_request_kind::connect) {
            throw std::invalid_argument("HTTP Datagrams require an upgrade-protocol tunnel route");
        }
        if (config.peer_transport_fin_timeout_.value() <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("CONNECT peer transport FIN timeout must be greater than zero");
        }
        if (config.idle_timeout_.has_value() && config.idle_timeout_->value() <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("CONNECT idle timeout must be greater than zero");
        }
        return config;
    }

    [[nodiscard]] static route_endpoint tunnel(route_stream_handler::invoke_type invoke, std::string_view protocol, http_tunnel_route_config config) {
        if (!protocol.empty()) {
            if (!is_valid_http_header_name(protocol)) {
                throw std::invalid_argument("CONNECT protocol must be an HTTP token");
            }
            if (http_ascii_equals_ignore_case(protocol, "websocket")) {
                throw std::invalid_argument("websocket routes must use websocket()");
            }
        }
        const auto kind = classify_connect_tunnel(protocol);
        config = validate_tunnel_config(kind, config);
        return route_endpoint(tunnel_route_endpoint(invoke, protocol, kind, config));
    }

    [[nodiscard]] const tunnel_route_endpoint* tunnel() const& noexcept {
        return std::get_if<tunnel_route_endpoint>(&value_);
    }
    const tunnel_route_endpoint* tunnel() const&& = delete;

    [[nodiscard]] const buffered_route_endpoint* buffered() const& noexcept {
        return std::get_if<buffered_route_endpoint>(&value_);
    }
    [[nodiscard]] const buffered_route_endpoint* buffered() const&& = delete;

    [[nodiscard]] const response_stream_route_endpoint* response_stream() const& noexcept {
        return std::get_if<response_stream_route_endpoint>(&value_);
    }
    [[nodiscard]] const response_stream_route_endpoint* response_stream() const&& = delete;

    [[nodiscard]] const websocket_route_endpoint* websocket() const& noexcept {
        return std::get_if<websocket_route_endpoint>(&value_);
    }
    [[nodiscard]] const websocket_route_endpoint* websocket() const&& = delete;

    // The streaming handler thunk, or null for a buffered-response endpoint.
    [[nodiscard]] route_stream_handler::invoke_type stream_invoke() const noexcept {
        if (const auto* endpoint = response_stream()) {
            return endpoint->invoke();
        }
        if (const auto* endpoint = websocket()) {
            return endpoint->invoke();
        }
        if (const auto* endpoint = tunnel()) {
            return endpoint->invoke();
        }
        return nullptr;
    }

private:
    friend class router;

    using value_type = std::variant<buffered_route_endpoint, response_stream_route_endpoint, websocket_route_endpoint, tunnel_route_endpoint>;

    template <typename endpoint_type>
    explicit route_endpoint(endpoint_type endpoint) noexcept :
        value_(std::move(endpoint)) {}

    value_type value_;
};

struct route_param_predicate final {
    std::string name_;
    move_only_function<bool(std::string_view) const> test_;
};

class route_entry final {
public:
    struct init_type final {
        std::size_t index_{0};
        bool is_controller_{true};
        std::size_t target_slot_{0};
        inline_member_action member_action_{};
        http_known_method method_;
        // Non-empty only for an extension-method route, where it is the exact,
        // case-sensitive wire token (RFC 9110 9.1) and `method` is unknown.
        // Known methods keep the enum as their identity so the routing fast
        // path never compares strings.
        std::string_view method_token_{};
        std::string_view path_;
        route_endpoint endpoint_;
        bool dynamic_{false};
    };

    route_entry(init_type init) :
        index_(init.index_),
        is_controller_(init.is_controller_),
        target_slot_(init.target_slot_),
        member_action_(init.member_action_),
        method_(init.method_),
        method_token_(init.method_token_),
        path_(init.path_),
        endpoint_(std::move(init.endpoint_)),
        dynamic_(init.dynamic_) {}
    route_entry(const route_entry&) = delete;
    route_entry& operator=(const route_entry&) = delete;
    route_entry(route_entry&&) noexcept = default;
    route_entry& operator=(route_entry&&) = delete;

    [[nodiscard]] std::size_t index() const noexcept {
        return index_;
    }

    [[nodiscard]] bool is_controller() const noexcept {
        return is_controller_;
    }

    [[nodiscard]] std::size_t target_slot() const noexcept {
        return target_slot_;
    }

    [[nodiscard]] const inline_member_action& member_action() const noexcept {
        return member_action_;
    }

    [[nodiscard]] http_known_method method() const noexcept {
        return method_;
    }

    // Empty unless this is an extension-method route.
    [[nodiscard]] std::string_view method_token() const noexcept {
        return method_token_;
    }

    [[nodiscard]] std::string_view path() const noexcept {
        return path_;
    }

    [[nodiscard]] const route_endpoint& endpoint() const noexcept {
        return endpoint_;
    }

    [[nodiscard]] bool dynamic() const noexcept {
        return dynamic_;
    }

    // A ceiling declared by one of this route's middlewares, or 0 for none.
    // Read before the body is accepted, so it bounds what is buffered rather
    // than what a handler later sees.
    [[nodiscard]] std::size_t max_request_body_bytes() const noexcept {
        return max_request_body_bytes_;
    }

    [[nodiscard]] std::span<const std::string_view> param_names() const noexcept {
        return param_names_;
    }

    [[nodiscard]] std::size_t middleware_offset() const noexcept {
        return middleware_offset_;
    }

    [[nodiscard]] std::size_t middleware_count() const noexcept {
        return middleware_count_;
    }

    [[nodiscard]] bool has_middleware() const noexcept {
        return middleware_count_ != 0;
    }

    // True when at least one frame in this route's range is a path-scoped
    // middleware whose scope covers only part of the route's request paths;
    // dispatch then checks the request path before running such a frame.
    [[nodiscard]] bool has_conditional_middleware() const noexcept {
        return conditional_middleware_;
    }

private:
    friend class router;
    friend class route_table;

    struct param_binding final {
        std::shared_ptr<const route_param_predicate> rule_;
        std::size_t capture_{};
    };

    [[nodiscard]] bool accepts(std::span<const std::string_view> values) const;

    std::size_t index_;
    bool is_controller_;
    std::size_t target_slot_;
    inline_member_action member_action_;
    http_known_method method_;
    std::string method_token_;
    std::string path_;
    route_endpoint endpoint_;
    bool dynamic_{false};
    std::size_t max_request_body_bytes_{0};
    std::span<const std::string_view> param_names_{};
    std::vector<param_binding> predicates_;
    // Same method, protocol and trie leaf. At most one unguarded fallback.
    const route_entry* alternative_{nullptr};
    std::size_t middleware_offset_{0};
    std::size_t middleware_count_{0};
    bool conditional_middleware_{false};
};
class route_table;

template <typename callback_type>
using callback_registration = std::unique_ptr<callback_type>;

template <typename handler_type>
struct scoped_fallback final {
    std::string prefix_;
    callback_registration<handler_type> handler_;
};

// The one immutable route plan of a process run, compiled once at startup and
// shared by every worker: every route with its endpoint metadata, limits and
// parameter names, the middleware frame layout, the lookup indices, and the
// error/not-found fallbacks. Workers bind only their own handler targets and
// middleware instances to it (route_table), by route and frame index.
class compiled_route_plan final {
public:
    compiled_route_plan() = default;

    compiled_route_plan(const compiled_route_plan&) = delete;
    compiled_route_plan& operator=(const compiled_route_plan&) = delete;
    compiled_route_plan(compiled_route_plan&&) = delete;
    compiled_route_plan& operator=(compiled_route_plan&&) = delete;

    [[nodiscard]] bool has_route_rate_limit() const noexcept {
        return has_route_rate_limit_;
    }

    [[nodiscard]] std::span<const controller_descriptor> controllers() const noexcept {
        return controllers_;
    }

    [[nodiscard]] std::span<const callable_descriptor> callables() const noexcept {
        return callables_;
    }

private:
    friend class route_table;
    friend class router;
    friend class controller_store;

    static constexpr std::size_t routable_method_count = 7;
    static constexpr std::size_t no_route_index = (std::numeric_limits<std::size_t>::max)();

    struct static_route_slot final {
        std::uint64_t hash_{};
        std::size_t route_index_{no_route_index};
    };

    struct extension_path_type final {
        std::string_view path_;
        std::span<const std::string_view> methods_;
    };

    struct dynamic_node_type;

    struct dynamic_static_child_type final {
        std::string_view segment_;
        dynamic_node_type* node_{nullptr};
    };

    struct dynamic_node_type final {
        dynamic_node_type() :
            static_children_() {}

        std::vector<dynamic_static_child_type> static_children_;
        dynamic_node_type* param_child_{nullptr};
        const route_entry* route_{nullptr};
        const route_entry* wildcard_{nullptr};
    };

    struct connect_protocol_index_type final {
        explicit connect_protocol_index_type(std::string_view value) :
            protocol_(value) {}
        std::string protocol_;
        dynamic_node_type root_;
    };

    std::vector<controller_descriptor> controllers_;
    std::vector<callable_descriptor> callables_;
    std::vector<route_entry> routes_;
    // One descriptor per middleware instance a worker materializes. Frames
    // name their instance by index, so an app-wide middleware is one instance
    // shared by every route of a worker.
    std::vector<controller_middleware_descriptor> middleware_instances_;
    std::vector<std::size_t> middleware_frame_instances_;
    // Parallel to middleware_frame_instances_: the path scope a conditional
    // frame checks at dispatch, or empty for an unconditional frame. Only
    // routes flagged has_conditional_middleware() read it. Views borrow the
    // registration-owned use_at prefixes, which outlive every plan.
    std::vector<std::string_view> middleware_scopes_;
    // A contiguous block at the end of the frames: the app-wide middlewares
    // that declared they also run when no route matched.
    std::size_t unmatched_middleware_offset_{0};
    std::size_t unmatched_middleware_count_{0};
    bool unmatched_conditional_middleware_{false};
    std::vector<std::string_view> param_names_;
    // Sorted by case-sensitive method token, then canonical path.
    std::vector<std::size_t> extension_route_indices_;
    // Sorted distinct canonical paths, naming every registered token for
    // 405/OPTIONS Allow in registration order. The spans slice
    // extension_methods_ and borrow the routes' own path and token storage.
    std::vector<extension_path_type> extension_paths_;
    std::vector<std::string_view> extension_methods_;
    std::vector<std::size_t> connect_route_indices_;
    std::vector<connect_protocol_index_type> connect_protocols_;
    std::vector<static_route_slot> static_slots_;
    std::array<dynamic_node_type, routable_method_count> dynamic_roots_;
    std::vector<dynamic_node_type> dynamic_node_arena_;
    // Distinct registered route patterns, sorted, so url_for finds its pattern
    // by binary search.
    std::vector<std::string_view> url_patterns_;
    http_error_handler_ref error_handler_{nullptr};
    http_not_found_handler_ref not_found_handler_{nullptr};
    // Sealed host registrations outlive the plan, descendants before ancestors.
    std::span<const scoped_fallback<http_error_handler>> prefix_error_handlers_;
    std::span<const scoped_fallback<http_not_found_handler>> prefix_not_found_handlers_;
    std::uint32_t static_method_mask_{0};
    std::uint32_t dynamic_method_mask_{0};
    std::size_t static_slot_mask_{};
    bool has_route_rate_limit_{false};
};

using compiled_route_plan_ptr_type = std::unique_ptr<const compiled_route_plan>;

// Lightweight, self-contained route-resolution result types. A materialized
// resolution is a match, method-not-allowed, not-found, rejection or a
// predicate failure to deliver through the request's normal exception path.

inline constexpr std::size_t max_route_params = 16;
class route_entry;

class route_match final {
public:
    [[nodiscard]] std::span<const std::string_view> values() const& noexcept {
        return std::span(views_).first(param_count_);
    }
    [[nodiscard]] std::span<const std::string_view> values() const&& = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return param_count_;
    }

    void clear() noexcept {
        param_count_ = 0;
    }

    void truncate(std::size_t count) noexcept {
        param_count_ = count <= param_count_ ? count : param_count_;
    }

    [[nodiscard]] bool add(std::string_view value) noexcept {
        if (param_count_ >= max_route_params) {
            return false;
        }

        views_[param_count_++] = value;
        return true;
    }

private:
    std::array<std::string_view, max_route_params> views_{};
    std::size_t param_count_{0};
};

class route_not_found final {
private:
    friend class route_resolution;
    constexpr route_not_found() noexcept = default;
};

// A target that names no resource at all (rootless or dot-segment path): no
// route and no document-root file may answer it, only the not-found path.
class route_rejected final {
private:
    friend class route_resolution;
    constexpr route_rejected() noexcept = default;
};

class route_method_not_allowed final {
public:
    [[nodiscard]] constexpr std::uint32_t allowed_methods() const noexcept {
        return allowed_methods_;
    }
    // The distinct extension tokens registered on the resource, for Allow.
    // Borrowed from the compiled route plan.
    [[nodiscard]] constexpr std::span<const std::string_view> extension_methods() const noexcept {
        return extension_methods_;
    }

private:
    friend class route_resolution;

    constexpr route_method_not_allowed(std::uint32_t allowed_methods, std::span<const std::string_view> extension_methods) noexcept :
        allowed_methods_(allowed_methods),
        extension_methods_(extension_methods) {}

    std::uint32_t allowed_methods_;
    std::span<const std::string_view> extension_methods_;
};

class resolved_route final {
public:
    // Process-invariant route data from the compiled plan.
    [[nodiscard]] const route_entry& route() const noexcept {
        return *route_;
    }

    // The resolving worker's handler. handler() requires a buffered-response
    // endpoint; stream_handler() a response-stream, websocket or tunnel one.
    [[nodiscard]] route_handler handler() const noexcept;
    [[nodiscard]] route_stream_handler stream_handler() const noexcept;

    // Static routes carry an empty match; dynamic routes carry their captured
    // values in the same value object. Callers never need a nullable match side
    // channel.
    [[nodiscard]] const route_match& match() const& noexcept {
        return match_;
    }
    [[nodiscard]] const route_match& match() const&& = delete;

    [[nodiscard]] context_route_match context_match() const& noexcept RUVIA_LIFETIMEBOUND {
        return {route_->path(), route_->param_names(), match_.values(), reinterpret_cast<std::uintptr_t>(route_)};
    }
    context_route_match context_match() const&& = delete;

private:
    friend class route_resolution;

    resolved_route(const route_entry& route, void* handler_target) noexcept :
        route_(&route),
        handler_target_(handler_target) {}

    resolved_route(const route_entry& route, void* handler_target, const route_match& match) noexcept :
        route_(&route),
        handler_target_(handler_target),
        match_(match) {}

    const route_entry* route_;
    void* handler_target_;
    route_match match_;
};

class route_resolution final {
public:
    route_resolution() noexcept :
        value_(route_not_found{}) {}

    [[nodiscard]] static route_resolution resolved(const route_entry& route, void* handler_target) noexcept {
        return route_resolution(resolved_route(route, handler_target));
    }

    [[nodiscard]] static route_resolution resolved(const route_entry& route, void* handler_target, const route_match& match) noexcept {
        return route_resolution(resolved_route(route, handler_target, match));
    }

    // The mask spans only classified methods, so it can be empty for a resource
    // that has extension-method routes. A non-empty `extension_methods` alone
    // still makes the resource exist, so an extension-only path answers 405
    // with an Allow built from its tokens instead of collapsing to 404.
    [[nodiscard]] static route_resolution method_not_allowed(std::uint32_t allowed_methods, std::span<const std::string_view> extension_methods) noexcept {
        if (allowed_methods == 0 && extension_methods.empty()) {
            return route_resolution();
        }
        // Every existing resource also has an automatic OPTIONS response,
        // including a resource whose only registered methods are extensions.
        return route_resolution(route_method_not_allowed(allowed_methods | http_known_method_bit(http_known_method::options), extension_methods));
    }

    [[nodiscard]] static route_resolution reject() noexcept {
        return route_resolution(route_rejected{});
    }

    [[nodiscard]] static route_resolution failed(std::exception_ptr failure) noexcept {
        return route_resolution(std::move(failure));
    }

    [[nodiscard]] const std::exception_ptr* failure() const& noexcept {
        return std::get_if<std::exception_ptr>(&value_);
    }
    const std::exception_ptr* failure() const&& = delete;

    [[nodiscard]] const resolved_route* resolved() const& noexcept {
        return std::get_if<resolved_route>(&value_);
    }
    [[nodiscard]] const resolved_route* resolved() const&& = delete;

    [[nodiscard]] const route_method_not_allowed* method_not_allowed() const& noexcept {
        return std::get_if<route_method_not_allowed>(&value_);
    }
    [[nodiscard]] const route_method_not_allowed* method_not_allowed() const&& = delete;

    [[nodiscard]] const route_rejected* rejected() const& noexcept {
        return std::get_if<route_rejected>(&value_);
    }
    [[nodiscard]] const route_rejected* rejected() const&& = delete;

private:
    using value_type = std::variant<route_not_found, route_method_not_allowed, resolved_route, route_rejected, std::exception_ptr>;

    template <typename alternative_type>
    explicit route_resolution(alternative_type alternative) noexcept :
        value_(std::move(alternative)) {}

    value_type value_;
};

struct middleware_chain final {
    using terminal_variant = std::variant<std::monostate, route_handler, route_stream_handler>;

    const route_table& table_;
    std::span<const route_middleware> frames_;
    std::span<const std::string_view> scopes_;
    terminal_variant terminal_;
};

[[nodiscard]] task<void> run_chain(const middleware_chain& chain, context& context_value);
struct route_request_view final {
    http_known_method known_method_{http_known_method::unknown};
    std::string_view method_{};
    std::string_view path_{};
    std::string_view connect_target_{};
    std::string_view extended_protocol_{};
    bool connect_udp_upgrade_{false};
};

class controller_store;

// One worker's binding of the process route plan: the worker's controller
// instance behind every route and the worker's middleware instance behind
// every frame, indexed exactly like the plan. Everything else -- lookup,
// endpoint metadata, limits, fallbacks -- is read from the shared plan.
class route_table final {
public:
    // Immutable zero-route table shared by standalone http_server instances.
    [[nodiscard]] static const route_table& empty() noexcept;
    // Creates an initially empty table bound to `plan` (used by workers before
    // binding their worker-thread controller_store & middleware instances).
    static std::unique_ptr<route_table> make_unbound(const compiled_route_plan& plan);
    // The plan and the controllers must outlive the table. Middleware
    // instances are created here and destroyed with the table.
    route_table(const compiled_route_plan& plan, const controller_store& controllers);
    ~route_table();
    route_table(const route_table&) = delete;
    route_table& operator=(const route_table&) = delete;
    route_table(route_table&&) = delete;
    route_table& operator=(route_table&&) = delete;
    // Owner thread: binds worker-local targets and materializes middleware
    // instances for `plan` and `controllers`.
    void bind(const compiled_route_plan& plan, const controller_store& controllers);
    // Owner thread: destroys materialized middleware instances and clears
    // handler targets so worker-local controllers can retire safely.
    void reset() noexcept;
    // Owner thread, before this worker admits its first routed listener.
    // Both plans and controller stores retain their existing lifetimes.
    void swap(route_table& other) noexcept;

    [[nodiscard]] bool has_route_rate_limit() const noexcept {
        return plan_->has_route_rate_limit_;
    }
    // Builds a request path from a registered route pattern: ":name" segments
    // take the next value (percent-encoded, non-empty), a trailing "*" takes
    // the final value (slashes preserved, may be empty). The pattern is the
    // route's identity -- an unregistered pattern, a value-count mismatch, a
    // "."/".." value, or a pattern starting with an empty segment (a "//"
    // network-path reference) is a programming error and throws
    // std::invalid_argument. A root "*" value's leading slash becomes "%2F".
    [[nodiscard]] std::string url_for(std::string_view pattern, std::span<const std::string_view> values) const;
    [[nodiscard]] route_resolution resolve(const http_request& request) const noexcept;
    [[nodiscard]] route_resolution resolve(route_request_view request) const noexcept;

    // Whether ANY route in the table uses this exact token. RFC 9110 15.5.6
    // makes 405 conditional on the method being "known by the origin server",
    // so a token nobody registered is 501 no matter what the target path holds.
    [[nodiscard]] bool recognizes_method_token(std::string_view method_token) const noexcept;
    // Canonical buffered-response application dispatch for unresolved requests
    // and callers that need it to own the route context. An unresolved route
    // first consults the configured document root, then falls through to
    // 404/405/OPTIONS handling. Any failure escaping the routing machinery
    // becomes an error response, except an inbound transport failure, which
    // propagates. Connection persistence and wire framing remain the HTTP/1
    // driver's responsibility. Pass document_root_binding::none() when no root
    // is configured, or the worker's configured(generation) lease otherwise.
    // The caller owns response and keeps it alive until dispatch completes;
    // successful completion assigns the selected final response directly.
    task<void> dispatch_buffered_response(const http_request& request, const route_resolution& resolution, document_root_binding document_root, const context_services& services, static_file_selection_mode static_file_mode, http_response& response) const;
    // The one matched-route invocation every transport awaits: builds the
    // context in this frame, runs the route chain, applies the response policy
    // for routes without middleware, finalizes a failure, and falls back to the
    // request-only handler when the context cannot be built or finalization
    // fails. `body_failure`, when given, is a request-body failure the transport
    // records outside the handler's reads (HTTP/2 DATA): a handler that returns
    // without surfacing it gets that failure instead. Returns whether the
    // response accounts for that failure. The context dies before this
    // returns, so body completion and the request arena outlive it.
    [[nodiscard]] task<bool> dispatch_resolved_route(const http_request& request, const resolved_route& resolved, const context_services& services, const std::optional<http_request_body_failure>* body_failure, http_response& response) const;
    [[nodiscard]] task<error_handler_outcome> respond_error_outcome(const http_request& request, http_error_view error, const context_services& services) const;
    task<http_response> respond_error(const http_request& request, http_error_view error, const context_services& services) const;
    task<http_response> respond_exception(const http_request& request, std::exception_ptr exception, const context_services& services) const;
    // Absence means the bound output handled the request; a value is the one
    // buffered response produced before a response-stream commit.
    task<std::optional<http_response>> dispatch_response_stream(const http_request& request, const resolved_route& route, response_stream_channel& response_stream, const context_services& services) const;
    // A CONNECT tunnel or WebSocket upgrade: `handler` is the terminal that
    // commits the upgrade. Absence means the terminal took the request.
    task<std::optional<http_response>> dispatch_upgrade(const http_request& request, const resolved_route& route, const route_stream_handler& handler, const context_services& services) const;
    // The not-found handler that applies to `path`: the tightest prefix scope
    // covering it, else the plan-wide one; null when neither is configured.
    [[nodiscard]] http_not_found_handler_ref not_found_handler_for(std::string_view path) const noexcept;
    // Reuses the transport's already-bound context and response writer.
    task<std::optional<http_response>> dispatch_bound_stream(const resolved_route& resolved, stream_context& context_value, route_stream_handler handler) const;
    task<http_response> dispatch_bound_buffered(const resolved_route& resolved, buffered_context& context_value, const std::optional<http_request_body_failure>* body_failure = nullptr) const;
    [[nodiscard]] task<http_response> invoke_route(const resolved_route& resolved, buffered_context& context_value) const;
    // Failed buffered/stream invocations preserve only the explicit policy;
    // discarded representation fields never enter the replacement error.
    // If finalization fails, destroy the context before the request-only fallback.
    template <typename result_type = http_response>
    [[nodiscard]] task<result_type> finalize_failure(context& context, std::exception_ptr exception) const;

private:
    friend class router;

    [[nodiscard]] route_resolution resolve(http_known_method method, std::string_view path) const;
    [[nodiscard]] route_resolution resolve_connect(std::string_view protocol, std::string_view target) const;
    // Extension-method routing, kept off every enum-indexed structure. The
    // request's exact token is compared against a small cold list, which costs
    // a known-method request nothing: the HTTP/1 driver only reaches it when
    // classify_http_method() returned unknown.
    [[nodiscard]] route_resolution resolve_extension_method(std::string_view method_token, std::string_view path) const;
    // Distinct tokens of the extension routes on `path`, precomputed in the
    // plan; empty when none is registered there.
    [[nodiscard]] std::span<const std::string_view> extension_methods_for(std::string_view path) const noexcept;
    [[nodiscard]] route_resolution resolved(const route_entry& route) const noexcept;
    [[nodiscard]] route_resolution resolved(const route_entry& route, const route_match& match) const noexcept;

    static constexpr std::size_t routable_method_count = compiled_route_plan::routable_method_count;
    static constexpr std::size_t no_route_index = compiled_route_plan::no_route_index;
    using dynamic_node_type = compiled_route_plan::dynamic_node_type;
    using dynamic_static_child_type = compiled_route_plan::dynamic_static_child_type;

    [[nodiscard]] static std::size_t method_index(http_known_method method) noexcept;
    [[nodiscard]] static bool is_routable_method(http_known_method method) noexcept;
    [[nodiscard]] static bool supports_head_fallback(const route_entry& route) noexcept;
    [[nodiscard]] static std::uint64_t path_hash(std::string_view path) noexcept;
    [[nodiscard]] static std::uint64_t route_hash(http_known_method method, std::uint64_t hash) noexcept;
    [[nodiscard]] static const route_entry* select_candidate(const route_entry* candidate, const route_match& captures);
    [[nodiscard]] static const route_entry* find_dynamic_node(const dynamic_node_type& node, std::string_view path, route_match& captures);
    [[nodiscard]] static const dynamic_static_child_type* find_dynamic_static_child(const dynamic_node_type& node, std::string_view segment) noexcept;

    [[nodiscard]] const route_entry* find_static_route(http_known_method method, std::string_view path, std::uint64_t hash) const noexcept;
    [[nodiscard]] const route_entry* find_dynamic_route(http_known_method method, std::string_view path, route_match& match) const;
    [[nodiscard]] std::uint32_t allowed_methods(std::string_view path, std::uint64_t hash, route_match& match, std::uint32_t excluded_mask = 0, std::uint32_t initial_mask = 0) const;
    // The handler is copied into the coroutine frame: callers may pass one
    // bound from the resolved route as a temporary.
    [[nodiscard]] task<std::optional<http_response>> dispatch_stream_route(const http_request& request, const resolved_route& route, route_stream_handler handler, const context_services& services, response_stream_channel* response_stream = nullptr) const;

    // A route's own frames and, only when some are conditional, their scopes.
    [[nodiscard]] middleware_chain route_chain(const route_entry& route) const noexcept;
    // Runs `frames` around `terminal`, whose response becomes the result; the
    // completion check shared by matched buffered routes and the unmatched
    // chain.
    [[nodiscard]] task<http_response> respond_through_chain(middleware_chain chain, buffered_context& context_value, route_handler terminal) const;
    // Runs the unmatched-request middleware, if any, and applies the final
    // response policy even when the terminal is the only handler.
    [[nodiscard]] task<http_response> run_unmatched_chain(buffered_context& context_value, route_handler terminal) const;
    [[nodiscard]] task<http_response> respond_not_found(const http_request& request, const context_services& services) const;
    [[nodiscard]] task<http_response> respond_exception(context& context, std::exception_ptr exception) const;
    [[nodiscard]] task<http_response> respond_exception(context& context, std::exception_ptr exception, http_error_handler_ref error_handler) const;
    [[nodiscard]] task<http_response> respond_exception(const http_request& request, std::exception_ptr exception, const context_services& services, http_error_handler_ref error_handler) const;
    [[nodiscard]] static task<http_response> invoke_not_found_terminal(const route_table& table, http_not_found_handler_ref not_found_handler, context& terminal_context);

public:
    [[nodiscard]] http_error_handler_ref error_handler_for(std::string_view path) const noexcept;

private:
    explicit route_table(const compiled_route_plan& plan);
    void build_middleware_instances();

    const compiled_route_plan* plan_;
    // Worker-bound, indexed like the plan: the bound target (controller or
    // callable instance + inline member-action pointer) behind each route,
    // the middleware instances this table owns, and each frame bound to its
    // instance.
    std::vector<bound_route_target> route_targets_;
    std::vector<void*> middleware_instances_;
    std::vector<route_middleware> middleware_frames_;
};

struct resolved_route_invocation final {
    context_request_storage storage_;

    resolved_route_invocation(const route_table& routes, const http_request& request, const resolved_route& resolved, const context_services& services) :
        storage_(request, services, resolved.context_match()) {
        storage_.services_.bind_routes(routes);
        storage_.services_.bind_route_body_limit(resolved.route().max_request_body_bytes());
    }

    resolved_route_invocation(const resolved_route_invocation&) = delete;
    resolved_route_invocation& operator=(const resolved_route_invocation&) = delete;

    [[nodiscard]] buffered_context& route_context() & noexcept RUVIA_LIFETIMEBOUND {
        return storage_.buffered_;
    }
    buffered_context& route_context() && = delete;

    [[nodiscard]] context& middleware_context() & noexcept RUVIA_LIFETIMEBOUND {
        return storage_.context_;
    }
    context& middleware_context() && = delete;

    void complete_response(const resolved_route& resolved, const std::optional<http_request_body_failure>* body_failure, http_response&& route_response, http_response& out) {
        if (body_failure != nullptr && body_failure->has_value() && storage_.context_.exception() == nullptr) {
            throw make_http_protocol_error(**body_failure);
        }
        if (!resolved.route().has_middleware()) {
            context_access::apply_response_policy(storage_.context_, route_response);
        }
        out = std::move(route_response);
    }

    [[nodiscard]] bool body_failure_handled(const std::optional<http_request_body_failure>* body_failure) const noexcept {
        return body_failure != nullptr && body_failure->has_value() && storage_.context_.exception() != nullptr;
    }
};

// application, test_app and router own this same dispatch configuration. Their
// lifecycle guards remain outside the component; validation, callback
// ownership, registration storage and router binding have one implementation.
// Bound callback views borrow this immovable owner until its routers have retired.
class app_configuration final {
public:
    app_configuration();

    app_configuration(const app_configuration&) = delete;
    app_configuration& operator=(const app_configuration&) = delete;
    app_configuration(app_configuration&&) = delete;
    app_configuration& operator=(app_configuration&&) = delete;

    void add_middleware(owned_middleware_descriptor&& descriptor);
    [[nodiscard]] std::vector<owned_middleware_descriptor> clear_middlewares() noexcept;
    void add_worker_state(worker_state_definition&& definition);
    [[nodiscard]] std::vector<worker_state_definition> clear_worker_states() noexcept;
    void on_error(callback_registration<http_error_handler>&& handler);
    void on_error(scoped_fallback<http_error_handler>&& registration);
    // Returns the cleared handler so the caller destroys it after releasing its lock.
    [[nodiscard]] callback_registration<http_error_handler> on_error(std::nullptr_t) noexcept;
    [[nodiscard]] std::vector<scoped_fallback<http_error_handler>> clear_scoped_errors() noexcept;
    void on_not_found(callback_registration<http_not_found_handler>&& handler);
    void on_not_found(scoped_fallback<http_not_found_handler>&& registration);
    [[nodiscard]] callback_registration<http_not_found_handler> on_not_found(std::nullptr_t) noexcept;
    [[nodiscard]] std::vector<scoped_fallback<http_not_found_handler>> clear_scoped_not_found() noexcept;
    // The rule every request of the host passes; validated before it replaces
    // the previous one.
    void rate_limit(const rate_limit_config& config);
    void rate_limit(std::nullptr_t) noexcept;

    [[nodiscard]] std::span<const worker_state_definition> worker_states() const& noexcept RUVIA_LIFETIMEBOUND {
        return worker_states_;
    }
    std::span<const worker_state_definition> worker_states() const&& = delete;
    [[nodiscard]] const std::optional<rate_limit_config>& rate_limit() const& noexcept RUVIA_LIFETIMEBOUND {
        return rate_limit_;
    }
    const std::optional<rate_limit_config>& rate_limit() const&& = delete;

private:
    friend class router;

    callback_registration<http_error_handler> error_handler_;
    callback_registration<http_not_found_handler> not_found_handler_;
    std::vector<scoped_fallback<http_error_handler>> prefix_error_handlers_;
    std::vector<scoped_fallback<http_not_found_handler>> prefix_not_found_handlers_;
    std::vector<owned_middleware_descriptor> middlewares_;
    std::vector<worker_state_definition> worker_states_;
    std::optional<rate_limit_config> rate_limit_;
};

// The controller and callable instances of one worker, instantiated and
// destroyed on the owning worker thread.
class controller_store final {
public:
    controller_store() = default;
    explicit controller_store(const compiled_route_plan& plan, bool multi_worker = true);
    ~controller_store();

    controller_store(const controller_store&) = delete;
    controller_store& operator=(const controller_store&) = delete;
    controller_store(controller_store&&) noexcept = default;
    controller_store& operator=(controller_store&& other) noexcept;

    void reset() noexcept;

    [[nodiscard]] void* controller_instance(std::size_t slot) const noexcept {
        return controllers_[slot].get();
    }

    [[nodiscard]] void* callable_instance(std::size_t slot) const noexcept {
        return callable_ptrs_[slot];
    }

private:
    std::vector<worker_instance> controllers_;
    std::vector<worker_instance> owned_callables_;
    std::vector<void*> callable_ptrs_;
};

// No worker or controller instances exist while validating declarations.
[[nodiscard]] compiled_route_plan_ptr_type compile_route_plan(const route_collection& routes, const app_configuration& configuration, bool multi_worker = true);

// Pin configured callables before entering the application lock: publication
// only swaps owning pointers, and router views borrow an address-stable owner.
template <typename signature_type>
[[nodiscard]] callback_registration<move_only_function<signature_type>> own_callback(move_only_function<signature_type>&& callback) {
    if (!callback) {
        return {};
    }
    return std::make_unique<move_only_function<signature_type>>(std::move(callback));
}

// Startup builder shared by all hosts via detail::route_collection.
class router final {
public:
    router();
    ~router();

    router(const router&) = delete;
    router& operator=(const router&) = delete;
    router(router&&) = delete;
    router& operator=(router&&) = delete;

    void declare_routes(const route_collection& routes, bool multi_worker = true);
    void register_endpoint(bool is_controller, std::size_t target_slot, inline_member_action member_action, http_known_method method, std::string_view method_token, std::string_view path, route_endpoint endpoint, std::span<const controller_middleware_descriptor> route_middlewares);

    [[nodiscard]] compiled_route_plan_ptr_type compile(const app_configuration& configuration);

private:
    // A route's own (controller + route) middleware descriptors, as a slice of
    // route_middleware_descriptors_. Parallel to the plan's routes.
    struct route_middleware_range_type final {
        std::size_t offset_{0};
        std::size_t count_{0};
    };

    void validate_route_target(http_known_method method, std::string_view method_token, std::string_view path, const route_endpoint& endpoint) const;
    void append_route_middlewares(route_entry& route, std::span<const controller_middleware_descriptor> route_middlewares);
    void build_middleware_frames(std::span<const owned_middleware_descriptor> registrations);
    void build_static_index();
    void build_extension_index();
    void build_dynamic_routes();
    void append_dynamic_param_name(route_entry& route, std::string_view name);
    void insert_dynamic(compiled_route_plan::dynamic_node_type& root, route_entry& route);
    void build_url_patterns();

    [[nodiscard]] static bool is_dynamic_path(std::string_view path) noexcept;

    std::unique_ptr<compiled_route_plan> plan_;
    // Indexed by registration order; ordinary static routes reuse their hash when sealing.
    std::vector<std::uint64_t> route_hashes_;
    std::vector<controller_middleware_descriptor> route_middleware_descriptors_;
    std::vector<route_middleware_range_type> route_middleware_ranges_;
};

}  // namespace ruvia::detail
