#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <tl/expected.hpp>

#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "context/context_access.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/capability_scope.h"
#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_capsule.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_request.h"
#include "ruvia/http_status.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia::detail {

void http_client_response_state::throw_output_stopped() const {
    if (const auto* sender = upload(); sender && sender->failure_) {
        rethrow_stored_failure(sender->failure_);
    }
    rethrow_response_failure();
    if (const auto reason = output()->abort_reason_; reason != client_abort_reason::none) {
        const auto code = http_client_abort_error(reason);
        throw make_response_error(code, http_client_error_message(code));
    }
    if (flags_.pool_closed_ && tunnel()) {
        throw make_response_error(make_error_code(http_client_errc::closing), "HTTP client tunnel failed");
    }
    throw make_response_error(std::make_error_code(std::errc::operation_canceled), tunnel() ? "HTTP client tunnel output stopped" : "HTTP request upload stopped");
}

namespace {

struct http_client_output_write_input final {
    http_client_response pin_;
    outbound_bytes bytes_;
    operation_options operation_;
};

struct in_flight_output_guard final {
    http_client_response_state& state_;
    http_client_output_queue& output_;
    bool active_{true};
    ~in_flight_output_guard() noexcept {
        if (!active_) {
            return;
        }
        output_.stop();
        if (state_.pool_ != nullptr && !state_.flags_.complete_ && !state_.flags_.abandoned_) {
            state_.pool_->abandon_response(state_);
        }
    }
};

// The input pin and owned payload live in this single cold frame. Policies
// handle upload validation/trailers and tunnel retirement without another task.
// The operation's own interruption aborts the exchange or tunnel and reports
// its timeout or cancellation, even if the driver had already taken the chunk.
template <typename policy, typename error_type>
[[nodiscard]] task<tl::expected<void, error_type>> write_client_output(http_client_response_state* state_value, http_client_output_write_input input) {
    auto& output = *state_value->output();
    auto activity = acquire_lane(output.operation_active_, "HTTP client output operation is already active");
    try {
        const http_client_operation_interruption interruption(*state_value, http_client_operation_lane::output, input.operation_);
        policy::require_write(*state_value);
        if (input.bytes_.empty()) {
            co_return tl::expected<void, error_type>{};
        }
        const auto byte_count = input.bytes_.size();
        output.publish_chunk(std::move(input.bytes_));
        in_flight_output_guard in_flight{*state_value, output};
        while (output.chunk_ready() && !output.stopped_) {
            co_await output.space_.wait();
        }
        in_flight.active_ = false;
        state_value->throw_if_output_interrupted();
        // Retirement may stop the queue after its driver acknowledged this chunk
        // but before this waiter resumes. It cannot revoke the completed write.
        if (output.chunk_ready()) {
            state_value->throw_output_stopped();
        }
        if constexpr (std::same_as<error_type, std::error_code>) {
            if (auto* tunnel = state_value->tunnel()) {
                tunnel->bytes_sent_ += byte_count;
            }
        }
        co_return tl::expected<void, error_type>{};
    } catch (client_failure_exception& error) {
        if constexpr (std::same_as<error_type, http_client_failure>) {
            co_return tl::unexpected(std::move(error).take_failure());
        } else {
            co_return tl::unexpected(error.code());
        }
    }
}

template <typename policy, typename input_type, typename error_type>
[[nodiscard]] task<tl::expected<void, error_type>> finish_client_output(http_client_response_state* state_value, input_type input, operation_options operation) {
    auto& output = *state_value->output();
    auto activity = acquire_lane(output.operation_active_, "HTTP client output operation is already active");
    try {
        const http_client_operation_interruption interruption(*state_value, http_client_operation_lane::output, operation);
        if (!policy::begin_finish(*state_value, input)) {
            co_return tl::expected<void, error_type>{};
        }
        if (output.chunk_ready()) {
            throw std::logic_error("HTTP client output queue still owns a chunk");
        }
        output.end_requested_ = true;
        in_flight_output_guard in_flight{*state_value, output};
        output.notify_chunk();
        while (!output.ended_ && (!output.stopped_ || output.completion_pending_)) {
            co_await output.space_.wait();
        }
        in_flight.active_ = false;
        state_value->throw_if_output_interrupted();
        if (!output.ended_) {
            state_value->throw_output_stopped();
        }
        co_return tl::expected<void, error_type>{};
    } catch (client_failure_exception& error) {
        if constexpr (std::same_as<error_type, http_client_failure>) {
            co_return tl::unexpected(std::move(error).take_failure());
        } else {
            co_return tl::unexpected(error.code());
        }
    }
}

struct http_client_upload_end_input final {
    http_client_response pin_;
    http_header_block fields_;
};

}  // namespace

