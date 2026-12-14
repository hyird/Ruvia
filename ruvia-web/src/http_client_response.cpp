#include <algorithm>
#include <array>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "content_decode_pipeline.h"
#include "http_client_pool.h"
#include "http_client_request_storage.h"
#include "http_client_response_state.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_status.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

bool http_client_response_memory_domain::try_charge_in_flight(std::size_t bytes_value) noexcept {
    return bytes_value == 0 || result_budget_domain_->reserve_in_flight(bytes_value);
}

void http_client_response_memory_domain::charge_in_flight(std::size_t bytes_value) {
    if (!try_charge_in_flight(bytes_value)) {
        throw http_client_error(make_error_code(http_client_errc::result_budget_exceeded), "HTTP client in-flight response memory budget is exhausted");
    }
}

void http_client_response_memory_domain::release_in_flight(std::size_t bytes_value) noexcept {
    if (bytes_value != 0) {
        result_budget_domain_->release_in_flight(bytes_value);
    }
}

http_client_response_memory_domain::http_client_response_memory_domain(const worker_ref& worker_value, const std::shared_ptr<http_client_result_budget_domain>& result_budget_domain) :
    worker_(worker_value),
    result_budget_domain_(result_budget_domain) {
    if (!worker_.valid()) {
        throw std::invalid_argument("HTTP client response memory requires a worker");
    }
}

http_client_response_memory_domain::~http_client_response_memory_domain() {
    if (phase_ != phase_type::prepared) {
        require_current();
    }
    if (state_head_ != nullptr || references_ != 0) {
        std::terminate();
    }
}

http_client_response_memory_domain::owner http_client_response_memory_domain::create(const worker_ref& worker_value, const std::shared_ptr<http_client_result_budget_domain>& result_budget_domain) {
    return owner(new http_client_response_memory_domain(worker_value, result_budget_domain), deleter_type{});
}

void http_client_response_memory_domain::destroy() noexcept {
    delete this;
}

void http_client_response_memory_domain::deleter_type::operator()(http_client_response_memory_domain* domain) const noexcept {
    if (domain != nullptr) {
        domain->release_root();
    }
}

void http_client_response_memory_domain::require_current() const noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
}

void http_client_response_memory_domain::retain() noexcept {
    require_current();
    if (references_ == (std::numeric_limits<std::size_t>::max)()) {
        std::terminate();
    }
    ++references_;
}

void http_client_response_memory_domain::release() noexcept {
    require_current();
    if (references_ == 0) {
        std::terminate();
    }
    if (--references_ == 0) {
        destroy();
    }
}

void http_client_response_memory_domain::release_root() noexcept {
    // Startup rollback has never published worker-affine response storage.
    // No worker scheduling is necessary (or possible after failed preparation).
    if (phase_ == phase_type::prepared) {
        if (references_ != 1 || state_head_ != nullptr) {
            std::terminate();
        }
        references_ = 0;
        destroy();
        return;
    }
    // Active storage is retired explicitly by the pool on its owning worker;
    // do not conceal a missing join with unstructured deferred destruction.
    release();
}

http_client_response_state* http_client_response_memory_domain::create_state(http_client_pool& pool) {
    require_current();
    if (phase_ == phase_type::retired) {
        throw std::logic_error("HTTP client response transport is retired");
    }
    phase_ = phase_type::active;
    charge_in_flight(sizeof(http_client_response_state));
    http_client_response_state* state_value = nullptr;
    try {
        state_value = new http_client_response_state(*this);
    } catch (...) {
        release_in_flight(sizeof(http_client_response_state));
        throw;
    }
    state_value->pool_ = &pool;
    attach_state(*state_value);
    return state_value;
}

void http_client_response_memory_domain::attach_state(http_client_response_state& state_value) noexcept {
    require_current();
    state_value.next_memory_state_ = state_head_;
    if (state_head_ != nullptr) {
        state_head_->previous_memory_state_ = &state_value;
    }
    state_head_ = &state_value;
    retain();
}

void http_client_response_memory_domain::destroy_state(http_client_response_state* state_value) noexcept {
    require_current();
    if (state_value == nullptr || &state_value->memory_domain_ != this) {
        std::terminate();
    }
    if (state_value->pool_ != nullptr) {
        unlink_state(*state_value);
    } else if (state_value->previous_memory_state_ != nullptr || state_value->next_memory_state_ != nullptr) {
        std::terminate();
    }
    delete state_value;
    release_in_flight(sizeof(http_client_response_state));
    release();
}

void http_client_response_memory_domain::unlink_state(http_client_response_state& state_value) noexcept {
    if (state_value.previous_memory_state_ != nullptr) {
        state_value.previous_memory_state_->next_memory_state_ = state_value.next_memory_state_;
    } else if (state_head_ == &state_value) {
        state_head_ = state_value.next_memory_state_;
    } else {
        std::terminate();
    }
    if (state_value.next_memory_state_ != nullptr) {
        state_value.next_memory_state_->previous_memory_state_ = state_value.previous_memory_state_;
    }
    state_value.previous_memory_state_ = nullptr;
    state_value.next_memory_state_ = nullptr;
}

void http_client_response_memory_domain::detach_transport_bindings(http_client_pool& pool) noexcept {
    require_current();
    phase_ = phase_type::retired;
    while (state_head_ != nullptr) {
        auto* state_value = state_head_;
        if (state_value->pool_ != &pool) {
            std::terminate();
        }
        // Revoke registration before notifying consumers. A continuation may
        // release this state or a sibling; never cache a next pointer across it.
        unlink_state(*state_value);
        state_value->detach_transport_bindings();
    }
}

http_client_response_state::http_client_response_state(http_client_response_memory_domain& memory_domain) :
    head_signal_(memory_domain.worker()),
    body_signal_(memory_domain.worker()),
    space_signal_(memory_domain.worker()),
    body_reservation_(&memory_domain),
    headers_reservation_(&memory_domain),
    trailers_reservation_(&memory_domain),
    informational_reservation_(&memory_domain),
    body_operation_scope_(memory_domain.worker()),
    memory_domain_(memory_domain) {}

http_client_response_state::~http_client_response_state() = default;

void http_client_response_state::require_owner_worker(const char* message) const {
    if (!memory_domain_.worker().is_current()) {
        throw std::logic_error(message);
    }
}

