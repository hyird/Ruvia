#include "routing/route_table.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <list>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "capability/worker_state.h"
#include "context/context_access.h"
#include "file/static_root_index.h"
#include "file/static_root_publisher.h"
#include "routing/route_path_segment.h"
#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/detail/response_header_batch.h"
#include "ruvia/failure_report.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_error.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/middleware.h"
#include "ruvia/move_only_function.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/url_encoding.h"

namespace ruvia {
namespace {

[[nodiscard]] task<http_response> return_moved_response(http_response response) {
    co_return response;
}

[[nodiscard]] task<void> invoke_bound_stream_terminal(bool check_before_commit, bool& handler_invoked, route_stream_handler handler, stream_context& terminal_context) {
    auto& base_context = detail::context_access::middleware(terminal_context);
    if (check_before_commit && !detail::context_access::try_before_commit_sync(base_context)) {
        co_await detail::context_access::run_before_commit(base_context);
    }
    handler_invoked = true;
    co_await handler(terminal_context);
}

}  // namespace

task<http_response> detail::route_table::invoke_not_found_terminal(const route_table& table, http_not_found_handler_ref not_found_handler, context& terminal_context) {
    if (not_found_handler == nullptr) {
        co_return make_route_not_found_response();
    }
    std::exception_ptr exception;
    try {
        co_return co_await not_found_handler(terminal_context);
    } catch (...) {
        exception = std::current_exception();
    }
    co_return co_await table.respond_exception(terminal_context, exception);
}

// Each table runs on one worker. Only adoption touches the shared snapshot;
// overlapping requests lease stable list nodes with a worker-local count.
class detail::route_table::static_root_mount final {
    struct generation final {
        document_root_snapshot root_;
        std::size_t leases_{};
    };
    using generations = std::list<generation>;

public:
    explicit static_root_mount(const static_root_publisher_state& publisher) :
        publisher_(publisher),
        adopted_(publisher.generation()) {
        roots_.push_front({publisher.snapshot()});
    }

    ~static_root_mount() {
        if (roots_.size() != 1 || roots_.front().leases_ != 0) {
            std::terminate();
        }
    }

    static_root_mount(const static_root_mount&) = delete;
    static_root_mount& operator=(const static_root_mount&) = delete;

    class lease final {
    public:
        explicit lease(static_root_mount& mount) :
            mount_(mount),
            node_(mount.current()) {
            ++node_->leases_;
        }

        lease(const lease&) = delete;
        lease& operator=(const lease&) = delete;

        ~lease() {
            if (--node_->leases_ == 0 && node_ != mount_.roots_.begin()) {
                mount_.roots_.erase(node_);
            }
        }

        [[nodiscard]] const static_root_snapshot& root() const noexcept {
            return *node_->root_;
        }

    private:
        static_root_mount& mount_;
        generations::iterator node_;
    };

private:
    [[nodiscard]] generations::iterator current() {
        // Read the generation first. A racing publication may give us an
        // even newer snapshot, but can never tag an old snapshot as current.
        const auto latest = publisher_.generation();
        if (latest != adopted_) {
            auto next = publisher_.snapshot();
            auto& current = roots_.front();
            if (current.leases_ == 0) {
                current.root_ = std::move(next);
            } else if (next != current.root_) {
                roots_.push_front({std::move(next)});
            }
            adopted_ = latest;
        }
        return roots_.begin();
    }