task<tl::expected<http_client_response, http_client_failure>> http_client_response_handoff::receive(http_client_response pin, std::string_view head_message, operation_options operation) {
    return scope_.attach(receive_owned(std::move(pin), head_message, std::move(operation)));
}

task<void> http_client_response_handoff::run_redirect(http_client_response pin) {
    auto& state = *pin.state_;
    auto& upload = *state.upload();
    auto& result = upload.redirect_->result_;
    try {
        // The first pool joins this task even after the chain switches origins.
        // Stop its pending hop on retirement, but not a handed-off response.
        auto retirement = state.pool_->pool_stop_token().register_callback([&stop = upload.redirect_->stop_]() noexcept {
            stop.request_stop();
        });
        http_client_response initial(&state);
        initial.consumer_ = true;
        auto chain = http_client_request::follow_redirects(std::move(*upload.redirect_request_), std::move(initial), upload.redirect_deadline_);
        upload.redirect_request_.reset();
        auto response = co_await std::move(chain);
        if (!response) {
            result.emplace<http_client_failure>(std::move(response.error()));
        } else if (response->state_ == &state) {
            response->consumer_ = false;
            result.emplace<std::nullptr_t>(nullptr);
        } else {
            result.emplace<http_client_response>(std::move(*response));
        }
    } catch (...) {
        result.emplace<std::exception_ptr>(std::current_exception());
    }
    state.head_signal_.notify();
}

task<tl::expected<http_client_response, http_client_failure>> http_client_response_handoff::receive_owned(http_client_response pin, std::string_view head_message, operation_options operation) {
    // `pin` keeps the response state, and with it this handoff, alive.
    auto activity = acquire_lane(active_, "HTTP response receive is already active");
    if (taken_) {
        throw std::logic_error("HTTP response has already been transferred");
    }
    auto& state = *pin.state_;
    try {
        const http_client_operation_interruption interruption(state, http_client_operation_lane::read, operation);
        co_await state.await_head(head_message);
        auto* upload = state.upload();
        if (upload && upload->redirect_request_ && !upload->redirect_) {
            // A completed first hop survives pool teardown, but starting a
            // redirect still needs the pool's task group.
            if (state.pool_ == nullptr || state.pool_->pool_stop_token().stop_requested()) {
                throw state.make_response_error(make_error_code(http_client_errc::closing), head_message);
            }
            upload->redirect_ = http_client_charged_box<http_client_upload_redirect>(state.memory_domain());
            try {
                state.pool_->tasks().spawn(run_redirect(http_client_response(&state)));
            } catch (...) {
                upload->redirect_.reset();
                throw;
            }
        }
        if (upload && upload->redirect_) {
            auto& result = upload->redirect_->result_;
            while (std::holds_alternative<std::monostate>(result)) {
                co_await state.head_signal_.wait();
                state.throw_if_read_interrupted();
            }
            taken_ = true;
            if (auto* failure = std::get_if<std::exception_ptr>(&result)) {
                std::rethrow_exception(*failure);
            }
            if (auto* error = std::get_if<http_client_failure>(&result)) {
                co_return tl::unexpected(std::move(*error));
            }
            if (auto* redirected = std::get_if<http_client_response>(&result)) {
                co_return std::move(*redirected);
            }
        } else {
            taken_ = true;
        }
        pin.consumer_ = true;
        co_return std::move(pin);
    } catch (client_failure_exception& error) {
        co_return tl::unexpected(std::move(error).take_failure());
    }
}