void http_client_response_state::detach_transport_bindings() noexcept {
    if (auto* queue = output()) {
        queue->stop();
    }
    data_credit_.reset();
    exchange_.reset();
    pool_ = nullptr;
    transport_ = http_client_response_transport::unassigned;
    if (!complete_) {
        pool_closed_ = true;
        complete_ = true;
    }
    head_signal_.notify();
    body_signal_.notify();
    space_signal_.notify();
}

http_client_result_budget_domain::http_client_result_budget_domain(http_client_result_budget_config config) :
    max_retained_bytes_(config.max_retained_bytes_),
    max_in_flight_bytes_(config.max_in_flight_bytes_) {
    if (max_retained_bytes_ == 0 || max_in_flight_bytes_ == 0) {
        throw std::invalid_argument("HTTP client result byte budget must be greater than zero");
    }
}

bool http_client_result_budget_domain::reserve_in_flight(std::size_t bytes_value) noexcept {
    if (bytes_value > max_in_flight_bytes_ - in_flight_bytes_) {
        return false;
    }
    in_flight_bytes_ += bytes_value;
    return true;
}

void http_client_result_budget_domain::release_in_flight(std::size_t bytes_value) noexcept {
    if (bytes_value > in_flight_bytes_) {
        std::terminate();
    }
    in_flight_bytes_ -= bytes_value;
}

bool http_client_result_budget_domain::try_reserve(std::size_t bytes_value) noexcept {
    auto retained = retained_bytes_.load(std::memory_order_relaxed);
    for (;;) {
        if (bytes_value > max_retained_bytes_ - retained) {
            return false;
        }
        if (retained_bytes_.compare_exchange_weak(retained, retained + bytes_value, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
}

void http_client_result_budget_domain::release(std::size_t bytes_value) noexcept {
    const auto previous = retained_bytes_.fetch_sub(bytes_value, std::memory_order_acq_rel);
    if (previous < bytes_value) {
        std::terminate();
    }
}

http_client_result_budget_lease::http_client_result_budget_lease(const std::shared_ptr<http_client_result_budget_domain>& domain, std::size_t bytes_value) noexcept :
    domain_(domain),
    bytes_(bytes_value) {}

http_client_result_budget_lease::http_client_result_budget_lease(http_client_result_budget_lease&& other) noexcept :
    domain_(std::move(other.domain_)),
    bytes_(std::exchange(other.bytes_, 0)) {}

http_client_result_budget_lease& http_client_result_budget_lease::operator=(http_client_result_budget_lease&& other) noexcept {
    if (this != &other) {
        if (domain_) {
            domain_->release(bytes_);
        }
        domain_ = std::move(other.domain_);
        bytes_ = std::exchange(other.bytes_, 0);
    }
    return *this;
}

http_client_result_budget_lease::~http_client_result_budget_lease() {
    if (domain_ != nullptr) {
        domain_->release(bytes_);
    }
}

std::optional<http_client_result_budget_lease> http_client_result_budget_lease::try_acquire(const std::shared_ptr<http_client_result_budget_domain>& domain, std::size_t bytes_value) noexcept {
    if (!domain->try_reserve(bytes_value)) {
        return std::nullopt;
    }
    return http_client_result_budget_lease(domain, bytes_value);
}

class http_client_content_decoder final {
public:
    http_client_content_decoder(http_client_response_memory_domain& domain, std::span<const http_content_coding> codings, std::size_t max_decoded_bytes, std::size_t max_decompression_ratio) :
        output_reservation_(&domain),
        edge_reservation_(&domain),
        pipeline_(std::in_place, codings, http_content_decode_options{.max_decoded_bytes_ = max_decoded_bytes}, max_decompression_ratio) {}

    [[nodiscard]] bool finished() const noexcept {
        return !pipeline_;
    }

    [[nodiscard]] bool has_pending_work() const noexcept {
        return pipeline_ && pipeline_->has_pending_work();
    }

    [[nodiscard]] std::string_view output() const& noexcept RUVIA_LIFETIMEBOUND {
        return output_.view();
    }
    std::string_view output() const&& = delete;

    void clear_output() noexcept {
        output_.clear_retaining_small(content_decode_pipeline::chunk_bytes);
        output_reservation_.shrink_to(output_.capacity());
    }

    // The last delivered view may still borrow output_ after a producer failure.
    void discard_stages() noexcept {
        pipeline_.reset();
        edge_reservation_.clear();
    }

    void finish_input() {
        if (const auto failure = pipeline_->finish_input()) {
            throw_decode_failure(*failure);
        }
        discard_stages();
    }

    [[nodiscard]] std::size_t pump(std::string_view wire, bool wire_eof, std::size_t stop_at) {
        std::array<char, content_decode_pipeline::chunk_bytes> scratch;
        const auto initial = wire.size();
        while (output_.size() < stop_at) {
            if (wire.empty() && !has_pending_work()) {
                if (wire_eof) {
                    finish_input();
                }
                break;
            }
            const auto spare = output_.prepare_spare();
            const bool direct = spare.size() >= scratch.size();
            const auto target = direct ? spare.first(scratch.size()) : std::span<char>(scratch);
            const auto room = (std::min)(stop_at - output_.size(), target.size());
            const auto step = pipeline_->decode(wire, target, room, edge_reservation_);
            wire.remove_prefix(step.consumed_bytes());
            if (const auto* chunk = step.get_if<decode_output>()) {
                if (direct) {
                    output_.commit(chunk->text().size());
                } else {
                    append_output(chunk->text());
                }
            } else if (const auto* failure = step.get_if<http_content_decode_failure>()) {
                throw_decode_failure(failure->error());
            }
        }
        return initial - wire.size();
    }

private:
    void append_output(std::string_view bytes) {
        const auto plan = http_io_buffer_growth_plan::for_append(output_, bytes);
        if (plan.reallocating_) {
            // Both allocations are live until the old output has been copied.
            output_reservation_.resize_to(plan.peak_bytes_);
        }
        output_.append(bytes);
        output_reservation_.shrink_to(plan.final_capacity_);
    }

    [[noreturn]] void throw_decode_failure(http_content_decode_error error) const {
        if (error == http_content_decode_error::decoded_size_exceeded) {
            const auto* message = pipeline_->ratio_exceeded() ? "HTTP response decompression ratio exceeds configured limit" : "HTTP response exceeds configured byte limit";
            throw http_client_error(make_error_code(http_client_errc::response_too_large), message);
        }
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "invalid HTTP response Content-Encoding");
    }

    http_client_in_flight_reservation output_reservation_;
    http_client_in_flight_reservation edge_reservation_;
    http_io_buffer output_;
    std::optional<content_decode_pipeline> pipeline_;
};

// Configures incremental Content-Encoding decoding at head arrival so
// responses still deliver headers first without pre-buffering to EOF.
void configure_http_client_response_decoding(http_client_response_state& state_value, const http_response_body_plan& plan) {
    state_value.body_decoded_ = false;
    state_value.body_decode_blocks_forwarding_ = false;
    state_value.content_decoder_.reset();
    // A 206 body (single range or multipart/byteranges) holds slices of the
    // encoded representation that cannot be decoded alone (RFC 9110 §14,
    // §15.3.7); it is exposed as received, with Content-Encoding kept.
    if (!state_value.decode_content_ || plan.body_suppressed() || plan.response_status() == http_status::partial_content) {
        return;
    }
    const auto parsed_coding = parse_http_content_coding_headers(state_value.headers_);
    // Content codings are an open registry (RFC 9110 §8.4.1, §16.6.1), and a
    // request without Accept-Encoding accepts every coding (§12.5.3). A
    // syntactically valid stack with an unsupported token (not over-deep) is
    // exposed as received, with Content-Encoding kept.
    const auto* unsupported = parsed_coding.unsupported();
    if (unsupported != nullptr && !unsupported->depth_exceeded()) {
        return;
    }
    if (parsed_coding.invalid() != nullptr || unsupported != nullptr) {
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "invalid HTTP response Content-Encoding");
    }
    if (parsed_coding.codings().empty()) {
        return;
    }
    const auto* ex = state_value.exchange_control();
    const std::size_t max_decompressed = ex != nullptr ? ex->max_decompressed_response_bytes_ : (std::size_t{64} * 1024 * 1024);
    const std::size_t max_ratio = ex != nullptr ? ex->max_decompression_ratio_ : std::size_t{100};
    state_value.body_decode_blocks_forwarding_ = has_http_cache_no_transform(state_value.headers_);
    state_value.body_decoded_ = true;
    state_value.content_decoder_ = std::make_unique<http_client_content_decoder>(
        state_value.memory_domain(),
        parsed_coding.codings(),
        max_decompressed,
        max_ratio);
    state_value.headers_.erase_if([](http_header_view field) noexcept {
        return http_ascii_equals_ignore_case(field.name(), "Content-Encoding") || http_ascii_equals_ignore_case(field.name(), "Content-Length");
    });
}

void http_client_response_state::retain_informational(http_client_response_head&& received, std::optional<http_client_request_content_signal> request_content_signal) {
    auto& ex = ensure_exchange_control();
    // The packed block contains exactly the names and values. Decoders bound
    // each head's field count; only the byte limit spans multiple heads.
    const auto& fields = received.headers();
    auto budget = ex.informational_budget_;
    if (!budget.add(fields.storage_bytes()) || !budget.add(saturating_mul(fields.size(), http_field_line_overhead))) {
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "informational response metadata exceeds byte limit");
    }

    // Even fieldless heads consume vector storage. Reserve before taking
    // ownership so a failure leaves the previous heads and their charge intact.
    const auto heap = saturating_add(ex.informational_heap_, fields.heap_bytes());
    constexpr auto entry_bytes = sizeof(http_client_informational_response);
    const auto capacity = informational_.capacity();
    if (capacity == informational_.size()) {
        const auto target = (std::max)(capacity + 1, (std::min)(informational_.max_size(), saturating_mul(capacity, 2)));
        informational_reservation_.resize_to(saturating_add(saturating_mul(target, entry_bytes), heap));
        try {
            informational_.reserve(target);
            if (informational_.capacity() != target) {
                informational_reservation_.resize_to(saturating_add(saturating_mul(informational_.capacity(), entry_bytes), heap));
            }
        } catch (...) {
            informational_reservation_.shrink_to(saturating_add(saturating_mul(informational_.capacity(), entry_bytes), ex.informational_heap_));
            throw;
        }
    } else {
        informational_reservation_.resize_to(saturating_add(saturating_mul(capacity, entry_bytes), heap));
    }

    http_client_informational_response head(received.status());
    head.headers_ = std::move(received).take_headers();
    informational_.push_back(std::move(head));
    ex.informational_budget_ = budget;
    ex.informational_heap_ = heap;
    if (auto* value = upload(); value && request_content_signal == http_client_request_content_signal::continue_) {
        value->content_released_ = true;
        value->output_.notify_chunk();
    }
}

