#include <algorithm>
#include <cstddef>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "http_client_pool.h"
#include "http_client_response_state.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_capsule.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "transport_stream_end.h"

namespace ruvia::detail {
namespace {

struct http_client_output_write_input final {
    http_client_response pin_;
    std::string bytes_;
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
        if (state_.pool_ != nullptr && !state_.complete_ && !state_.abandoned_) {
            state_.pool_->abandon_response(state_);
        }
    }
};

// The input pin and owned payload live in this single cold frame. Policies
// handle upload validation/trailers and tunnel retirement without another task.
// The operation's own interruption aborts the exchange or tunnel and reports
// its timeout or cancellation, even if the driver had already taken the chunk.
template <typename policy, bool expected_result = false>
[[nodiscard]] task<std::conditional_t<expected_result, tl::expected<void, http_client_failure>, void>> write_client_output(http_client_response_state* state_value, http_client_output_write_input input) {
    auto& output = policy::output(*state_value);
    auto activity = acquire_operation_lane(output.operation_active_, "HTTP client output operation is already active");
    try {
        const http_client_operation_interruption interruption(*state_value, http_client_operation_lane::output, input.operation_);
        policy::require_write(*state_value);
        if (output.chunk_ready_) {
            throw std::logic_error("HTTP client output queue still owns a chunk");
        }
        if (input.bytes_.empty()) {
            if constexpr (expected_result) {
                co_return tl::expected<void, http_client_failure>{};
            } else {
                co_return;
            }
        }
        output.chunk_ = std::move(input.bytes_);
        output.chunk_ready_ = true;
        in_flight_output_guard in_flight{*state_value, output};
        output.notify_chunk();
        while (output.chunk_ready_ && !output.stopped_) {
            co_await output.space_.wait();
        }
        in_flight.active_ = false;
        state_value->throw_if_output_interrupted();
        // Retirement may stop the queue after its driver acknowledged this chunk
        // but before this waiter resumes. It cannot revoke the completed write.
        if (output.chunk_ready_) {
            policy::throw_stopped(*state_value);
        }
        if constexpr (expected_result) {
            co_return tl::expected<void, http_client_failure>{};
        }
    } catch (const http_client_error& error) {
        if constexpr (expected_result) {
            co_return tl::unexpected(http_client_failure::from_error(error));
        } else {
            throw;
        }
    }
}

template <typename policy, typename input_type, bool expected_result = false>
[[nodiscard]] task<std::conditional_t<expected_result, tl::expected<void, http_client_failure>, void>> finish_client_output(http_client_response_state* state_value, input_type input, operation_options operation) {
    auto& output = policy::output(*state_value);
    auto activity = acquire_operation_lane(output.operation_active_, "HTTP client output operation is already active");
    try {
        const http_client_operation_interruption interruption(*state_value, http_client_operation_lane::output, operation);
        if (!policy::begin_finish(*state_value, input)) {
            if constexpr (expected_result) {
                co_return tl::expected<void, http_client_failure>{};
            } else {
                co_return;
            }
        }
        if (output.chunk_ready_) {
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
            policy::throw_stopped(*state_value);
        }
        if constexpr (expected_result) {
            co_return tl::expected<void, http_client_failure>{};
        }
    } catch (const http_client_error& error) {
        if constexpr (expected_result) {
            co_return tl::unexpected(http_client_failure::from_error(error));
        } else {
            throw;
        }
    }
}

struct http_client_upload_end_input final {
    http_client_response pin_;
    std::vector<http_header> fields_;
};

}  // namespace

task<tl::expected<http_client_response, http_client_failure>> http_client_response_handoff::receive(http_client_response pin, std::string_view head_message, operation_options operation) {
    return scope_.attach(receive_owned(std::move(pin), head_message, std::move(operation)));
}