    const static_root_publisher_state& publisher_;
    std::uint64_t adopted_;
    generations roots_;
};

detail::route_table::route_table() noexcept {
    static const compiled_route_plan empty_plan;
    plan_ = &empty_plan;
}

detail::route_table::route_table(const compiled_route_plan& plan) :
    route_table() {
    // Delegation runs our destructor even on partial construction. Reserve
    // before invoking a factory so every returned instance is owned at once.
    plan_ = &plan;
    if (plan.rate_limit_ || plan.has_route_rate_limit_) {
        limiter_.emplace(plan.rate_limit_);
    }
    if (plan.static_root_) {
        static_root_ = std::make_unique<static_root_mount>(*plan.static_root_);
    }
    instances_.reserve(plan.controllers_.size() + plan.callable_instance_count_ + plan.middleware_instances_.size());
    route_targets_.reserve(plan.targets_.size());
    middleware_.reserve(plan.middleware_instances_.size());
    for (const auto create : plan.controllers_) {
        instances_.push_back(create());
    }
    for (const auto& binding : plan.targets_) {
        if (const auto* controller = std::get_if<compiled_route_plan::controller_binding>(&binding)) {
            route_targets_.push_back({instances_[controller->slot_].get(), controller->member_});
        } else {
            const auto* callable = std::get<const callable_descriptor*>(binding);
            auto* target = callable->prototype_.get();
            if (callable->clone_) {
                target = instances_.emplace_back(callable->clone_(target)).get();
            }
            route_targets_.push_back({target, nullptr});
        }
    }
    for (const auto* definition : plan.middleware_instances_) {
        auto& instance = instances_.emplace_back(definition->create());
        middleware_.push_back(definition->bind(instance.get()));
    }
}

detail::route_table::~route_table() {
    retire_worker_instances(instances_);
}

void detail::route_table::reset() noexcept {
    route_table{}.swap(*this);
}

void detail::route_table::swap(route_table& other) noexcept {
    std::swap(plan_, other.plan_);
    static_root_.swap(other.static_root_);
    limiter_.swap(other.limiter_);
    instances_.swap(other.instances_);
    route_targets_.swap(other.route_targets_);
    middleware_.swap(other.middleware_);
}

// Substitute parameters and percent-encode path values while preserving the
// same segments used to build and resolve the registered route.

namespace {

// RFC 3986 pchar minus pct-encoded; only a wildcard spans segments.
[[nodiscard]] constexpr bool is_url_for_literal(char value, bool wildcard) noexcept {
    const auto byte = static_cast<unsigned char>(value);
    return is_uri_unreserved_byte(byte) || value == '!' || value == '$' || value == '&' || value == '\'' || value == '(' || value == ')' || value == '*' || value == '+' || value == ',' || value == ';' || value == '=' || value == ':' || value == '@' || (wildcard && value == '/');
}

struct url_value_size final {
    std::size_t plain_prefix_;
    std::size_t encoded_size_;
};

[[nodiscard]] url_value_size measure_url_for_value(std::string_view value, detail::route_segment_kind kind, bool at_root) {
    const bool wildcard = kind == detail::route_segment_kind::wildcard;
    if (!wildcard && value.empty()) {
        throw std::invalid_argument("url_for route parameter value must not be empty");
    }

    // RFC 3986 5.2.4 resolvers remove dot segments, and WHATWG URL parsers
    // treat "%2E" spellings the same way. Only retained slashes delimit them.
    const auto check_segment = [wildcard](std::string_view segment) {
        if (segment == "." || segment == "..") {
            throw std::invalid_argument(wildcard ? "url_for '*' value must not contain a '.' or '..' segment" : "url_for route parameter value must not be '.' or '..'");
        }
    };
    url_value_size size{.plain_prefix_ = value.size(), .encoded_size_ = value.size()};
    std::size_t start = 0;
    bool has_backslash = false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char byte = value[i];
        if (wildcard && byte == '/') {
            check_segment(value.substr(start, i - start));
            start = i + 1;
            continue;
        }
        if (!is_url_for_literal(byte, wildcard)) {
            has_backslash = has_backslash || byte == '\\';
            size.plain_prefix_ = (std::min)(size.plain_prefix_, i);
            size.encoded_size_ = saturating_add(size.encoded_size_, std::size_t{2});
        }
    }
    check_segment(value.substr(start));
    if (wildcard && (has_backslash || (at_root && value.starts_with('/')))) {
        throw std::invalid_argument("url_for '*' value has a separator the route cannot capture");
    }
    return size;
}

void append_url_for_value(std::string& output, std::string_view value, std::size_t plain_size, bool wildcard) {
    while (!value.empty()) {
        if (plain_size != 0) {
            output.append(value.data(), plain_size);
        }
        if (plain_size == value.size()) {
            return;
        }
        append_percent_byte(output, static_cast<unsigned char>(value[plain_size]));
        value.remove_prefix(plain_size + 1);
        const auto escaped = std::ranges::find_if_not(value, [wildcard](char byte) noexcept {
            return is_url_for_literal(byte, wildcard);
        });
        plain_size = static_cast<std::size_t>(escaped - value.begin());
    }
}

}  // namespace

std::string detail::route_table::url_for(std::string_view pattern, std::span<const std::string_view> values) const {
    if (!std::ranges::binary_search(plan_->url_patterns_, pattern)) {
        throw std::invalid_argument("url_for pattern is not a registered route");
    }

    // Compilation bounds the number of substitutions and makes '*' final.
    // Borrow literal runs up to each placeholder until validation completes.
    struct substitution final {
        std::string_view literal_;
        std::size_t plain_prefix_;
    };
    std::array<substitution, max_route_params> substitutions{};
    std::size_t wildcard_index = values.size();
    std::size_t next_value = 0;
    std::size_t estimated_size = 0;
    auto literal = pattern;
    auto remaining = pattern;
    std::string_view segment;
    std::string_view rest;
    while (split_path_segment(remaining, segment, rest)) {
        const bool at_root = remaining.size() == pattern.size();
        remaining = rest;
        if (at_root && segment.empty() && !remaining.empty()) {
            throw std::invalid_argument("url_for pattern must not start with an empty segment");
        }
        const auto kind = classify_route_segment(segment);
        if (kind == route_segment_kind::literal) {
            continue;
        }
        if (next_value == values.size()) {
            throw std::invalid_argument(kind == route_segment_kind::wildcard ? "url_for is missing a value for '*'" : "url_for is missing a route parameter value");
        }

        const auto value = values[next_value];
        const auto size = measure_url_for_value(value, kind, at_root);
        auto prefix = literal.substr(0, literal.size() - remaining.size() - segment.size());
        if (kind == route_segment_kind::wildcard) {
            wildcard_index = next_value;
            if (value.empty() && !at_root) {
                prefix.remove_suffix(1);
            }
        }
        substitutions[next_value++] = {.literal_ = prefix, .plain_prefix_ = size.plain_prefix_};
        estimated_size = saturating_add(saturating_add(estimated_size, prefix.size()), size.encoded_size_);
        literal = remaining;
    }
    if (next_value != values.size()) {
        throw std::invalid_argument("url_for received more values than the pattern has parameters");
    }

    std::string url;
    url.reserve(saturating_add(estimated_size, literal.size()));
    for (std::size_t i = 0; i < values.size(); ++i) {
        const auto& part = substitutions[i];
        url.append(part.literal_);
        append_url_for_value(url, values[i], part.plain_prefix_, i == wildcard_index);
    }
    if (!literal.empty()) {
        url.append(literal);
    }
    return url;
}

ruvia::route_handler detail::resolved_route::handler() const noexcept {
    return route_handler::from_raw(handler_target_, route_->endpoint().buffered()->invoke());
}

ruvia::route_stream_handler detail::resolved_route::stream_handler() const noexcept {
    return route_stream_handler::from_raw(handler_target_, route_->endpoint().stream_invoke());
}

detail::route_resolution detail::route_table::resolved(const route_entry& route) const noexcept {
    return route_resolution::resolved(route, const_cast<bound_route_target*>(&route_targets_[route.index()]));
}

detail::route_resolution detail::route_table::resolved(const route_entry& route, const route_match& match) const noexcept {
    return route_resolution::resolved(route, const_cast<bound_route_target*>(&route_targets_[route.index()]), match);
}

