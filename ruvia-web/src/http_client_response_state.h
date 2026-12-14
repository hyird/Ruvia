#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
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

#include "connection_lifecycle.h"
#include "http_client_request_storage.h"
#include "ruvia/byte_view.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_status.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_connection.h"
#endif
#ifdef RUVIA_ENABLE_HTTP3
#include "ruvia/http3_connection.h"
#endif

namespace ruvia {
class operation_deadline;
class response_stream_writer;
}  // namespace ruvia

namespace ruvia::detail {

class client_request_policy;
class http_client_content_decoder;
class http_client_pool;
class http_client_response_state;
struct http2_client_stream;
struct http_client_route;
struct http_client_websocket_handshake;

class http_client_result_budget_domain final {
public:
    explicit http_client_result_budget_domain(http_client_result_budget_config config);

    http_client_result_budget_domain(const http_client_result_budget_domain&) = delete;
    http_client_result_budget_domain& operator=(const http_client_result_budget_domain&) = delete;

    [[nodiscard]] bool try_reserve(std::size_t bytes) noexcept;
    void release(std::size_t bytes) noexcept;

    // Only the owning worker accesses receive accounting. Escaped results
    // independently use the thread-safe retained-result counter above.
    [[nodiscard]] bool reserve_in_flight(std::size_t bytes) noexcept;
    void release_in_flight(std::size_t bytes) noexcept;

private:
    const std::size_t max_retained_bytes_;
    std::atomic<std::size_t> retained_bytes_{0};
    const std::size_t max_in_flight_bytes_;
    std::size_t in_flight_bytes_{0};
};

// One received final response head, after its protocol driver stored the
// response fields in the state's headers_.
struct http_client_final_head final {
    http_received_status status_;
    http_protocol_version protocol_version_;
    std::optional<http_client_request_content_signal> request_content_signal_;
    // Target of a request addressed to the fixed origin, whose jar retains the
    // head's Set-Cookie fields; nullopt for a tunnel to another authority.
    std::optional<std::string_view> origin_target_;
    // The protocol's verdict that this head opens the request's tunnel: a 2xx
    // to CONNECT, or the HTTP/1 101 upgrade of CONNECT-UDP (RFC 9298 section 3).
    bool opens_tunnel_{false};
};

// Retains fields and Content-Length from an HTTP/2 or HTTP/3 head before
// handshake validation and final-head publication.
void retain_http_client_binary_response_head(http_client_response_state& state_value, http_client_response_head&& head);

// The final-head publication shared by HTTP/1, HTTP/2 and HTTP/3: stops an upload the
// response completed, records status, version and body plan, derives HTTP/2
// and HTTP/3 framing, retains origin cookies, settles tunnel acceptance
// (rejecting an invalid CONNECT-UDP head), selects collection of an encoded
// body, then wakes the head consumer.
void publish_http_client_final_head(http_client_response_state& state_value, client_request_policy& policy, const http_client_final_head& head, bool notify_head = true);

// Validates an RFC 8441 Extended CONNECT WebSocket response head (HTTP/2 or
// HTTP/3) and records the negotiated subprotocol and compression on `websocket`.
void accept_extended_connect_websocket_response(http_client_websocket_handshake& websocket, http_status_code status, const http_field_block& headers, bool stream_ended, std::string_view error_message);

// Transport EOF checks the exchange deadline. Only the consumer drains the
// decoder and validates the final coding boundary.
void check_response_decode_deadline(const http_client_response_state& state_value, const operation_deadline& timeout);

// Response storage and in-flight budget accounting of one client pool, plus the
// registry of live response states so the pool can retire their transport
// borrows on join. Worker-affine, reference counted by the pool root and every
// live state.
class http_client_response_memory_domain final {
public:
    class deleter_type final {
    public:
        void operator()(http_client_response_memory_domain* domain) const noexcept;
    };

    using owner = std::unique_ptr<http_client_response_memory_domain, deleter_type>;

    [[nodiscard]] static owner create(const worker_ref& worker, const std::shared_ptr<http_client_result_budget_domain>& result_budget_domain);

    http_client_response_memory_domain(const http_client_response_memory_domain&) = delete;
    http_client_response_memory_domain& operator=(const http_client_response_memory_domain&) = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept {
        return worker_;
    }
    [[nodiscard]] bool active() const noexcept {
        return phase_ == phase_type::active;
    }

    [[nodiscard]] bool try_charge_in_flight(std::size_t bytes_value) noexcept;
    void charge_in_flight(std::size_t bytes_value);
    void release_in_flight(std::size_t bytes_value) noexcept;

    [[nodiscard]] http_client_response_state* create_state(http_client_pool& pool);
    void destroy_state(http_client_response_state* state) noexcept;
    void detach_transport_bindings(http_client_pool& pool) noexcept;

private:
    enum class phase_type : unsigned char {
        prepared,
        active,
        retired,
    };

    http_client_response_memory_domain(const worker_ref& worker_value, const std::shared_ptr<http_client_result_budget_domain>& result_budget_domain);
    ~http_client_response_memory_domain();

    void destroy() noexcept;
    void require_current() const noexcept;
    void attach_state(http_client_response_state& state) noexcept;
    void unlink_state(http_client_response_state& state) noexcept;
    void retain() noexcept;
    void release() noexcept;
    void release_root() noexcept;

    worker_ref worker_;
    std::shared_ptr<http_client_result_budget_domain> result_budget_domain_;
    http_client_response_state* state_head_{};
    std::size_t references_{1};
    phase_type phase_{phase_type::prepared};

    friend class deleter_type;
    friend class http_client_response_state;
};

class http_client_in_flight_reservation final {
public:
    constexpr http_client_in_flight_reservation() noexcept = default;
    explicit constexpr http_client_in_flight_reservation(http_client_response_memory_domain* domain) noexcept :
        domain_(domain) {}
    ~http_client_in_flight_reservation() {
        clear();
    }
    http_client_in_flight_reservation(const http_client_in_flight_reservation&) = delete;
    http_client_in_flight_reservation& operator=(const http_client_in_flight_reservation&) = delete;
    http_client_in_flight_reservation(http_client_in_flight_reservation&& other) noexcept :
        domain_(std::exchange(other.domain_, nullptr)),
        bytes_(std::exchange(other.bytes_, 0)) {}
    http_client_in_flight_reservation& operator=(http_client_in_flight_reservation&& other) noexcept {
        if (this != &other) {
            clear();
            domain_ = std::exchange(other.domain_, nullptr);
            bytes_ = std::exchange(other.bytes_, 0);
        }
        return *this;
    }

    [[nodiscard]] bool try_resize_to(std::size_t target_bytes) noexcept {
        if (domain_ == nullptr || target_bytes == bytes_) {
            return true;
        }
        if (target_bytes > bytes_) {
            if (!domain_->try_charge_in_flight(target_bytes - bytes_)) {
                return false;
            }
        } else {
            domain_->release_in_flight(bytes_ - target_bytes);
        }
        bytes_ = target_bytes;
        return true;
    }

    void resize_to(std::size_t target_bytes) {
        if (domain_ == nullptr || target_bytes == bytes_) {
            return;
        }
        if (target_bytes > bytes_) {
            domain_->charge_in_flight(target_bytes - bytes_);
        } else {
            domain_->release_in_flight(bytes_ - target_bytes);
        }
        bytes_ = target_bytes;
    }

    void shrink_to(std::size_t target_bytes) noexcept {
        if (domain_ != nullptr && target_bytes < bytes_) {
            domain_->release_in_flight(bytes_ - target_bytes);
            bytes_ = target_bytes;
        }
    }