void retain_http_client_binary_response_head(http_client_response_state& state_value, http_client_response_head&& head) {
    state_value.content_length_ = head.content_length();
    state_value.set_headers(std::move(head).take_headers());
}

#ifdef RUVIA_ENABLE_HTTP3
void http_client_response_state::note_alt_svc_request_start() noexcept {
    auto* ex = exchange_control();
    if (ex != nullptr && ex->route_ != nullptr && pool_ != nullptr && pool_->can_observe_alt_svc(*ex->route_)) {
        ex->alt_svc_request_time_ = std::time(nullptr);
    }
}
#endif

void publish_http_client_final_head(http_client_response_state& state_value, client_request_policy& policy, const http_client_final_head& head, bool notify_head) {
    const auto status = head.status_.status();
    if (auto* upload = state_value.upload(); upload && !upload->output_.ended_) {
        const bool rewrite_upload_redirect = upload->redirect_request_ != nullptr && (status == http_status::see_other || ((status == http_status::moved_permanently || status == http_status::found) && state_value.request_method_ == http_known_method::post));
        if (head.request_content_signal_ == http_client_request_content_signal::exchange_complete || rewrite_upload_redirect) {
            if (rewrite_upload_redirect) {
                upload->abandoned_ = true;
            }
            upload->output_.stop();
        }
    }
    state_value.status_ = head.status_;
    state_value.protocol_version_ = head.protocol_version_;
    const auto& body_plan = state_value.response_body_plan_.emplace(plan_http_response_body(state_value.request_method_, status));
    // HTTP/1 keeps its parser-selected framing, including 205 and Upgrade.
    if (head.protocol_version_ == http_protocol_version::http2 || head.protocol_version_ == http_protocol_version::http3) {
        state_value.framing_ = body_plan.content_semantics() == http_response_content_semantics::connect_tunnel
            ? http_client_response_framing::tunnel
            : body_plan.body_suppressed()
            ? http_client_response_framing::none
            : http_client_response_framing::stream;
    }
    // A received final head changes the jar before consumers can issue
    // another request, regardless of body completion or abandonment.
    if (head.origin_target_) {
        policy.retain_response_cookies(*head.origin_target_, state_value.headers_);
    }
#ifdef RUVIA_ENABLE_HTTP3
    if (const auto* ex = state_value.exchange_control(); ex != nullptr && ex->route_ != nullptr && state_value.pool_ != nullptr) {
        state_value.pool_->observe_alt_svc(*ex->route_, state_value.headers_, ex->alt_svc_request_time_);
    }
#endif
    auto* const tunnel = state_value.tunnel();
    if (tunnel != nullptr) {
        if (head.opens_tunnel_ && tunnel->udp_ && !validate_http_connect_udp_response(state_value.protocol_version_, status, state_value.headers_).has_value()) {
            throw http_client_error(make_error_code(http_client_errc::protocol_error), "invalid CONNECT-UDP response head");
        }
        tunnel->accepted_ = head.opens_tunnel_;
        if (!tunnel->accepted_) {
            tunnel->output_.stop();
        }
#ifdef RUVIA_ENABLE_HTTP3
        else if (head.protocol_version_ == http_protocol_version::http3) {
            tunnel->bind_native_datagrams();
        }
#endif
    }
    if (tunnel == nullptr || !tunnel->accepted_) {
        configure_http_client_response_decoding(state_value, body_plan);
    }
    state_value.head_ready_ = true;
    if (notify_head) {
        state_value.head_signal_.notify();
    }
}

