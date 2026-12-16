#include "ruvia/test_app.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

#include "context_access.h"
#include "http_client_config_storage.h"
#include "http_request_admission.h"
#include "inline_storage.h"
#include "response_file.h"
#include "route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/controller.h"
#include "ruvia/env.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_response.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_ref.h"
#include "server_options.h"
#include "worker_capabilities.h"

namespace ruvia {

test_request::test_request(std::string_view method_token, std::string_view target) :
    method_(method_token),
    target_(target) {}

test_request test_request::method(std::string_view method_token, std::string_view target) {
    return test_request(method_token, target);
}

test_request test_request::get(std::string_view target) {
    return test_request("GET", target);
}

test_request test_request::post(std::string_view target) {
    return test_request("POST", target);
}

test_request test_request::put(std::string_view target) {
    return test_request("PUT", target);
}

test_request test_request::patch(std::string_view target) {
    return test_request("PATCH", target);
}

test_request test_request::delete_(std::string_view target) {
    return test_request("DELETE", target);
}

test_request test_request::head(std::string_view target) {
    return test_request("HEAD", target);
}

test_request test_request::options(std::string_view target) {
    return test_request("OPTIONS", target);
}

test_request& test_request::set_header(std::string_view name, std::string_view value) & {
    bool replaced = false;
    std::size_t write_index = 0;
    for (std::size_t index = 0; index < headers_.size(); ++index) {
        if (http_ascii_equals_ignore_case(headers_[index].first, name)) {
            if (!replaced) {
                headers_[write_index].first.assign(name);
                headers_[write_index].second.assign(value);
                ++write_index;
                replaced = true;
            }
            continue;
        }
        if (write_index != index) {
            headers_[write_index] = std::move(headers_[index]);
        }
        ++write_index;
    }
    headers_.erase(headers_.begin() + static_cast<std::ptrdiff_t>(write_index), headers_.end());
    if (!replaced) {
        headers_.emplace_back(name, value);
    }
    return *this;
}

test_request& test_request::append_header(std::string_view name, std::string_view value) & {
    headers_.emplace_back(name, value);
    return *this;
}

test_request& test_request::append_headers(argument_list<http_header_view> headers) & {
    headers_.reserve(headers_.size() + headers.size());
    for (const auto& entry : headers) {
        headers_.emplace_back(entry.name(), entry.value());
    }
    return *this;
}

test_request& test_request::body(outbound_bytes bytes_value) & {
    body_ = std::move(bytes_value).take_text();
    return *this;
}

test_request& test_request::body(outbound_bytes bytes_value, std::string_view content_type_value) & {
    body_ = std::move(bytes_value).take_text();
    return set_header("Content-Type", content_type_value);
}

test_request& test_request::json(outbound_bytes json_text) & {
    return body(std::move(json_text), "application/json");
}

test_request& test_request::form(outbound_bytes url_encoded) & {
    return body(std::move(url_encoded), "application/x-www-form-urlencoded");
}

test_request& test_request::cookie(std::string_view name, std::string_view value) & {
    if (!cookies_.empty()) {
        cookies_.append("; ");
    }
    cookies_.append(name);
    cookies_.push_back('=');
    cookies_.append(value);
    return *this;
}

test_request& test_request::remote(std::string_view address, std::optional<port_number> port) & {
    remote_address_.assign(address);
    remote_port_ = port;
    return *this;
}

test_request& test_request::arrival(std::chrono::steady_clock::time_point instant) & {
    arrival_ = instant;
    return *this;
}

// test_app drives the production worker bring-up (worker_capabilities
// start/stop) and the production per-request chain (admission, dispatch, the
// response tail) on one core event loop. Only the transport is absent.
struct test_app::impl_type final {
    enum class lifecycle_type : std::uint8_t { configuring,
        initializing,
        ready,
        failed };

    struct owned_runtime final {
        blocking_pool blocking_pool_{{.thread_count_ = 1}};
        worker_pool event_loop_pool_{{.loop_count_ = 1, .blocking_pool_ = &blocking_pool_}};
    };

    // The table borrows both the plan and controller instances. Retire them
    // as one unit if startup fails after route compilation.
    struct dispatch_routes final {
        dispatch_routes(std::span<const detail::controller_registrar> registrars, const detail::app_configuration& configuration) :
            controllers_(registrars),
            plan_(detail::compile_route_plan(registrars, controllers_, configuration)),
            table_(*plan_, controllers_) {}

        detail::controller_store controllers_;
        detail::compiled_route_plan_ptr_type plan_;
        detail::route_table table_;
    };