    void clear() noexcept {
        if (domain_ != nullptr && bytes_ != 0) {
            domain_->release_in_flight(bytes_);
            bytes_ = 0;
        }
    }

    void swap(http_client_in_flight_reservation& other) noexcept {
        std::swap(domain_, other.domain_);
        std::swap(bytes_, other.bytes_);
    }

private:
    http_client_response_memory_domain* domain_{nullptr};
    std::size_t bytes_{0};
};

// Heap-allocated optional mode or transient state charged to the response memory domain.
template <typename mode_type>
class http_client_charged_box final {
public:
    constexpr http_client_charged_box() noexcept = default;
    template <typename... args_type>
    explicit http_client_charged_box(http_client_response_memory_domain& domain, args_type&&... args) :
        reservation_(&domain) {
        reservation_.resize_to(sizeof(mode_type));
        value_ = std::make_unique<mode_type>(std::forward<args_type>(args)...);
    }
    http_client_charged_box(const http_client_charged_box&) = delete;
    http_client_charged_box& operator=(const http_client_charged_box&) = delete;
    http_client_charged_box(http_client_charged_box&&) noexcept = default;
    http_client_charged_box& operator=(http_client_charged_box&&) noexcept = default;
    ~http_client_charged_box() = default;

    void reset() noexcept {
        value_.reset();
        reservation_.clear();
    }

    [[nodiscard]] mode_type* get() const noexcept {
        return value_.get();
    }
    [[nodiscard]] mode_type& operator*() const noexcept {
        return *value_;
    }
    [[nodiscard]] mode_type* operator->() const noexcept {
        return value_.get();
    }
    [[nodiscard]] explicit operator bool() const noexcept {
        return value_ != nullptr;
    }

private:
    // Declared before value_ so value_ is destroyed before its charge is released.
    http_client_in_flight_reservation reservation_{};
    std::unique_ptr<mode_type> value_{};
};

inline std::uint64_t next_nonzero_id(std::uint64_t& value) noexcept {
    if (++value == 0) {
        ++value;
    }
    return value;
}

// Unified value-semantic deadline state machine shared by HTTP/1, HTTP/2 and HTTP/3
// client exchanges: admission/acquisition, connect, total request_timeout_,
// read/write inactivity, consumer backpressure suspension, ordinary tunnel
// preservation of request_timeout_ with tunnel idle_timeout_, and WebSocket exemption.
enum class client_exchange_deadline_phase : std::uint8_t {
    acquiring,
    connecting,
    exchanging,
    reading_body,
    ordinary_tunnel,
    websocket_tunnel,
};

struct client_exchange_timeouts final {
    std::optional<timeout_duration> connect_{};
    std::optional<timeout_duration> read_{};
    std::optional<timeout_duration> write_{};
    std::optional<timeout_duration> acquire_{};
    std::optional<timeout_duration> tunnel_idle_{};
    bool websocket_{false};
};

class client_exchange_deadline_tracker final {
public:
    using time_point = std::chrono::steady_clock::time_point;

    client_exchange_deadline_tracker() noexcept = default;
    client_exchange_deadline_tracker(operation_deadline total_deadline, client_exchange_timeouts timeouts) noexcept :
        total_deadline_(total_deadline),
        acquire_deadline_(total_deadline.constrained_by(timeouts.acquire_)),
        connect_deadline_(total_deadline.constrained_by(timeouts.connect_)),
        timeouts_(timeouts) {}

    [[nodiscard]] client_exchange_deadline_phase phase() const noexcept {
        return phase_;
    }
    [[nodiscard]] const client_exchange_timeouts& timeouts() const noexcept {
        return timeouts_;
    }
    [[nodiscard]] const operation_deadline& total_deadline() const noexcept {
        return total_deadline_;
    }
    [[nodiscard]] const operation_deadline& acquire_deadline() const noexcept {
        return acquire_deadline_;
    }
    [[nodiscard]] const operation_deadline& connect_deadline() const noexcept {
        return connect_deadline_;
    }
    [[nodiscard]] const operation_deadline& active_deadline() const noexcept {
        switch (phase_) {
            case client_exchange_deadline_phase::acquiring:
                return acquire_deadline_;
            case client_exchange_deadline_phase::connecting:
                return connect_deadline_;
            case client_exchange_deadline_phase::exchanging:
            case client_exchange_deadline_phase::reading_body:
            case client_exchange_deadline_phase::ordinary_tunnel:
            case client_exchange_deadline_phase::websocket_tunnel:
                break;
        }
        return total_deadline_;
    }

    [[nodiscard]] operation_deadline single_write_deadline() const noexcept {
        return active_deadline().constrained_by(timeouts_.write_);
    }
    [[nodiscard]] operation_deadline single_read_deadline(bool apply_inactivity = true) const noexcept {
        return apply_inactivity ? active_deadline().constrained_by(active_inactivity_duration()) : active_deadline();
    }

    [[nodiscard]] std::optional<timeout_duration> active_inactivity_duration() const noexcept {
        if (receive_complete_) {
            return std::nullopt;
        }
        switch (phase_) {
            case client_exchange_deadline_phase::exchanging:
            case client_exchange_deadline_phase::reading_body:
                return timeouts_.read_;
            case client_exchange_deadline_phase::ordinary_tunnel:
                return timeouts_.tunnel_idle_;
            case client_exchange_deadline_phase::acquiring:
            case client_exchange_deadline_phase::connecting:
            case client_exchange_deadline_phase::websocket_tunnel:
                break;
        }
        return std::nullopt;
    }

    const operation_deadline& begin_acquire() noexcept {
        phase_ = client_exchange_deadline_phase::acquiring;
        receive_complete_ = false;
        read_deadline_.reset();
        write_deadline_.reset();
        acquire_deadline_ = total_deadline_.constrained_by(timeouts_.acquire_);
        return acquire_deadline_;
    }

    const operation_deadline& begin_acquire(operation_deadline existing_acquire) noexcept {
        phase_ = client_exchange_deadline_phase::acquiring;
        receive_complete_ = false;
        read_deadline_.reset();
        write_deadline_.reset();
        acquire_deadline_ = existing_acquire;
        return acquire_deadline_;
    }

    const operation_deadline& begin_connect() noexcept {
        phase_ = client_exchange_deadline_phase::connecting;
        read_deadline_.reset();
        write_deadline_.reset();
        connect_deadline_ = total_deadline_.constrained_by(timeouts_.connect_);
        return connect_deadline_;
    }

    void begin_exchange(bool arm_read_inactivity = false, time_point now = std::chrono::steady_clock::now()) noexcept {
        phase_ = client_exchange_deadline_phase::exchanging;
        receive_complete_ = false;
        write_deadline_.reset();
        if (arm_read_inactivity) {
            arm_inactivity(now);
        } else {
            read_deadline_.reset();
        }
    }

    void on_final_head(bool accepted_tunnel, bool suppress_read_inactivity = false, time_point now = std::chrono::steady_clock::now()) noexcept {
        if (timeouts_.websocket_ && accepted_tunnel) {
            phase_ = client_exchange_deadline_phase::websocket_tunnel;
            total_deadline_ = operation_deadline{};
            read_deadline_.reset();
            return;
        }
        phase_ = accepted_tunnel ? client_exchange_deadline_phase::ordinary_tunnel : client_exchange_deadline_phase::reading_body;
        if (suppress_read_inactivity) {
            read_deadline_.reset();
        } else {
            arm_inactivity(now);
        }
    }

    void on_receive_complete() noexcept {
        receive_complete_ = true;
        read_deadline_.reset();
    }