void check_response_decode_deadline(const http_client_response_state& state_value, const operation_deadline& timeout) {
    if (state_value.content_decoder_ != nullptr && timeout.expired()) {
        throw http_client_error(std::make_error_code(std::errc::timed_out), "HTTP response body decoding timed out");
    }
}

}  // namespace ruvia::detail

namespace ruvia {

http_client_response_bytes::http_client_response_bytes(std::span<const char> buffered, std::span<const char> pending, detail::http_client_result_budget_lease&& lease_value) :
    lease_(std::move(lease_value)),
    data_(std::make_unique_for_overwrite<char[]>(lease_.size())) {
    if (!buffered.empty()) {
        std::memcpy(data_.get(), buffered.data(), buffered.size());
    }
    if (!pending.empty()) {
        std::memcpy(data_.get() + buffered.size(), pending.data(), pending.size());
    }
}

http_client_response_bytes::http_client_response_bytes(http_client_response_bytes&&) noexcept = default;

http_client_response_bytes& http_client_response_bytes::operator=(http_client_response_bytes&& other) noexcept {
    if (this != &other) {
        data_ = std::move(other.data_);
        lease_ = std::move(other.lease_);
    }
    return *this;
}

http_client_response_bytes::~http_client_response_bytes() = default;

std::vector<std::byte> http_client_response_bytes::take_bytes() && {
    const auto count = size();
    if (count == 0) {
        data_.reset();
        lease_ = {};
        return {};
    }
    const auto view = bytes();
    std::vector<std::byte> owned(view.begin(), view.end());
    data_.reset();
    lease_ = {};
    return owned;
}

std::string http_client_response_bytes::take_text() && {
    const auto count = size();
    if (count == 0) {
        data_.reset();
        lease_ = {};
        return {};
    }
    std::string owned(data_.get(), count);
    data_.reset();
    lease_ = {};
    return owned;
}

const std::error_category& http_client_category() noexcept {
    class category final : public std::error_category {
    public:
        const char* name() const noexcept override {
            return "ruvia.http_client";
        }
        std::string message(int value) const override {
            switch (static_cast<http_client_errc>(value)) {
                case http_client_errc::not_configured:
                    return "HTTP client is not configured";
                case http_client_errc::invalid_request:
                    return "invalid HTTP request";
                case http_client_errc::resolve_failed:
                    return "HTTP name resolution failed";
                case http_client_errc::connect_failed:
                    return "HTTP connection failed";
                case http_client_errc::tls_failed:
                    return "HTTP TLS handshake failed";
                case http_client_errc::protocol_unavailable:
                    return "HTTP protocol unavailable";
                case http_client_errc::io_error:
                    return "HTTP I/O failed";
                case http_client_errc::protocol_error:
                    return "HTTP protocol error";
                case http_client_errc::response_too_large:
                    return "HTTP response too large";
                case http_client_errc::queue_full:
                    return "HTTP request queue full";
                case http_client_errc::closing:
                    return "HTTP client closing";
                case http_client_errc::result_budget_exceeded:
                    return "HTTP result budget exceeded";
                case http_client_errc::handshake_rejected:
                    return "HTTP handshake rejected";
                case http_client_errc::message_too_large:
                    return "WebSocket message too large";
                case http_client_errc::websocket_eof_before_close:
                    return "WebSocket EOF before Close";
                case http_client_errc::invalid_json:
                    return "HTTP response JSON payload is invalid";
            }
            return "unknown HTTP client error";
        }
    };
    static const category instance;
    return instance;
}

namespace {

constexpr std::size_t response_body_read_chunk_bytes = detail::content_decode_pipeline::chunk_bytes;

void check_response_operation_affinity(void* target) noexcept {
    const auto& state_value = *static_cast<const detail::http_client_response_state*>(target);
    if (!state_value.memory_domain().worker().is_current()) {
        std::terminate();
    }
}

detail::http_client_response_state& require_response_state(detail::http_client_response_state* state_value) {
    if (state_value == nullptr) {
        throw std::logic_error("response owner has moved");
    }
    return *state_value;
}

detail::http_client_response_state& require_response_body_state(detail::http_client_response_state* state_value) {
    auto& state = require_response_state(state_value);
    state.require_owner_worker("HTTP response requires its owner worker");
    return state;
}
}  // namespace

http_client_response::http_client_response(detail::http_client_pool& pool) :
    state_(pool.response_memory().create_state(pool)),
    body_(state_) {
    state_->decode_content_ = pool.config().decode_content_;
}

http_client_response::http_client_response(detail::http_client_response_state* state_value) noexcept :
    state_(state_value),
    body_(state_value),
    consumer_(false) {
    if (state_ != nullptr) {
        state_->retain_reference();
    }
}

http_client_response::http_client_response(http_client_response&& other) noexcept :
    state_(std::exchange(other.state_, nullptr)),
    body_(state_),
    consumer_(other.consumer_) {
    other.body_.state_ = nullptr;
}

http_client_response& http_client_response::operator=(http_client_response&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    release();
    state_ = std::exchange(other.state_, nullptr);
    consumer_ = other.consumer_;
    body_.state_ = state_;
    other.body_.state_ = nullptr;
    other.consumer_ = false;
    return *this;
}

http_client_response::~http_client_response() {
    release();
}

void http_client_response::release() noexcept {
    if (state_ == nullptr) {
        return;
    }
    check_response_operation_affinity(state_);
    auto* state_value = std::exchange(state_, nullptr);
    body_.state_ = nullptr;
    if (consumer_) {
        state_value->body_operation_scope_.close();
    }
    if (consumer_ && !state_value->complete_ && !state_value->abandoned_ && state_value->pool_ != nullptr) {
        state_value->pool_->abandon_response(*state_value);
    }
    state_value->release_reference();
}

std::span<const http_client_informational_response> http_client_response::informational_responses() const& {
    return require_response_state(state_).informational_;
}

http_status_code http_client_response::status() const {
    return require_response_state(state_).status_.status();
}
http_received_status http_client_response::received_status() const {
    return require_response_state(state_).status_;
}
http_protocol_version http_client_response::protocol_version() const {
    return require_response_state(state_).protocol_version_;
}
http_client_response_framing http_client_response::framing() const {
    return require_response_state(state_).framing_;
}
std::optional<std::uint64_t> http_client_response::content_length() const {
    return require_response_state(state_).content_length_;
}
const http_client_connection_info& http_client_response::connection_info() const& {
    return require_response_state(state_).connection_info_;
}
tl::expected<void, http_client_failure> http_client_response::reprioritize(http_priority priority) & {
    auto& state_value = require_response_state(state_);
    state_value.require_owner_worker("HTTP response requires its owner worker");
    if (state_value.complete_) {
        // The peer already finished the stream; there is nothing left to schedule.
        return {};
    }
    if (state_value.abandoned_ || state_value.pool_ == nullptr) {
        return tl::unexpected(http_client_failure::from_error(state_value.make_response_error(make_error_code(http_client_errc::closing), "response transport is retired")));
    }
    try {
        state_value.pool_->reprioritize(state_value, priority);
        return {};
    } catch (const http_client_error& error) {
        return tl::unexpected(http_client_failure::from_error(error));
    }
}
const http_field_block& http_client_response::headers() const& {
    return require_response_state(state_).headers_;
}
http_field_block http_client_response::take_headers() && {
    auto& state_value = require_response_state(state_);
    state_value.require_owner_worker("HTTP response requires its owner worker");
    auto extracted = std::exchange(state_value.headers_, {});
    state_value.headers_reservation_.clear();
    return extracted;
}
const http_field_block& http_client_response::trailers() const& {
    return require_response_state(state_).trailers_;
}
http_field_block http_client_response::take_trailers() && {
    auto& state_value = require_response_state(state_);
    state_value.require_owner_worker("HTTP response requires its owner worker");
    auto extracted = std::exchange(state_value.trailers_, {});
    state_value.trailers_reservation_.clear();
    return extracted;
}

void detail::http_client_response_state::retain_reference() noexcept {
    check_response_operation_affinity(this);
    if (references_ == (std::numeric_limits<std::size_t>::max)()) {
        std::terminate();
    }
    ++references_;
}

void detail::http_client_response_state::release_reference() noexcept {
    check_response_operation_affinity(this);
    if (references_ == 0) {
        std::terminate();
    }
    if (--references_ == 0) {
        memory_domain_.destroy_state(this);
    }
}

void detail::http_client_response_state::notify_producer_space() noexcept {
    space_signal_.notify();
}

void detail::http_client_response_state::rethrow_response_failure() const {
    if (failure_) {
        try {
            std::rethrow_exception(failure_);
        } catch (const http_client_error& error) {
            if (error.connection_info() == nullptr && connection_info_.id_ != 0) {
                throw http_client_error(error.code(), error.what(), error.status(), &connection_info_, request_written_);
            }
            throw;
        }
    }
}

task<void> detail::http_client_response_state::dispatch_informational(const operation_deadline& timeout) {
    for (;;) {
        auto* ex = exchange_control();
        if (ex == nullptr || ex->informational_delivered_ >= informational_.size()) {
            break;
        }
        const auto index = ex->informational_delivered_++;
        auto callback = ex->informational_callback_;
        if (!callback || !*callback) {
            continue;
        }
        if (!ex->informational_abort_) {
            ex->informational_abort_.emplace();
        }
        if (ex->informational_stop_requested_) {
            ex->informational_abort_->request_stop();
        }
        stop_source deadline_stop;
        stop_group cancellation{ex->informational_stop_, ex->informational_abort_->token(), deadline_stop.token()};
        worker_timer_registration timer;
        if (const auto deadline = timeout.deadline()) {
            (void)timer.schedule(memory_domain_.worker(), *deadline, [&deadline_stop](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired) {
                    deadline_stop.request_stop();
                }
            });
        }
        if (timeout.expired()) {
            informational_failed_ = true;
            throw http_client_error(std::make_error_code(std::errc::timed_out), "informational callback deadline expired");
        }
        if (cancellation.token().stop_requested()) {
            informational_failed_ = true;
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "informational callback cancelled");
        }
        // Later interim heads may relocate informational_ while the callback is
        // suspended. Borrow from the coroutine frame until delivery completes.
        auto fields = std::move(informational_[index].headers_);
        try {
            co_await (*callback)(informational_[index].status(), fields, cancellation.token());
        } catch (...) {
            informational_[index].headers_ = std::move(fields);
            informational_failed_ = true;
            throw;
        }
        informational_[index].headers_ = std::move(fields);
        if (timeout.expired()) {
            informational_failed_ = true;
            throw http_client_error(std::make_error_code(std::errc::timed_out), "informational callback deadline expired");
        }
        if (cancellation.token().stop_requested()) {
            informational_failed_ = true;
            throw http_client_error(std::make_error_code(std::errc::operation_canceled), "informational callback cancelled");
        }
    }
}