    detail::app_configuration configuration_;
    std::vector<detail::controller_registrar> registrars_{};
    std::optional<dispatch_routes> routes_;
    env env_{env::from_process()};
    detail::worker_codecs codecs_;
    // The defaults a server starts from: no listener-specific policy applies.
    detail::http_server_options options_{};
    // Private runtime when constructed without an external event_loop_ref.
    std::optional<owned_runtime> owned_runtime_;
    event_loop_ref event_loop_;
    worker_ref worker_;
    stop_source stop_source_;
    stop_token stop_token_{stop_source_.token()};
    std::vector<worker_capability_extension> capability_extensions_{};
    std::vector<detail::http_client_definition_type> http_clients_{};
    detail::borrowed_clients clients_;
    std::optional<detail::worker_capabilities> capabilities_;
    lifecycle_type lifecycle_{lifecycle_type::configuring};
    std::exception_ptr startup_failure_{};

    static event_loop_ref require_valid_loop(event_loop_ref loop) {
        if (!loop.valid()) {
            throw std::invalid_argument("test_app requires a valid event loop");
        }
        return loop;
    }

    impl_type() :
        owned_runtime_(std::in_place),
        event_loop_(owned_runtime_->event_loop_pool_.loop(0)),
        worker_(event_loop_.worker()) {
        options_.codecs_ = &codecs_;
    }

    explicit impl_type(event_loop_ref loop) :
        owned_runtime_(std::nullopt),
        event_loop_(require_valid_loop(std::move(loop))),
        worker_(event_loop_.worker()) {
        options_.codecs_ = &codecs_;
    }

    ~impl_type() {
        if (capabilities_.has_value()) {
            const bool stop_started = lifecycle_ == lifecycle_type::ready;
            if (stop_started) {
                stop_source_.request_stop();
            }
            if (worker_.is_current()) {
                capabilities_->retire_immediately();
                capabilities_.reset();
            } else {
                try {
                    auto stopped = event_loop_.submit(stop_capabilities_on_worker(*this, stop_started));
                    if (stopped.accepted()) {
                        std::move(stopped).take_value().take_value();
                    } else if (!owned_runtime_.has_value()) {
                        capabilities_->retire_immediately();
                        capabilities_.reset();
                    } else {
                        std::terminate();
                    }
                } catch (...) {
                    std::terminate();
                }
            }
        }
        if (owned_runtime_.has_value()) {
            owned_runtime_->blocking_pool_.request_stop();
            owned_runtime_->event_loop_pool_.request_stop();
            owned_runtime_->event_loop_pool_.join();
            owned_runtime_->blocking_pool_.join();
        }
    }

    [[nodiscard]] static task<void> start_capabilities_on_worker(impl_type& self, detail::worker_capability_definitions definitions, detail::worker_capability_options capability_options) {
        self.capabilities_.emplace(self.event_loop_, definitions, std::move(capability_options));
        try {
            co_await self.capabilities_->start();
        } catch (...) {
            self.capabilities_.reset();
            throw;
        }
    }

    [[nodiscard]] static task<void> stop_capabilities_on_worker(impl_type& self, bool stop_started) noexcept {
        if (stop_started) {
            try {
                co_await self.capabilities_->stop();
            } catch (...) {
                report_unhandled_failure("test_app shutdown", std::current_exception());
            }
        }
        self.capabilities_.reset();
    }

    void require_configurable(const char* message = "test_app must be configured before its first dispatch()") const {
        if (lifecycle_ != lifecycle_type::configuring) {
            throw std::logic_error(message);
        }
    }

