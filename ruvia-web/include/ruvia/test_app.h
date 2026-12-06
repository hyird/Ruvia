#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/context.h"
#include "ruvia/controller.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_error.h"
#include "ruvia/http_server.h"
#include "ruvia/ip_address.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/middleware.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class http_client;
struct worker_capability_extension;
// In-memory testing facade for applications built on Ruvia -- the actix
// test_request / Hono app.request() analog. test_app serves exactly the
// controllers named through controllers<...>() (none by default),
// compiles them with the same route plan application::run() uses,
// finalizes the production route table, and dispatches TestRequests through
// the real buffered request chain of a server with default options: request
// admission (body ceilings, rate limits), routing,
// controller/route/global middleware, validators, prefix and app-wide
// not_found/on_error fallbacks, url_for, worker state, worker capability
// extensions (http_client, use_db, use_redis), and the response tail
// (CORS, content-coding and error recovery) all behave as they do in a
// running server. The private worker is brought up and retired by the same
// worker capability chain a server worker uses.
// No socket is opened; dispatch() drives that worker to completion
// synchronously and returns an independently owned response.
//
// Scope: buffered-response routes (including 404/405/501/OPTIONS fallbacks).
// Streaming/SSE/websocket/tunnel routes need a transport stream; drive those
// through a real loopback server instead.

class test_app;

// Builder for one in-memory request. Owns every string handed to it, so a
// test_request may be built from temporaries and reused across dispatches.
class test_request final {
public:
    test_request(const test_request&) = default;
    test_request(test_request&&) noexcept = default;
    test_request& operator=(const test_request&) = default;
    test_request& operator=(test_request&&) noexcept = default;

    [[nodiscard]] static test_request method(std::string_view method_token, std::string_view target) {
        return test_request(method_token, target);
    }

    [[nodiscard]] static test_request get(std::string_view target) {
        return test_request("GET", target);
    }

    [[nodiscard]] static test_request post(std::string_view target) {
        return test_request("POST", target);
    }

    [[nodiscard]] static test_request put(std::string_view target) {
        return test_request("PUT", target);
    }

    [[nodiscard]] static test_request patch(std::string_view target) {
        return test_request("PATCH", target);
    }

    [[nodiscard]] static test_request delete_(std::string_view target) {
        return test_request("DELETE", target);
    }

    [[nodiscard]] static test_request head(std::string_view target) {
        return test_request("HEAD", target);
    }

    [[nodiscard]] static test_request options(std::string_view target) {
        return test_request("OPTIONS", target);
    }

    test_request& header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND {
        headers_.emplace_back(name, value);
        return *this;
    }
    test_request&& header(std::string_view name, std::string_view value) && RUVIA_LIFETIMEBOUND {
        return std::move(header(name, value));
    }

    test_request& body(outbound_bytes bytes_value) & RUVIA_LIFETIMEBOUND {
        body_ = std::move(bytes_value).take_string();
        return *this;
    }
    test_request&& body(outbound_bytes bytes_value) && RUVIA_LIFETIMEBOUND {
        return std::move(body(std::move(bytes_value)));
    }

    test_request& body(outbound_bytes bytes_value, std::string_view content_type_value) & RUVIA_LIFETIMEBOUND {
        body_ = std::move(bytes_value).take_string();
        return header("Content-Type", content_type_value);
    }
    test_request&& body(outbound_bytes bytes_value, std::string_view content_type_value) && RUVIA_LIFETIMEBOUND {
        return std::move(body(std::move(bytes_value), content_type_value));
    }

    test_request& json(outbound_bytes json_text) & RUVIA_LIFETIMEBOUND {
        return body(std::move(json_text), "application/json");
    }
    test_request&& json(outbound_bytes json_text) && RUVIA_LIFETIMEBOUND {
        return std::move(json(std::move(json_text)));
    }