task<void> detail::http_client_response_state::await_head(std::string_view head_message) {
    while ((!head_ready_ || informational_active()) && !failure_ && !pool_closed_) {
        throw_if_read_interrupted();
        co_await head_signal_.wait();
    }
    if (!head_ready_ || informational_active() || informational_failed_) {
        rethrow_response_failure();
    }
    if (pool_closed_) {
        throw http_client_error(make_error_code(http_client_errc::closing), head_message, std::nullopt, bound_connection_info());
    }
}

namespace {
[[noreturn]] void throw_interrupted(const detail::http_client_response_state& state_value, ruvia::operation_interrupt_cause cause, std::string_view timed_out, std::string_view cancelled) {
    const bool timeout = cause == ruvia::operation_interrupt_cause::timed_out;
    throw state_value.make_response_error(timeout ? std::make_error_code(std::errc::timed_out) : std::make_error_code(std::errc::operation_canceled), timeout ? timed_out : cancelled);
}
}  // namespace

void detail::http_client_response_state::throw_if_read_interrupted() const {
    if (read_interrupted()) {
        throw_interrupted(*this, *read_operation_->cause(), "HTTP client read timed out", "HTTP client read cancelled");
    }
}

operation_options detail::http_client_response_state::downstream_step(const operation_steps& steps) const {
    auto step = steps.try_next();
    if (!step.has_value()) {
        throw_interrupted(*this, operation_interrupt_cause::timed_out, "HTTP client read timed out", "HTTP client read cancelled");
    }
    return std::move(*step);
}

