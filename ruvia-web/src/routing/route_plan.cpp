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
#include <unordered_map>
#include <utility>
#include <variant>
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

// Only the plan escapes compilation. No host or worker can publish a partially
// lowered declaration or invoke a factory while the indexes are being built.
class route_plan_compiler final {
public:
    explicit route_plan_compiler(compiled_route_plan& plan) noexcept :
        plan_(plan) {}

    void compile(const route_collection& routes, const app_configuration& configuration, std::shared_ptr<static_root_publisher_state> static_root, bool multi_worker);

private:
    [[nodiscard]] compiled_route_plan::target_binding bind_target(const staged_route& route, bool multi_worker);
    [[nodiscard]] static bool validate_target(const staged_route& route);
    [[nodiscard]] static bool is_dynamic_path(std::string_view path) noexcept;
    void append_route_middlewares(route_entry& route, std::span<const owned_middleware_descriptor> globals, std::span<const controller_middleware_descriptor> modifiers);
    void build_dynamic_routes();
    void append_dynamic_param_name(route_entry& route, std::string_view name);
    void insert_dynamic(compiled_route_plan::dynamic_node_type& root, route_entry& route);
    void build_url_patterns();

    compiled_route_plan& plan_;
    std::unordered_map<const void*, std::size_t> controller_slots_;
};

namespace {

[[nodiscard]] route_endpoint compile_endpoint(const staged_endpoint& endpoint) {
    if (const auto* buffered = std::get_if<route_handler::invoke_type>(&endpoint)) {
        return route_endpoint::buffered(*buffered);
    }
    if (const auto* stream = std::get_if<route_stream_handler::invoke_type>(&endpoint)) {
        return route_endpoint::response_stream(*stream);
    }
    if (const auto* ws = std::get_if<staged_websocket_upgrade>(&endpoint)) {
        return route_endpoint::websocket(ws->invoke_, ws->config_);
    }
    const auto& tunnel = std::get<staged_tunnel_upgrade>(endpoint);
    return route_endpoint::tunnel(tunnel.invoke_, tunnel.protocol_, tunnel.config_);
}

}  // namespace

compiled_route_plan::target_binding route_plan_compiler::bind_target(const staged_route& route, bool multi_worker) {
    if (const auto* action = std::get_if<controller_action>(&route.target_)) {
        const auto [slot, inserted] = controller_slots_.try_emplace(action->type_key_, plan_.controllers_.size());
        if (inserted) {
            plan_.controllers_.push_back(action->create_);
        }
        return compiled_route_plan::controller_binding{slot->second, &action->member_};
    }
    const auto& callable = std::get<callable_descriptor>(route.target_);
    if (callable.clone_) {
        plan_.callable_instance_count_ += route.methods_.values().size();
    } else if (multi_worker) {
        throw std::invalid_argument("move-only route callables cannot be shared across multiple workers; use a final controller or a copyable callable");
    }
    return &callable;
}

bool route_plan_compiler::validate_target(const staged_route& route) {
    const std::string_view path = route.path_;
    const auto* tunnel = std::get_if<staged_tunnel_upgrade>(&route.endpoint_);
    if (tunnel && tunnel->protocol_.empty()) {
        if (path != "*" && !is_valid_http_connect_authority(path)) {
            throw std::invalid_argument("CONNECT route requires host:port authority or *");
        }
        return false;
    }
    if (path.find('?') != std::string_view::npos || !is_valid_http_origin_form_target(path)) {
        throw std::invalid_argument("route path must be an origin-form path without query");
    }
    if (has_dot_segment(path)) {
        throw std::invalid_argument("route path must not contain dot segments");
    }
    const bool dynamic = is_dynamic_path(path);
    if (dynamic && !route.methods_.extension().empty()) {
        throw std::invalid_argument("extension method routes must use a static path");
    }
    return dynamic;
}