    template <typename t_type>
        requires(!std::convertible_to<const t_type&, outbound_bytes>) && (requires(const t_type& v) {
            { detail::json_model_codec<t_type>::serialize(v) } -> std::same_as<std::string>;
        } || requires(const t_type& v) {
            { to_json(v) } -> std::same_as<std::string>;
        })
    test_request& json(const t_type& value) & RUVIA_LIFETIMEBOUND {
        if constexpr (requires(const t_type& v) {
                          { detail::json_model_codec<t_type>::serialize(v) } -> std::same_as<std::string>;
                      }) {
            body_ = detail::json_model_codec<t_type>::serialize(value);
        } else {
            body_ = to_json(value);
        }
        return header("Content-Type", "application/json");
    }
    template <typename t_type>
        requires(!std::convertible_to<const t_type&, outbound_bytes>) && (requires(const t_type& v) {
            { detail::json_model_codec<t_type>::serialize(v) } -> std::same_as<std::string>;
        } || requires(const t_type& v) {
            { to_json(v) } -> std::same_as<std::string>;
        })
    test_request&& json(const t_type& value) && RUVIA_LIFETIMEBOUND {
        return std::move(json(value));
    }

    test_request& form(outbound_bytes url_encoded) & RUVIA_LIFETIMEBOUND {
        return body(std::move(url_encoded), "application/x-www-form-urlencoded");
    }
    test_request&& form(outbound_bytes url_encoded) && RUVIA_LIFETIMEBOUND {
        return std::move(form(std::move(url_encoded)));
    }

    // Appends one pair to the request's single Cookie header, building it the
    // way a browser would ("a=1; b=2").
    test_request& cookie(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND {
        if (!cookies_.empty()) {
            cookies_.append("; ");
        }
        cookies_.append(name);
        cookies_.push_back('=');
        cookies_.append(value);
        return *this;
    }
    test_request&& cookie(std::string_view name, std::string_view value) && RUVIA_LIFETIMEBOUND {
        return std::move(cookie(name, value));
    }

    test_request& remote(std::string_view address, std::uint16_t port = 0) & RUVIA_LIFETIMEBOUND {
        remote_address_.assign(address);
        remote_port_ = port;
        return *this;
    }
    test_request&& remote(std::string_view address, std::uint16_t port = 0) && RUVIA_LIFETIMEBOUND {
        return std::move(remote(address, port));
    }

    test_request& remote(std::string_view address, port_number port) & RUVIA_LIFETIMEBOUND {
        return remote(address, port.value());
    }
    test_request&& remote(std::string_view address, port_number port) && RUVIA_LIFETIMEBOUND {
        return std::move(remote(address, port.value()));
    }

    // Pins the steady-clock instant the request arrives at for the app-wide
    // and route rate limits, so a test places requests at exact window
    // offsets instead of sleeping. Unpinned requests read the steady clock,
    // as in a running server. Instants must not run backwards for one client.
    test_request& arrival(std::chrono::steady_clock::time_point instant) & RUVIA_LIFETIMEBOUND {
        arrival_ = instant;
        return *this;
    }
    test_request&& arrival(std::chrono::steady_clock::time_point instant) && RUVIA_LIFETIMEBOUND {
        return std::move(arrival(instant));
    }

private:
    friend class test_app;

    test_request(std::string_view method_token, std::string_view target) :
        method_(method_token),
        target_(target) {}

    std::string method_;
    std::string target_;
    std::vector<std::pair<std::string, std::string>> headers_;
    std::string cookies_;
    std::string body_;
    std::string remote_address_{"127.0.0.1"};
    std::uint16_t remote_port_{0};
    std::optional<std::chrono::steady_clock::time_point> arrival_{};
};

// One in-memory application instance. Construction is cheap; controllers are
// instantiated and the route table finalized on the first dispatch(), so the
// configuration calls below may run in any order before that. Not thread-safe:
// drive one test_app from one thread, like the single-threaded worker it
// stands in for. Middleware, worker state, fallback handlers and the rate
// limit are the dispatch_configuration members application shares, with the
// same registration rules; here they are accepted until the first dispatch().
class test_app final : public dispatch_configuration<test_app> {
public:
    test_app();
    // Reuses a caller-owned running event_loop (for example from a shared
    // event_loop_pool) instead of spawning private event-loop and
    // blocking-pool threads. The loop must stay valid and driven on another
    // thread for the lifetime of this test_app; test_app never stops or joins
    // it.
    explicit test_app(event_loop loop);
    explicit test_app(event_loop_pool& pool);
    explicit test_app(event_loop_pool&&) = delete;
    ~test_app();

