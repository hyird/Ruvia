#include "ruvia/controller.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "rate_limit.h"
#include "route_table.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/dispatch_configuration.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_error.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/middleware.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/router.h"
#include "ruvia/test_app.h"
#include "ruvia/url_encoding.h"
#include "ruvia/websocket.h"
#include "worker_state.h"

namespace ruvia {

// The route-registration surface a controller sees. Each call builds the
// endpoint its route kind runs and hands it, with the scope's prefix and
// middlewares, to the router's single registration path.

namespace {

using detail::controller_middleware_descriptor;

[[nodiscard]] std::size_t write_joined_controller_path(char* destination, std::string_view prefix, std::string_view path) noexcept {
    std::size_t length = 0;
    if (!prefix.empty() && prefix != "/") {
        if (prefix.front() != '/') {
            destination[length++] = '/';
        }
        prefix.copy(destination + length, prefix.size());
        length += prefix.size();
        if (length > 1 && destination[length - 1] == '/') {
            --length;
        }
    }
    if (path.empty() || path == "/") {
        if (length == 0) {
            destination[length++] = '/';
        }
        return length;
    }
    if (path.front() == '/') {
        path.remove_prefix(1);
    }
    destination[length++] = '/';
    path.copy(destination + length, path.size());
    return length + path.size();
}

struct scoped_controller_path final {
    static constexpr std::size_t inline_capacity = 256;
    std::array<char, inline_capacity> inline_{};
    std::string heap_{};
    std::string_view view_{};

