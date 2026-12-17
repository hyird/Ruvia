#include "http2_push_inbox.h"

#ifdef RUVIA_ENABLE_HTTP2

#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <tl/expected.hpp>

#include "http_client_connection.h"
#include "http_client_deadlines.h"
#include "http_client_pool.h"
#include "http_client_response_state.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

// Optional heavy mode for accepted HTTP/2 server pushes.
struct http_client_push_state final {
    http_client_push_state(const worker_ref& worker_value, http2_push_request&& request) noexcept :
        promised_request_(std::move(request)),
        response_(worker_value) {}
    http_client_push_state(worker_ref&&, http2_push_request&&) = delete;
    http_client_push_state(const worker_ref&&, http2_push_request&&) = delete;

    http2_push_request promised_request_;
    http_client_response_handoff response_;
};

void http_client_push_state_deleter::operator()(http_client_push_state* state) const noexcept {
    delete state;
}

http_client_push_state& http_client_response_state::emplace_push_mode(http2_push_request&& request) {
    auto& box = mode_.emplace<http_client_charged_box<http_client_push_state, http_client_push_state_deleter>>(memory_domain_, memory_domain_.worker(), std::move(request));
    return *box;
}

http_client_push_state* http_client_response_state::push() noexcept {
    auto* box = std::get_if<http_client_charged_box<http_client_push_state, http_client_push_state_deleter>>(&mode_);
    return box != nullptr ? box->get() : nullptr;
}

const http_client_push_state* http_client_response_state::push() const noexcept {
    const auto* box = std::get_if<http_client_charged_box<http_client_push_state, http_client_push_state_deleter>>(&mode_);
    return box != nullptr ? box->get() : nullptr;
}

struct http2_push_inbox::driver final {
    driver(http2_push_inbox& inbox, http_client_pool& pool, http_client_connection& connection, http_client_response response, http_client_response_state& state_value) :
        inbox_(inbox),
        connection_(connection),
        response_(std::move(response)),
        state_(state_value),
        stream_(
            connection,
            pool.worker(),
            state_value,
            client_exchange_deadline_tracker(
                operation_deadline(pool.config().push_.timeout_),
                client_exchange_timeouts{.read_ = pool.config().read_timeout_})) {}
    ~driver() {
        if (registered_) {
            connection_.remove_http2_stream(stream_);
            --inbox_.active_;
        }
    }
    driver(const driver&) = delete;
    driver& operator=(const driver&) = delete;

    http2_push_inbox& inbox_;
    http_client_connection& connection_;
    http_client_response response_;
    http_client_response_state& state_;
    http2_client_stream stream_;
    bool registered_{false};
};

std::optional<http_client_push> http2_push_inbox::next(const worker_ref& worker) {
    if (!worker.is_current()) {
        throw std::logic_error("push requires its owner worker");
    }
    if (pushes_.empty()) {
        return std::nullopt;
    }
    auto result_value = std::move(pushes_.front());
    pushes_.pop_front();
    return result_value;
}