    test_app(const test_app&) = delete;
    test_app& operator=(const test_app&) = delete;
    test_app(test_app&&) = delete;
    test_app& operator=(test_app&&) = delete;

    // Names the controllers this app serves; each call appends. A controller
    // named twice fails the first request with "duplicate route registration".
    template <typename... controller_types>
        requires(sizeof...(controller_types) > 0)
    test_app& controllers() & RUVIA_LIFETIMEBOUND {
        const std::array<detail::controller_registrar, sizeof...(controller_types)> registrars{detail::controller_registrar_of<controller_types>()...};
        return add_controllers(registrars);
    }
    template <typename... controller_types>
        requires(sizeof...(controller_types) > 0)
    test_app& controllers() && = delete;

    test_app& server(server_config config) & RUVIA_LIFETIMEBOUND;
    test_app& server(server_config) && = delete;
    test_app& trusted_proxies(trusted_proxy_config config) & RUVIA_LIFETIMEBOUND;
    test_app& trusted_proxies(trusted_proxy_config) && = delete;
    test_app& trusted_proxies(std::nullptr_t) & RUVIA_LIFETIMEBOUND;
    test_app& trusted_proxies(std::nullptr_t) && = delete;
    test_app& http_client(http_client_config config) & RUVIA_LIFETIMEBOUND;
    test_app& http_client(http_client_config) && = delete;
    test_app& http_client(std::nullptr_t) & RUVIA_LIFETIMEBOUND;
    test_app& http_client(std::nullptr_t) && = delete;
    void require_stopped(const char* running_message = "test_app must be configured before its first dispatch()") const;
    template <typename edit_type>
        requires std::invocable<edit_type&, std::vector<worker_capability_extension>&>
    test_app& edit_capability_extension(edit_type&& edit, const char* running_message = "test_app must be configured before its first dispatch()") & RUVIA_LIFETIMEBOUND {
        auto fn = [&edit](std::vector<worker_capability_extension>& extensions) {
            edit(extensions);
        };
        return edit_capability_extensions(fn, running_message);
    }
    template <typename edit_type>
    test_app& edit_capability_extension(edit_type&&, const char* = "test_app must be configured before its first dispatch()") && = delete;

    // The worker event loop and handle this test_app executes on (its private
    // loop for the default constructor, or the borrowed external loop), so
    // tests can construct and connect standalone http_client (or ruvia::db
    // clients bound via ruvia::bind_db() / ruvia::bind_redis()) on the exact
    // worker that executes test_app requests and lend them below.
    [[nodiscard]] event_loop loop() const& noexcept RUVIA_LIFETIMEBOUND;
    event_loop loop() const&& = delete;
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

    test_app& bind_http_client(std::string_view alias, const ruvia::http_client& client) & RUVIA_LIFETIMEBOUND;
    test_app& bind_http_client(std::string_view, const ruvia::http_client&) && = delete;
    test_app& bind_http_client(std::string_view, const ruvia::http_client&&) = delete;
    test_app& bind_client_extension(const void* kind_key, const worker_ref& client_worker, std::string_view alias, const void* client) & RUVIA_LIFETIMEBOUND;
    test_app& bind_client_extension(const void*, const worker_ref&, std::string_view, const void*) && = delete;

    template <typename state_type>
    test_app& bind_worker_state(state_type& state) & RUVIA_LIFETIMEBOUND {
        return add_worker_state(detail::worker_state_definition::borrow(state));
    }
    template <typename state_type>
    test_app& bind_worker_state(state_type&) && = delete;

    // Dispatches one request through the production route table and returns
    // an independently owned response. Request-level failures become the same error
    // responses a server would send. Handlers execute on one real Ruvia worker,
    // including per-worker state semantics.
    [[nodiscard]] dispatch_response dispatch(const test_request& request) &;
    dispatch_response dispatch(const test_request&) && = delete;

private:
    friend class dispatch_configuration<test_app>;

    test_app& add_controllers(std::span<const detail::controller_registrar> registrars) &;
    void edit_configuration(function_ref<void(detail::app_configuration&)> edit);
    test_app& edit_capability_extensions(function_ref<void(std::vector<worker_capability_extension>&)> edit, const char* running_message) &;

    struct impl_type;
    std::unique_ptr<impl_type> impl_;
};

}  // namespace ruvia