    scoped_controller_path(std::string_view prefix, std::string_view path) {
        if (prefix.empty() || prefix == "/") {
            if (path.empty()) {
                view_ = "/";
                return;
            }
            if (path.front() == '/') {
                view_ = path;
                return;
            }
        }
        const std::size_t max_size = prefix.size() + path.size() + 2U;
        if (max_size <= inline_capacity) {
            const auto length = write_joined_controller_path(inline_.data(), prefix, path);
            view_ = std::string_view(inline_.data(), length);
            return;
        }
        heap_.resize(max_size);
        heap_.resize(write_joined_controller_path(heap_.data(), prefix, path));
        view_ = heap_;
    }
};

[[nodiscard]] std::vector<controller_middleware_descriptor> merge_middleware_descriptors(std::span<const controller_middleware_descriptor> base, std::span<const controller_middleware_descriptor> extra) {
    std::vector<controller_middleware_descriptor> middlewares;
    middlewares.reserve(base.size() + extra.size());
    middlewares.insert(middlewares.end(), base.begin(), base.end());
    middlewares.insert(middlewares.end(), extra.begin(), extra.end());
    return middlewares;
}
}  // namespace

std::string detail::join_route_group_path(std::string_view prefix, std::string_view path) {
    scoped_controller_path joined(prefix, path);
    if (!joined.heap_.empty()) {
        return std::move(joined.heap_);
    }
    return std::string(joined.view_);
}

std::string_view detail::require_extended_connect_protocol(std::string_view protocol) {
    if (protocol.empty()) {
        throw std::invalid_argument("extended CONNECT protocol must not be empty");
    }
    if (!is_valid_http_header_name(protocol)) {
        throw std::invalid_argument("CONNECT protocol must be an HTTP token");
    }
    if (http_ascii_equals_ignore_case(protocol, "websocket")) {
        throw std::invalid_argument("websocket routes must use websocket() or RUVIA_GET_WS");
    }
    return protocol;
}

detail::controller_route_builder::controller_route_builder(router& router_value, std::string_view prefix, std::vector<controller_middleware_descriptor> middlewares) :
    controller_route_builder(router_value, join_route_group_path({}, prefix), std::move(middlewares), owned_prefix_tag_type{}) {}

detail::controller_route_builder::controller_route_builder(router& router_value, std::string prefix, std::vector<controller_middleware_descriptor> middlewares, owned_prefix_tag_type) :
    router_(router_value),
    prefix_(std::move(prefix)),
    middlewares_(std::move(middlewares)) {}

detail::controller_route_builder::~controller_route_builder() = default;

void detail::controller_route_builder::register_route(http_known_method method, std::string_view method_token, std::string_view path, route_handler handler, std::span<const controller_middleware_descriptor> middlewares) const {
    const scoped_controller_path joined(prefix_, path);
    router_.register_endpoint(method, method_token, joined.view_, route_endpoint::buffered(handler.raw_invoke()), handler.raw_target(), middlewares_, middlewares);
}

void detail::controller_route_builder::register_route(http_known_method method, std::string_view method_token, std::string_view path, route_stream_handler handler, std::span<const controller_middleware_descriptor> middlewares) const {
    const scoped_controller_path joined(prefix_, path);
    router_.register_endpoint(method, method_token, joined.view_, route_endpoint::response_stream(handler.raw_invoke()), handler.raw_target(), middlewares_, middlewares);
}

void detail::controller_route_builder::register_tunnel_route(std::string_view protocol, std::string_view target, route_stream_handler handler, std::span<const controller_middleware_descriptor> middlewares, http_tunnel_route_config config) const {
    std::optional<scoped_controller_path> joined;
    if (!protocol.empty()) {
        joined.emplace(prefix_, target);
    }
    const auto path = protocol.empty() ? target : joined->view_;
    router_.register_endpoint(http_known_method::connect, {}, path, route_endpoint::tunnel(handler.raw_invoke(), protocol, config), handler.raw_target(), middlewares_, middlewares);
}

void detail::controller_route_builder::register_websocket_route(http_known_method method, std::string_view path, route_stream_handler handler, std::span<const controller_middleware_descriptor> middlewares, websocket_route_config websocket_config) const {
    const scoped_controller_path joined(prefix_, path);
    router_.register_endpoint(method, {}, joined.view_, route_endpoint::websocket(handler.raw_invoke(), std::move(websocket_config)), handler.raw_target(), middlewares_, middlewares);
}
detail::controller_route_builder detail::controller_route_builder::create_scope(std::string_view prefix, std::span<const controller_middleware_descriptor> middlewares) const {
    auto merged = merge_middleware_descriptors(middlewares_, middlewares);
    return controller_route_builder(router_, join_route_group_path(prefix_, prefix), std::move(merged), owned_prefix_tag_type{});
}

namespace detail {

struct controller_registry_state final {
    std::mutex mutex_;
    std::vector<controller_registrar> registrars_{};
    bool sealed_{false};
};

controller_registry_state& controller_registry() {
    static controller_registry_state state;
    return state;
}

controller_store::controller_store(std::span<const controller_registrar> registrars) :
    controller_store() {
    // Delegation also runs ~controller_store() if a later constructor throws.
    instances_.reserve(registrars.size());
    for (const auto& registrar : registrars) {
        instances_.emplace_back(registrar.create_(), registrar.destroy_);
    }
}

controller_store::~controller_store() {
    retire_worker_instances(instances_);
}

controller_store& controller_store::operator=(controller_store&& other) noexcept {
    if (this != &other) {
        retire_worker_instances(instances_);
        instances_ = std::move(other.instances_);
    }
    return *this;
}

bool add_controller_registrar(controller_registrar registrar_value) {
    auto& state_value = controller_registry();
    for (;;) {
        std::vector<controller_registrar> grown;
        bool sealed = false;
        std::size_t needed_capacity = 0;
        {
            std::lock_guard lock(state_value.mutex_);
            if (state_value.sealed_) {
                sealed = true;
            } else {
                for (const auto& existing : state_value.registrars_) {
                    if (existing == registrar_value) {
                        return true;
                    }
                }
                if (state_value.registrars_.size() < state_value.registrars_.capacity()) {
                    state_value.registrars_.push_back(registrar_value);
                    return true;
                }
                needed_capacity = (std::max)(state_value.registrars_.capacity() * 2U, std::size_t{8});
            }
        }
        if (sealed) {
            throw std::logic_error("controller registration is sealed; load every controller module before application::run()");
        }
        grown.reserve(needed_capacity);
        std::vector<controller_registrar> retired;
        {
            std::lock_guard lock(state_value.mutex_);
            if (state_value.sealed_) {
                sealed = true;
            } else if (state_value.registrars_.capacity() < grown.capacity()) {
                for (const auto& existing : state_value.registrars_) {
                    grown.push_back(existing);
                }
                retired.swap(state_value.registrars_);
                state_value.registrars_.swap(grown);
            }
        }
        if (sealed) {
            throw std::logic_error("controller registration is sealed; load every controller module before application::run()");
        }
    }
}

std::vector<controller_registrar> seal_controller_registrars() {
    std::vector<controller_registrar> registrars{};
    auto& state_value = controller_registry();
    for (;;) {
        std::size_t expected = 0;
        {
            std::lock_guard lock(state_value.mutex_);
            if (registrars.capacity() >= state_value.registrars_.size()) {
                state_value.sealed_ = true;
                registrars = state_value.registrars_;
                return registrars;
            }
            expected = state_value.registrars_.size();
        }
        registrars.reserve(expected);
    }
}

}  // namespace detail

}  // namespace ruvia