    void finalize() {
        if (lifecycle_ == lifecycle_type::ready) {
            return;
        }
        if (lifecycle_ == lifecycle_type::initializing) {
            throw std::logic_error("test_app dispatch() cannot be reentered during startup");
        }
        if (lifecycle_ == lifecycle_type::failed) {
            std::rethrow_exception(startup_failure_);
        }
        lifecycle_ = lifecycle_type::initializing;

        try {
            routes_.emplace(registrars_, configuration_);
            if (owned_runtime_.has_value()) {
                owned_runtime_->event_loop_pool_.start();
            }

            const auto& host_rate_limit = configuration_.rate_limit();
            const detail::worker_capability_definitions definitions{
                .extensions_ = std::span<const worker_capability_extension>(capability_extensions_),
                .worker_states_ = configuration_.worker_states(),
                .http_clients_ = std::span<const detail::http_client_definition_type>(http_clients_),
            };
            detail::worker_capability_options capability_options{
                .default_rate_limit_ = host_rate_limit ? std::optional<rate_limit_rule>(host_rate_limit->rule_) : std::nullopt,
                .route_rate_limits_ = routes_->table_.has_route_rate_limit() ? detail::route_rate_limit_presence::present : detail::route_rate_limit_presence::absent,
                .rate_limit_capacity_ = host_rate_limit ? host_rate_limit->capacity_per_worker_ : default_rate_limit_capacity_per_worker,
                .max_decoded_body_bytes_ = options_.server_.max_buffered_body_bytes_,
                .request_target_policy_ = options_.server_.request_target_policy_,
                .http_client_worker_ = options_.server_.http_client_worker_,
                .env_ = &env_,
                .trusted_proxies_ = options_.trusted_proxies_.empty() ? nullptr : &options_.trusted_proxies_,
                .precompressed_static_files_ = options_.compression_.has_value(),
                .file_io_timeout_ = options_.server_.write_timeout_,
                .connection_failure_ = &options_.connection_failure_,
            };
            auto started = event_loop_.submit(start_capabilities_on_worker(*this, definitions, std::move(capability_options)));
            if (!started.accepted()) {
                throw std::logic_error("test_app event loop is not accepting work");
            }
            std::move(started).take_value().take_value();
            clients_.set_host_extensions(capabilities_->extension_slots());
            lifecycle_ = lifecycle_type::ready;
        } catch (...) {
            startup_failure_ = std::current_exception();
            routes_.reset();
            lifecycle_ = lifecycle_type::failed;
            throw;
        }
    }