task<tl::expected<http_client_response, http_client_failure>> http_client_response_handoff::receive_owned(http_client_response pin, std::string_view head_message, operation_options operation) {
    // `pin` keeps the response state, and with it this handoff, alive.
    auto activity = acquire_operation_lane(active_, "HTTP response receive is already active");
    if (taken_) {
        throw std::logic_error("HTTP response has already been transferred");
    }
    const operation_deadline receive_deadline(operation.timeout_);
    operation.timeout_ = receive_deadline.timeout();
    try {
        {
            const http_client_operation_interruption interruption(*pin.state_, http_client_operation_lane::read, operation);
            co_await pin.state_->await_head(head_message);
        }
        taken_ = true;
        pin.consumer_ = true;
        if (pin.state_->upload_ && pin.state_->upload_->redirect_request_) {
            auto redirect_request = std::move(*pin.state_->upload_->redirect_request_);
            pin.state_->upload_->redirect_request_.reset();
            const auto redirect_deadline = pin.state_->upload_->redirect_deadline_.constrained_by(receive_deadline.timeout());
            co_return co_await http_client_request::follow_redirects(std::move(redirect_request), std::move(pin), redirect_deadline);
        }
        co_return std::move(pin);
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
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
void require_writable(detail::http_client_response_state& state_value) {
    state_value.require_owner_worker("HTTP exchange must run on its owner worker");
    if (!state_value.upload_ || state_value.upload_->output_.stopped_ || state_value.upload_->output_.ended_ || state_value.upload_->output_.end_requested_) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP request upload is no longer writable");
    }
}
struct upload_output_policy final {
    static detail::http_client_output_queue& output(detail::http_client_response_state& state_value) noexcept {
        return state_value.upload_->output_;
    }
    static void require_write(detail::http_client_response_state& state_value) {
        auto& queue = output(state_value);
        if (queue.stopped_ || queue.ended_ || queue.end_requested_) {
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP request upload is no longer writable");
        }
    }
    static bool begin_finish(detail::http_client_response_state& state_value, detail::http_client_upload_end_input& input) {
        require_write(state_value);
        state_value.upload_->trailers_ = std::move(input.fields_);
        return true;
    }
    [[noreturn]] static void throw_stopped(detail::http_client_response_state& state_value) {
        if (state_value.upload_->failure_) {
            std::rethrow_exception(state_value.upload_->failure_);
        }
        if (state_value.failure_) {
            std::rethrow_exception(state_value.failure_);
        }
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP request upload stopped");
    }
};
task<void> await_attached_transfer(task<void> transfer) {
    co_await std::move(transfer);
}

}  // namespace

task<void> body_reader::pipe_to(http_client_request_body_writer& writer, operation_options operation) & {
    if (writer.state_ == nullptr || worker_ == nullptr || !worker_->is_current()) {
        throw std::logic_error("request body forwarding requires live endpoints on the current worker");
    }
    require_writable(*writer.state_);
    auto relay = writer.state_->upload_->output_.output_scope_.attach(writer.relay_body(http_client_response(writer.state_), *this, std::move(operation)));
    return operation_scope_.attach(await_attached_transfer(std::move(relay)));
}

task<void> http_client_request_body_writer::relay_body(http_client_response pin, body_reader& source, operation_options operation) {
    auto& state = *pin.state_;
    auto& upload = *state.upload_;
    auto& output = upload.output_;
    auto read_lane = ruvia::acquire_operation_lane(source.read_active_, "request body read is already in progress");
    auto write_lane = ruvia::acquire_operation_lane(output.operation_active_, "HTTP client output operation is already active");
    require_writable(state);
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
            upload_output_policy::throw_stopped(state);
        }
        auto read_operation = next_step();
        read_operation.stop_token_ = read_stop.token();
        std::optional<std::span<const std::byte>> chunk;
        try {
            chunk = co_await source.read_(std::move(read_operation));
        } catch (...) {
            if (downstream_stop.stop_requested() && !operation.stop_token_.stop_requested()) {
                upload_output_policy::throw_stopped(state);
            }
            throw;
        }
        if (output.stopped_) {
            upload_output_policy::throw_stopped(state);
        }
        if (!chunk) {
            co_return;
        }
        auto bytes = as_chars(*chunk);
        while (!bytes.empty()) {
            const auto count = (std::min)(bytes.size(), upload.config_.max_chunk_bytes_);
            const detail::http_client_operation_interruption interruption(state, detail::http_client_operation_lane::output, next_step());
            if (output.stopped_) {
                upload_output_policy::throw_stopped(state);
            }
            if (output.chunk_ready_) {
                throw std::logic_error("HTTP client output queue still owns a chunk");
            }
            output.borrowed_chunk_ = bytes.substr(0, count);
            output.chunk_ready_ = true;
            output.notify_chunk();
            // A stopped write can still hold a socket/TLS or protocol borrow.
            while (output.chunk_ready_ && (!output.stopped_ || output.chunk_in_flight_)) {
                co_await output.space_.wait();
            }
            output.borrowed_chunk_.reset();
            state.throw_if_output_interrupted();
            if (output.chunk_ready_) {
                upload_output_policy::throw_stopped(state);
            }
            bytes.remove_prefix(count);
        }
    }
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
    auto& upload = *state_value->upload_;
    const bool abandon_upload = !upload.output_.ended_ && !upload.output_.stopped_;
    upload.output_.output_scope_.close();
    upload.response_.release(response_);
    if (abandon_upload && upload.response_.taken() && !state_value->complete_ && state_value->pool_ != nullptr) {
        // Keep the retained consumer's read scope open to observe cancellation.
        state_value->pool_->abandon_response(*state_value);
    } else if (!upload.output_.ended_) {
        upload.output_.stop();
    }
    response_.release();
    body_.state_ = nullptr;
}