namespace {

[[nodiscard]] bool is_routable_origin_or_asterisk_path(http_known_method known_method, std::string_view path) noexcept {
    // Routes and path scopes name origin paths. A generic-scheme absolute-form
    // target can carry a rootless path ("x:admin/panel") that the segment trie
    // would match like "/admin/panel" while every path-scoped middleware and
    // fallback treats it as outside its prefix, so it names no route here.
    // Only an OPTIONS asterisk-form stays, for the server-wide answer.
    //
    // Dot-segments are refused for the same reason: path scopes compare raw
    // segments, while a handler resolving "/public/../private" (a wildcard
    // capture handed to static_file, for one) reaches a resource outside the
    // scope the route was matched and guarded under. A conforming client
    // removes them before sending (RFC 3986 5.2.4).
    //
    // The rejection is terminal: the document root normalizes dot segments
    // itself, so serving "/private/./file" from it would bypass the guards of
    // the route that owns "/private/file".
    return !path.empty() && (path.front() == '/' || (path == "*" && known_method == http_known_method::options)) && !detail::has_dot_segment(path);
}

}  // namespace

detail::route_resolution detail::route_table::resolve(const http_request& request) const noexcept {
    return resolve(route_request_view{
        .known_method_ = request.known_method(),
        .method_ = request.method(),
        .path_ = request.path(),
        .connect_target_ = request.path(),
        .connect_udp_upgrade_ = is_http_connect_udp_upgrade_request(request),
    });
}

detail::route_resolution detail::route_table::resolve(route_request_view request) const noexcept try {
    if (request.known_method_ == http_known_method::connect && request.extended_protocol_.empty()) {
        return resolve_connect({}, request.connect_target_);
    }
    const auto path = request.path_;
    if (!is_routable_origin_or_asterisk_path(request.known_method_, path)) {
        return route_resolution::reject();
    }
    if (request.known_method_ == http_known_method::connect) {
        if (request.extended_protocol_ == "websocket") {
            auto websocket = resolve(http_known_method::get, path);
            const auto* route = websocket.resolved();
            return route != nullptr && route->route().endpoint().websocket() != nullptr ? websocket : route_resolution::reject();
        }
        return resolve_connect(request.extended_protocol_, path);
    }
    // Ignore an HTTP/1 Upgrade with no matching tunnel and route the GET.
    if (request.connect_udp_upgrade_) {
        auto tunnel = resolve_connect("connect-udp", path);
        if (tunnel.resolved() != nullptr) {
            return tunnel;
        }
    }
    return request.known_method_ == http_known_method::unknown ? resolve_extension_method(request.method_, path) : resolve(request.known_method_, path);
} catch (...) {
    // The drivers select a route at head arrival, before an error handler can
    // run. Preserve the exception, never a miss that could serve a fallback.
    return route_resolution::failed(std::current_exception());
}

detail::route_resolution detail::route_table::resolve_connect(std::string_view protocol, std::string_view target) const {
    if (const auto* route = plan_->static_routes_.find_connect(protocol, target)) {
        return resolved(*route);
    }
    if (!protocol.empty()) {
        const auto& protocols = plan_->connect_protocols_;
        const auto index = std::ranges::lower_bound(protocols, protocol, {}, &compiled_route_plan::connect_protocol_index_type::protocol_);
        if (index != protocols.end() && index->protocol_ == protocol) {
            route_match match;
            if (const auto* found = find_dynamic_node(index->root_, target, match)) {
                return resolved(*found, match);
            }
        }
    }
    return {};
}

detail::route_resolution detail::route_table::resolve_extension_method(std::string_view method_token, std::string_view path) const {
    const auto& index = plan_->static_routes_;
    if (!index.recognizes_method_token(method_token)) {
        return {};
    }
    const auto hash = static_route_index::path_hash(path);
    if (const auto* route = index.find(http_known_method::unknown, path, hash, method_token)) {
        return resolved(*route);
    }
    route_match match;
    return route_resolution::method_not_allowed(allowed_methods(path, hash, match), index.extension_methods_for(path));
}

bool detail::static_route_index::recognizes_method_token(std::string_view token) const noexcept {
    return std::ranges::binary_search(extension_tokens_, token);
}

std::span<const std::string_view> detail::static_route_index::extension_methods_for(std::string_view path) const noexcept {
    const auto found = std::ranges::lower_bound(extension_paths_, path, [](std::string_view left, std::string_view right) noexcept {
        return compare_uri_paths(left, right) < 0;
    }, &extension_path::path_);
    return found != extension_paths_.end() && uri_paths_equivalent(found->path_, path) ? found->methods_ : std::span<const std::string_view>{};
}

detail::route_resolution detail::route_table::resolve(http_known_method method, std::string_view path) const {
    // RFC 9110 7.1 / 9.3.7: the asterisk-form target ("OPTIONS *") applies to the
    // server as a whole, not any resource, so it must not bind to a route -- a
    // catch-all such as all("/*", handler) would otherwise capture it through the
    // wildcard node. Leave it unresolved so dispatch emits the server-wide response.
    if (method == http_known_method::options && path == "*") {
        return route_resolution{};
    }
    const auto& index = plan_->static_routes_;
    const auto method_bit = http_known_method_bit(method);
    const bool has_static_method = (index.method_mask() & method_bit) != 0;
    auto hash = has_static_method ? static_route_index::path_hash(path) : 0;
    if (has_static_method) {
        if (const auto* route = index.find(method, path, hash)) {
            return resolved(*route);
        }
    }

    route_match match;
    const auto* dynamic_route = find_dynamic_route(method, path, match);
    if (dynamic_route != nullptr) {
        return resolved(*dynamic_route, match);
    }

    if (!has_static_method && index.method_mask() != 0) {
        hash = static_route_index::path_hash(path);
    }
    auto excluded_mask = method_bit;
    std::uint32_t initial_mask = 0;
    if (method == http_known_method::head) {
        constexpr auto get_bit = http_known_method_bit(http_known_method::get);
        const auto* fallback = (index.method_mask() & get_bit) != 0 ? index.find(http_known_method::get, path, hash) : nullptr;
        if (fallback == nullptr) {
            fallback = find_dynamic_route(http_known_method::get, path, match);
        }
        if (fallback != nullptr && supports_head_fallback(*fallback)) {
            return resolved(*fallback, match);
        }
        excluded_mask |= get_bit;
        if (fallback != nullptr) {
            initial_mask |= get_bit;
        }
    }
    return route_resolution::method_not_allowed(allowed_methods(path, hash, match, excluded_mask, initial_mask), index.extension_methods_for(path));
}