void detail::http_client_response_state::rethrow_downstream_failure(const operation_steps& steps) const {
    try {
        throw;
    } catch (const std::system_error& error) {
        if (steps.interrupted(error)) {
            throw_interrupted(*this, error.code() == std::errc::timed_out ? operation_interrupt_cause::timed_out : operation_interrupt_cause::cancelled, "HTTP client read timed out", "HTTP client read cancelled");
        }
        throw;
    }
}

void detail::http_client_response_state::throw_if_output_interrupted() const {
    if (output_operation_ != nullptr && output_operation_->interrupted()) {
        throw_interrupted(*this, *output_operation_->cause(), "HTTP client write timed out", "HTTP client write cancelled");
    }
}

detail::http_client_operation_interruption::http_client_operation_interruption(http_client_response_state& state, http_client_operation_lane lane, const operation_options& operation) try :
    state_(state),
    lane_(lane),
    interrupt_(state.interrupt_source_, state.memory_domain().worker(), operation, &state, lane == http_client_operation_lane::read ? &wake_reader : &abort_output, lane == http_client_operation_lane::read ? "HTTP client read" : "HTTP client write") {
    (lane == http_client_operation_lane::read ? state.read_operation_ : state.output_operation_) = &interrupt_;
} catch (const std::system_error& error) {
    throw state.make_response_error(error.code(), lane == http_client_operation_lane::read ? "HTTP client read could not start" : "HTTP client write could not start");
}

detail::http_client_operation_interruption::~http_client_operation_interruption() {
    (lane_ == http_client_operation_lane::read ? state_.read_operation_ : state_.output_operation_) = nullptr;
}

void detail::http_client_operation_interruption::wake_reader(void* state) noexcept {
    auto& state_value = *static_cast<http_client_response_state*>(state);
    state_value.head_signal_.notify();
    state_value.body_signal_.notify();
}

void detail::http_client_operation_interruption::abort_output(void* state) noexcept {
    auto& state_value = *static_cast<http_client_response_state*>(state);
    if (auto* queue = state_value.output()) {
        queue->stop();
    }
    if (state_value.pool_ != nullptr && !state_value.complete_ && !state_value.abandoned_) {
        state_value.pool_->abandon_response(state_value);
    }
}

std::string_view detail::http_client_response_state::buffered_body() const noexcept {
    return content_decoder_ ? content_decoder_->output() : buffered_.view();
}

void detail::http_client_response_state::discard_response_body() noexcept {
    buffered_.discard();
    pending_.discard();
    body_reservation_.clear();
    offset_ = 0;
    pending_offset_ = 0;
    content_decoder_.reset();
    notify_producer_space();
}

void detail::http_client_response_state::discard_failed_encoded_response() noexcept {
    if (!complete_ && content_decoder_ != nullptr) {
        // A producer-side failure is not a consumer read. Keep the allocation
        // backing the last delivered slice until the next read (or destruction).
        pending_.discard();
        pending_offset_ = 0;
        content_decoder_->discard_stages();
        shrink_body_in_flight();
        notify_producer_space();
    }
}

bool detail::http_client_response_state::has_pending_decoder_work() const noexcept {
    return content_decoder_ != nullptr && content_decoder_->has_pending_work();
}

void detail::http_client_response_state::finish_decoder_at_eof() {
    if (content_decoder_ == nullptr || content_decoder_->finished() || failure_ || pool_closed_) {
        return;
    }
    try {
        content_decoder_->finish_input();
    } catch (...) {
        failure_ = std::current_exception();
        // verify_complete() is observational: it must not invalidate a delivered view.
        content_decoder_->discard_stages();
    }
}

void detail::http_client_response_state::release_consumed_body_prefix() {
    const auto size = buffered_body().size();
    if (offset_ > size) {
        std::terminate();
    }
    // A partly consumed buffer keeps its prefix behind the cursor: compacting
    // it on every chunk would move the unread tail once per read. Producers
    // only append to pending_, so the retained prefix never limits them.
    if (offset_ == 0 || offset_ != size) {
        return;
    }
    if (content_decoder_) {
        content_decoder_->clear_output();
    } else if (buffered_.holds_vector()) {
        // An owned HTTP/3 DATA buffer came from its codec event; release it so
        // the next owned DATA event can be adopted without copying.
        buffered_.discard();
        shrink_body_in_flight();
    } else {
        buffered_.clear_retaining_small(response_body_read_chunk_bytes);
        shrink_body_in_flight();
        if (pending_.empty() && pending_offset_ == 0 && !pending_.holds_vector() && buffered_.capacity() > pending_.capacity()) {
            pending_.swap(buffered_);
        }
    }
    offset_ = 0;
    if (content_decoder_ == nullptr || (pending_offset_ == pending_.size() && !content_decoder_->has_pending_work())) {
        notify_producer_space();
    }
}