    void on_read_progress(bool suppress_inactivity = false, time_point now = std::chrono::steady_clock::now()) noexcept {
        if (suppress_inactivity || receive_complete_) {
            read_deadline_.reset();
            return;
        }
        arm_inactivity(now);
    }

    void on_send_progress(bool suppress_inactivity = false, time_point now = std::chrono::steady_clock::now()) noexcept {
        if (suppress_inactivity || receive_complete_) {
            return;
        }
        if ((phase_ == client_exchange_deadline_phase::exchanging || phase_ == client_exchange_deadline_phase::ordinary_tunnel) && read_deadline_.has_value()) {
            arm_inactivity(now);
        }
    }

    void suspend_read_inactivity() noexcept {
        read_deadline_.reset();
    }

    void begin_write(time_point now = std::chrono::steady_clock::now()) noexcept {
        write_deadline_ = timeouts_.write_ ? std::optional(deadline_after(now, timeouts_.write_->value())) : std::nullopt;
    }

    void on_write_progress(time_point now = std::chrono::steady_clock::now()) noexcept {
        begin_write(now);
    }

    void end_write() noexcept {
        write_deadline_.reset();
    }

    [[nodiscard]] std::optional<time_point> read_deadline() const noexcept {
        return read_deadline_;
    }
    [[nodiscard]] std::optional<time_point> write_deadline() const noexcept {
        return write_deadline_;
    }

    [[nodiscard]] std::optional<time_point> earliest_deadline() const noexcept {
        auto deadline = active_deadline().deadline();
        for (const auto bound : {read_deadline_, write_deadline_}) {
            if (bound && (!deadline || *bound < *deadline)) {
                deadline = bound;
            }
        }
        return deadline;
    }

    [[nodiscard]] bool expired(time_point now = std::chrono::steady_clock::now()) const noexcept {
        const auto outer = active_deadline().deadline();
        return (outer && *outer <= now) || (read_deadline_ && *read_deadline_ <= now) || (write_deadline_ && *write_deadline_ <= now);
    }

private:
    void arm_inactivity(time_point now) noexcept {
        if (const auto duration = active_inactivity_duration()) {
            read_deadline_ = deadline_after(now, duration->value());
        } else {
            read_deadline_.reset();
        }
    }

    operation_deadline total_deadline_{};
    operation_deadline acquire_deadline_{};
    operation_deadline connect_deadline_{};
    client_exchange_timeouts timeouts_{};
    std::optional<time_point> read_deadline_{};
    std::optional<time_point> write_deadline_{};
    client_exchange_deadline_phase phase_{client_exchange_deadline_phase::acquiring};
    bool receive_complete_{false};
};

// Composite per-stream timer armed from client_exchange_deadline_tracker;
// reschedules lazily when a deadline only moves later and cancels immediately
// once no deadline remains (e.g. an accepted WebSocket session).
struct http_client_stream_timer final {
    using time_point = std::chrono::steady_clock::time_point;

    std::optional<time_point> timer_at_;
    worker_timer_registration timer_;

    void cancel() noexcept {
        timer_.cancel();
        timer_at_.reset();
    }

    template <typename callback_type>
    void schedule(const worker_ref& worker, const client_exchange_deadline_tracker& deadlines, callback_type&& on_expired) {
        const auto deadline = deadlines.earliest_deadline();
        if (!deadline) {
            cancel();
            return;
        }
        if (timer_at_ && *timer_at_ <= *deadline) {
            return;
        }
        timer_.cancel();
        timer_at_.reset();
        if (timer_.schedule(worker, *deadline, [on_expired = std::forward<callback_type>(on_expired)](worker_timer_status outcome) mutable noexcept {
            if (outcome == worker_timer_status::expired) {
                on_expired();
            }
        })) {
            timer_at_ = deadline;
        }
    }
    template <typename callback_type>
    void schedule(worker_ref&&, const client_exchange_deadline_tracker&, callback_type&&) = delete;
    template <typename callback_type>
    void schedule(const worker_ref&&, const client_exchange_deadline_tracker&, callback_type&&) = delete;

    template <typename expired_type, typename error_type>
    void schedule_with_retry(const worker_ref& worker, const client_exchange_deadline_tracker& deadlines, expired_type on_expired, error_type on_error) {
        schedule(worker, deadlines, [this, &worker, &deadlines, on_expired, on_error]() noexcept {
            timer_at_.reset();
            if (deadlines.expired()) {
                on_expired();
                return;
            }
            try {
                schedule_with_retry(worker, deadlines, on_expired, on_error);
            } catch (...) {
                on_error(std::current_exception());
            }
        });
    }
    template <typename expired_type, typename error_type>
    void schedule_with_retry(worker_ref&&, const client_exchange_deadline_tracker&, expired_type, error_type) = delete;
    template <typename expired_type, typename error_type>
    void schedule_with_retry(const worker_ref&&, const client_exchange_deadline_tracker&, expired_type, error_type) = delete;
};

// Owned by the response memory domain, not by a connection/session arena.
// At most one application chunk is queued; wire drivers borrow it until their
// protocol cursor commits it. Terminal wakeups never free a pending SSL span.
class http_client_output_queue final {
public:
    explicit http_client_output_queue(const worker_ref& worker_value) :
        chunk_signal_(worker_value),
        space_(worker_value),
        output_scope_(worker_value) {}
    void notify_chunk() noexcept {
        chunk_signal_.notify();
        if (wake_ != nullptr) {
            wake_(wake_target_);
        }
    }

    [[nodiscard]] bool chunk_ready() const noexcept {
        return !std::holds_alternative<std::monostate>(chunk_);
    }
    void publish_chunk(outbound_bytes&& bytes) {
        require_space();
        chunk_.emplace<outbound_bytes>(std::move(bytes));
        notify_chunk();
    }

    // A relay or WebSocket writer must keep its source alive even after stop()
    // until the wire driver releases its last borrow.
    class borrowed_chunk final {
    public:
        borrowed_chunk(http_client_output_queue& output, std::string_view bytes) :
            output_(output) {
            output_.require_space();
            output_.chunk_.emplace<std::string_view>(bytes);
            output_.notify_chunk();
        }
        borrowed_chunk(const borrowed_chunk&) = delete;
        borrowed_chunk& operator=(const borrowed_chunk&) = delete;
        ~borrowed_chunk() {
            output_.chunk_.emplace<std::monostate>();
        }
        [[nodiscard]] bool pending() const noexcept {
            return output_.chunk_ready() && (!output_.stopped_ || output_.chunk_in_flight_);
        }

    private:
        http_client_output_queue& output_;
    };

    // Drivers may suspend with this view in a socket write or a flow-control
    // wait. Stopping the queue does not release that borrow.
    class chunk_lease final {
    public:
        explicit chunk_lease(http_client_output_queue& output) noexcept :
            output_(output) {
            output_.chunk_in_flight_ = true;
        }
        chunk_lease(const chunk_lease&) = delete;
        chunk_lease& operator=(const chunk_lease&) = delete;
        ~chunk_lease() {
            output_.chunk_in_flight_ = false;
            if (output_.stopped_ && std::holds_alternative<std::string_view>(output_.chunk_)) {
                output_.space_.notify();
            }
        }
        [[nodiscard]] std::string_view view() const noexcept {
            if (const auto* owned = std::get_if<outbound_bytes>(&output_.chunk_)) {
                return owned->text();
            }
            return std::get<std::string_view>(output_.chunk_);
        }

    private:
        http_client_output_queue& output_;
    };