bool detail::route_table::supports_head_fallback(const route_entry& route) noexcept {
    // RFC 9110 9.3.2: HEAD is GET without content. Buffered responses omit
    // content; response-stream/SSE handlers observe completed at explicit
    // commit and must not start producing a body. A websocket GET is an
    // upgrade, not a representation, so HEAD needs its own route there.
    const auto& endpoint = route.endpoint();
    return route.method() == http_known_method::get && (endpoint.buffered() != nullptr || endpoint.response_stream() != nullptr);
}

std::uint64_t detail::static_route_index::path_hash(std::string_view path) noexcept {
    // FNV-1a over the canonical octets (uri_paths_equivalent), so every
    // spelling of one path hashes alike without decoding into storage. A
    // literal '/' and a decoded "%2F" hash alike; only equality tells them apart.
    auto hash = detail::fnv1a_offset_basis;
    for (std::size_t i = 0; i < path.size();) {
        const auto unit = path[i] == '%' ? next_uri_path_unit(path, i) : static_cast<unsigned char>(path[i++]);
        hash = detail::fnv1a_accumulate_byte(hash, static_cast<unsigned char>(unit));
    }

    // MurmurHash3's public-domain fmix64 spreads common path prefixes across
    // the low bits used by the power-of-two table.
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdULL;
    hash ^= hash >> 33;
    hash *= 0xc4ceb9fe1a85ec53ULL;
    hash ^= hash >> 33;
    return hash;
}

detail::static_route_index::key detail::static_route_index::key::path(http_known_method method, std::string_view target, std::uint64_t hash, std::string_view qualifier) noexcept {
    hash = fnv1a_accumulate_byte(hash, static_cast<unsigned char>(method));
    return {method, target, qualifier, fnv1a_accumulate(hash, qualifier)};
}

detail::static_route_index::key detail::static_route_index::key::connect(std::string_view protocol, std::string_view target) noexcept {
    if (!protocol.empty()) {
        return path(http_known_method::connect, target, path_hash(target), protocol);
    }
    // Authority equivalence folds host spelling (including IPv6) and compares
    // numeric ports. It is not URI path equivalence.
    const auto authority = parse_http_authority(target);
    const auto hash = authority ? fnv1a_accumulate_integer(http_uri_host_hash(authority->host()), authority->port().value_or(port_number{}).value()) : 0;
    return {http_known_method::connect, target, {}, hash};
}

bool detail::static_route_index::key::matches(const route_entry& route) const noexcept {
    if (method_ != route.method()) {
        return false;
    }
    if (method_ == http_known_method::connect) {
        if (qualifier_ != route.endpoint().tunnel()->protocol()) {
            return false;
        }
        if (qualifier_.empty()) {
            return target_ == route.path() || http_authorities_equal(target_, route.path(), std::nullopt);
        }
    } else if (method_ == http_known_method::unknown && qualifier_ != route.method_token()) {
        return false;
    }
    return target_ == route.path() || uri_paths_equivalent(target_, route.path());
}

std::size_t detail::static_route_index::probe(const key& lookup) const noexcept {
    const auto mask = slots_.size() - 1;
    auto index = static_cast<std::size_t>(lookup.hash_) & mask;
    for (;;) {
        const auto& candidate = slots_[index];
        if (!candidate.route_ || (candidate.hash_ == lookup.hash_ && lookup.matches(*candidate.route_))) {
            return index;
        }
        index = (index + 1) & mask;
    }
}

const detail::route_entry* detail::static_route_index::find(http_known_method method, std::string_view path, std::uint64_t hash, std::string_view extension) const noexcept {
    return slots_[probe(key::path(method, path, hash, extension))].route_;
}

const detail::route_entry* detail::static_route_index::find_connect(std::string_view protocol, std::string_view target) const noexcept {
    if (has_static_connect_) {
        if (const auto* route = slots_[probe(key::connect(protocol, target))].route_) {
            return route;
        }
    }
    return protocol.empty() ? connect_fallback_ : nullptr;
}

std::uint32_t detail::route_table::allowed_methods(std::string_view path, std::uint64_t hash, route_match& match, std::uint32_t excluded_mask, std::uint32_t initial_mask) const {
    std::uint32_t mask = initial_mask;
    // An explicit OPTIONS-only route also establishes that the resource exists.
    const auto& index = plan_->static_routes_;
    auto candidate_mask = (index.method_mask() | plan_->dynamic_method_mask_) & ~excluded_mask;
    while (candidate_mask != 0) {
        const auto i = static_cast<std::size_t>(std::countr_zero(candidate_mask));
        const auto method = static_cast<http_known_method>(i);
        const auto method_bit = 1U << i;
        candidate_mask &= ~method_bit;

        // resolve() already proved requested_method has no route for this path, so it
        // was cleared from the candidate mask above.
        const bool has_static_routes = (index.method_mask() & method_bit) != 0;
        const auto* const static_route = has_static_routes ? index.find(method, path, hash) : nullptr;
        const auto* route = static_route != nullptr ? static_route : find_dynamic_route(method, path, match);
        if (route != nullptr) {
            mask |= method_bit;
            if (supports_head_fallback(*route)) {
                mask |= http_known_method_bit(http_known_method::head);
            }
        }
    }
    return mask;
}