void detail::http_client_response_state::promote_pending_body(std::optional<std::size_t> collection_limit) {
    if (!collection_limit && offset_ != buffered_body().size()) {
        return;
    }
    release_consumed_body_prefix();
    if (!content_decoder_) {
        // Collection consumes both slices directly, without joining them here.
        if (collection_limit || pending_.empty()) {
            return;
        }
        if (pool_ != nullptr) {
            pool_->release_response_data(*this);
        }
        buffered_.swap(pending_);
        notify_producer_space();
        return;
    }
    if (content_decoder_->finished() || (collection_limit && exceeds_body_limit(*collection_limit))) {
        return;
    }
    const bool wire_eof = receive_complete() && !failure_ && !pool_closed_;
    const auto wire = pending_.view().substr(pending_offset_);
    if (wire.empty() && !content_decoder_->has_pending_work() && !wire_eof) {
        return;
    }
    // A collector needs one extra byte to distinguish excess output from a
    // separate codec footer at exactly the limit. A reader stops at one chunk.
    const auto stop_at = collection_limit ? saturating_add(saturating_add(*collection_limit, offset_), std::size_t{1}) : response_body_read_chunk_bytes;
    try {
        pending_offset_ += content_decoder_->pump(wire, wire_eof, stop_at);
        if (pending_offset_ == pending_.size()) {
            pending_offset_ = 0;
            if (pending_.holds_vector()) {
                pending_.discard();
            } else {
                pending_.clear_retaining_small(response_body_read_chunk_bytes);
            }
            shrink_body_in_flight();
        }
    } catch (...) {
        failure_ = std::current_exception();
        discard_response_body();
        if (pool_ != nullptr && !complete_ && !abandoned_) {
            pool_->abandon_response(*this, true);
        }
        rethrow_response_failure();
    }
    if (pending_.empty() && !content_decoder_->has_pending_work()) {
        if (pool_ != nullptr) {
            pool_->release_response_data(*this);
        }
        notify_producer_space();
    }
}

tl::expected<bool, http_client_failure> http_client_response_body::verify_complete() const {
    auto& state_value = require_response_body_state(state_);
    if (!state_value.receive_complete() || state_value.offset_ != state_value.buffered_body().size() || state_value.pending_offset_ != state_value.pending_.size() || state_value.has_pending_decoder_work()) {
        return false;
    }
    state_value.finish_decoder_at_eof();
    try {
        state_value.rethrow_response_failure();
        if (state_value.pool_closed_) {
            return tl::unexpected(http_client_failure(make_error_code(http_client_errc::closing), "HTTP response body read failed", std::nullopt, state_value.bound_connection_info()));
        }
        return true;
    } catch (const http_client_error& error) {
        return tl::unexpected(http_client_failure::from_error(error));
    }
}

task<tl::expected<std::optional<std::span<const std::byte>>, http_client_failure>> http_client_response_body::read(operation_options operation) & {
    auto& state_value = require_response_body_state(state_);
    return state_value.body_operation_scope_.attach(state_value.consume_body<std::span<const std::byte>>(std::move(operation)));
}

task<tl::expected<std::optional<std::string_view>, http_client_failure>> http_client_response_body::read_text(operation_options operation) & {
    auto& state_value = require_response_body_state(state_);
    return state_value.body_operation_scope_.attach(state_value.consume_body<std::string_view>(std::move(operation)));
}