task<tl::expected<void, http_client_failure>> http_client_request_body_writer::write(outbound_bytes bytes_value, operation_options operation) & {
    if (state_ == nullptr) {
        throw std::logic_error("HTTP request exchange is empty");
    }
    state_->require_owner_worker("HTTP exchange must run on its owner worker");
    if (!state_->upload_) {
        throw std::logic_error("HTTP request exchange has no upload state");
    }
    if (bytes_value.size() > state_->upload_->config_.max_chunk_bytes_) {
        throw std::length_error("HTTP upload chunk exceeds configured bound");
    }
    return state_->upload_->output_.output_scope_.attach(detail::write_client_output<upload_output_policy, true>(state_, detail::http_client_output_write_input{http_client_response(state_), std::move(bytes_value).take_text(), std::move(operation)}));
}
task<tl::expected<void, http_client_failure>> http_client_request_body_writer::finish(argument_list<http_header_view> fields_value, operation_options operation) & {
    if (state_ == nullptr) {
        throw std::logic_error("HTTP request exchange is empty");
    }
    state_->require_owner_worker("HTTP exchange must run on its owner worker");
    if (!state_->upload_) {
        throw std::logic_error("HTTP request exchange has no upload state");
    }
    http_request_trailers validation;
    if (validation.append(fields_value.span()) != http_request_trailer_status::accepted) {
        throw std::invalid_argument("invalid request trailer section");
    }
    std::vector<http_header> trailers;
    const auto taken = std::move(validation).take_fields();
    trailers.reserve(taken.size());
    for (const auto& field : taken) {
        trailers.emplace_back(field.name(), field.value());
    }
    return state_->upload_->output_.output_scope_.attach(detail::finish_client_output<upload_output_policy, detail::http_client_upload_end_input, true>(state_, detail::http_client_upload_end_input{http_client_response(state_), std::move(trailers)}, std::move(operation)));
}
bool http_client_request_body_writer::complete() const noexcept {
    return state_ == nullptr || state_->upload_->output_.ended_;
}
bool http_client_request_body_writer::writable() const noexcept {
    if (state_ == nullptr || !state_->upload_) {
        return false;
    }
    const auto& output = state_->upload_->output_;
    return !output.stopped_ && !output.ended_ && !output.end_requested_;
}
void http_client_request_body_writer::abandon() & noexcept {
    if (state_ == nullptr || !state_->upload_ || state_->upload_->output_.ended_ || state_->upload_->output_.stopped_) {
        return;
    }
    state_->upload_->abandoned_ = true;
    state_->upload_->output_.stop();
}

task<tl::expected<http_client_response, http_client_failure>> http_client_exchange::response(operation_options operation) & {
    auto* state_value = response_.state_;
    if (state_value == nullptr || state_value->upload_->response_.taken()) {
        throw std::logic_error("HTTP exchange response has already been transferred");
    }
    state_value->require_owner_worker("HTTP exchange must run on its owner worker");
    return state_value->upload_->response_.receive(http_client_response(state_value), "HTTP request failed before response head", std::move(operation));
}
namespace {
void require_output(detail::http_client_response_state* state_value, bool finishing) {
    if (state_value == nullptr) {
        throw std::logic_error("HTTP client tunnel is empty");
    }
    state_value->require_owner_worker("HTTP client tunnel requires its owner worker");
    // Normal retirement stops the queue after both directions complete, but
    // cannot invalidate a finish that has already succeeded. Writes and failed
    // or abandoned tunnels still reject terminal output operations.
    const bool completed_finish = finishing && state_value->tunnel_ && state_value->tunnel_->output_.ended_ && state_value->complete_;
    if (!state_value->tunnel_ || (state_value->pool_ == nullptr && !completed_finish) || (state_value->tunnel_->output_.stopped_ && !completed_finish) || !state_value->tunnel_->accepted_ || state_value->abandoned_ || state_value->failure_ || state_value->pool_closed_) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP client tunnel is closed");
    }
    auto& output = state_value->tunnel_->output_;
    if (!finishing && (output.ended_ || output.end_requested_)) {
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP client tunnel sending direction is closed");
    }
}
struct tunnel_output_policy final {
    static detail::http_client_output_queue& output(detail::http_client_response_state& state_value) noexcept {
        return state_value.tunnel_->output_;
    }
    static void require_write(detail::http_client_response_state& state_value) {
        auto& queue = output(state_value);
        if (queue.stopped_ || queue.end_requested_ || state_value.abandoned_) {
            throw_stopped(state_value);
        }
    }
    static bool begin_finish(detail::http_client_response_state& state_value, http_client_response&) {
        auto& queue = output(state_value);
        if (queue.ended_) {
            return false;
        }
        if (queue.stopped_ || state_value.abandoned_) {
            throw_stopped(state_value);
        }
        return true;
    }
    [[noreturn]] static void throw_stopped(detail::http_client_response_state& state_value) {
        if (state_value.failure_) {
            std::rethrow_exception(state_value.failure_);
        }
        if (state_value.pool_closed_) {
            throw http_client_error(make_error_code(http_client_errc::closing), "HTTP client tunnel failed");
        }
        throw http_client_error(std::make_error_code(std::errc::operation_canceled), "HTTP client tunnel output stopped");
    }
};
void abort_tunnel(detail::http_client_response_state* state, bool malformed) noexcept {
    if (state == nullptr || !state->tunnel_ || state->pool_ == nullptr) {
        return;
    }
    if (state->tunnel_->output_.stopped_ && !malformed) {
        return;
    }
    if (!state->memory_domain().worker().is_current()) {
        std::terminate();
    }
    state->tunnel_->output_.stop();
    if ((!state->complete_ || malformed) && !state->abandoned_) {
        state->pool_->abandon_response(*state, malformed);
    }
}
}  // namespace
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
        state_value->tunnel_->output_.output_scope_.close();
        state_value->tunnel_->output_.stop();
    }
    response_.release();
}
http_tunnel& http_client_tunnel::stream() & {
    if (response_.state_ == nullptr) {
        throw std::logic_error("HTTP client tunnel is empty");
    }
    return response_.state_->tunnel_->stream_;
}
}  // namespace ruvia