bool detail::route_entry::accepts(std::span<const std::string_view> values) const {
    std::string decoded;
    for (const auto& binding : predicates_) {
        const auto& rule = *binding.rule_;
        const auto mode = rule.name_ == "*" ? url_decode_mode::path : url_decode_mode::percent;
        const auto value = decode_url_component(values[binding.capture_], decoded, mode);
        if (!value || !rule.test_(*value)) {
            return false;
        }
    }
    return true;
}

const detail::route_entry* detail::route_table::select_candidate(const route_entry* candidate, const route_match& captures) {
    const route_entry* selected = nullptr;
    const route_entry* fallback = nullptr;
    for (; candidate != nullptr; candidate = candidate->alternative_) {
        if (candidate->predicates_.empty()) {
            fallback = candidate;
        } else if (candidate->accepts(captures.values())) {
            // Registration order across controller translation units is not
            // a tie breaker, even when two live predicates start overlapping.
            if (selected != nullptr) {
                throw std::logic_error("ambiguous route parameter predicates");
            }
            selected = candidate;
        }
    }
    return selected != nullptr ? selected : fallback;
}

const detail::route_entry* detail::route_table::find_dynamic_node(const dynamic_node_type& node_value, std::string_view path, route_match& captures) {
    std::string_view segment;
    std::string_view rest;
    if (!split_path_segment(path, segment, rest)) {
        if (const auto* route = select_candidate(node_value.route_, captures)) {
            return route;
        }
    } else {
        if (const auto* child = find_dynamic_static_child(node_value, segment)) {
            if (const auto* route = find_dynamic_node(*child->node_, rest, captures)) {
                return route;
            }
        }
        if (node_value.param_child_ && !segment.empty() && captures.add(segment)) {
            if (const auto* route = find_dynamic_node(*node_value.param_child_, rest, captures)) {
                return route;
            }
            captures.truncate(captures.size() - 1);
        }
    }

    // Each failed branch restores its own captures, including a rejected
    // wildcard. An empty remainder is still a valid wildcard capture.
    if (node_value.wildcard_ != nullptr && captures.add(path.starts_with('/') ? path.substr(1) : path)) {
        if (const auto* route = select_candidate(node_value.wildcard_, captures)) {
            return route;
        }
        captures.truncate(captures.size() - 1);
    }
    return nullptr;
}

const detail::route_table::dynamic_static_child_type* detail::route_table::find_dynamic_static_child(const dynamic_node_type& node_value, std::string_view segment) noexcept {
    // Literal segments compare in their canonical form (uri_paths_equivalent),
    // so "%61dmin" and "admin" select the same child; children are sorted by
    // compare_uri_paths at build time.
    if (node_value.static_children_.size() <= 4) {
        for (const auto& child : node_value.static_children_) {
            if (uri_paths_equivalent(child.segment_, segment)) {
                return &child;
            }
        }
        return nullptr;
    }

    const auto iter = std::ranges::partition_point(node_value.static_children_, [segment](const dynamic_static_child_type& child_value) noexcept {
        return compare_uri_paths(child_value.segment_, segment) < 0;
    });
    if (iter != node_value.static_children_.end() && uri_paths_equivalent(iter->segment_, segment)) {
        return &*iter;
    }
    return nullptr;
}

const detail::route_entry* detail::route_table::find_dynamic_route(http_known_method method, std::string_view path, route_match& match) const {
    match.clear();
    if ((plan_->dynamic_method_mask_ & http_known_method_bit(method)) == 0) {
        return nullptr;
    }
    return find_dynamic_node(plan_->dynamic_roots_[static_cast<std::size_t>(method)], path, match);
}

// Choosing what answers a request: the matched route, a 405 with Allow, the
// document-root fallback, or nothing -- and running a buffered handler once one
// is chosen.

namespace {

// Methods a document-root file supports: the fallback serves GET and HEAD and
// answers OPTIONS; every other known method is 405 with this Allow set.
constexpr std::uint32_t document_root_method_mask = http_known_method_bit(http_known_method::get) | http_known_method_bit(http_known_method::head) | http_known_method_bit(http_known_method::options);

// The request's document-root lease keeps the result alive through middleware.
[[nodiscard]] const detail::static_root_entry* probe_document_root_resource(const static_root_snapshot& root, const http_request& request, bool allow_spa) {
    // Only an origin-form path names a document-root resource: a CONNECT
    // authority or "OPTIONS *" reaches here unrouted as well and must not be
    // probed as a file name. resolve() has already rejected dot segments.
    // static_file takes a decoded file path: decode it here, once, so a name
    // holding an encoded octet ("%20", UTF-8) resolves (RFC 3986 2.1, 6.2.2.2).
    if (!request.path().starts_with('/') || request.path().find("//") != std::string_view::npos) {
        return nullptr;
    }
    std::string decoded;
    const auto path = decode_url_component(request.path(), decoded, url_decode_mode::path);
    return path ? detail::static_root_access::resolve_request(root, *path, allow_spa) : nullptr;
}

}  // namespace

task<std::optional<http_response>> detail::route_table::dispatch_response_stream(const http_request& request, const resolved_route& resolved, detail::response_stream_channel& response_stream, const context_services& services) const {
    if (resolved.route().endpoint().response_stream() == nullptr) {
        throw std::logic_error("route is not a response stream route");
    }
    return dispatch_stream_route(request, resolved, resolved.stream_handler(), services, &response_stream);
}

task<std::optional<http_response>> detail::route_table::dispatch_upgrade(const http_request& request, const resolved_route& resolved, const route_stream_handler& handler, const context_services& services) const {
    const auto& endpoint = resolved.route().endpoint();
    if (endpoint.tunnel() == nullptr && endpoint.websocket() == nullptr) {
        throw std::logic_error("route is not an upgrade route");
    }
    return dispatch_stream_route(request, resolved, handler, services);
}