    void acknowledge_chunk() noexcept {
        chunk_.emplace<std::monostate>();
        space_.notify();
    }
    void finish() noexcept {
        ended_ = true;
        space_.notify();
    }
    void stop() noexcept {
        if (stopped_) {
            return;
        }
        stopped_ = true;
        notify_chunk();
        space_.notify();
        if (auto* stop_relay = relay_stop_) {
            stop_relay->request_stop();
        }
    }
    void* wake_target_{};
    void (*wake_)(void*) noexcept {};
    worker_signal chunk_signal_;
    worker_signal space_;
    stop_source* relay_stop_{};
    bool end_requested_{};
    bool completion_pending_{};
    bool ended_{};
    bool stopped_{};
    bool operation_active_{};

private:
    void require_space() const {
        if (chunk_ready()) {
            throw std::logic_error("HTTP client output queue still owns a chunk");
        }
    }

    std::variant<std::monostate, outbound_bytes, std::string_view> chunk_;
    bool chunk_in_flight_{};

public:
    operation_scope output_scope_;
};

// Transfers the response of an exchange or a push to its consumer once, after
// the final head arrived. Allocated only for streaming upload and push modes;
// one started receive runs at a time, and the owner retiring closes cold ones.
class http_client_response_handoff final {
public:
    explicit http_client_response_handoff(const worker_ref& worker_value) noexcept :
        scope_(worker_value) {}
    http_client_response_handoff(worker_ref&&) = delete;
    http_client_response_handoff(const worker_ref&&) = delete;
    http_client_response_handoff(const http_client_response_handoff&) = delete;
    http_client_response_handoff& operator=(const http_client_response_handoff&) = delete;

    [[nodiscard]] bool taken() const noexcept {
        return taken_;
    }
    [[nodiscard]] bool has_pending_receive() const noexcept {
        return scope_.has_pending_operations();
    }
    [[nodiscard]] task<tl::expected<http_client_response, http_client_failure>> receive(http_client_response pin, std::string_view head_message, operation_options operation);
    void release(http_client_response& owner) noexcept;

private:
    [[nodiscard]] task<tl::expected<http_client_response, http_client_failure>> receive_owned(http_client_response pin, std::string_view head_message, operation_options operation);

    operation_scope scope_;
    bool taken_{false};
    bool active_{false};
};

#ifdef RUVIA_ENABLE_HTTP3
struct http_client_http3_datagram_state final {
    explicit http_client_http3_datagram_state(http_client_response_memory_domain& domain) noexcept :
        reservation_(&domain) {}

    std::deque<std::string> queue_{};
    std::size_t bytes_{0};
    http_client_in_flight_reservation reservation_;
};
#endif

// Optional heavy mode for CONNECT, CONNECT-UDP, HTTP/1.1 Upgrade and WebSocket.
class http_client_tunnel_state final {
public:
    http_client_tunnel_state(http_client_response_state& response, http_client_tunnel_config config, bool udp);
#ifdef RUVIA_ENABLE_HTTP3
    void bind_native_datagrams() noexcept;
    [[nodiscard]] http_client_http3_datagram_state& ensure_http3_datagrams(http_client_response_memory_domain& domain) {
        if (!http3_datagrams_) {
            http3_datagrams_ = http_client_charged_box<http_client_http3_datagram_state>(domain, domain);
        }
        return *http3_datagrams_;
    }
#endif
    std::vector<http_header> request_headers_;
    http_client_output_queue output_;
    http_client_tunnel_config config_;
#ifdef RUVIA_ENABLE_HTTP3
    http_client_charged_box<http_client_http3_datagram_state> http3_datagrams_{};
    bool http3_native_datagrams_{false};
#endif
    bool udp_;
    bool accepted_{};
    bool receive_ended_{};
    http_tunnel stream_;

private:
    static task<std::optional<std::span<const std::byte>>> read(void* target, operation_options operation);
    static task<std::optional<std::span<const std::byte>>> read_pinned(http_client_response pin, operation_options operation);
    static task<void> write(void* target, outbound_bytes&& bytes, operation_options operation);
    static task<void> finish(void* target, operation_options operation);
    static void abort(void* target, bool malformed) noexcept;
#ifdef RUVIA_ENABLE_HTTP3
    static task<std::optional<http_tunnel_input>> read_datagram(void* target, operation_options operation);
    static task<bool> write_datagram(void* target, std::string_view bytes, operation_options operation);
#endif
};

// Optional heavy mode for streaming request-body uploads.
class http_client_upload_state final {
public:
    http_client_upload_state(const worker_ref& worker_value, http_client_upload_config config) :
        output_(worker_value),
        config_(config),
        content_released_(config.expectation_ == http_client_request_expectation::none),
        response_(worker_value) {}
    http_client_upload_state(worker_ref&&, http_client_upload_config) = delete;
    http_client_upload_state(const worker_ref&&, http_client_upload_config) = delete;

    std::vector<http_header> request_headers_;
    http_client_output_queue output_;
    http_client_upload_config config_;
    http_field_block trailers_;
    bool abandoned_{};
    std::exception_ptr failure_;
    bool content_released_{};
    http_client_response_handoff response_;
    operation_deadline redirect_deadline_;
    std::unique_ptr<http_client_request> redirect_request_;
};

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

enum class http_client_response_transport : std::uint8_t {
    unassigned,
    http1,
    http2,
    http3,
};

enum class http_client_informational_delivery_phase : std::uint8_t {
    idle,
    active,
    failed,
};

// Transient in-flight exchange and transport-binding control state. Detached
// and freed as soon as the exchange finishes (or when the pool detaches).
struct http_client_exchange_control_state final {
    client_exchange_timeouts timeouts_{};
    std::shared_ptr<http_client_informational_callback> informational_callback_{};
    stop_token informational_stop_{};
    std::optional<stop_source> informational_abort_{};
    http_field_section_budget informational_budget_{};
    std::size_t informational_heap_{0};
    std::size_t informational_delivered_{0};
    std::size_t max_decompression_ratio_{100};
    std::size_t max_decompressed_response_bytes_{std::size_t{64} * 1024 * 1024};
    const http_client_route* route_{nullptr};
#ifdef RUVIA_ENABLE_HTTP3
    std::optional<std::time_t> alt_svc_request_time_{};
#endif
#ifdef RUVIA_ENABLE_HTTP2
    http2_client_stream* http2_stream_{nullptr};
#endif
    std::size_t connection_index_{0};
    std::uint64_t connection_serial_{0};
    std::uint64_t connection_generation_{0};
    std::uint64_t request_id_{0};
    std::uint64_t cancellation_ticket_{0};
    std::uint64_t stream_id_{0};
    http_client_informational_delivery_phase informational_phase_{http_client_informational_delivery_phase::idle};
    bool informational_stop_requested_{false};
};

// Short fragments stay in the empty string's inline capacity. Once they
// spill, all protocols use the same byte vector as owned DATA and bytes().
class http_client_body_buffer final {
    using byte_storage = std::vector<std::byte>;

public:
    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* text = std::get_if<std::string>(&storage_)) {
            return *text;
        }
        return as_chars(std::get<byte_storage>(storage_));
    }
    std::string_view view() const&& = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return view().size();
    }

    [[nodiscard]] bool empty() const noexcept {
        return size() == 0;
    }

    [[nodiscard]] std::size_t capacity() const noexcept {
        if (const auto* text = std::get_if<std::string>(&storage_)) {
            return text->capacity();
        }
        return std::get<byte_storage>(storage_).capacity();
    }

    [[nodiscard]] std::size_t heap_bytes() const noexcept {
        const auto* bytes = std::get_if<byte_storage>(&storage_);
        return bytes ? bytes->capacity() : 0;
    }

    void adopt(byte_storage&& bytes) noexcept {
        storage_.emplace<byte_storage>(std::move(bytes));
    }

    void reserve(std::size_t target) {
        if (auto* bytes = std::get_if<byte_storage>(&storage_)) {
            bytes->reserve(target);
            return;
        }
        const auto prefix = as_bytes(view());
        byte_storage bytes;
        bytes.reserve(target);
        bytes.insert(bytes.end(), prefix.begin(), prefix.end());
        adopt(std::move(bytes));
    }

    // The response has already reserved room and charged its capacity.
    void append(std::string_view chunk) {
        if (auto* text = std::get_if<std::string>(&storage_)) {
            text->append(chunk);
            return;
        }
        auto& bytes = std::get<byte_storage>(storage_);
        const auto raw = as_bytes(chunk);
        bytes.insert(bytes.end(), raw.begin(), raw.end());
    }

    void erase_prefix(std::size_t count) noexcept {
        if (auto* text = std::get_if<std::string>(&storage_)) {
            text->erase(0, count);
            return;
        }
        auto& bytes = std::get<byte_storage>(storage_);
        bytes.erase(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(count));
    }

    void clear_retaining_small(std::size_t retained_bytes) noexcept {
        if (auto* bytes = std::get_if<byte_storage>(&storage_); bytes && bytes->capacity() <= retained_bytes) {
            bytes->clear();
        } else {
            discard();
        }
    }

    void discard() noexcept {
        storage_.emplace<std::string>();
    }

    [[nodiscard]] std::string take_string_from(std::size_t offset) {
        std::string result(view().substr(offset));
        discard();
        return result;
    }

    [[nodiscard]] byte_storage collect(std::string_view prefix, std::size_t offset) && {
        const auto tail = as_bytes(view().substr(offset));
        // The retained lease covers only unread bytes, never a consumed
        // prefix or unused growth capacity from the in-flight reservation.
        if (prefix.empty()) {
            if (auto* bytes = std::get_if<byte_storage>(&storage_); bytes && bytes->capacity() == tail.size()) {
                return std::move(*bytes);
            }
            return {tail.begin(), tail.end()};
        }
        const auto first = as_bytes(prefix);
        byte_storage result;
        result.reserve(first.size() + tail.size());
        result.insert(result.end(), first.begin(), first.end());
        if (!tail.empty()) {
            result.insert(result.end(), tail.begin(), tail.end());
        }
        return result;
    }

    void swap(http_client_body_buffer& other) noexcept {
        storage_.swap(other.storage_);
    }