namespace ruvia::detail {

std::string_view normalize_fallback_prefix(std::string_view prefix) {
    if (prefix.empty() || prefix.front() != '/') {
        throw std::invalid_argument("fallback prefix must start with '/'");
    }
    if ((prefix.find('?') != std::string_view::npos) || !is_valid_http_origin_form_target(prefix)) {
        throw std::invalid_argument("fallback prefix must be an origin-form path without query");
    }
    while (prefix.size() > 1 && prefix.back() == '/') {
        prefix.remove_suffix(1);
    }
    if (prefix == "/") {
        throw std::invalid_argument("fallback prefix must not be '/'; register app-wide without a prefix");
    }
    return prefix;
}

namespace {

template <typename handler_type>
[[nodiscard]] scoped_fallback<handler_type> own_scoped_fallback(borrowed_text prefix, handler_type&& handler) {
    // Moving an inline callable can change or release the borrowed prefix.
    // Validate inside the guard to preserve the sealed-host error.
    return {.prefix_ = std::string(prefix.view()), .handler_ = own_callback(std::move(handler))};
}

template <typename handler_type>
void insert_scoped_fallback(std::vector<scoped_fallback<handler_type>>& handlers, scoped_fallback<handler_type>&& registration) {
    if (!registration.handler_) {
        throw std::invalid_argument("fallback handler must not be null");
    }
    auto& prefix = registration.prefix_;
    prefix.resize(normalize_fallback_prefix(prefix).size());
    // Reverse canonical order puts every descendant before its ancestors.
    const auto position = std::ranges::lower_bound(handlers, prefix, [](std::string_view left, std::string_view right) noexcept {
        return compare_uri_paths(left, right) > 0;
    }, &scoped_fallback<handler_type>::prefix_);
    if (position != handlers.end() && uri_paths_equivalent(position->prefix_, prefix)) {
        throw std::invalid_argument("duplicate fallback prefix");
    }
    handlers.insert(position, std::move(registration));
}

}  // namespace

app_configuration::app_configuration() = default;

void app_configuration::add_middleware(owned_middleware_descriptor&& descriptor) {
    const auto& value = descriptor.descriptor_;
    if (value.validated_model_type_key() != nullptr) {
        throw std::invalid_argument("validator middleware binds to a route and cannot be app-wide");
    }
    // Route admission reads body-limit declarations from route and controller
    // lists only; app-wide they would silently bound nothing. The app-wide
    // ceiling is server_config::max_buffered_body_bytes_.
    if (value.request_body_limit() != 0) {
        throw std::invalid_argument("body_limit binds to a route or controller and cannot be app-wide");
    }
    middlewares_.push_back(std::move(descriptor));
}

void app_configuration::add_worker_state(worker_state_definition&& definition) {
    for (const auto& existing : worker_states_) {
        if (existing.type_key() == definition.type_key()) {
            throw std::invalid_argument("worker state type is already registered");
        }
    }
    worker_states_.push_back(std::move(definition));
}

// A second app-wide registration throws like a duplicate scoped prefix rather
// than silently replacing the first by call order.
void app_configuration::on_error(callback_registration<http_error_handler>&& handler) {
    if (!handler) {
        throw std::invalid_argument("error handler must not be null");
    }
    if (error_handler_) {
        throw std::invalid_argument("duplicate app-wide error handler");
    }
    error_handler_ = std::move(handler);
}

callback_registration<http_error_handler> app_configuration::on_error(std::nullptr_t) noexcept {
    return std::exchange(error_handler_, nullptr);
}

void app_configuration::on_error(scoped_fallback<http_error_handler>&& registration) {
    insert_scoped_fallback(prefix_error_handlers_, std::move(registration));
}

void app_configuration::on_not_found(callback_registration<http_not_found_handler>&& handler) {
    if (!handler) {
        throw std::invalid_argument("not found handler must not be null");
    }
    if (not_found_handler_) {
        throw std::invalid_argument("duplicate app-wide not found handler");
    }
    not_found_handler_ = std::move(handler);
}

callback_registration<http_not_found_handler> app_configuration::on_not_found(std::nullptr_t) noexcept {
    return std::exchange(not_found_handler_, nullptr);
}

void app_configuration::on_not_found(scoped_fallback<http_not_found_handler>&& registration) {
    insert_scoped_fallback(prefix_not_found_handlers_, std::move(registration));
}

void app_configuration::rate_limit(const rate_limit_config& config) {
    validate_rate_limit_config(config);
    rate_limit_ = config;
}

void app_configuration::rate_limit(std::nullptr_t) noexcept {
    rate_limit_.reset();
}

}  // namespace ruvia::detail