void http_client_response_handoff::release(http_client_response& owner) noexcept {
    scope_.close();
    if (taken_) {
        owner.consumer_ = false;
    }
}
}  // namespace ruvia::detail
namespace ruvia {
namespace {
struct upload_output_policy final {
    static void require_write(detail::http_client_response_state& state_value) {
        const auto& queue = state_value.upload()->output_;
        if (queue.stopped_ && !queue.ended_) {
            // A cold write or finish can start after the driver has already
            // reported the failure that woke an earlier producer.
            state_value.throw_output_stopped();
        }
        if (queue.ended_ || queue.end_requested_) {
            throw state_value.make_response_error(std::make_error_code(std::errc::operation_canceled), "HTTP request upload is no longer writable");
        }
    }
    static bool begin_finish(detail::http_client_response_state& state_value, detail::http_client_upload_end_input& input) {
        require_write(state_value);
        state_value.upload()->trailers_ = std::move(input.fields_);
        return true;
    }
};
// One cold frame per distinct endpoint scope.
template <typename result_type>
task<result_type> await_attached_transfer(task<result_type> transfer) {
    co_return co_await std::move(transfer);
}

struct proxy_transfer final {
    explicit proxy_transfer(const worker_ref& worker) :
        tasks_(worker) {}

    void fail(http_client_failure&& error) {
        if (!failure_) {
            failure_.emplace(std::move(error));
            tasks_.request_stop();
        }
    }

    [[nodiscard]] static http_client_failure downstream_failure(const std::system_error& error, const detail::http_client_response_state* state) {
        // Preserve the server driver's transport exception for disconnects.
        if (error.code() != std::errc::timed_out && error.code() != std::errc::operation_canceled) {
            throw;
        }
        return http_client_failure(error.code(), error.what(), std::nullopt, state ? state->bound_connection_info() : nullptr, state && state->flags_.request_written_);
    }

    task<void> upload(body_reader& input, http_client_request_body_writer& output, detail::http_client_response_state& state, const operation_options& operation) {
        // A stopped queue can be the protocol's early response signal, or an
        // independent HTTP/1 write failure with a valid reply still in flight.
        // In both cases let the response leg decide the exchange's outcome.
        const auto defer_to_response = [&state](std::error_code code) {
            return state.upload()->output_.stopped_ && code != std::errc::timed_out;
        };
        try {
            co_await input.pipe_to(output, operation);
            auto end = co_await output.finish({}, operation);
            if (!end && !defer_to_response(end.error().code())) {
                fail(std::move(end.error()));
            }
        } catch (detail::client_failure_exception& error) {
            if (!defer_to_response(error.code())) {
                fail(std::move(error).take_failure());
            }
        } catch (const std::system_error& error) {
            if (error.code() != std::errc::operation_canceled || !tasks_.stop_requested()) {
                fail(downstream_failure(error, &state));
            }
        } catch (...) {
            tasks_.request_stop();
            throw;
        }
    }