private:
    std::variant<std::string, byte_storage> storage_;
};

struct http_client_forwarded_response final {
    context& context_;
    http_known_method request_method_;
    http_protocol_version protocol_version_;
};

struct http_client_response_output final {
    response_stream_writer& writer_;
    std::optional<http_client_forwarded_response> forwarded_{};
};

// Lean address-stable resident response storage. Heavy modes (tunnel, upload,
// push, H3 datagrams) and transient in-flight exchange control state live in
// separate domain-charged allocations.
class http_client_response_state final {
    friend class http_client_pool;
    // Outbound fields belong to the exchange, not the body producer. A regular
    // request uses the space otherwise occupied by a charged mode box.
    using mode_variant = std::variant<
        std::vector<http_header>,
        http_client_charged_box<http_client_tunnel_state>,
        http_client_charged_box<http_client_upload_state>,
        http_client_charged_box<http_client_push_state>>;
    mode_variant mode_;
    http_client_charged_box<http_client_exchange_control_state> exchange_;

public:
    explicit http_client_response_state(http_client_response_memory_domain& memory_domain);
    ~http_client_response_state();

    template <typename view>
    [[nodiscard]] task<tl::expected<std::conditional_t<std::is_void_v<view>, void, std::optional<view>>, http_client_failure>> consume_body(operation_options operation, std::conditional_t<std::is_void_v<view>, http_client_response_output, std::nullptr_t> output = {});
    template <typename result_type>
    [[nodiscard]] task<tl::expected<result_type, http_client_failure>> collect_body(std::size_t max_bytes, operation_options operation, http_client_json_parser parse = {});
    template <typename result_type>
    [[nodiscard]] result_type finish_collection(std::size_t effective_limit, http_client_json_parser parse = {});
    void retain_reference() noexcept;
    void release_reference() noexcept;
    [[nodiscard]] http_client_response_memory_domain& memory_domain() const noexcept {
        return memory_domain_;
    }
    void require_owner_worker(const char* message) const;
    void notify_producer_space() noexcept;
    [[nodiscard]] task<void> await_head(std::string_view head_message);
    void rethrow_response_failure() const;
    [[nodiscard]] const http_client_connection_info* bound_connection_info() const noexcept {
        return connection_info_.id_ != 0 ? &connection_info_ : nullptr;
    }
    [[nodiscard]] http_client_error make_response_error(std::error_code code, std::string_view message, std::optional<http_status_code> status = std::nullopt) const {
        return http_client_error(code, message, status, bound_connection_info(), request_written_);
    }
    [[nodiscard]] bool read_interrupted() const noexcept {
        return read_operation_ != nullptr && read_operation_->interrupted();
    }
    void throw_if_read_interrupted() const;
    void throw_if_output_interrupted() const;
    [[nodiscard]] operation_options downstream_step(const operation_steps& steps) const;
    [[noreturn]] void rethrow_downstream_failure(const operation_steps& steps) const;
    void discard_response_body() noexcept;
    void discard_failed_encoded_response() noexcept;
    [[nodiscard]] task<void> dispatch_informational(const operation_deadline& timeout);

    [[nodiscard]] http_client_exchange_control_state& ensure_exchange_control() {
        if (!exchange_) {
            exchange_ = http_client_charged_box<http_client_exchange_control_state>(memory_domain_);
        }
        return *exchange_;
    }
    [[nodiscard]] http_client_exchange_control_state* exchange_control() noexcept {
        return exchange_.get();
    }
    [[nodiscard]] const http_client_exchange_control_state* exchange_control() const noexcept {
        return exchange_.get();
    }
    void finish_exchange_control() noexcept {
        exchange_.reset();
    }

    [[nodiscard]] http_client_tunnel_state& emplace_tunnel_mode(http_client_tunnel_config config, bool udp) {
        auto& box = mode_.emplace<http_client_charged_box<http_client_tunnel_state>>(memory_domain_, *this, config, udp);
        return *box;
    }
    [[nodiscard]] http_client_upload_state& emplace_upload_mode(http_client_upload_config config) {
        auto& box = mode_.emplace<http_client_charged_box<http_client_upload_state>>(memory_domain_, memory_domain_.worker(), config);
        return *box;
    }
    [[nodiscard]] http_client_push_state& emplace_push_mode(http2_push_request&& request) {
        auto& box = mode_.emplace<http_client_charged_box<http_client_push_state>>(memory_domain_, memory_domain_.worker(), std::move(request));
        return *box;
    }

    [[nodiscard]] bool has_informational_callback() const noexcept {
        const auto* ex = exchange_control();
        return ex != nullptr && static_cast<bool>(ex->informational_callback_);
    }
    [[nodiscard]] bool informational_active() const noexcept {
        const auto* ex = exchange_control();
        return ex != nullptr && ex->informational_phase_ == http_client_informational_delivery_phase::active;
    }
    [[nodiscard]] bool read_inactivity_suppressed() const noexcept {
        return informational_active() || (data_credit_.has_value() && accepted_tunnel() == nullptr);
    }
    void request_informational_stop() noexcept {
        if (auto* ex = exchange_control()) {
            ex->informational_stop_requested_ = ex->informational_stop_requested_ || informational_active();
            if (ex->informational_abort_) {
                ex->informational_abort_->request_stop();
            }
        }
    }