    [[nodiscard]] task<dispatch_response> execute_request(const test_request& request) {
        const auto request_start = std::chrono::steady_clock::now();
        detail::inline_http_header_views<16> active_headers(request.headers_.size() + (!request.cookies_.empty() ? 1U : 0U));
        http_request_expectations expectations;
        for (const auto& [name, value] : request.headers_) {
            active_headers.push_back(http_header_view(name, value));
            if (http_ascii_equals_ignore_case(name, "Expect")) {
                expectations.update(value);
            }
        }
        if (!request.cookies_.empty()) {
            active_headers.push_back(http_header_view("Cookie", request.cookies_));
        }
        auto parsed = make_http_request({
            .method_ = request.method_,
            .target_ = request.target_,
            .headers_ = active_headers.view(),
            .body_ = std::as_bytes(std::span(request.body_.data(), request.body_.size())),
            .request_target_policy_ = options_.server_.request_target_policy_,
        });
        std::optional<http_protocol_error> parse_error;
        if (!parsed) {
            parse_error = make_http_protocol_error(parsed.error());
            parsed = make_http_request("GET", "/");
        }
        auto& parsed_value = *parsed;

        const auto& routes_value = routes_->table_;
        const auto resolution = routes_value.resolve(parsed_value);
        detail::http_response_tail tail(parsed_value, request_start);
        // A test request has no transport connection, hence connection id zero.
        auto services = capabilities_->make_context_services(stop_token_).with_plain_transport(0, request.remote_address_, request.remote_port_ ? request.remote_port_->value() : std::uint16_t{0});
        if (!clients_.empty()) {
            services.bind_router_capabilities(&clients_, nullptr);
        }

        // A malformed request is rejected before admission, with no coding
        // promise, exactly as a server answers a malformed head.
        tail.bind_services(services);
        http_response response;
        if (parse_error.has_value()) {
            const auto rejection = detail::http_request_rejection::error(*parse_error);
            response = co_await detail::respond_http_request_rejection(routes_value, parsed_value, rejection, services);
        } else {
            // The body is already available, so there is no interim 100 to send.
            // Unsupported expectations still reject the request before dispatch.
            const auto expectation = expectations.server_plan(http_request_content_indication::no_content, http_unsupported_expectation_policy::reject);
            // These borrowed arguments must remain in the coroutine frame across
            // suspension. MSVC cannot tail-transfer this call with braced temporaries.
            const detail::http_request_admission_input input{
                .resolution_ = resolution,
                .expectation_ = &expectation,
                .pinned_arrival_ = request.arrival_,
            };
            const auto policy = detail::http_request_admission_policy::server(options_);
            co_await tail.dispatch_buffered(routes_value, input, policy, services, response);
        }
        const auto preparation = tail.prepare(response, options_, worker_);
        const auto* ready = preparation.ready();
        const auto prepared = ready != nullptr ? *ready : co_await tail.finish_prepare(preparation, response, options_, routes_value, services);

        std::string body;
        // On the wire, HEAD responses and content-forbidden statuses carry no
        // body, so the facade must not surface one
        // either. Writer-synthesized fields (Content-Length, Date, Connection)
        // are framing concerns and stay absent here.
        if (!prepared.write_plan_.body_plan().body_suppressed()) {
            if (response.file_body() || response.has_multipart_file_body()) {
                detail::response_file_source source(response, {.worker_ = worker_, .stop_ = stop_token_, .timeout_ = options_.server_.write_timeout_});
                for (;;) {
                    const auto chunk = co_await source.next();
                    if (chunk.kind() == detail::response_body_chunk::kind_type::end) {
                        break;
                    }
                    if (chunk.kind() == detail::response_body_chunk::kind_type::failed) {
                        throw std::runtime_error("failed to read file response in test_app");
                    }
                    body.append(chunk.bytes());
                }
            } else {
                body = std::move(response).take_body();
            }
        }
        dispatch_response result_value(std::move(response));
        result_value.body_ = std::move(body);
        co_return result_value;
    }
};

test_app::test_app() :
    impl_(std::make_unique<impl_type>()) {}

test_app::test_app(event_loop_ref loop) :
    impl_(std::make_unique<impl_type>(std::move(loop))) {}

test_app::test_app(worker_pool& pool) :
    test_app([&pool] {
        if (pool.loop_count() == 0) {
            throw std::invalid_argument("test_app requires an worker_pool with at least one loop");
        }
        return pool.next_loop();
    }()) {}

test_app::~test_app() = default;

test_app& test_app::set_server_config(server_config config) & {
    impl_->require_configurable();
    impl_->options_.set_server(config);
    return *this;
}

test_app& test_app::set_trusted_proxies(trusted_proxy_config config) & {
    impl_->require_configurable();
    impl_->options_.set_trusted_proxies(config);
    return *this;
}

test_app& test_app::clear_trusted_proxies() & {
    impl_->require_configurable();
    impl_->options_.clear_trusted_proxies();
    return *this;
}

event_loop_ref test_app::loop() const& noexcept {
    return impl_->event_loop_;
}

const worker_ref& test_app::worker() const& noexcept {
    return impl_->worker_;
}

test_app& test_app::register_http_client(http_client_config config) & {
    impl_->require_configurable("cannot configure HTTP client after test_app first dispatch()");
    validate_capability_alias(config.alias_.view(), "HTTP client alias must not be empty");
    detail::http_client_definition_type replacement{std::string(config.alias_.view()), detail::http_client_config_storage(config)};
    std::optional<detail::http_client_definition_type> retired;
    upsert_named_capability_definition(impl_->http_clients_, std::move(replacement), retired);
    return *this;
}

test_app& test_app::clear_http_clients() & {
    impl_->require_configurable("cannot configure HTTP client after test_app first dispatch()");
    impl_->http_clients_.clear();
    return *this;
}

void test_app::require_stopped(const char* running_message) const {
    impl_->require_configurable(running_message);
}

test_app& test_app::edit_capability_extensions(function_ref<void(std::vector<worker_capability_extension>&)> edit, const char* running_message) & {
    impl_->require_configurable(running_message);
    edit(impl_->capability_extensions_);
    return *this;
}

test_app& test_app::bind_erased_client_extension(const void* kind_key, const worker_ref& client_worker, std::string_view alias, const void* client) & {
    impl_->require_configurable();
    impl_->clients_.bind_extension(kind_key, impl_->worker_, client_worker, alias, client);
    return *this;
}

test_app& test_app::bind_http_client(std::string_view alias, const ruvia::http_client& client) & {
    impl_->require_configurable();
    impl_->clients_.bind_http_client(impl_->worker_, alias, client);
    return *this;
}

void test_app::edit_configuration(function_ref<void(detail::app_configuration&)> edit) {
    impl_->require_configurable();
    edit(impl_->configuration_);
}

test_app& test_app::add_controllers(std::span<const detail::controller_registrar> registrars) & {
    impl_->require_configurable();
    impl_->registrars_.insert(impl_->registrars_.end(), registrars.begin(), registrars.end());
    return *this;
}

dispatch_response test_app::dispatch(const test_request& request) & {
    impl_->finalize();

    auto submitted = impl_->event_loop_.submit(impl_->execute_request(request));
    if (!submitted.accepted()) {
        throw std::logic_error("test_app event loop is not accepting work");
    }
    return std::move(submitted).take_value().take_value();
}

}  // namespace ruvia