    task_group tasks_;
    std::optional<http_client_failure> failure_;
};

}  // namespace

task<void> body_reader::pipe_to(http_client_request_body_writer& writer, operation_options operation) & {
    if (writer.state_ == nullptr || worker_ == nullptr || !worker_->is_current()) {
        throw std::logic_error("request body forwarding requires live endpoints on the current worker");
    }
    writer.state_->require_owner_worker("HTTP exchange must run on its owner worker");
    upload_output_policy::require_write(*writer.state_);
    auto relay = writer.state_->upload()->output_.output_scope_.attach(writer.relay_body(http_client_response(writer.state_), *this, std::move(operation)));
    return operation_scope_.attach(await_attached_transfer(std::move(relay)));
}

task<void> http_client_request_body_writer::relay_body(http_client_response pin, body_reader& source, operation_options operation) {
    auto& state = *pin.state_;
    auto& upload = *state.upload();
    auto& output = upload.output_;
    auto read_lane = ruvia::acquire_lane(source.read_active_, "request body read is already in progress");
    auto write_lane = ruvia::acquire_lane(output.operation_active_, "HTTP client output operation is already active");
    upload_output_policy::require_write(state);
    stop_source downstream_stop;
    const stop_group read_stop{operation.stop_token_, downstream_stop.token()};
    struct relay_registration final {
        detail::http_client_output_queue& output_;
        ~relay_registration() {
            output_.relay_stop_ = nullptr;
        }
    } registered{output};
    output.relay_stop_ = &downstream_stop;
    const ruvia::operation_steps steps(operation);
    const auto next_step = [&steps] {
        return ruvia::detail::next_step_or_timeout(steps, "request body forwarding");
    };
    for (;;) {
        if (output.stopped_) {
            state.throw_output_stopped();
        }
        auto read_operation = next_step();
        read_operation.stop_token_ = read_stop.token();
        std::optional<std::span<const std::byte>> chunk;
        try {
            chunk = co_await source.read_(std::move(read_operation));
        } catch (const std::system_error& error) {
            // Only cancellation caused by the stopped output belongs to the
            // upload. A concurrent source failure still belongs to the reader.
            if (error.code() == std::errc::operation_canceled && downstream_stop.stop_requested() && !operation.stop_token_.stop_requested()) {
                state.throw_output_stopped();
            }
            throw;
        }
        if (output.stopped_) {
            state.throw_output_stopped();
        }
        if (!chunk) {
            co_return;
        }
        auto bytes = as_chars(*chunk);
        while (!bytes.empty()) {
            const auto count = (std::min)(bytes.size(), upload.config_.max_chunk_bytes_.value());
            const detail::http_client_operation_interruption interruption(state, detail::http_client_operation_lane::output, next_step());
            if (output.stopped_) {
                state.throw_output_stopped();
            }
            const detail::http_client_output_queue::borrowed_chunk pending(output, bytes.substr(0, count));
            while (pending.pending()) {
                co_await output.space_.wait();
            }
            state.throw_if_output_interrupted();
            if (output.chunk_ready()) {
                state.throw_output_stopped();
            }
            bytes.remove_prefix(count);
        }
    }
}

task<tl::expected<void, http_client_failure>> http_client_request::proxy_to(stream_context& downstream, http_client_upload_config config, operation_options operation) && {
    return proxy_to_destination(http_client_response::pipe_destination(downstream), config, std::move(operation));
}

task<tl::expected<void, http_client_failure>> http_client_request::proxy_to(request_stream& downstream, http_client_upload_config config, operation_options operation) && {
    if (downstream.tunnel_requested()) {
        throw std::logic_error("a tunnel request cannot be proxied as an HTTP upload");
    }
    return proxy_to_destination(http_client_response::pipe_destination(downstream), config, std::move(operation));
}

task<tl::expected<void, http_client_failure>> http_client_request::proxy_to_destination(http_client_response::pipe_destination downstream, http_client_upload_config config, operation_options operation) {
    require_upload(config);
    auto& client_scope = client_.registration_.scope();
    auto proxy = client_scope.attach(proxy_owned(std::move(*this), downstream, config, std::move(operation)));
    if (&client_scope == &downstream.scope_) {
        return proxy;
    }
    return downstream.scope_.attach(await_attached_transfer(std::move(proxy)));
}

task<tl::expected<void, http_client_failure>> http_client_request::proxy_owned(http_client_request request, http_client_response::pipe_destination downstream, http_client_upload_config config, operation_options operation) {
    const auto deadline = operation_deadline(operation.timeout_).constrained_by(request.client_.options_.timeout_).constrained_by(request.client_.pool_->config().request_timeout_);
    operation.timeout_ = deadline.timeout();
    proxy_transfer transfer(downstream.stream_.worker());
    const linked_operation_options linked(operation, request.client_.options_.stop_token_, request.client_.host_stop_token_, downstream.stream_.stop_token(), transfer.tasks_.token());
    const auto& options = linked.options();
    if (options.stop_token_.stop_requested() || deadline.expired()) {
        const auto reason = options.stop_token_.stop_requested() ? std::errc::operation_canceled : std::errc::timed_out;
        co_return tl::unexpected(http_client_failure(std::make_error_code(reason), "HTTP proxy could not start", std::nullopt, nullptr, false));
    }

    const auto& received = detail::context_access::request(detail::context_access::middleware(downstream.stream_));
    std::optional<http_status_code> local_status;
    if (downstream.stream_.transport().early_data()) {
        // RFC 8470 §6.1: the gateway has no assurance that the selected
        // origin understands Early-Data. Ask for a non-early retry locally.
        local_status = http_status::too_early;
    } else if (received.method() == "OPTIONS" || received.method() == "TRACE") {
        // RFC 9110 §§7.6.2, 9.3.7: the received request controls the hop
        // limit, even when the gateway rewrites the method or request fields.
        const auto hops = parse_http_max_forwards(received.headers());
        if (hops.is_invalid()) {
            local_status = http_status::bad_request;
        } else if (hops.exhausted()) {
            // Do not automatically reflect TRACE fields or request targets.
            local_status = received.method() == "OPTIONS" ? http_status::no_content : http_status::forbidden;
        } else if (const auto next = hops.decremented()) {
            std::array<char, max_decimal_size> digits;
            request.set_header("Max-Forwards", format_decimal(digits, *next));
        } else {
            editable_http_headers(request.headers_.fields_).remove("Max-Forwards");
        }
    }
    if (local_status) {
        try {
            co_await downstream.stream_.response().stream({.status_ = *local_status}).finish({}, options);
        } catch (const std::system_error& error) {
            co_return tl::unexpected(proxy_transfer::downstream_failure(error, nullptr));
        }
        co_return tl::expected<void, http_client_failure>{};
    }
    auto& input = downstream.stream_.body().stream();
    request.append_header("Via", detail::http_gateway_via(received.protocol_version()));
    request.client_.options_ = options;
    auto exchange = co_await upload_owned(std::move(request), config);
    if (!exchange) {
        co_return tl::unexpected(std::move(exchange.error()));
    }
    auto& output = exchange->body();
    auto& state = *output.state_;
    std::optional<http_client_response> response;
    std::exception_ptr failure;
    try {
        transfer.tasks_.spawn(transfer.upload(input, output, state, options));
        auto head = co_await exchange->response(options);
        if (!head) {
            transfer.fail(std::move(head.error()));
        } else {
            response.emplace(std::move(*head));
            auto sent = co_await response->pipe_to_destination(downstream, options);
            if (!sent) {
                transfer.fail(std::move(sent.error()));
            }
        }
    } catch (...) {
        failure = std::current_exception();
        transfer.tasks_.request_stop();
    }

    // A final head alone is not an instruction to stop uploading. After
    // response EOF, abandon just the remaining send half. An incomplete
    // HTTP/1 write can still hold a borrowed input span in the socket.
    output.abandon();
    // A bodyless redirect can hand back a different response. Keep both
    // owners pinned until their drivers signal retirement, including when
    // a suppressed downstream body leaves unread data at the origin.
    auto* redirected = response && response->state_ != &state ? response->state_ : nullptr;
    for (auto* pending : {&state, redirected}) {
        if (pending == nullptr) {
            continue;
        }
        const bool interrupted_write = pending == &state && !output.complete() && pending->uses_http1();
        if (pending->pool_ && (!pending->flags_.complete_ || interrupted_write)) {
            pending->pool_->abandon_response(*pending);
        }
        while (pending->exchange_control()) {
            co_await pending->head_signal_.wait();
        }
    }
    co_await transfer.tasks_.join();
    if (failure) {
        try {
            std::rethrow_exception(failure);
        } catch (detail::client_failure_exception& error) {
            transfer.fail(std::move(error).take_failure());
        } catch (const std::system_error& error) {
            transfer.fail(proxy_transfer::downstream_failure(error, &state));
        }
    }
    if (transfer.failure_) {
        co_return tl::unexpected(std::move(*transfer.failure_));
    }
    co_return tl::expected<void, http_client_failure>{};
}

http_client_exchange::http_client_exchange(http_client_response response) noexcept :
    response_(std::move(response)),
    body_(response_.state_) {}
http_client_exchange::http_client_exchange(http_client_exchange&& other) noexcept :
    response_(std::move(other.response_)),
    body_(response_.state_) {
    other.body_.state_ = nullptr;
}
http_client_exchange& http_client_exchange::operator=(http_client_exchange&& other) noexcept {
    if (this != &other) {
        release();
        response_ = std::move(other.response_);
        body_.state_ = response_.state_;
        other.body_.state_ = nullptr;
    }
    return *this;
}
http_client_exchange::~http_client_exchange() {
    release();
}
void http_client_exchange::release() noexcept {
    auto* state_value = response_.state_;
    if (state_value == nullptr) {
        return;
    }
    auto& upload = *state_value->upload();
    const bool abandon_upload = !upload.output_.ended_ && !upload.output_.stopped_;
    upload.output_.output_scope_.close();
    upload.response_.release(response_);
    if (!upload.response_.taken() && upload.redirect_) {
        upload.redirect_->stop_.request_stop();
    }
    if (abandon_upload && upload.response_.taken() && !state_value->flags_.complete_ && state_value->pool_ != nullptr) {
        // Keep the retained consumer's read scope open to observe cancellation.
        state_value->pool_->abandon_response(*state_value);
    } else if (!upload.output_.ended_) {
        upload.output_.stop();
    }
    if (upload.response_.taken()) {
        state_value->release_mode();
    }
    response_.release();
    body_.state_ = nullptr;
}

task<tl::expected<void, http_client_failure>> http_client_request_body_writer::write(outbound_bytes bytes_value, operation_options operation) & {
    if (state_ == nullptr) {
        throw std::logic_error("HTTP request exchange is empty");
    }
    state_->require_owner_worker("HTTP exchange must run on its owner worker");
    auto& upload = *state_->upload();
    if (bytes_value.size() > upload.config_.max_chunk_bytes_.value()) {
        throw std::length_error("HTTP upload chunk exceeds configured bound");
    }
    return upload.output_.output_scope_.attach(detail::write_client_output<upload_output_policy, http_client_failure>(state_, detail::http_client_output_write_input{http_client_response(state_), std::move(bytes_value), std::move(operation)}));
}
task<tl::expected<void, http_client_failure>> http_client_request_body_writer::finish(argument_list<http_header_view> fields_value, operation_options operation) & {
    if (state_ == nullptr) {
        throw std::logic_error("HTTP request exchange is empty");
    }
    state_->require_owner_worker("HTTP exchange must run on its owner worker");
    http_request_trailers trailers;
    if (trailers.append(fields_value.span()) != http_request_trailer_status::accepted) {
        throw std::invalid_argument("invalid request trailer section");
    }
    return state_->upload()->output_.output_scope_.attach(detail::finish_client_output<upload_output_policy, detail::http_client_upload_end_input, http_client_failure>(state_, detail::http_client_upload_end_input{http_client_response(state_), std::move(trailers).take_fields()}, std::move(operation)));
}
bool http_client_request_body_writer::complete() const noexcept {
    return state_ == nullptr || state_->upload()->output_.ended_;
}
bool http_client_request_body_writer::writable() const noexcept {
    if (state_ == nullptr) {
        return false;
    }
    const auto& output = state_->upload()->output_;
    return !output.stopped_ && !output.ended_ && !output.end_requested_;
}
void http_client_request_body_writer::abandon() & noexcept {
    if (state_ == nullptr) {
        return;
    }
    auto& upload = *state_->upload();
    if (!upload.output_.ended_ && !upload.output_.stopped_) {
        upload.abandoned_ = true;
        // An HTTP/1 final chunk already in the socket can still complete.
        // Its driver owns the wire bytes; the caller need not wait for it.
        upload.output_.completion_pending_ = false;
        upload.output_.stop();
    }
}

task<tl::expected<http_client_response, http_client_failure>> http_client_exchange::response(operation_options operation) & {
    auto* state_value = response_.state_;
    if (state_value == nullptr || state_value->upload()->response_.taken()) {
        throw std::logic_error("HTTP exchange response has already been transferred");
    }
    state_value->require_owner_worker("HTTP exchange must run on its owner worker");
    return state_value->upload()->response_.receive(http_client_response(state_value), "HTTP request failed before response head", std::move(operation));
}
http_client_tunnel::http_client_tunnel(http_client_response response) noexcept :
    response_(std::move(response)) {}
http_client_tunnel::http_client_tunnel(http_client_tunnel&& other) noexcept :
    response_(std::move(other.response_)) {}
http_client_tunnel& http_client_tunnel::operator=(http_client_tunnel&& other) noexcept {
    if (this != &other) {
        release();
        response_ = std::move(other.response_);
    }
    return *this;
}
http_client_tunnel::~http_client_tunnel() {
    release();
}
void http_client_tunnel::release() noexcept {
    if (auto* state_value = response_.state_; state_value != nullptr) {
        auto& output = state_value->tunnel()->output_;
        output.output_scope_.close();
        output.stop();
    }
    response_.release();
}
http_tunnel& http_client_tunnel::stream() & {
    if (response_.state_ == nullptr) {
        throw std::logic_error("HTTP client tunnel is empty");
    }
    return response_.state_->tunnel()->stream_;
}
}  // namespace ruvia

