#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "realtime/websocket_liveness_clock.h"
#include "routing/route_path_segment.h"
#include "routing/route_table.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/middleware.h"
#include "ruvia/url_encoding.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/websocket_protocol.h"

namespace ruvia::detail {

std::shared_ptr<const route_param_predicate> make_route_param_predicate(std::string_view name, move_only_function<bool(std::string_view) const> test) {
    if (name.empty() || !test) {
        throw std::invalid_argument("where requires a parameter name and a predicate");
    }
    return std::make_shared<const route_param_predicate>(std::string(name), std::move(test));
}

websocket_route_endpoint::websocket_route_endpoint(route_stream_handler::invoke_type invoke, websocket_route_config&& config) :
    invoke_(invoke),
    config_(std::move(config)) {
    config_.lifecycle_ = normalize_websocket_lifecycle_options(config_.lifecycle_);
    validate_websocket_zlib_options(config_.deflate_.deflater_);
    if (config_.subprotocols_.empty()) {
        if (config_.require_subprotocol_) {
            throw std::invalid_argument("a websocket route requiring a subprotocol must list subprotocols");
        }
        return;
    }

    websocket_subprotocol_set protocols;
    subprotocols_.reserve((std::min)(config_.subprotocols_.size(), max_websocket_subprotocols));
    for (const std::string_view protocol : config_.subprotocols_) {
        if (!protocols.append(protocol)) {
            throw std::invalid_argument("websocket subprotocols must contain at most 64 unique HTTP tokens");
        }
        subprotocols_.push_back(protocol);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

detail::router::router() :
    plan_(std::make_unique<compiled_route_plan>()),
    route_hashes_(),
    route_middleware_descriptors_(),
    route_middleware_ranges_() {}

detail::router::~router() = default;

void detail::router::append_route_middlewares(route_entry& route, std::span<const controller_middleware_descriptor> route_middlewares) {
    const auto offset = route_middleware_descriptors_.size();
    std::size_t body_limit = 0;
    for (const auto& descriptor : route_middlewares) {
        if (const auto& rule = descriptor.matcher()) {
            if (!route.dynamic()) {
                throw std::invalid_argument("where requires a dynamic route");
            }
            route.predicates_.push_back({rule});
            continue;
        }
        // Body policies take effect before any request middleware runs.
        const auto declared_limit = descriptor.request_body_limit();
        if (declared_limit != 0 && (body_limit == 0 || declared_limit < body_limit)) {
            body_limit = declared_limit;
        }
        if (descriptor.invoke() == nullptr) {
            continue;
        }
        const auto* const key = descriptor.validated_model_type_key();
        if (key != nullptr && std::ranges::any_of(std::span(route_middleware_descriptors_).subspan(offset), [key](const auto& registered) noexcept {
            return registered.validated_model_type_key() == key;
        })) {
            throw std::invalid_argument("duplicate validated model type on route");
        }
        plan_->has_route_rate_limit_ = plan_->has_route_rate_limit_ || descriptor.uses_route_rate_limit();
        route_middleware_descriptors_.push_back(descriptor);
    }
    route_middleware_ranges_.push_back({offset, route_middleware_descriptors_.size() - offset});
    route.max_request_body_bytes_ = body_limit;
}

void detail::router::declare_routes(const route_collection& routes, bool multi_worker) {
    const auto staged_routes = routes.routes();
    const auto controllers = routes.controllers();
    const auto callables = routes.callables();
    if (multi_worker) {
        for (const auto& callable : callables) {
            if (!callable.multi_worker_safe()) {
                throw std::invalid_argument("move-only route callables cannot be shared across multiple workers; use a final controller or a copyable callable");
            }
        }
    }
    plan_->controllers_.assign(controllers.begin(), controllers.end());
    plan_->callables_.assign(callables.begin(), callables.end());
    plan_->routes_.reserve(staged_routes.size());
    route_hashes_.reserve(staged_routes.size());
    route_middleware_ranges_.reserve(staged_routes.size());
    for (const auto& route : staged_routes) {
        if (!is_valid_http_method_token(route.method_)) {
            throw std::invalid_argument("route method must be a valid HTTP token");
        }
        const auto method = classify_http_method(route.method_);
        const auto token = method == http_known_method::unknown ? std::string_view(route.method_) : std::string_view{};
        auto endpoint = [&]() -> route_endpoint {
            if (const auto* buffered = std::get_if<route_handler::invoke_type>(&route.invoke_)) {
                return route_endpoint::buffered(*buffered);
            }
            const auto stream_invoke = std::get<route_stream_handler::invoke_type>(route.invoke_);
            if (const auto* ws = std::get_if<websocket_route_config>(&route.upgrade_)) {
                return route_endpoint::websocket(stream_invoke, *ws);
            }
            if (const auto* tun = std::get_if<staged_tunnel_upgrade>(&route.upgrade_)) {
                return route_endpoint::tunnel(stream_invoke, tun->protocol_, tun->config_);
            }
            return route_endpoint::response_stream(stream_invoke);
        }();
        register_endpoint(route.is_controller_, route.target_slot_, route.member_action_, method, token, route.path_, std::move(endpoint), route.modifiers_);
    }
}

void detail::router::validate_route_target(http_known_method method, std::string_view method_token, std::string_view path, const route_endpoint& endpoint) const {
    if (const auto* tunnel = endpoint.tunnel()) {
        if (method != http_known_method::connect || !method_token.empty()) {
            throw std::invalid_argument("tunnel route requires CONNECT");
        }
        if (tunnel->protocol().empty()) {
            if (path != "*" && !is_valid_http_connect_authority(path)) {
                throw std::invalid_argument("CONNECT route requires host:port authority or *");
            }
        } else if ((path.find('?') != std::string_view::npos) || !is_valid_http_origin_form_target(path) || has_dot_segment(path)) {
            throw std::invalid_argument("upgrade-protocol tunnel route requires an origin-form path");
        }
        return;
    }
    // An extension route carries unknown plus a token; anything else must sit
    // in the enum-indexed fast path.
    if (method_token.empty() && !route_table::is_routable_method(method)) {
        throw std::invalid_argument("route method must be routable");
    }
    // Only built-in methods have dynamic-segment tries; extension methods
    // use the immutable static-path index.
    if (!method_token.empty() && is_dynamic_path(path)) {
        throw std::invalid_argument("extension method routes must use a static path");
    }
    if ((path.find('?') != std::string_view::npos) || !ruvia::is_valid_http_origin_form_target(path)) {
        throw std::invalid_argument("route path must be an origin-form path without query");
    }
    // resolve() rejects every request carrying a dot segment before lookup,
    // so such a pattern would register a handler nothing can reach.
    if (has_dot_segment(path)) {
        throw std::invalid_argument("route path must not contain dot segments");
    }
}

detail::compiled_route_plan_ptr_type detail::router::compile(const app_configuration& configuration, std::shared_ptr<static_root_publisher_state> static_root) {
    build_middleware_frames(configuration.middlewares_);
    auto& plan = *plan_;
    plan.static_root_ = std::move(static_root);
    if (configuration.error_handler_) {
        plan.error_handler_ = *configuration.error_handler_;
    }
    if (configuration.not_found_handler_) {
        plan.not_found_handler_ = *configuration.not_found_handler_;
    }
    plan.prefix_error_handlers_ = configuration.prefix_error_handlers_;
    plan.prefix_not_found_handlers_ = configuration.prefix_not_found_handlers_;
    for (const auto& route : plan.routes_) {
        if (route.endpoint().tunnel() != nullptr) {
            plan.connect_route_indices_.push_back(route.index());
        }
        if (route.method() == http_known_method::unknown) {
            plan.extension_route_indices_.push_back(route.index());
        }
    }
    build_extension_index();
    build_static_index();
    build_dynamic_routes();
    build_url_patterns();
    return std::move(plan_);
}

detail::compiled_route_plan_ptr_type detail::compile_route_plan(const route_collection& routes, const app_configuration& configuration, std::shared_ptr<static_root_publisher_state> static_root, bool multi_worker) {
    router routes_value;
    routes_value.declare_routes(routes, multi_worker);
    return routes_value.compile(configuration, std::move(static_root));
}

void detail::router::register_endpoint(bool is_controller, std::size_t target_slot, inline_member_action member_action, http_known_method method, std::string_view method_token, std::string_view path, route_endpoint endpoint, std::span<const controller_middleware_descriptor> route_middlewares) {
    if (!method_token.empty()) {
        if (!is_valid_http_method_token(method_token)) {
            throw std::invalid_argument("extension route method must be a valid HTTP method token");
        }
        if (classify_http_method(method_token) != http_known_method::unknown) {
            throw std::invalid_argument("extension route method is a known method; register it with its typed route method");
        }
    }
    validate_route_target(method, method_token, path, endpoint);

    auto& routes = plan_->routes_;
    const auto* tunnel = endpoint.tunnel();
    const bool dynamic = (tunnel == nullptr || !tunnel->protocol().empty()) && is_dynamic_path(path);
    std::uint64_t hash = 0;
    if (!dynamic) {
        // Dynamic conflicts are checked where their canonical trie paths meet.
        hash = route_table::route_hash(method, route_table::path_hash(tunnel == nullptr ? path : tunnel->protocol()));
        if (!method_token.empty()) {
            hash ^= route_table::path_hash(method_token);
        }
        for (std::size_t i = 0; i < route_hashes_.size(); ++i) {
            if (route_hashes_[i] != hash) {
                continue;
            }
            const auto& registered = routes[i];
            if (registered.dynamic() || registered.method() != method || registered.method_token() != method_token) {
                continue;
            }
            if (tunnel != nullptr) {
                const auto* registered_tunnel = registered.endpoint().tunnel();
                if (registered_tunnel != nullptr && registered_tunnel->protocol() == tunnel->protocol() && (tunnel->protocol().empty() ? registered.path() == path || http_authorities_equal(path, registered.path(), std::nullopt) : uri_paths_equivalent(registered.path(), path))) {
                    throw std::invalid_argument("duplicate CONNECT route registration");
                }
            } else if (uri_paths_equivalent(registered.path(), path)) {
                throw std::invalid_argument("duplicate route registration");
            }
        }
    }

    const auto index = routes.size();
    auto& route = routes.emplace_back(route_entry::init_type{.index_ = index, .is_controller_ = is_controller, .target_slot_ = target_slot, .member_action_ = member_action, .method_ = method, .method_token_ = method_token, .path_ = path, .endpoint_ = std::move(endpoint), .dynamic_ = dynamic});
    append_route_middlewares(route, route_middlewares);
    route_hashes_.push_back(hash);
}

void detail::router::build_static_index() {
    auto& plan = *plan_;
    const auto is_indexed = [](const route_entry& route) {
        return !route.dynamic() && route_table::is_routable_method(route.method());
    };
    const auto route_count = static_cast<std::size_t>(std::ranges::count_if(plan.routes_, is_indexed));
    if (route_count == 0) {
        return;
    }
    if (route_count > plan.static_slots_.max_size() / 2) {
        throw std::length_error("too many static routes");
    }

    plan.static_slots_.resize(std::bit_ceil(route_count * 2));
    plan.static_slot_mask_ = plan.static_slots_.size() - 1;
    for (const auto& route : plan.routes_) {
        if (!is_indexed(route)) {
            continue;
        }
        const auto hash = route_hashes_[route.index()];
        auto slot_index = static_cast<std::size_t>(hash) & plan.static_slot_mask_;
        while (plan.static_slots_[slot_index].route_index_ != compiled_route_plan::no_route_index) {
            slot_index = (slot_index + 1) & plan.static_slot_mask_;
        }
        plan.static_slots_[slot_index] = {hash, route.index()};
        plan.static_method_mask_ |= 1U << route_table::method_index(route.method());
    }
}

void detail::router::build_extension_index() {
    auto& plan = *plan_;
    auto& indices = plan.extension_route_indices_;
    std::ranges::sort(indices, [&plan](std::size_t left, std::size_t right) noexcept {
        const auto order = compare_uri_paths(plan.routes_[left].path(), plan.routes_[right].path());
        return order != 0 ? order < 0 : plan.routes_[left].method_token() < plan.routes_[right].method_token();
    });
    plan.extension_methods_.reserve(indices.size());
    for (std::size_t first = 0; first < indices.size();) {
        const auto path = plan.routes_[indices[first]].path();
        const auto offset = plan.extension_methods_.size();
        auto last = first;
        do {
            plan.extension_methods_.push_back(plan.routes_[indices[last]].method_token());
            ++last;
        } while (last < indices.size() && uri_paths_equivalent(plan.routes_[indices[last]].path(), path));
        plan.extension_paths_.push_back({.path_ = path, .methods_ = std::span<const std::string_view>(plan.extension_methods_).subspan(offset)});
        first = last;
    }
    std::ranges::sort(indices, [&plan](std::size_t left, std::size_t right) noexcept {
        const auto& left_route = plan.routes_[left];
        const auto& right_route = plan.routes_[right];
        if (left_route.method_token() != right_route.method_token()) {
            return left_route.method_token() < right_route.method_token();
        }
        return compare_uri_paths(left_route.path(), right_route.path()) < 0;
    });
}

namespace {

// How much of a route's request-path space one path-scoped middleware covers.
enum class middleware_scope_coverage : std::uint8_t {
    // No request the route can match is under the scope: the frame is omitted.
    none,
    // Some matched requests are under the scope and some are not: the frame is
    // kept with its scope and checked against the request path at dispatch.
    partial,
    // Every request the route can match is under the scope: the frame is
    // unconditional.
    full,
};

// Classifies a route pattern against a normalized scope prefix with the
// matcher's own segment rules, so the answer holds for the request paths the
// route actually serves rather than for the pattern text. A request is under
// the scope exactly when its leading segments are equivalent to the prefix's
// segments (path_is_under_prefix); a literal route segment matches exactly the
// request segments of the same canonical form (uri_paths_equivalent), so
// comparing it with that equivalence is exact.
[[nodiscard]] middleware_scope_coverage route_scope_coverage(std::string_view pattern, bool dynamic, std::string_view prefix) noexcept {
    if (!dynamic) {
        // A static route serves exactly its own path.
        return detail::path_is_under_prefix(pattern, prefix) ? middleware_scope_coverage::full : middleware_scope_coverage::none;
    }
    if (prefix.empty()) {
        return middleware_scope_coverage::full;
    }

    // Set once a parameter faces a prefix segment: it may or may not capture
    // that exact text, so only the request can decide.
    bool request_dependent = false;
    for (;;) {
        std::string_view prefix_segment;
        std::string_view prefix_rest;
        if (!detail::split_path_segment(prefix, prefix_segment, prefix_rest)) {
            return request_dependent ? middleware_scope_coverage::partial : middleware_scope_coverage::full;
        }
        std::string_view pattern_segment;
        std::string_view pattern_rest;
        if (!detail::split_path_segment(pattern, pattern_segment, pattern_rest)) {
            // Every matched request ends above the scope.
            return middleware_scope_coverage::none;
        }
        const auto kind = detail::classify_route_segment(pattern_segment);
        if (kind == detail::route_segment_kind::wildcard) {
            // The capture may be empty or may spell out the rest of the prefix.
            return middleware_scope_coverage::partial;
        }
        if (kind == detail::route_segment_kind::param) {
            if (prefix_segment.empty()) {
                // A parameter never matches an empty segment.
                return middleware_scope_coverage::none;
            }
            request_dependent = true;
        } else if (!uri_paths_equivalent(pattern_segment, prefix_segment)) {
            return middleware_scope_coverage::none;
        }
        prefix = prefix_rest;
        pattern = pattern_rest;
    }
}

[[nodiscard]] std::string describe_route(http_known_method method, std::string_view path) {
    std::string text(known_http_method_token(method));
    text.push_back(' ');
    text.append(path);
    return text;
}

}  // namespace

void detail::router::build_middleware_frames(std::span<const owned_middleware_descriptor> registrations) {
    auto& plan = *plan_;
    // Instances: the app-wide middlewares first (one each, shared by every
    // route of a worker), then every route's own middlewares in registration
    // order (one instance per route registration).
    const auto global_count = registrations.size();
    if (registrations.empty()) {
        plan.middleware_instances_ = std::move(route_middleware_descriptors_);
    } else {
        plan.middleware_instances_.reserve(global_count + route_middleware_descriptors_.size());
        for (const auto& registration : registrations) {
            const auto& descriptor = registration.descriptor_;
            plan.has_route_rate_limit_ = plan.has_route_rate_limit_ || descriptor.uses_route_rate_limit();
            plan.middleware_instances_.push_back(descriptor);
        }
        for (auto& descriptor : route_middleware_descriptors_) {
            plan.middleware_instances_.push_back(std::move(descriptor));
        }
    }

    const auto frame_capacity = plan.routes_.size() * global_count + plan.middleware_instances_.size();
    plan.middleware_frame_instances_.reserve(frame_capacity);
    plan.middleware_scopes_.reserve(frame_capacity);
    for (auto& route : plan.routes_) {
        // App-wide middleware runs before controller/route middleware on every
        // matched route: each route's contiguous frame range starts with the
        // shared global instances.
        //
        // A path-scoped registration (use_at) applies to the request paths
        // under its prefix, decided here once per route against every path the
        // route can match: a route entirely inside the scope gets an
        // unconditional frame, a route entirely outside gets none, and only a
        // route that serves paths on both sides (a parameter or wildcard facing
        // the prefix) keeps the frame with its scope for a dispatch-time check.
        const auto offset = plan.middleware_frame_instances_.size();
        bool conditional_middleware = false;
        for (std::size_t i = 0; i < global_count; ++i) {
            const std::string_view scope = registrations[i].prefix_;
            const auto coverage = route_scope_coverage(route.path(), route.dynamic(), scope);
            if (coverage == middleware_scope_coverage::none) {
                continue;
            }
            const auto conditional = coverage == middleware_scope_coverage::partial;
            conditional_middleware = conditional_middleware || conditional;
            plan.middleware_frame_instances_.push_back(i);
            plan.middleware_scopes_.push_back(conditional ? scope : std::string_view{});
        }
        const auto range = route_middleware_ranges_[route.index()];
        for (std::size_t i = 0; i < range.count_; ++i) {
            plan.middleware_frame_instances_.push_back(global_count + range.offset_ + i);
            plan.middleware_scopes_.emplace_back();
        }
        route.middleware_offset_ = offset;
        route.middleware_count_ = plan.middleware_frame_instances_.size() - offset;
        route.conditional_middleware_ = conditional_middleware;
    }

    // The unmatched-request block, appended once after every route's range so
    // it stays contiguous and no route can accidentally include it.
    plan.unmatched_middleware_offset_ = plan.middleware_frame_instances_.size();
    bool unmatched_conditional = false;
    for (std::size_t i = 0; i < global_count; ++i) {
        if (plan.middleware_instances_[i].runs_on_unmatched_requests()) {
            const std::string_view scope = registrations[i].prefix_;
            unmatched_conditional = unmatched_conditional || !scope.empty();
            plan.middleware_frame_instances_.push_back(i);
            plan.middleware_scopes_.push_back(scope);
        }
    }
    plan.unmatched_middleware_count_ = plan.middleware_frame_instances_.size() - plan.unmatched_middleware_offset_;
    plan.unmatched_conditional_middleware_ = unmatched_conditional;
}

void detail::router::build_url_patterns() {
    auto& patterns = plan_->url_patterns_;
    patterns.reserve(plan_->routes_.size());
    for (const auto& route : plan_->routes_) {
        const auto* tunnel = route.endpoint().tunnel();
        if (tunnel != nullptr && tunnel->protocol().empty()) {
            continue;
        }
        patterns.push_back(route.path());
    }
    std::ranges::sort(patterns);
    const auto duplicates = std::ranges::unique(patterns);
    patterns.erase(duplicates.begin(), duplicates.end());
}

namespace {

struct dynamic_route_upper_bounds final {
    std::size_t nodes_{0};
    std::size_t param_names_{0};
};

[[nodiscard]] dynamic_route_upper_bounds dynamic_upper_bounds(std::string_view path) noexcept {
    dynamic_route_upper_bounds bounds;
    while (true) {
        std::string_view segment;
        std::string_view rest;
        if (!detail::split_path_segment(path, segment, rest)) {
            return bounds;
        }
        const auto kind = detail::classify_route_segment(segment);
        if (kind == detail::route_segment_kind::wildcard) {
            ++bounds.param_names_;
        } else {
            ++bounds.nodes_;
            if (kind == detail::route_segment_kind::param) {
                ++bounds.param_names_;
            }
        }
        if (rest.empty()) {
            return bounds;
        }
        path = rest;
    }
}

// Templated so the plan's private node type is never named outside its friends.
// Literal children sort by canonical form, the order find_dynamic_static_child
// searches in.
template <typename node_type>
void sort_dynamic_node(node_type& node_value) {
    std::ranges::sort(node_value.static_children_, [](const auto& left, const auto& right) {
        return compare_uri_paths(left.segment_, right.segment_) < 0;
    });
    for (auto& child : node_value.static_children_) {
        sort_dynamic_node(*child.node_);
    }
    if (node_value.param_child_) {
        sort_dynamic_node(*node_value.param_child_);
    }
}

}  // namespace

void detail::router::build_dynamic_routes() {
    auto& plan = *plan_;
    plan.connect_protocols_.reserve(plan.connect_route_indices_.size());

    std::size_t dynamic_node_capacity = 0;
    std::size_t param_name_capacity = 0;
    for (const auto& route : plan.routes_) {
        if (route.dynamic()) {
            const auto bounds = dynamic_upper_bounds(route.path());
            dynamic_node_capacity += bounds.nodes_;
            param_name_capacity += bounds.param_names_;
        }
    }
    // Both reserved up front: trie nodes and parameter-name views are borrowed
    // by address, so neither vector may reallocate while it is filled.
    plan.dynamic_node_arena_.reserve(dynamic_node_capacity);
    plan.param_names_.reserve(param_name_capacity);

    for (auto& route : plan.routes_) {
        if (!route.dynamic()) {
            continue;
        }
        if (const auto* tunnel = route.endpoint().tunnel()) {
            const auto protocol = tunnel->protocol();
            auto found = std::ranges::find(plan.connect_protocols_, protocol, &compiled_route_plan::connect_protocol_index_type::protocol_);
            if (found == plan.connect_protocols_.end()) {
                found = plan.connect_protocols_.emplace(plan.connect_protocols_.end(), protocol);
            }
            insert_dynamic(found->root_, route);
        } else {
            const auto method = route_table::method_index(route.method());
            plan.dynamic_method_mask_ |= 1U << method;
            insert_dynamic(plan.dynamic_roots_[method], route);
        }
    }
    for (auto& protocol : plan.connect_protocols_) {
        sort_dynamic_node(protocol.root_);
    }
    for (auto& root : plan.dynamic_roots_) {
        sort_dynamic_node(root);
    }
}

bool detail::router::is_dynamic_path(std::string_view path) noexcept {
    while (!path.empty()) {
        std::string_view segment;
        std::string_view rest;
        if (!split_path_segment(path, segment, rest)) {
            return false;
        }
        if (classify_route_segment(segment) != route_segment_kind::literal) {
            return true;
        }
        path = rest;
    }

    return false;
}

void detail::router::append_dynamic_param_name(route_entry& route, std::string_view name) {
    auto& names_storage = plan_->param_names_;
    const auto names = route.param_names();
    if (names.size() >= max_route_params) {
        throw std::invalid_argument("route has too many parameters");
    }

    const auto offset = names.empty() ? names_storage.size() : static_cast<std::size_t>(names.data() - names_storage.data());
    names_storage.push_back(name);
    route.param_names_ = std::span<const std::string_view>(names_storage.data() + offset, names.size() + 1);
}

void detail::router::insert_dynamic(compiled_route_plan::dynamic_node_type& root, route_entry& route) {
    auto path = route.path();
    auto* node_value = &root;
    auto& plan = *plan_;

    // All entries have their final addresses. Bind names to capture slots once,
    // not on each request, and keep equal-shape predicates at the same leaf.
    const auto bind = [&route](const route_entry*& head) {
        for (auto& binding : route.predicates_) {
            const auto names = route.param_names();
            const auto& name = binding.rule_->name_;
            const auto it = std::ranges::find(names, name);
            if (it == names.end() || std::find(it + 1, names.end(), name) != names.end()) {
                throw std::invalid_argument("where requires exactly one route parameter named " + name);
            }
            binding.capture_ = static_cast<std::size_t>(it - names.begin());
        }
        if (route.predicates_.empty()) {
            for (auto* other = head; other; other = other->alternative_) {
                if (other->predicates_.empty()) {
                    throw std::invalid_argument("conflicting dynamic routes match the same requests with equal precedence: " + describe_route(other->method(), other->path()) + " and " + describe_route(route.method(), route.path()));
                }
            }
        }
        route.alternative_ = head;
        head = &route;
    };

    while (true) {
        std::string_view segment;
        std::string_view rest;
        if (!split_path_segment(path, segment, rest)) {
            bind(node_value->route_);
            return;
        }
        const auto kind = classify_route_segment(segment);
        if (kind == route_segment_kind::wildcard) {
            if (!rest.empty()) {
                throw std::invalid_argument("wildcard route segment must be final");
            }
            append_dynamic_param_name(route, "*");
            bind(node_value->wildcard_);
            return;
        }
        if (kind == route_segment_kind::param) {
            if (segment.size() == 1) {
                throw std::invalid_argument("route parameter name must not be empty");
            }
            append_dynamic_param_name(route, segment.substr(1));
            if (!node_value->param_child_) {
                plan.dynamic_node_arena_.emplace_back();
                node_value->param_child_ = &plan.dynamic_node_arena_.back();
            }
            node_value = node_value->param_child_;
        } else {
            compiled_route_plan::dynamic_node_type* child_node = nullptr;
            for (auto& child_value : node_value->static_children_) {
                if (uri_paths_equivalent(child_value.segment_, segment)) {
                    child_node = child_value.node_;
                    break;
                }
            }
            if (child_node == nullptr) {
                plan.dynamic_node_arena_.emplace_back();
                child_node = &plan.dynamic_node_arena_.back();
                node_value->static_children_.push_back(compiled_route_plan::dynamic_static_child_type{segment, child_node});
            }
            node_value = child_node;
        }

        if (rest.empty()) {
            bind(node_value->route_);
            return;
        }
        path = rest;
    }
}

namespace detail {

bool split_path_segment(std::string_view path, std::string_view& segment, std::string_view& rest) noexcept {
    if (path.empty()) {
        segment = {};
        rest = {};
        return false;
    }
    if (path.front() == '/') {
        path.remove_prefix(1);
    }

    const auto slash = path.find('/');
    if (slash == std::string_view::npos) {
        segment = path;
        rest = {};
        return true;
    }

    segment = path.substr(0, slash);
    rest = path.substr(slash);
    return true;
}

bool has_dot_segment(std::string_view path) noexcept {
    std::size_t cursor = 0;
    for (;;) {
        const auto slash = path.find('/', cursor);
        const auto end = slash == std::string_view::npos ? path.size() : slash;
        if (is_dot_segment(path.substr(cursor, end - cursor))) {
            return true;
        }
        if (slash == std::string_view::npos) {
            return false;
        }
        cursor = slash + 1;
    }
}

bool path_is_under_prefix(std::string_view path, std::string_view prefix) noexcept {
    if (prefix.empty()) {
        return true;
    }
    if (path.empty() || path.front() != '/') {
        return false;
    }
    std::size_t path_cursor = 1;
    std::size_t prefix_cursor = 1;
    for (;;) {
        const auto prefix_slash = prefix.find('/', prefix_cursor);
        const auto prefix_end = prefix_slash == std::string_view::npos ? prefix.size() : prefix_slash;
        const auto path_slash = path.find('/', path_cursor);
        const auto path_end = path_slash == std::string_view::npos ? path.size() : path_slash;
        if (!uri_paths_equivalent(path.substr(path_cursor, path_end - path_cursor), prefix.substr(prefix_cursor, prefix_end - prefix_cursor))) {
            return false;
        }
        if (prefix_end == prefix.size()) {
            return true;
        }
        if (path_end == path.size()) {
            return false;
        }
        prefix_cursor = prefix_end + 1;
        path_cursor = path_end + 1;
    }
}

}  // namespace detail

}  // namespace ruvia