task<void> detail::route_table::dispatch_buffered_response(const http_request& request, const route_resolution& resolution, const context_services& services, http_response& response) const {
    std::exception_ptr dispatch_exception;
    try {
        const auto* resolved = resolution.resolved();
        if (resolved == nullptr) {
            if (const auto* failure = resolution.failure()) {
                std::rethrow_exception(*failure);
            }
            // A document-root file or an automatic OPTIONS answer: complete
            // responses that still pass through the unmatched-request chain,
            // like every other answer to a request no route matched. A
            // rejected target is answered by the not-found path alone.
            const auto method = request.known_method();
            std::optional<detail::context_request_storage> unmatched_scoped;
            bool has_file = false;
            // Subrequests dispatch buffered routes only. A mount must not
            // make files visible to them or add methods to their Allow set.
            if (static_root_ && !resolution.rejected() && services.dispatch_depth() == 0) {
                const bool read = method == http_known_method::get || method == http_known_method::head;
                const static_root_mount::lease lease(*static_root_);
                const auto* entry = probe_document_root_resource(lease.root(), request, read && !resolution.method_not_allowed());
                if (entry && read) {
                    auto& scoped = unmatched_scoped.emplace(request, services);
                    detail::context_access::services(scoped.context_).bind_routes(*this);
                    const auto terminal = [&lease, entry](buffered_context& terminal_context) {
                        return response_builder(detail::context_access::middleware(terminal_context)).static_file_resolved(lease.root(), *entry, {}, std::nullopt, http_response{});
                    };
                    response = co_await respond_through_chain(plan_->unmatched_, scoped.buffered_, route_handler(terminal));
                    co_return;
                }
                has_file = entry != nullptr;
            }
            std::optional<http_response> unmatched_response;
            // One respond_error co_await serves both rejection kinds: each
            // co_await expression reserves its own slots for the call's
            // temporaries in the frame, so distinct inline sites would each
            // add a resident http_response-sized block.
            std::optional<http_error_view> error;
            if (request.known_method() == http_known_method::unknown && !plan_->static_routes_.recognizes_method_token(request.method())) {
                // RFC 9110 15.5.6/15.6.2: 405 says the method is known here but
                // unsupported by this resource; a token no route registered is
                // not known here at all, so it stays 501 whatever the path holds.
                error = http_error_view{.status_ = ruvia::http_status::not_implemented, .message_ = "method not implemented"};
            } else if (request.known_method() == http_known_method::options && request.path() == "*") {
                // RFC 9110 9.3.7: OPTIONS * asks about the server in general.
                // Methods differ per resource, so a server-wide Allow would
                // advertise methods most resources reject; answer without one.
                unmatched_response.emplace(http_response());
                unmatched_response->status(ruvia::http_status::no_content);
            } else if (resolution.method_not_allowed() != nullptr || has_file) {
                // The method is known here (registered as an extension token
                // or built in) but this resource -- a routed path or a
                // document-root file -- does not support it. Allow names what
                // the routes register for this path plus what the file supports.
                const auto* denied = resolution.method_not_allowed();
                const auto methods = (denied ? denied->allowed_methods() : 0U) | (has_file ? document_root_method_mask : 0U);
                const auto extensions = denied ? denied->extension_methods() : std::span<const std::string_view>{};
                if (method == http_known_method::options) {
                    services.cors().automatic_options(methods, extensions);
                    auto& staged = unmatched_response.emplace();
                    staged.allow_methods(methods, extensions);
                    staged.status(http_status::no_content);
                } else {
                    error = http_error_view{.status_ = http_status::method_not_allowed, .message_ = "method not allowed", .allowed_methods_ = methods, .extension_methods_ = extensions};
                }
            }

            if (error) {
                auto outcome = co_await respond_error_outcome(request, *error, services);
                response = std::move(outcome.response_);
                co_return;
            }

            if (unmatched_response) {
                if (plan_->unmatched_.empty()) {
                    response = std::move(*unmatched_response);
                    co_return;
                }
                auto& scoped = unmatched_scoped.emplace(request, services);
                detail::context_access::services(scoped.context_).bind_routes(*this);
                auto terminal = [&unmatched_response](buffered_context&) {
                    return return_moved_response(std::move(*unmatched_response));
                };
                response = co_await respond_through_chain(plan_->unmatched_, scoped.buffered_, route_handler(terminal));
                co_return;
            }

            response = co_await respond_not_found(request, services);
            co_return;
        }

        (void)co_await dispatch_resolved_route(request, *resolved, services, nullptr, response);
        co_return;
    } catch (...) {
        dispatch_exception = std::current_exception();
    }
    response = co_await respond_exception(request, dispatch_exception, services);
}

task<bool> detail::route_table::dispatch_resolved_route(const http_request& request, const resolved_route& resolved, const context_services& services, const std::optional<http_request_body_failure>* body_failure, http_response& response) const {
    const auto body_failed = [body_failure] {
        return body_failure != nullptr && body_failure->has_value();
    };
    bool body_failure_handled = false;
    std::exception_ptr dispatch_exception;
    try {
        resolved_route_invocation invocation(*this, request, resolved, services);
        std::exception_ptr route_exception;
        try {
            auto route_response = co_await invoke_route(resolved, invocation.route_context());
            invocation.complete_response(resolved, body_failure, std::move(route_response), response);
        } catch (...) {
            route_exception = std::current_exception();
        }
        if (route_exception != nullptr) {
            response = co_await finalize_failure(invocation.middleware_context(), route_exception);
        }
        body_failure_handled = invocation.body_failure_handled(body_failure);
    } catch (...) {
        dispatch_exception = std::current_exception();
    }
    if (dispatch_exception != nullptr) {
        // Context construction and failed error finalization keep the
        // request-only fallback; transport failures still escape to the session.
        body_failure_handled = body_failed();
        response = co_await respond_exception(request, dispatch_exception, services);
    }
    co_return body_failure_handled;
}