namespace ruvia::detail {
http_client_tunnel_state::http_client_tunnel_state(http_client_response_state& response, http_client_tunnel_config config, bool udp) :
    output_(response.memory_domain().worker()),
    config_(config),
    udp_(udp),
    stream_(response.memory_domain().worker(), &response, &read, &write, &finish, &abort, &status, {.capsules_ = true, .datagrams_ = udp}) {
    stream_.client_ = &response;
}
task<tl::expected<std::optional<std::span<const std::byte>>, std::error_code>> http_client_tunnel_state::read(void* target, operation_options operation) {
    auto& state = *static_cast<http_client_response_state*>(target);
    state.require_owner_worker("HTTP client tunnel requires its owner worker");
    return state.body_operation_scope_.attach(read_pinned(http_client_response(&state), std::move(operation)));
}
task<tl::expected<std::optional<std::span<const std::byte>>, std::error_code>> http_client_tunnel_state::read_pinned(http_client_response pin, operation_options operation) {
    auto outcome = co_await pin.state_->consume_body<std::span<const std::byte>>(std::move(operation));
    if (!outcome) {
        co_return tl::unexpected(outcome.error().code());
    }
    if (*outcome) {
        if (auto* tunnel = pin.state_->tunnel()) {
            tunnel->bytes_received_ += (*outcome)->size();
        }
    }
    co_return *outcome;
}
// Check terminal state when a cold reliable or native datagram write starts,
// before looking for a stream that retirement may already have detached.
void http_client_tunnel_state::require_write(http_client_response_state& state) {
    const auto& queue = state.tunnel()->output_;
    if (queue.stopped_ || queue.ended_ || queue.end_requested_ || state.flags_.abandoned_ || state.flags_.pool_closed_ || state.failure_) {
        state.throw_output_stopped();
    }
}
bool http_client_tunnel_state::begin_finish(http_client_response_state& state, http_client_response&) {
    const auto& queue = state.tunnel()->output_;
    // Normal retirement stops the queue but preserves a successful FIN.
    if (state.failure_ || state.flags_.abandoned_ || state.flags_.pool_closed_ || (queue.stopped_ && !(queue.ended_ && state.flags_.complete_))) {
        state.throw_output_stopped();
    }
    return !queue.ended_;
}
task<tl::expected<void, std::error_code>> http_client_tunnel_state::write(void* target, outbound_bytes&& bytes, operation_options operation) {
    auto& state_value = *static_cast<http_client_response_state*>(target);
    state_value.require_owner_worker("HTTP client tunnel requires its owner worker");
    auto& tunnel = *state_value.tunnel();
    if (bytes.size() > tunnel.config_.max_chunk_bytes_.value()) {
        throw std::length_error("HTTP client tunnel chunk exceeds configured bound");
    }
    return tunnel.output_.output_scope_.attach(write_client_output<http_client_tunnel_state, std::error_code>(&state_value, http_client_output_write_input{http_client_response(&state_value), std::move(bytes), std::move(operation)}));
}
task<tl::expected<void, std::error_code>> http_client_tunnel_state::finish(void* target, operation_options operation) {
    auto& state_value = *static_cast<http_client_response_state*>(target);
    state_value.require_owner_worker("HTTP client tunnel requires its owner worker");
    auto& tunnel = *state_value.tunnel();
    return tunnel.output_.output_scope_.attach(finish_client_output<http_client_tunnel_state, http_client_response, std::error_code>(&state_value, http_client_response(&state_value), std::move(operation)));
}
void http_client_tunnel_state::abort(void* target, bool malformed) noexcept {
    auto& state = *static_cast<http_client_response_state*>(target);
    if (!state.memory_domain().worker().is_current()) {
        std::terminate();
    }
    if (state.pool_) {
        state.pool_->abandon_response(state, malformed);
    } else {
        // Shutdown joined the driver, but a completed tunnel can still have
        // unread input and cold operations owned by the retained handle.
        state.flags_.abandoned_ = true;
    }
}
http_tunnel::status_snapshot http_client_tunnel_state::status(const void* target) noexcept {
    const auto& state = *static_cast<const http_client_response_state*>(target);
    const auto* tunnel = state.tunnel();
    if (tunnel == nullptr) {
        return {};
    }
    const auto& output = tunnel->output_;
    const bool completed = output.ended_ && (tunnel->receive_ended_ || state.flags_.complete_);
    const bool is_aborted = state.flags_.abandoned_ || state.failure_ != nullptr || state.flags_.pool_closed_ || (output.stopped_ && !completed);
    const bool is_connected = state.pool_ != nullptr && tunnel->accepted_ && !is_aborted && !completed && output.output_scope_.active();
    return {
        .connected_ = is_connected,
        .aborted_ = is_aborted,
        .operations_pending_ = state.body_operation_scope_.has_pending_operations() || output.output_scope_.has_pending_operations(),
        .bytes_received_ = tunnel->bytes_received_,
        .bytes_sent_ = tunnel->bytes_sent_,
    };
}
#ifdef RUVIA_ENABLE_HTTP3
void http_client_tunnel_state::bind_native_datagrams() noexcept {
    stream_.read_datagram_ = &read_datagram;
    stream_.write_datagram_ = &write_datagram;
}
task<tl::expected<std::optional<http_tunnel_input>, std::error_code>> http_client_tunnel_state::read_datagram(void* target, operation_options operation) {
    auto& state_value = *static_cast<http_client_response_state*>(target);
    state_value.require_owner_worker("HTTP client tunnel requires its owner worker");
    return state_value.body_operation_scope_.attach(http_client_pool::read_http3_tunnel_input(http_client_response(&state_value), std::move(operation)));
}
task<tl::expected<bool, std::error_code>> http_client_tunnel_state::write_datagram(void* target, std::string_view bytes, operation_options operation) {
    auto& state_value = *static_cast<http_client_response_state*>(target);
    state_value.require_owner_worker("HTTP client tunnel requires its owner worker");
    return state_value.tunnel()->output_.output_scope_.attach(http_client_pool::send_http3_datagram(http_client_response(&state_value), bytes, std::move(operation)));
}
#endif
}  // namespace ruvia::detail