void route_plan_compiler::compile(const route_collection& routes, const app_configuration& configuration, std::shared_ptr<static_root_publisher_state> static_root, bool multi_worker) {
    auto& plan = plan_;
    const auto& globals = configuration.middlewares_;
    std::size_t route_count = 0;
    std::size_t modifier_count = 0;
    for (const auto& route : routes.routes()) {
        const auto count = route.methods_.values().size();
        route_count += count;
        modifier_count += count * route.modifiers_.size();
    }
    plan.routes_.reserve(route_count);
    plan.targets_.reserve(route_count);
    plan.middleware_instances_.reserve(globals.size() + modifier_count);
    const auto frame_capacity = (route_count + 1) * globals.size() + modifier_count;
    plan.middleware_frame_instances_.reserve(frame_capacity);
    plan.middleware_scopes_.reserve(frame_capacity);
    for (const auto& registration : globals) {
        plan.has_route_rate_limit_ = plan.has_route_rate_limit_ || registration.descriptor_.uses_route_rate_limit();
        plan.middleware_instances_.push_back(&registration.descriptor_);
    }

    for (const auto& declaration : routes.routes()) {
        const bool dynamic = validate_target(declaration);
        const auto binding = bind_target(declaration, multi_worker);
        for (const auto method : declaration.methods_.values()) {
            auto& route = plan.routes_.emplace_back(route_entry::init_type{
                .index_ = plan.routes_.size(),
                .method_ = method,
                .method_token_ = declaration.methods_.extension(),
                .path_ = declaration.path_,
                .endpoint_ = compile_endpoint(declaration.endpoint_),
                .dynamic_ = dynamic,
            });
            plan.targets_.push_back(binding);
            append_route_middlewares(route, globals, declaration.modifiers_);
        }
    }

    plan.unmatched_middleware_offset_ = plan.middleware_frame_instances_.size();
    for (std::size_t i = 0; i < globals.size(); ++i) {
        if (globals[i].descriptor_.runs_on_unmatched_requests()) {
            const std::string_view scope = globals[i].prefix_;
            plan.unmatched_conditional_middleware_ = plan.unmatched_conditional_middleware_ || !scope.empty();
            plan.middleware_frame_instances_.push_back(i);
            plan.middleware_scopes_.push_back(scope);
        }
    }
    plan.unmatched_middleware_count_ = plan.middleware_frame_instances_.size() - plan.unmatched_middleware_offset_;
    plan.static_root_ = std::move(static_root);
    if (configuration.error_handler_) {
        plan.error_handler_ = *configuration.error_handler_;
    }
    if (configuration.not_found_handler_) {
        plan.not_found_handler_ = *configuration.not_found_handler_;
    }
    plan.prefix_error_handlers_ = configuration.prefix_error_handlers_;
    plan.prefix_not_found_handlers_ = configuration.prefix_not_found_handlers_;
    plan.static_routes_.build(plan.routes_);
    build_dynamic_routes();
    build_url_patterns();
}

compiled_route_plan_ptr_type compile_route_plan(const route_collection& routes, const app_configuration& configuration, std::shared_ptr<static_root_publisher_state> static_root, bool multi_worker) {
    auto plan = std::make_unique<compiled_route_plan>();
    route_plan_compiler(*plan).compile(routes, configuration, std::move(static_root), multi_worker);
    return plan;
}

void static_route_index::build(std::span<const route_entry> routes) {
    std::size_t count = 0;
    for (const auto& route : routes) {
        if (route.dynamic()) {
            continue;
        }
        if (route.path() == "*") {
            if (connect_fallback_) {
                throw std::invalid_argument("duplicate CONNECT route registration");
            }
            connect_fallback_ = &route;
        } else {
            ++count;
        }
    }
    if (count == 0) {
        return;
    }
    if (count > slots_.max_size() / 2) {
        throw std::length_error("too many static routes");
    }

    slots_.resize(std::bit_ceil(count * 2));
    std::vector<const route_entry*> extensions;
    for (const auto& route : routes) {
        if (route.dynamic() || &route == connect_fallback_) {
            continue;
        }
        const auto* tunnel = route.endpoint().tunnel();
        const auto lookup = tunnel ? key::connect(tunnel->protocol(), route.path()) : key::path(route.method(), route.path(), path_hash(route.path()), route.method_token());
        auto& candidate = slots_[probe(lookup)];
        if (candidate.route_) {
            throw std::invalid_argument(tunnel ? "duplicate CONNECT route registration" : "duplicate route registration");
        }
        candidate = {lookup.hash_, &route};
        if (tunnel) {
            has_static_connect_ = true;
        } else if (route.method() == http_known_method::unknown) {
            extensions.push_back(&route);
        } else {
            method_mask_ |= http_known_method_bit(route.method());
        }
    }
    if (!extensions.empty()) {
        build_extension_methods(extensions);
    }
}