task<http_response> detail::route_table::dispatch_bound_buffered(const resolved_route& resolved, buffered_context& context_value, const std::optional<http_request_body_failure>* body_failure) const {
    auto& base_context = detail::context_access::middleware(context_value);
    std::exception_ptr exception;
    try {
        auto response = co_await invoke_route(resolved, context_value);
        if (body_failure != nullptr && body_failure->has_value() && base_context.exception() == nullptr) {
            throw make_http_protocol_error(**body_failure);
        }
        if (!resolved.route().has_middleware()) {
            detail::context_access::apply_response_policy(base_context, response);
        }
        co_return response;
    } catch (...) {
        exception = std::current_exception();
    }
    co_return co_await finalize_failure(base_context, exception);
}

task<detail::error_handler_outcome> detail::route_table::respond_error_outcome(const http_request& request, http_error_view error, const context_services& services) const {
    // A request stream request reaches neither the error handler nor the
    // unmatched middleware: its listener serves no application route.
    const bool request_stream = static_cast<bool>(services.request_stream());
    const auto error_handler = request_stream ? nullptr : error_handler_for(request.path());
    // Nothing to wrap and no handler: the original allocation-free path.
    if (error_handler == nullptr && (request_stream || plan_->unmatched_.empty())) {
        co_return detail::error_handler_outcome{.response_ = make_default_error_response(error), .handler_failed_ = false};
    }

    detail::context_request_storage scoped(request, services);
    auto& base_context = scoped.context_;
    detail::context_access::services(base_context).bind_routes(*this);
    bool handler_failed = false;
    auto terminal = [error, error_handler, &handler_failed](buffered_context& terminal_context) -> task<http_response> {
        auto outcome = co_await invoke_error_handler_outcome(detail::context_access::middleware(terminal_context), error, error_handler);
        handler_failed = outcome.handler_failed_;
        co_return std::move(outcome.response_);
    };
    // Drivers call this to answer a rejection or a recovery outcome, so it must
    // always produce a response: a failure escaping the wrapping middleware
    // chain (for example a middleware that neither responds nor awaits next())
    // is answered the way dispatch answers it, without re-entering the chain.
    std::exception_ptr exception;
    try {
        auto response = co_await respond_through_chain(plan_->unmatched_, scoped.buffered_, route_handler(terminal));
        co_return detail::error_handler_outcome{.response_ = std::move(response), .handler_failed_ = handler_failed};
    } catch (...) {
        exception = std::current_exception();
    }
    co_return detail::error_handler_outcome{.response_ = co_await finalize_failure(base_context, exception), .handler_failed_ = true};
}

task<http_response> detail::route_table::respond_error(const http_request& request, http_error_view error, const context_services& services) const {
    auto outcome = co_await respond_error_outcome(request, error, services);
    co_return std::move(outcome.response_);
}

task<http_response> detail::route_table::respond_exception(const http_request& request, std::exception_ptr exception, const context_services& services) const {
    return respond_exception(request, std::move(exception), services, services.request_stream() ? nullptr : error_handler_for(request.path()));
}

task<http_response> detail::route_table::respond_exception(const http_request& request, std::exception_ptr exception, const context_services& services, http_error_handler_ref error_handler) const {
    if (services.handler_timed_out()) {
        co_return make_handler_timeout_response();
    }
    detail::rethrow_if_inbound_request_cancellation(exception, services);
    if (error_handler == nullptr) {
        auto answer = make_default_exception_response(exception);
        if (answer.unexpected_) {
            ruvia::report_unhandled_failure("request handler", exception);
        }
        co_return std::move(answer.response_);
    }

    detail::context_request_storage scoped(request, services);
    auto& base_context = scoped.context_;
    detail::context_access::services(base_context).bind_routes(*this);
    auto response = co_await respond_exception(base_context, exception, error_handler);
    detail::context_access::apply_response_policy(base_context, response);
    co_return response;
}

task<http_response> detail::route_table::respond_not_found(const http_request& request, const context_services& services) const {
    const auto not_found_handler = not_found_handler_for(request.path());
    if (not_found_handler == nullptr && plan_->unmatched_.empty()) {
        co_return make_route_not_found_response();
    }

    detail::context_request_storage scoped(request, services);
    auto& base_context = scoped.context_;
    detail::context_access::services(base_context).bind_routes(*this);
    // The handler's own failure keeps going through respond_exception, exactly as
    // before; wrapping it in the chain must not change which layer answers it.
    auto terminal = [this, not_found_handler](buffered_context& terminal_context) {
        return invoke_not_found_terminal(*this, not_found_handler, detail::context_access::middleware(terminal_context));
    };
    std::exception_ptr exception;
    try {
        co_return co_await respond_through_chain(plan_->unmatched_, scoped.buffered_, route_handler(terminal));
    } catch (...) {
        exception = std::current_exception();
    }
    co_return co_await finalize_failure(base_context, exception);
}

task<http_response> detail::route_table::respond_exception(context& context_value, std::exception_ptr exception) const {
    return respond_exception(context_value, std::move(exception), error_handler_for(detail::context_access::request(context_value).path()));
}

task<http_response> detail::route_table::respond_exception(context& context_value, std::exception_ptr exception, http_error_handler_ref error_handler) const {
    return invoke_error_handler(context_value, std::move(exception), error_handler);
}

// Which handler answers a failure on a given path: the most specific prefix
// scope that covers it, or the plan-wide fallback.