    [[nodiscard]] static constexpr std::size_t saturating_mul(std::size_t left, std::size_t right) noexcept {
        return right != 0 && left > (std::numeric_limits<std::size_t>::max)() / right ? (std::numeric_limits<std::size_t>::max)() : left * right;
    }

    void shrink_body_in_flight() noexcept {
        body_reservation_.shrink_to(saturating_add(buffered_.heap_bytes(), pending_.heap_bytes()));
    }

    void append_in_flight_body(std::string_view chunk) {
        if (chunk.empty()) {
            return;
        }
        if (pending_offset_ != 0 && chunk.size() > pending_.capacity() - pending_.size()) {
            pending_.erase_prefix(std::exchange(pending_offset_, 0));
        }
        const auto capacity = pending_.capacity();
        const auto size = pending_.size();
        if (chunk.size() > capacity - size) {
            constexpr auto max_size = static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
            if (chunk.size() > max_size - size) {
                throw http_client_error(make_error_code(http_client_errc::result_budget_exceeded), "HTTP client in-flight response memory budget is exhausted");
            }
            const auto needed = size + chunk.size();
            auto target = (std::max)(needed, (std::min)(max_size, saturating_mul(pending_.heap_bytes(), 2)));
            // A declared length may cap geometric growth, never trigger it.
            if (!content_decoder_ && content_length_ && *content_length_ >= needed && *content_length_ < target) {
                target = static_cast<std::size_t>(*content_length_);
            }
            const auto buffered_heap = buffered_.heap_bytes();
            body_reservation_.resize_to(saturating_add(buffered_heap, target));
            try {
                pending_.reserve(target);
            } catch (...) {
                shrink_body_in_flight();
                throw;
            }
            if (pending_.heap_bytes() != target) {
                body_reservation_.resize_to(saturating_add(buffered_heap, pending_.heap_bytes()));
            }
        }
        pending_.append(chunk);
    }

    void set_headers(http_field_block&& fields) {
        headers_reservation_.resize_to(fields.heap_bytes());
        headers_ = std::move(fields);
    }
    void set_trailers(http_field_block&& fields) {
        trailers_reservation_.resize_to(fields.heap_bytes());
        trailers_ = std::move(fields);
    }
    void reset_for_retry() noexcept {
        headers_ = {};
        headers_reservation_.clear();
        trailers_ = {};
        trailers_reservation_.clear();
        informational_.clear();
        if (auto* ex = exchange_control()) {
            ex->informational_budget_ = {};
            ex->informational_heap_ = 0;
            ex->informational_delivered_ = 0;
        }
        informational_failed_ = false;
        informational_reservation_.shrink_to(saturating_mul(informational_.capacity(), sizeof(http_client_informational_response)));
    }
#ifdef RUVIA_ENABLE_HTTP3
    void note_alt_svc_request_start() noexcept;
#endif
    void recycle_body_buffer(http_client_body_buffer& buffer) noexcept;
    void release_consumed_body_prefix();
    [[nodiscard]] std::string_view buffered_body() const noexcept;
    void promote_pending_body(std::optional<std::size_t> collection_limit = std::nullopt);
    [[nodiscard]] bool has_pending_decoder_work() const noexcept;
    void finish_decoder_at_eof();
    [[nodiscard]] std::size_t unread_pending_bytes() const noexcept {
        return pending_.size() - pending_offset_;
    }
    [[nodiscard]] bool exceeds_body_limit(std::size_t limit) const noexcept {
        if (content_decoder_ != nullptr) {
            return buffered_body().size() - offset_ > limit;
        }
        const auto unread_pending = unread_pending_bytes();
        return unread_pending > limit || buffered_.size() - offset_ > limit - unread_pending;
    }
    [[nodiscard]] bool collecting_body() const noexcept {
        return collection_limit_ && !exceeds_body_limit(*collection_limit_);
    }
    [[nodiscard]] bool collecting_wire_body() const noexcept {
        return !content_decoder_ && collecting_body();
    }
    [[nodiscard]] bool awaiting_body_space() const noexcept {
        if (collecting_body()) {
            return content_decoder_ && !pending_.empty();
        }
        return !pending_.empty() || !buffered_body().empty();
    }
    [[nodiscard]] bool awaiting_body_delivery() const noexcept {
        return !receive_complete() && buffered_body().size() == offset_ && pending_offset_ == pending_.size() && !has_pending_decoder_work();
    }
    [[nodiscard]] bool admit_body_bytes(std::size_t count, std::size_t max_response_bytes) {
        if (collecting_wire_body()) {
            const auto retained = buffered_.size() - offset_ + unread_pending_bytes();
            if (count > max_response_bytes - (std::min)(retained, max_response_bytes)) {
                discard_response_body();
                return false;
            }
        }
        return true;
    }
    [[nodiscard]] bool append_received_body(std::string_view chunk, std::size_t max_response_bytes) {
        if (!admit_body_bytes(chunk.size(), max_response_bytes)) {
            return false;
        }
        append_in_flight_body(chunk);
        body_signal_.notify();
        return true;
    }
    [[nodiscard]] bool append_received_data_event(http_stream_data_event& event, std::size_t max_response_bytes) {
        const auto incoming = event.bytes();
        if (incoming.empty()) {
            return true;
        }
        if (!event.owns_bytes() || !pending_.empty()) {
            return append_received_body(as_chars(incoming), max_response_bytes);
        }
        if (!admit_body_bytes(incoming.size(), max_response_bytes)) {
            return false;
        }
        auto owned = std::move(event).take_bytes();
        body_reservation_.resize_to(saturating_add(buffered_.heap_bytes(), owned.capacity()));
        pending_.adopt(std::move(owned));
        body_signal_.notify();
        return true;
    }
    [[nodiscard]] bool retain_data_credit(::ruvia::http_received_data_credit&& credit) {
        if (collecting_wire_body() || !credit.valid()) {
            return false;
        }
        if (data_credit_) {
            data_credit_->merge(std::move(credit));
        } else {
            data_credit_.emplace(std::move(credit));
        }
        return true;
    }
    bool release_data_credit() noexcept {
        if (!data_credit_) {
            return false;
        }
        data_credit_.reset();
        return true;
    }

    void retain_informational(http_client_response_head&& received, std::optional<http_client_request_content_signal> request_content_signal);