void static_route_index::build_extension_methods(std::vector<const route_entry*>& extensions) {
    std::ranges::sort(extensions, [](const route_entry* left, const route_entry* right) noexcept {
        const auto order = compare_uri_paths(left->path(), right->path());
        return order != 0 ? order < 0 : left->method_token() < right->method_token();
    });
    extension_methods_.reserve(extensions.size());
    for (std::size_t first = 0; first < extensions.size();) {
        const auto path = extensions[first]->path();
        const auto offset = extension_methods_.size();
        do {
            extension_methods_.push_back(extensions[first++]->method_token());
        } while (first < extensions.size() && uri_paths_equivalent(extensions[first]->path(), path));
        extension_paths_.push_back({path, std::span<const std::string_view>(extension_methods_).subspan(offset)});
    }
    extension_tokens_ = extension_methods_;
    std::ranges::sort(extension_tokens_);
    const auto duplicates = std::ranges::unique(extension_tokens_);
    extension_tokens_.erase(duplicates.begin(), duplicates.end());
}

}  // namespace ruvia::detail

namespace ruvia {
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

void detail::route_plan_compiler::append_route_middlewares(route_entry& route, std::span<const owned_middleware_descriptor> globals, std::span<const controller_middleware_descriptor> modifiers) {
    auto& plan = plan_;
    route.middleware_offset_ = plan.middleware_frame_instances_.size();
    // Only a scope crossing a parameter or wildcard needs a request-time check.
    for (std::size_t i = 0; i < globals.size(); ++i) {
        const std::string_view scope = globals[i].prefix_;
        const auto coverage = route_scope_coverage(route.path(), route.dynamic(), scope);
        if (coverage == middleware_scope_coverage::none) {
            continue;
        }
        const bool conditional = coverage == middleware_scope_coverage::partial;
        route.conditional_middleware_ = route.conditional_middleware_ || conditional;
        plan.middleware_frame_instances_.push_back(i);
        plan.middleware_scopes_.push_back(conditional ? scope : std::string_view{});
    }

    const auto first = plan.middleware_instances_.size();
    for (const auto& descriptor : modifiers) {
        if (const auto& rule = descriptor.matcher()) {
            if (!route.dynamic()) {
                throw std::invalid_argument("where requires a dynamic route");
            }
            route.predicates_.push_back({rule.get()});
            continue;
        }
        const auto limit = descriptor.request_body_limit();
        if (limit != 0 && (route.max_request_body_bytes_ == 0 || limit < route.max_request_body_bytes_)) {
            route.max_request_body_bytes_ = limit;
        }
        if (!descriptor.invoke()) {
            continue;
        }
        const auto* key = descriptor.validated_model_type_key();
        if (key && std::ranges::any_of(std::span(plan.middleware_instances_).subspan(first), [key](const auto* registered) noexcept {
            return registered->validated_model_type_key() == key;
        })) {
            throw std::invalid_argument("duplicate validated model type on route");
        }
        plan.has_route_rate_limit_ = plan.has_route_rate_limit_ || descriptor.uses_route_rate_limit();
        plan.middleware_frame_instances_.push_back(plan.middleware_instances_.size());
        plan.middleware_scopes_.emplace_back();
        plan.middleware_instances_.push_back(&descriptor);
    }
    route.middleware_count_ = plan.middleware_frame_instances_.size() - route.middleware_offset_;
}

void detail::route_plan_compiler::build_url_patterns() {
    auto& patterns = plan_.url_patterns_;
    patterns.reserve(plan_.routes_.size());
    for (const auto& route : plan_.routes_) {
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

void detail::route_plan_compiler::build_dynamic_routes() {
    auto& plan = plan_;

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
            plan.dynamic_method_mask_ |= http_known_method_bit(route.method());
            insert_dynamic(plan.dynamic_roots_[static_cast<std::size_t>(route.method())], route);
        }
    }
    std::ranges::sort(plan.connect_protocols_, {}, &compiled_route_plan::connect_protocol_index_type::protocol_);
    for (auto& protocol : plan.connect_protocols_) {
        sort_dynamic_node(protocol.root_);
    }
    for (auto& root : plan.dynamic_roots_) {
        sort_dynamic_node(root);
    }
}

bool detail::route_plan_compiler::is_dynamic_path(std::string_view path) noexcept {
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

void detail::route_plan_compiler::append_dynamic_param_name(route_entry& route, std::string_view name) {
    auto& names_storage = plan_.param_names_;
    const auto names = route.param_names();
    if (names.size() >= max_route_params) {
        throw std::invalid_argument("route has too many parameters");
    }

    const auto offset = names.empty() ? names_storage.size() : static_cast<std::size_t>(names.data() - names_storage.data());
    names_storage.push_back(name);
    route.param_names_ = std::span<const std::string_view>(names_storage.data() + offset, names.size() + 1);
}

void detail::route_plan_compiler::insert_dynamic(compiled_route_plan::dynamic_node_type& root, route_entry& route) {
    auto path = route.path();
    auto* node_value = &root;
    auto& plan = plan_;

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
