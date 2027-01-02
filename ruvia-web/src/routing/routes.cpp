#include "ruvia/routes.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "capability/worker_capabilities.h"
#include "file/static_root_publisher.h"
#include "routing/rate_limit.h"
#include "routing/route_table.h"
#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/dispatch_configuration.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_error.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/router.h"
#include "ruvia/test_app.h"
#include "ruvia/url_encoding.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] std::size_t write_joined_route_path(char* destination, std::string_view prefix, std::string_view path) noexcept {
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

template <typename handler_type>
[[nodiscard]] scoped_fallback<handler_type> own_scoped_fallback(borrowed_text prefix, handler_type&& handler) {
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

std::string join_route_group_path(std::string_view prefix, std::string_view path) {
    if (prefix.empty() || prefix == "/") {
        if (path.empty()) {
            return "/";
        }
        if (path.front() == '/') {
            return std::string(path);
        }
    }
    std::string result(prefix.size() + path.size() + 2U, '\0');
    result.resize(write_joined_route_path(result.data(), prefix, path));
    return result;
}

std::string_view require_extended_connect_protocol(std::string_view protocol) {
    if (protocol.empty()) {
        throw std::invalid_argument("extended CONNECT protocol must not be empty");
    }
    if (!is_valid_http_header_name(protocol)) {
        throw std::invalid_argument("CONNECT protocol must be an HTTP token");
    }
    const auto name = http_canonical_extended_connect_protocol(protocol);
    if (name == "websocket") {
        throw std::invalid_argument("websocket routes must use websocket()");
    }
    return name;
}

route_methods::route_methods(std::string_view token) :
    route_methods(classify_http_method(token)) {
    if (methods_[0] == http_known_method::connect) {
        throw std::invalid_argument("CONNECT routes must use connect() or connect_protocol()");
    }
    if (methods_[0] == http_known_method::unknown) {
        if (!is_valid_http_method_token(token)) {
            throw std::invalid_argument("route method must be a valid HTTP token");
        }
        extension_ = token;
    }
}

route_methods::route_methods(std::span<const http_known_method> methods) :
    count_(0) {
    if (methods.empty()) {
        throw std::invalid_argument("routes::on requires at least one HTTP method");
    }
    std::uint32_t seen = 0;
    for (const auto method : methods) {
        if (static_cast<std::size_t>(method) >= routable_count) {
            throw std::invalid_argument("routes::on requires routable HTTP methods");
        }
        const auto bit = http_known_method_bit(method);
        if ((seen & bit) != 0) {
            throw std::invalid_argument("routes::on requires distinct HTTP methods");
        }
        seen |= bit;
        methods_[count_++] = method;
    }
}

route_collection stage_routes(route_configurator configure) {
    route_collection batch;
    routes builder({batch, configure.controller_});
    configure.configure_(builder);
    return batch;
}

void route_collection::merge_from(route_collection&& other) {
    if (routes_.empty()) {
        routes_.swap(other.routes_);
        return;
    }
    // No user objects move: the declarations only transfer their owners.
    // Grow before publishing the first route, including for repeated modules.
    static_assert(std::is_nothrow_move_constructible_v<staged_route>);
    const auto required = routes_.size() + other.routes_.size();
    if (required > routes_.capacity()) {
        routes_.reserve((std::max)(required, routes_.size() * 2));
    }
    for (auto& route : other.routes_) {
        routes_.push_back(std::move(route));
    }
}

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

app_configuration::app_configuration() = default;
app_configuration::~app_configuration() = default;

worker_capability_definitions app_configuration::compile_capabilities() const& {
    return {.plan_ = capabilities_.compile(), .worker_states_ = worker_states_};
}

bool app_configuration::requires_static_root_scan() const noexcept {
    return std::holds_alternative<std::unique_ptr<document_root_config_storage>>(static_root_);
}

bool app_configuration::schedules_static_root_refresh() const noexcept {
    const auto* config = std::get_if<std::unique_ptr<document_root_config_storage>>(&static_root_);
    return config && (*config)->refresh_interval_.has_value();
}

std::shared_ptr<static_root_publisher_state> app_configuration::prepare_static_root(bool precompress) const {
    if (const auto* publisher = std::get_if<std::shared_ptr<static_root_publisher_state>>(&static_root_)) {
        return *publisher;
    }
    auto config = *std::get<std::unique_ptr<document_root_config_storage>>(static_root_);
    if (!precompress) {
        config.precompression_ = {};
    }
    return std::make_shared<static_root_publisher_state>(std::move(config));
}

void app_configuration::add_worker_state(worker_state_definition&& definition) {
    for (const auto& existing : worker_states_) {
        if (existing.type_key() == definition.type_key()) {
            throw std::invalid_argument("worker state type is already registered");
        }
    }
    worker_states_.push_back(std::move(definition));
}

std::vector<worker_state_definition> app_configuration::clear_worker_states() noexcept {
    std::vector<worker_state_definition> retired;
    retired.swap(worker_states_);
    return retired;
}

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

std::vector<scoped_fallback<http_error_handler>> app_configuration::clear_scoped_errors() noexcept {
    std::vector<scoped_fallback<http_error_handler>> retired;
    retired.swap(prefix_error_handlers_);
    return retired;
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

std::vector<scoped_fallback<http_not_found_handler>> app_configuration::clear_scoped_not_found() noexcept {
    std::vector<scoped_fallback<http_not_found_handler>> retired;
    retired.swap(prefix_not_found_handlers_);
    return retired;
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
host_type& dispatch_configuration<host_type>::apply_routes(detail::route_configurator configure) {
    auto batch = [&] {
        if constexpr (std::same_as<host_type, test_app> || std::same_as<host_type, router>) {
            // Single-owner hosts also guard against reentrant dispatch/freeze.
            return static_cast<host_type&>(*this).stage_routes(configure);
        } else {
            require_editable();
            return detail::stage_routes(configure);
        }
    }();
    return edit([&batch](detail::app_configuration& configuration) {
        configuration.routes_.merge_from(std::move(batch));
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::clear_routes() & {
    detail::route_collection retired;
    return edit([&retired](detail::app_configuration& configuration) {
        retired = std::exchange(configuration.routes_, {});
    });
}

template <typename host_type>
worker_capability_catalog dispatch_configuration<host_type>::capabilities() const
    requires(!std::same_as<host_type, router>)
{
    worker_capability_catalog snapshot;
    const auto capture = [&snapshot](const detail::app_configuration& configuration) {
        snapshot = configuration.capabilities_;
    };
    static_cast<const host_type&>(*this).edit_configuration(capture);
    return snapshot;
}

template <typename host_type>
bool dispatch_configuration<host_type>::try_set_capabilities(const worker_capability_catalog& expected, worker_capability_catalog replacement) &
    requires(!std::same_as<host_type, router>)
{
    bool published = false;
    edit([&](detail::app_configuration& configuration) {
        published = configuration.capabilities_.try_swap(expected, replacement);
    });
    return published;
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::add_middleware(detail::host_middleware_registration registration) {
    return edit([&registration](detail::app_configuration& configuration) {
        configuration.middlewares_.push_back(std::move(registration));
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::add_worker_state(detail::worker_state_definition definition) {
    return edit([&definition](detail::app_configuration& configuration) {
        configuration.add_worker_state(std::move(definition));
    });
}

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

template <typename host_type>
host_type& dispatch_configuration<host_type>::clear_middlewares() & {
    std::vector<detail::host_middleware_registration> retired;
    return edit([&retired](detail::app_configuration& configuration) {
        retired.swap(configuration.middlewares_);
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::clear_worker_states() & {
    std::vector<detail::worker_state_definition> retired;
    return edit([&retired](detail::app_configuration& configuration) {
        retired = configuration.clear_worker_states();
    });
}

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
host_type& dispatch_configuration<host_type>::clear_error_handlers() & {
    detail::callback_registration<http_error_handler> retired_global;
    std::vector<detail::scoped_fallback<http_error_handler>> retired_scoped;
    return edit([&](detail::app_configuration& configuration) {
        retired_global = configuration.on_error(nullptr);
        retired_scoped = configuration.clear_scoped_errors();
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::clear_not_found_handlers() & {
    detail::callback_registration<http_not_found_handler> retired_global;
    std::vector<detail::scoped_fallback<http_not_found_handler>> retired_scoped;
    return edit([&](detail::app_configuration& configuration) {
        retired_global = configuration.on_not_found(nullptr);
        retired_scoped = configuration.clear_scoped_not_found();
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
host_type& dispatch_configuration<host_type>::set_static_root(static_root_publisher publisher) & {
    require_editable();
    if (!publisher.valid()) {
        throw std::invalid_argument("document root publisher must be valid");
    }
    detail::app_configuration::static_root_source replacement(std::move(publisher.state_));
    return edit([&replacement](detail::app_configuration& configuration) {
        configuration.static_root_.swap(replacement);
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::set_static_root(static_root_publisher_config config) &
    requires(!std::same_as<host_type, router> && !std::same_as<host_type, test_app>)
{
    require_editable();
    detail::app_configuration::static_root_source replacement(std::make_unique<detail::document_root_config_storage>(std::move(config)));
    return edit([&replacement](detail::app_configuration& configuration) {
        configuration.static_root_.swap(replacement);
    });
}

template <typename host_type>
host_type& dispatch_configuration<host_type>::clear_static_root() & {
    detail::app_configuration::static_root_source retired;
    return edit([&retired](detail::app_configuration& configuration) {
        configuration.static_root_.swap(retired);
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
template class dispatch_configuration<http_server>;
template class dispatch_configuration<http_server_group>;
template class dispatch_configuration<test_app>;
template class dispatch_configuration<::ruvia::router>;

}  // namespace ruvia