    // Only outgoing requests have fields. Retries borrow them until the final
    // head; a redirect can then take the whole table while a write is pending.
    [[nodiscard]] std::span<const http_header> request_headers() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* fields = std::get_if<std::vector<http_header>>(&mode_)) {
            return *fields;
        }
        if (const auto* sending = upload()) {
            return sending->request_headers_;
        }
        return tunnel()->request_headers_;
    }
    std::span<const http_header> request_headers() const&& = delete;

    [[nodiscard]] std::vector<http_header> take_redirect_headers() noexcept {
        if (auto* sending = upload()) {
            return std::move(sending->request_headers_);
        }
        return std::move(std::get<std::vector<http_header>>(mode_));
    }

    [[nodiscard]] http_client_upload_state* upload() noexcept {
        auto* box = std::get_if<http_client_charged_box<http_client_upload_state>>(&mode_);
        return box != nullptr ? box->get() : nullptr;
    }
    [[nodiscard]] const http_client_upload_state* upload() const noexcept {
        const auto* box = std::get_if<http_client_charged_box<http_client_upload_state>>(&mode_);
        return box != nullptr ? box->get() : nullptr;
    }
    [[nodiscard]] http_client_tunnel_state* tunnel() noexcept {
        auto* box = std::get_if<http_client_charged_box<http_client_tunnel_state>>(&mode_);
        return box != nullptr ? box->get() : nullptr;
    }
    [[nodiscard]] const http_client_tunnel_state* tunnel() const noexcept {
        const auto* box = std::get_if<http_client_charged_box<http_client_tunnel_state>>(&mode_);
        return box != nullptr ? box->get() : nullptr;
    }
    [[nodiscard]] http_client_push_state* push() noexcept {
        auto* box = std::get_if<http_client_charged_box<http_client_push_state>>(&mode_);
        return box != nullptr ? box->get() : nullptr;
    }
    [[nodiscard]] const http_client_push_state* push() const noexcept {
        const auto* box = std::get_if<http_client_charged_box<http_client_push_state>>(&mode_);
        return box != nullptr ? box->get() : nullptr;
    }
    [[nodiscard]] http_client_tunnel_state* accepted_tunnel() noexcept {
        auto* value = tunnel();
        return value && value->accepted_ ? value : nullptr;
    }
    [[nodiscard]] const http_client_tunnel_state* accepted_tunnel() const noexcept {
        const auto* value = tunnel();
        return value && value->accepted_ ? value : nullptr;
    }
    [[nodiscard]] bool has_output() const noexcept {
        return tunnel() != nullptr || upload() != nullptr;
    }
    [[nodiscard]] http_client_output_queue* output() noexcept {
        if (auto* value = tunnel()) {
            return &value->output_;
        }
        auto* value = upload();
        return value ? &value->output_ : nullptr;
    }
    [[nodiscard]] const http_client_output_queue* output() const noexcept {
        if (const auto* value = tunnel()) {
            return &value->output_;
        }
        const auto* value = upload();
        return value ? &value->output_ : nullptr;
    }
    [[nodiscard]] bool tunnel_receive_ended() const noexcept {
        const auto* value = tunnel();
        return value && value->accepted_ && value->receive_ended_;
    }
    [[nodiscard]] bool receive_complete() const noexcept {
        return complete_ || tunnel_receive_ended();
    }

    worker_signal head_signal_;
    worker_signal body_signal_;
    worker_signal space_signal_;
    http_client_pool* pool_{nullptr};
    http_received_status status_{http_status::ok};
    http_known_method request_method_{http_known_method::unknown};
    http_protocol_version protocol_version_{http_protocol_version::http11};
    std::optional<http_response_body_plan> response_body_plan_{};
    http_client_response_framing framing_{http_client_response_framing::none};
    std::optional<std::uint64_t> content_length_;
    http_client_connection_info connection_info_;
    std::vector<http_client_informational_response> informational_;
    http_field_block headers_;
    http_field_block trailers_;
    http_client_body_buffer buffered_;
    http_client_body_buffer pending_;
    std::size_t offset_{0};
    std::size_t pending_offset_{0};
    std::uint64_t consumed_body_bytes_{0};
    std::size_t buffered_limit_{default_max_buffered_body_bytes};
    std::exception_ptr failure_;
    std::size_t references_{1};
    std::optional<std::size_t> collection_limit_;
    const operation_interrupt* read_operation_{};
    const operation_interrupt* output_operation_{};
    std::unique_ptr<http_client_content_decoder> content_decoder_;
    std::optional<::ruvia::http_received_data_credit> data_credit_{};
    http_client_in_flight_reservation body_reservation_;
    http_client_in_flight_reservation headers_reservation_;
    http_client_in_flight_reservation trailers_reservation_;
    http_client_in_flight_reservation informational_reservation_;
    http_client_response_transport transport_{http_client_response_transport::unassigned};
    bool request_written_{false};
    bool decode_content_{true};
    bool pool_closed_{false};
    bool head_ready_{false};
    bool complete_{false};
    bool abandoned_{false};
    bool body_operation_active_{false};
    bool body_decoded_{false};
    bool body_decode_blocks_forwarding_{false};
    bool informational_failed_{false};
    operation_interrupt_source interrupt_source_;
    // Declared after every field a body coroutine borrows, so the operation
    // scope closes while they are alive.
    operation_scope body_operation_scope_;

private:
    void detach_transport_bindings() noexcept;

    http_client_response_memory_domain& memory_domain_;
    http_client_response_state* previous_memory_state_{};
    http_client_response_state* next_memory_state_{};

    friend class http_client_response_memory_domain;
};

template <typename wake_fn_type, typename stop_predicate_type, typename release_fn_type, typename send_chunk_fn_type, typename finish_fn_type>
[[nodiscard]] task<void> run_multiplexed_client_upload(http_client_response_state& response, worker_signal& stream_signal, wake_fn_type wake_fn, stop_predicate_type stop_predicate, release_fn_type release_content, send_chunk_fn_type send_chunk, finish_fn_type finish_upload) {
    auto& output = *response.output();
    output.wake_target_ = &wake_fn;
    output.wake_ = [](void* target) noexcept {
        (*static_cast<wake_fn_type*>(target))();
    };
    struct upload_wake_guard final {
        http_client_output_queue& output_;
        ~upload_wake_guard() {
            output_.wake_ = nullptr;
            output_.wake_target_ = nullptr;
        }
    } wake_guard{output};
    auto* const upload = response.upload();
    const bool& ready = upload ? upload->content_released_ : response.tunnel()->accepted_;
    const auto stopped = [&output, &stop_predicate] {
        return output.ended_ || output.stopped_ || stop_predicate();
    };
    if (!ready) {
        worker_timer_registration continue_timer;
        if (upload) {
            (void)continue_timer.schedule(response.memory_domain().worker(), deadline_after(upload->config_.continue_timeout_.value()), [upload](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired && !upload->output_.stopped_) {
                    upload->content_released_ = true;
                    upload->output_.notify_chunk();
                }
            });
        }
        while (!ready && !stopped()) {
            co_await stream_signal.wait();
        }
    }
    if (stopped() || (upload && !release_content())) {
        co_return;
    }
    do {
        if (output.chunk_ready()) {
            const http_client_output_queue::chunk_lease chunk(output);
            if (!(co_await send_chunk(chunk.view()))) {
                co_return;
            }
            output.acknowledge_chunk();
        } else if (output.end_requested_) {
            if (co_await finish_upload() && !stopped()) {
                output.finish();
            }
            co_return;
        } else {
            co_await stream_signal.wait();
        }
    } while (!stopped());
}

struct http_client_informational_dispatch_turn final {
    const worker_ref& worker_;

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }
    void await_suspend(std::coroutine_handle<> continuation) const noexcept {
        worker_.defer_resume(continuation);
    }
    void await_resume() const noexcept {}
};

template <typename settle_type>
void settle_multiplexed_client_informational(http_client_response_state& response, std::exception_ptr failure, const settle_type& settle_stream) noexcept {
    if (auto* ex = response.exchange_control()) {
        ex->informational_phase_ = http_client_informational_delivery_phase::idle;
    }
    settle_stream(response, failure);
    if (failure) {
        if (auto* ex = response.exchange_control()) {
            ex->informational_phase_ = http_client_informational_delivery_phase::failed;
        }
        response.informational_failed_ = true;
        response.failure_ = std::move(failure);
    }
    response.head_signal_.notify();
    response.body_signal_.notify();
}

template <typename release_type, typename settle_type>
[[nodiscard]] task<void> deliver_multiplexed_client_informational(std::unique_ptr<http_client_response_state, release_type> borrow, operation_deadline timeout, settle_type settle_stream) {
    auto response = std::move(borrow);
    co_await http_client_informational_dispatch_turn{response->memory_domain().worker()};
    std::exception_ptr failure;
    try {
        co_await response->dispatch_informational(timeout);
    } catch (...) {
        failure = std::current_exception();
    }
    settle_multiplexed_client_informational(*response, std::move(failure), settle_stream);
}