namespace ruvia {

template <typename host_type>
template <typename change_type>
host_type& dispatch_configuration<host_type>::edit(change_type&& change) {
    auto& host = static_cast<host_type&>(*this);
    host.edit_configuration(function_ref<void(detail::app_configuration&)>(change));
    return host;
}

template <typename host_type>
void dispatch_configuration<host_type>::require_editable() {
    (void)edit([](detail::app_configuration&) noexcept {});
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::add_middleware(detail::owned_middleware_descriptor descriptor) {
    return edit([&descriptor](detail::app_configuration& configuration) {
        configuration.add_middleware(std::move(descriptor));
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::add_worker_state(detail::worker_state_definition definition) {
    return edit([&definition](detail::app_configuration& configuration) {
        configuration.add_worker_state(std::move(definition));
    });
}

// Handlers are pinned before the host's guard is taken: publication under it
// only swaps owning pointers.
template <typename host_type>
host_type& dispatch_configuration<host_type>::on_error(http_error_handler handler) & {
    auto owned = detail::own_callback(std::move(handler));
    return edit([&owned](detail::app_configuration& configuration) {
        configuration.on_error(std::move(owned));
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::on_not_found(http_not_found_handler handler) & {
    auto owned = detail::own_callback(std::move(handler));
    return edit([&owned](detail::app_configuration& configuration) {
        configuration.on_not_found(std::move(owned));
    });
}

// A cleared handler leaves through `retired`, destroyed once edit() returned.
template <typename host_type>
host_type& dispatch_configuration<host_type>::clear_error_handler() & {
    detail::callback_registration<http_error_handler> retired;
    return edit([&retired](detail::app_configuration& configuration) {
        retired = configuration.on_error(nullptr);
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::clear_not_found_handler() & {
    detail::callback_registration<http_not_found_handler> retired;
    return edit([&retired](detail::app_configuration& configuration) {
        retired = configuration.on_not_found(nullptr);
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::on_error_at(scoped_error_handler_options options) & {
    require_editable();
    auto owned = detail::own_scoped_fallback(options.prefix_, std::move(options.handler_));
    return edit([&owned](detail::app_configuration& configuration) {
        configuration.on_error(std::move(owned));
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::on_not_found_at(scoped_not_found_handler_options options) & {
    require_editable();
    auto owned = detail::own_scoped_fallback(options.prefix_, std::move(options.handler_));
    return edit([&owned](detail::app_configuration& configuration) {
        configuration.on_not_found(std::move(owned));
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::set_rate_limit(rate_limit_config config) & {
    return edit([&config](detail::app_configuration& configuration) {
        configuration.rate_limit(config);
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::clear_rate_limit() & {
    return edit([](detail::app_configuration& configuration) {
        configuration.rate_limit(nullptr);
    });
}

template class dispatch_configuration<application>;
template class dispatch_configuration<test_app>;
template class dispatch_configuration<::ruvia::router>;

}  // namespace ruvia