template <typename view>
task<tl::expected<std::conditional_t<std::is_void_v<view>, void, std::optional<view>>, http_client_failure>> detail::http_client_response_state::consume_body(operation_options operation, std::conditional_t<std::is_void_v<view>, http_client_response_output, std::nullptr_t>) {
    static_assert(!std::is_void_v<view>, "void consume_body is specialized in http_client_context_pipe.cpp");
    auto& state_value = *this;
    auto activity = acquire_operation_lane(state_value.body_operation_active_, "HTTP client response body operation is already active");
    try {
        const http_client_operation_interruption interruption(state_value, http_client_operation_lane::read, operation);
        promote_pending_body();
        while (awaiting_body_delivery()) {
            throw_if_read_interrupted();
            co_await body_signal_.wait();
            promote_pending_body();
        }
        const auto buffered = buffered_body();
        if (offset_ == buffered.size()) {
            rethrow_response_failure();
            if (pool_closed_) {
                throw make_response_error(make_error_code(http_client_errc::closing), "HTTP response body read failed");
            }
            discard_response_body();
            co_return std::optional<view>{std::nullopt};
        }
        const auto chunk = buffered.substr(offset_, response_body_read_chunk_bytes);
        offset_ += chunk.size();
        consumed_body_bytes_ = saturating_add(consumed_body_bytes_, static_cast<std::uint64_t>(chunk.size()));
        if constexpr (std::same_as<view, std::string_view>) {
            co_return std::optional<std::string_view>{chunk};
        } else {
            co_return std::optional<byte_view>{as_bytes(chunk)};
        }
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}

template task<tl::expected<std::optional<std::span<const std::byte>>, http_client_failure>> detail::http_client_response_state::consume_body<std::span<const std::byte>>(operation_options, std::nullptr_t);
template task<tl::expected<std::optional<std::string_view>, http_client_failure>> detail::http_client_response_state::consume_body<std::string_view>(operation_options, std::nullptr_t);

task<tl::expected<http_client_response_bytes, http_client_failure>> http_client_response::bytes(std::size_t max_bytes, operation_options operation) & {
    auto& state_value = require_response_body_state(state_);
    return state_value.body_operation_scope_.attach(state_value.collect_body<http_client_response_bytes>(max_bytes, std::move(operation)));
}

http_client_failure http_client_response::make_invalid_json_failure(std::string_view message, std::vector<validation_issue> issues) {
    return http_client_failure(make_error_code(http_client_errc::invalid_json), message, std::nullopt, nullptr, true, 0, std::move(issues));
}

::ruvia::operation_scope& http_client_response::body_scope() & {
    return require_response_body_state(state_).body_operation_scope_;
}

tl::expected<bool, http_client_failure> http_client_response::try_parse_ready_response_body(detail::http_client_response_state& state_value, std::size_t max_bytes, const operation_options& operation, detail::http_client_json_parser parse) {
    const auto effective_limit = (std::min)(max_bytes, state_value.buffered_limit_);
    const operation_deadline deadline(operation.timeout_);
    if (!state_value.receive_complete() && !state_value.exceeds_body_limit(effective_limit) && !operation.stop_token_.stop_requested() && !deadline.expired()) {
        return false;
    }
    auto activity = ruvia::acquire_operation_lane(state_value.body_operation_active_, "HTTP client response body operation is already active");
    try {
        if (operation.stop_token_.stop_requested()) {
            throw_interrupted(state_value, ruvia::operation_interrupt_cause::cancelled, "HTTP client read timed out", "HTTP client read cancelled");
        }
        if (deadline.expired()) {
            throw_interrupted(state_value, ruvia::operation_interrupt_cause::timed_out, "HTTP client read timed out", "HTTP client read cancelled");
        }
        state_value.promote_pending_body(effective_limit);
        if (!state_value.receive_complete() && !state_value.exceeds_body_limit(effective_limit)) {
            return false;
        }
        state_value.finish_collection<void>(effective_limit, parse);
        return true;
    } catch (const http_client_error& error) {
        return tl::unexpected(http_client_failure::from_error(error));
    }
}

task<tl::expected<void, http_client_failure>> http_client_response::parse_response_body(detail::http_client_response_state& state, std::size_t max_bytes, operation_options operation, detail::http_client_json_parser parse) {
    return state.collect_body<void>(max_bytes, std::move(operation), parse);
}

template <typename result_type>
result_type detail::http_client_response_state::finish_collection(std::size_t effective_limit, http_client_json_parser parse) {
    auto& state_value = *this;
    state_value.rethrow_response_failure();
    if (state_value.pool_closed_) {
        throw state_value.make_response_error(make_error_code(http_client_errc::closing), "HTTP response body read failed");
    }
    const auto remaining = state_value.buffered_body().size() - state_value.offset_;
    if (state_value.exceeds_body_limit(effective_limit)) {
        throw state_value.make_response_error(make_error_code(http_client_errc::response_too_large), "HTTP response body exceeds its collection byte limit");
    }
    const auto unread_pending = state_value.pending_.size() - state_value.pending_offset_;
    const auto total_remaining = remaining + unread_pending;
    if (total_remaining == 0) {
        state_value.discard_response_body();
        if constexpr (std::is_void_v<result_type>) {
            parse({}, {});
            return;
        } else {
            return result_type{};
        }
    }
    auto reservation = http_client_result_budget_lease::try_acquire(memory_domain_.result_budget_domain_, total_remaining);
    if (!reservation) {
        throw make_response_error(make_error_code(http_client_errc::result_budget_exceeded), "HTTP client retained result byte budget is exhausted");
    }
    const auto buffered = buffered_body().substr(offset_);
    const auto pending = pending_.view().substr(pending_offset_);
    const auto consume = [this, total_remaining]() noexcept {
        consumed_body_bytes_ = saturating_add(consumed_body_bytes_, static_cast<std::uint64_t>(total_remaining));
        discard_response_body();
    };
    if constexpr (std::is_void_v<result_type>) {
        // The parser borrows a contiguous slice; only split input needs joining.
        try {
            if (buffered.empty() || pending.empty()) {
                parse(buffered.empty() ? pending : buffered, std::move(*reservation));
            } else {
                std::string joined;
                joined.reserve(total_remaining);
                joined.append(buffered).append(pending);
                parse(joined, std::move(*reservation));
            }
        } catch (...) {
            consume();
            throw;
        }
        consume();
    } else {
        http_client_response_bytes result_value{std::span(buffered), std::span(pending), std::move(*reservation)};
        consume();
        return result_value;
    }
}

template <typename result_type>
task<tl::expected<result_type, http_client_failure>> detail::http_client_response_state::collect_body(std::size_t max_bytes, operation_options operation, http_client_json_parser parse) {
    auto& state_value = *this;
    auto activity = acquire_operation_lane(state_value.body_operation_active_, "HTTP client response body operation is already active");
    const operation_deadline deadline(operation.timeout_);
    const operation_options interrupt_options{.timeout_ = deadline.timeout(), .stop_token_ = operation.stop_token_};
    try {
        const http_client_operation_interruption interruption(state_value, http_client_operation_lane::read, interrupt_options);
        if (deadline.expired() && !operation.stop_token_.stop_requested()) {
            throw_interrupted(state_value, operation_interrupt_cause::timed_out, "HTTP client read timed out", "HTTP client read cancelled");
        }
        const auto effective_limit = (std::min)(max_bytes, state_value.buffered_limit_);
        state_value.promote_pending_body(effective_limit);
        if (!state_value.receive_complete() && !state_value.exceeds_body_limit(effective_limit)) {
            state_value.collection_limit_ = effective_limit;
            struct collection_limit_guard final {
                explicit collection_limit_guard(std::optional<std::size_t>& limit) noexcept :
                    limit_(limit) {}
                collection_limit_guard(const collection_limit_guard&) = delete;
                collection_limit_guard& operator=(const collection_limit_guard&) = delete;
                ~collection_limit_guard() {
                    limit_.reset();
                }

                std::optional<std::size_t>& limit_;
            };
            const collection_limit_guard reset_collection_limit(state_value.collection_limit_);
            while (!state_value.receive_complete() && !state_value.exceeds_body_limit(effective_limit) && !state_value.read_interrupted() && !deadline.expired()) {
                if (state_value.pool_ != nullptr && (!state_value.content_decoder_ || (state_value.pending_offset_ == state_value.pending_.size() && !state_value.has_pending_decoder_work()))) {
                    state_value.pool_->release_response_data(state_value);
                }
                state_value.notify_producer_space();
                co_await state_value.body_signal_.wait();
                state_value.promote_pending_body(effective_limit);
            }
        }
        // A ready body can reach this point before the timer callback runs.
        if (const auto cause = state_value.read_operation_->cause(); cause || deadline.expired()) {
            throw_interrupted(state_value, cause.value_or(operation_interrupt_cause::timed_out), "HTTP client read timed out", "HTTP client read cancelled");
        }
        if constexpr (std::is_void_v<result_type>) {
            state_value.finish_collection<void>(effective_limit, parse);
            co_return tl::expected<void, http_client_failure>{};
        } else {
            co_return state_value.finish_collection<result_type>(effective_limit, parse);
        }
    } catch (const http_client_error& error) {
        co_return tl::unexpected(http_client_failure::from_error(error));
    }
}

template task<tl::expected<http_client_response_bytes, http_client_failure>> detail::http_client_response_state::collect_body<http_client_response_bytes>(std::size_t, operation_options, detail::http_client_json_parser);
template task<tl::expected<void, http_client_failure>> detail::http_client_response_state::collect_body<void>(std::size_t, operation_options, detail::http_client_json_parser);

std::optional<std::string_view> http_client_response::header(std::string_view name) const& {
    return find_first_http_header(require_response_state(state_).headers_, name);
}

http_unique_field_lookup http_client_response::unique_header(std::string_view name) const& {
    return find_unique_http_header(require_response_state(state_).headers_, name);
}

std::optional<std::string_view> http_client_response::trailer(std::string_view name) const& {
    return find_first_http_header(require_response_state(state_).trailers_, name);
}

}  // namespace ruvia