template <typename release_type, typename settle_type>
void queue_multiplexed_client_informational(task_scope& tasks, http_client_response_state& response, client_exchange_deadline_tracker& deadlines, const operation_deadline& timeout, std::size_t& borrowed_operations, release_type release, settle_type settle_stream) {
    if (!response.has_informational_callback() || response.informational_active()) {
        return;
    }
    response.exchange_control()->informational_phase_ = http_client_informational_delivery_phase::active;
    deadlines.suspend_read_inactivity();
    response.retain_reference();
    ++borrowed_operations;
    auto release_borrow = [release](http_client_response_state* value) noexcept {
        value->release_reference();
        release();
    };
    try {
        tasks.spawn(deliver_multiplexed_client_informational(std::unique_ptr<http_client_response_state, decltype(release_borrow)>(&response, release_borrow), timeout, settle_stream));
    } catch (...) {
        settle_multiplexed_client_informational(response, std::current_exception(), settle_stream);
    }
}

enum class http_client_data_receive_status : std::uint8_t {
    progress,
    waiting_for_credit,
    too_large,
};

[[nodiscard]] inline http_client_data_receive_status receive_multiplexed_client_data(http_client_response_state& response, client_exchange_deadline_tracker& deadlines, http_stream_data_event& event, http_received_data_credit&& credit, std::size_t max_bytes) {
    if (!response.append_received_data_event(event, max_bytes)) {
        return http_client_data_receive_status::too_large;
    }
    if (!response.retain_data_credit(std::move(credit))) {
        return http_client_data_receive_status::progress;
    }
    if (deadlines.phase() != client_exchange_deadline_phase::ordinary_tunnel) {
        // A consumer must return credit before the peer can make more progress.
        deadlines.suspend_read_inactivity();
    }
    return http_client_data_receive_status::waiting_for_credit;
}

inline void finish_multiplexed_client_body(http_client_response_state& response, client_exchange_deadline_tracker& deadlines, http_stream_message_end_event& end) {
    response.set_trailers(std::move(end).take_trailers());
    check_response_decode_deadline(response, deadlines.active_deadline());
    deadlines.on_receive_complete();
    response.complete_ = true;
}

enum class http_client_operation_lane : std::uint8_t {
    read,
    output,
};

class http_client_operation_interruption final {
public:
    http_client_operation_interruption(http_client_response_state& state, http_client_operation_lane lane, const operation_options& operation);
    ~http_client_operation_interruption();
    http_client_operation_interruption(const http_client_operation_interruption&) = delete;
    http_client_operation_interruption& operator=(const http_client_operation_interruption&) = delete;

private:
    static void wake_reader(void* state) noexcept;
    static void abort_output(void* state) noexcept;

    http_client_response_state& state_;
    http_client_operation_lane lane_;
    operation_interrupt interrupt_;
};

enum class http_client_idle_kind : std::uint8_t {
    http1 = 0,
    multiplexed = 1,
};

struct http_client_idle_node;

struct http_client_idle_link final {
    http_client_idle_node* prev_{nullptr};
    http_client_idle_node* next_{nullptr};
};

// Embedded by value in http_client_connection and http3_client_connection for
// synchronous O(1) per-pool and per-worker LRU tracking without eviction scans.
struct http_client_idle_node final {
    http_client_pool* pool_{nullptr};
    void* owner_{nullptr};
    void (*evict_)(void*) noexcept {nullptr};
    std::uint64_t order_{0};
    http_client_idle_kind kind_{http_client_idle_kind::http1};
    bool linked_{false};
    http_client_idle_link pool_link_{};
    http_client_idle_link worker_link_{};
};

template <http_client_idle_link http_client_idle_node::* link_member>
class http_client_idle_lru_list final {
public:
    constexpr http_client_idle_lru_list() noexcept = default;
    http_client_idle_lru_list(const http_client_idle_lru_list&) = delete;
    http_client_idle_lru_list& operator=(const http_client_idle_lru_list&) = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] bool empty() const noexcept {
        return head_ == nullptr;
    }
    [[nodiscard]] http_client_idle_node* oldest() const noexcept {
        return head_;
    }
    [[nodiscard]] http_client_idle_node* newest() const noexcept {
        return tail_;
    }

    void push_back(http_client_idle_node& node) noexcept {
        auto& link = node.*link_member;
        link.prev_ = tail_;
        link.next_ = nullptr;
        if (tail_ != nullptr) {
            (tail_->*link_member).next_ = &node;
        } else {
            head_ = &node;
        }
        tail_ = &node;
        ++size_;
    }

    void erase(http_client_idle_node& node) noexcept {
        auto& link = node.*link_member;
        if (link.prev_ != nullptr) {
            (link.prev_->*link_member).next_ = link.next_;
        } else {
            head_ = link.next_;
        }
        if (link.next_ != nullptr) {
            (link.next_->*link_member).prev_ = link.prev_;
        } else {
            tail_ = link.prev_;
        }
        link.prev_ = nullptr;
        link.next_ = nullptr;
        --size_;
    }

private:
    http_client_idle_node* head_{nullptr};
    http_client_idle_node* tail_{nullptr};
    std::size_t size_{0};
};

// O(1) indexed cancellation directory entry embedded on the waiting stack frame.
struct http_client_cancel_entry final {
    void* context_{nullptr};
    void (*cancel_)(void*) noexcept {nullptr};

    void cancel() const noexcept {
        if (cancel_ != nullptr) {
            cancel_(context_);
        }
    }
};

class http_client_cancellation_guard final {
public:
    http_client_cancellation_guard(http_client_pool& pool, void* context, void (*on_cancel)(void*) noexcept);
    http_client_cancellation_guard(const http_client_cancellation_guard&) = delete;
    http_client_cancellation_guard& operator=(const http_client_cancellation_guard&) = delete;
    http_client_cancellation_guard(http_client_cancellation_guard&&) = delete;
    http_client_cancellation_guard& operator=(http_client_cancellation_guard&&) = delete;
    ~http_client_cancellation_guard();

    [[nodiscard]] std::uint64_t ticket() const noexcept {
        return directory_lease_.ticket_;
    }
    void arm(const stop_token& stop);

private:
    struct directory_lease final {
        http_client_pool& pool_;
        std::uint64_t ticket_{0};
        directory_lease(http_client_pool& pool, http_client_cancel_entry& entry);
        ~directory_lease();
    };

    http_client_cancel_entry entry_;
    directory_lease directory_lease_;
    std::uint64_t registered_ticket_{0};
    // Declared last so stop_registration joins before the directory slot is released.
    worker_cancellation_registration<worker_cancellation_target<http_client_pool>> registration_;
};

class http_client_response_cancellation final {
public:
    http_client_response_cancellation(http_client_pool& pool, http_client_response_state& response, void* context, void (*on_cancel)(void*) noexcept);
    http_client_response_cancellation(const http_client_response_cancellation&) = delete;
    http_client_response_cancellation& operator=(const http_client_response_cancellation&) = delete;
    http_client_response_cancellation(http_client_response_cancellation&&) = delete;
    http_client_response_cancellation& operator=(http_client_response_cancellation&&) = delete;
    ~http_client_response_cancellation();

    [[nodiscard]] std::uint64_t ticket() const noexcept {
        return guard_.ticket();
    }
    void arm(const stop_token& stop) {
        guard_.arm(stop);
    }

private:
    http_client_response_state& response_;
    http_client_cancellation_guard guard_;
};

}  // namespace ruvia::detail