void http2_push_inbox::accept(http_client_pool& pool, http_client_connection& connection, http2_push_promise_event&& promise) {
    const auto& config = pool.config();
    const bool https = config.scheme_ == http_scheme::https;
    if (!config.push_.enabled_ || !connection.alias_route() || pushes_.size() >= config.push_.max_queued_pushes_ || active_ >= config.push_.max_concurrent_pushes_ || !http_ascii_equals_ignore_case(promise.request_.scheme_, https ? "https" : "http") || !http_authorities_equal(borrowed_text(promise.request_.authority_), borrowed_text(std::string_view(config.authority_)), https ? 443 : 80)) {
        ++rejected_;
        connection.http2_.submit_reset(promise.promised_stream_id_);
        return;
    }
    try {
        http_client_response response(pool);
        auto& state_value = *response.state_;
        state_value.body_.buffered_limit_ = config.max_response_bytes_;
        auto& ex = state_value.ensure_exchange_control();
        ex.max_decompression_ratio_ = config.max_decompression_ratio_;
        ex.max_decompressed_response_bytes_ = config.max_decompressed_response_bytes_;
        state_value.flags_.transport_ = http_client_response_transport::http2;
        state_value.head_.request_method_ = classify_http_method(promise.request_.method_);
        ex.connection_index_ = connection.index();
        ex.connection_serial_ = connection.serial();
        ex.connection_generation_ = connection.generation_;
        ex.stream_id_ = promise.promised_stream_id_;
        ex.request_id_ = connection.next_http2_request_id();
        const auto& push_mode = state_value.emplace_push_mode(std::move(promise.request_));
        auto owned_driver = std::make_unique<driver>(*this, pool, connection, http_client_response(response.state_), state_value);
        owned_driver->stream_.request_target_ = push_mode.promised_request_.target_;
        owned_driver->stream_.request_id_ = ex.request_id_;
        owned_driver->stream_.stream_id_ = promise.promised_stream_id_;
        owned_driver->stream_.input_mark_ = connection.http2_.input_reads();
        connection.register_http2_stream(owned_driver->stream_);
        owned_driver->registered_ = true;
        ++active_;
        pushes_.push_back(http_client_push(std::move(response)));
        try {
            pool.tasks().spawn(run(std::move(owned_driver)));
        } catch (...) {
            pushes_.pop_back();
            throw;
        }
        ++received_;
    } catch (...) {
        ++rejected_;
        connection.http2_.submit_reset(promise.promised_stream_id_);
    }
}

task<void> http2_push_inbox::run(std::unique_ptr<driver> driver_value) {
    auto& stream = driver_value->stream_;
    auto& state_value = driver_value->state_;
    try {
        while ((!stream.complete_ || state_value.informational_active()) && !stream.failed()) {
            co_await stream.signal_.wait();
        }
        state_value.failure_ = stream.failure_;
        if (stream.error_) {
            state_value.failure_ = std::make_exception_ptr(http_client_error(*stream.error_, http_client_error_message(*stream.error_)));
        }
    } catch (...) {
        state_value.failure_ = std::current_exception();
        driver_value->connection_.http2_.submit_reset(stream.stream_id_);
    }
    if (state_value.failure_ != nullptr) {
        state_value.discard_failed_encoded_response();
    }
    auto response = std::move(driver_value->response_);
    driver_value.reset();
    state_value.flags_.complete_ = true;
    state_value.finish_exchange_control();
    state_value.head_signal_.notify();
    state_value.body_signal_.notify();
    state_value.space_signal_.notify();
}

}  // namespace ruvia::detail

namespace ruvia {
http_client_push::http_client_push(http_client_response response) noexcept :
    response_(std::move(response)) {}
http_client_push::http_client_push(http_client_push&& other) noexcept :
    response_(std::move(other.response_)) {}
http_client_push& http_client_push::operator=(http_client_push&& other) noexcept {
    if (this != &other) {
        release();
        response_ = std::move(other.response_);
    }
    return *this;
}
http_client_push::~http_client_push() {
    release();
}
void http_client_push::release() noexcept {
    if (auto* state_value = response_.state_; state_value != nullptr) {
        if (!state_value->memory_domain().worker().is_current()) {
            std::terminate();
        }
        if (auto* push_mode = state_value->push()) {
            push_mode->response_.release(response_);
        }
    }
    response_.release();
}
const http2_push_request& http_client_push::request() const& {
    const auto* state_value = response_.state_;
    const auto* push_mode = state_value != nullptr ? state_value->push() : nullptr;
    if (push_mode == nullptr) {
        throw std::logic_error("push owner has moved");
    }
    if (!state_value->memory_domain().worker().is_current()) {
        throw std::logic_error("push requires its owner worker");
    }
    return push_mode->promised_request_;
}
task<tl::expected<http_client_response, http_client_failure>> http_client_push::response(operation_options operation) & {
    auto* state_value = response_.state_;
    (void)request();
    auto& push_mode = *state_value->push();
    if (push_mode.response_.taken() || push_mode.response_.has_pending_receive()) {
        throw std::logic_error("push response has already been transferred or is active");
    }
    return push_mode.response_.receive(http_client_response(state_value), "HTTP push failed before its response head", std::move(operation));
}
}  // namespace ruvia

#endif