namespace {

// Descendants precede ancestors, so the first hit is the tightest scope.
// Matching uses whole segments; "/api" scopes "/api/x" but not "/apix".
template <typename signature_type>
[[nodiscard]] function_ref<signature_type> select_prefix_handler(std::span<const detail::scoped_fallback<move_only_function<signature_type>>> handlers, std::string_view path, function_ref<signature_type> fallback) noexcept {
    for (const auto& candidate : handlers) {
        if (detail::path_is_under_prefix(path, candidate.prefix_)) {
            return *candidate.handler_;
        }
    }
    return fallback;
}

}  // namespace

detail::http_error_handler_ref detail::route_table::error_handler_for(std::string_view path) const noexcept {
    return select_prefix_handler(plan_->prefix_error_handlers_, path, plan_->error_handler_);
}

detail::http_not_found_handler_ref detail::route_table::not_found_handler_for(std::string_view path) const noexcept {
    return select_prefix_handler(plan_->prefix_not_found_handlers_, path, plan_->not_found_handler_);
}

// Running a route that streams its response: binding the writer to the context
// for the handler's lifetime, producing the head the HTTP/1 sink commits, and
// unwinding when the handler throws after bytes are already on the wire.

namespace {

class response_stream_context_binding final {
public:
    explicit response_stream_context_binding(detail::response_stream_channel* writer) noexcept :
        writer_(writer) {}

    ~response_stream_context_binding() {
        if (writer_ != nullptr) {
            detail::streaming_access::release_context(*writer_);
        }
    }

    response_stream_context_binding(const response_stream_context_binding&) = delete;
    response_stream_context_binding& operator=(const response_stream_context_binding&) = delete;

private:
    detail::response_stream_channel* writer_;
};

}  // namespace

task<std::optional<http_response>> detail::route_table::dispatch_stream_route(const http_request& request, const resolved_route& resolved, route_stream_handler handler, const context_services& services, detail::response_stream_channel* response_stream) const {
    const auto& route = resolved.route();
    detail::context_request_storage scoped(request, services, resolved.context_match());
    auto& base_context = scoped.context_;
    auto& context_value = scoped.stream_;
    auto& context_services_value = detail::context_access::services(base_context);
    context_services_value.bind_routes(*this);
    context_services_value.bind_route_body_limit(route.max_request_body_bytes());
    if (response_stream != nullptr) {
        context_services_value.bind_response_stream(*response_stream);
    }
    auto* const bound_writer = context_services_value.response_output().response_stream();
    response_stream_context_binding stream_context_binding(bound_writer);
    if (bound_writer != nullptr) {
        detail::streaming_access::bind_context(*bound_writer, base_context, base_context.stop_token());
    }
    co_return co_await dispatch_bound_stream(resolved, context_value, handler);
}

task<std::optional<http_response>> detail::route_table::dispatch_bound_stream(const resolved_route& resolved, stream_context& context_value, route_stream_handler handler) const {
    const auto& route = resolved.route();
    auto& base_context = detail::context_access::middleware(context_value);
    auto& context_services_value = detail::context_access::services(base_context);
    auto* const bound_writer = context_services_value.response_output().response_stream();

    // Records that next() reached the handler even when it emitted no bytes.
    bool handler_invoked = false;
    std::exception_ptr exception;
    try {
        if (!route.has_middleware()) {
            handler_invoked = true;
            co_await handler(context_value);
        } else {
            // The stream terminal: a websocket or tunnel upgrade runs any
            // registered before-commit hooks (such as session commit) before its
            // handshake head, then the handler runs. A response stream runs them
            // explicitly during commit() (or finish() for an empty response).
            const bool check_before_commit = route.endpoint().response_stream() == nullptr;
            auto terminal = [check_before_commit, &handler_invoked, handler](stream_context& terminal_context) {
                return invoke_bound_stream_terminal(check_before_commit, handler_invoked, handler, terminal_context);
            };
            co_await run_chain(route.middleware_, base_context, route_stream_handler(terminal));
            if (!detail::context_access::has_response(base_context)) {
                if (auto context_exception = base_context.exception()) {
                    std::rethrow_exception(context_exception);
                }
                if (!handler_invoked && !detail::context_access::output_committed(base_context)) {
                    throw std::logic_error(
                        "context is not finalized; stream middleware must select a response, "
                        "commit the stream, or await next()");
                }
            }
        }
    } catch (...) {
        exception = std::current_exception();
    }
    if (context_services_value.handler_timed_out()) {
        co_return std::nullopt;
    }
    if (context_services_value.connection_aborted() || context_services_value.io().request_reset()) {
        if (exception != nullptr) {
            std::rethrow_exception(exception);
        }
        if (auto context_exception = base_context.exception()) {
            std::rethrow_exception(context_exception);
        }
        co_return std::nullopt;
    }

    if (exception == nullptr) {
        // The middleware chain records downstream failures in context.exception().
        // Middleware can replace an uncommitted response, but a clean terminator
        // after a committed failure would frame a truncated body as complete.
        const bool output_committed = detail::context_access::output_committed(base_context);
        if (output_committed) {
            if (auto context_exception = base_context.exception()) {
                std::rethrow_exception(context_exception);
            }
        } else if (detail::context_access::has_response(base_context)) {
            co_return detail::context_access::take_response(base_context);
        }
        if (!handler_invoked && !output_committed) {
            throw std::logic_error("stream route completed without a response or handled output");
        }

        try {
            // Finish while the caller still owns the bound context, after
            // middleware has had its chance to adjust an uncommitted head.
            // A handler may have caught a failed send after commit. Never
            // finish that truncated response or invent a second failure.
            if (bound_writer != nullptr && (!output_committed || (bound_writer->committed() && !bound_writer->aborted()))) {
                co_await bound_writer->finish();
            }
            co_return std::nullopt;
        } catch (...) {
            exception = std::current_exception();
        }
    }

    if (detail::context_access::output_committed(base_context)) {
        std::rethrow_exception(exception);
    }
    co_return co_await finalize_failure(base_context, exception);
}

}  // namespace ruvia