namespace ruvia::detail {
http_client_tunnel_state::http_client_tunnel_state(http_client_response_state& response, http_client_tunnel_config config, bool udp) :
    output_(response.memory_domain().worker()),
    config_(config),
    udp_(udp),
    stream_(response.memory_domain().worker(), &response, &read, &write, &finish, &abort, {.capsules_ = true, .datagrams_ = udp}) {
    stream_.client_ = &response;
}
task<std::optional<std::span<const std::byte>>> http_client_tunnel_state::read(void* target, operation_options operation) {
    auto& state = *static_cast<http_client_response_state*>(target);
    state.require_owner_worker("HTTP client tunnel requires its owner worker");
    return state.body_operation_scope_.attach(read_pinned(http_client_response(&state), std::move(operation)));
}
task<std::optional<std::span<const std::byte>>> http_client_tunnel_state::read_pinned(http_client_response pin, operation_options operation) {
    auto outcome = co_await pin.state_->consume_body<std::span<const std::byte>>(std::move(operation));
    if (!outcome) {
        throw http_client_error(outcome.error().code(), outcome.error().message(), outcome.error().status());
    }
    co_return *outcome;
}
task<void> http_client_tunnel_state::write(void* target, std::string&& bytes, operation_options operation) {
    auto& state_value = *static_cast<http_client_response_state*>(target);
    require_output(&state_value, false);
    if (bytes.size() > state_value.tunnel_->config_.max_chunk_bytes_) {
        throw std::length_error("HTTP client tunnel chunk exceeds configured bound");
    }
    return state_value.tunnel_->output_.output_scope_.attach(write_client_output<tunnel_output_policy>(&state_value, http_client_output_write_input{http_client_response(&state_value), std::move(bytes), std::move(operation)}));
}
task<void> http_client_tunnel_state::finish(void* target, operation_options operation) {
    auto& state_value = *static_cast<http_client_response_state*>(target);
    require_output(&state_value, true);
    return state_value.tunnel_->output_.output_scope_.attach(finish_client_output<tunnel_output_policy>(&state_value, http_client_response(&state_value), std::move(operation)));
}
void http_client_tunnel_state::abort(void* target, bool malformed) noexcept {
    abort_tunnel(static_cast<http_client_response_state*>(target), malformed);
}
#ifdef RUVIA_ENABLE_HTTP3
void http_client_tunnel_state::bind_native_datagrams() noexcept {
    stream_.read_datagram_ = &read_datagram;
    stream_.write_datagram_ = &write_datagram;
}
task<std::optional<http_tunnel_input>> http_client_tunnel_state::read_datagram(void* target, operation_options operation) {
    auto& state_value = *static_cast<http_client_response_state*>(target);
    return state_value.body_operation_scope_.attach(state_value.pool_->read_http3_tunnel_input(state_value, std::move(operation)));
}
task<bool> http_client_tunnel_state::write_datagram(void* target, std::string_view bytes, operation_options operation) {
    auto& state_value = *static_cast<http_client_response_state*>(target);
    return state_value.tunnel_->output_.output_scope_.attach(state_value.pool_->send_http3_datagram(state_value, bytes, std::move(operation)));
}
#endif
}  // namespace ruvia::detail
