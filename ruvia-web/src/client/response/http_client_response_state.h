#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/capability_scope.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_status.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"

namespace ruvia {
#ifdef RUVIA_ENABLE_HTTP2
struct http2_push_request;
#endif
enum class client_abort_reason : std::uint8_t;
class http_io_buffer;
class operation_deadline;
}  // namespace ruvia

namespace ruvia::detail {

// Internal exception carrier inside ruvia-web/src/client/; caught at every
// public tl::expected<..., http_client_failure> or tl::expected<..., std::error_code>
// boundary so no custom client exception escapes public APIs.
class client_failure_exception final : public std::system_error {
public:
    client_failure_exception(std::error_code code, std::string_view message, std::optional<http_status_code> status = std::nullopt, const http_client_connection_info* connection = nullptr, bool request_written = true, std::size_t redirect_hops = 0) :
        std::system_error(code, std::string(message)),
        failure_(code, message, status, connection, request_written, redirect_hops) {}

    explicit client_failure_exception(http_client_failure failure) :
        std::system_error(failure.code(), std::string(failure.message())),
        failure_(std::move(failure)) {}

    [[nodiscard]] const http_client_failure& failure() const& noexcept {
        return failure_;
    }
    [[nodiscard]] http_client_failure take_failure() && noexcept {
        return std::move(failure_);
    }

private:
    http_client_failure failure_;
};

class response_stream_channel;
class client_request_policy;
class http_client_content_decoder;
class http_client_pool;
class http_client_request_storage;
class http_client_response_state;
[[nodiscard]] http_client_response_state& require_response_worker(http_client_response_state* state);
struct http2_client_stream;
struct http3_client_stream;
struct http_client_websocket_handshake;

struct http_client_content_decoder_deleter final {
    void operator()(http_client_content_decoder* decoder) const noexcept;
};

#ifdef RUVIA_ENABLE_HTTP2
struct http_client_push_state;

struct http_client_push_state_deleter final {
    void operator()(http_client_push_state* state) const noexcept;
};
#endif

#ifdef RUVIA_ENABLE_HTTP3
template <typename context_type>
class http3_datagram_queue;

class http_client_in_flight_reservation;

struct http3_datagram_queue_deleter final {
    void operator()(http3_datagram_queue<http_client_in_flight_reservation>* queue) const noexcept;
};
#endif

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
// response fields in the state's head_.headers_.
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
void accept_extended_connect_websocket_response(http_client_websocket_handshake& websocket, http_status_code status, const http_header_block& headers, bool stream_ended, std::string_view error_message);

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

// Domain-less in-flight byte counter for fields resident inside
// http_client_response_state, sharing its single memory_domain_ reference.
class http_client_in_flight_charge final {
public:
    http_client_in_flight_charge() noexcept = default;
    http_client_in_flight_charge(const http_client_in_flight_charge&) = delete;
    http_client_in_flight_charge& operator=(const http_client_in_flight_charge&) = delete;

    [[nodiscard]] std::size_t bytes() const noexcept {
        return bytes_;
    }
    [[nodiscard]] bool try_resize_to(http_client_response_memory_domain& domain, std::size_t target_bytes) noexcept;
    void resize_to(http_client_response_memory_domain& domain, std::size_t target_bytes);
    void shrink_to(http_client_response_memory_domain& domain, std::size_t target_bytes) noexcept;
    void clear(http_client_response_memory_domain& domain) noexcept;

private:
    friend class http_client_in_flight_reservation;
    std::size_t bytes_{0};
};

class http_client_in_flight_reservation final {
public:
    http_client_in_flight_reservation() noexcept = default;
    explicit http_client_in_flight_reservation(http_client_response_memory_domain* domain) noexcept :
        domain_(domain) {}
    ~http_client_in_flight_reservation() {
        clear();
    }
    http_client_in_flight_reservation(const http_client_in_flight_reservation&) = delete;
    http_client_in_flight_reservation& operator=(const http_client_in_flight_reservation&) = delete;
    http_client_in_flight_reservation(http_client_in_flight_reservation&& other) noexcept :
        domain_(std::exchange(other.domain_, nullptr)) {
        charge_.bytes_ = std::exchange(other.charge_.bytes_, 0);
    }
    http_client_in_flight_reservation& operator=(http_client_in_flight_reservation&& other) noexcept {
        if (this != &other) {
            clear();
            domain_ = std::exchange(other.domain_, nullptr);
            charge_.bytes_ = std::exchange(other.charge_.bytes_, 0);
        }
        return *this;
    }

    [[nodiscard]] std::size_t bytes() const noexcept {
        return charge_.bytes();
    }
    [[nodiscard]] bool try_resize_to(std::size_t target_bytes) noexcept {
        return domain_ == nullptr || charge_.try_resize_to(*domain_, target_bytes);
    }
    void resize_to(std::size_t target_bytes) {
        if (domain_ != nullptr) {
            charge_.resize_to(*domain_, target_bytes);
        }
    }
    void shrink_to(std::size_t target_bytes) noexcept {
        if (domain_ != nullptr) {
            charge_.shrink_to(*domain_, target_bytes);
        }
    }
    void clear() noexcept {
        if (domain_ != nullptr) {
            charge_.clear(*domain_);
        }
    }
    void swap(http_client_in_flight_reservation& other) noexcept {
        std::swap(domain_, other.domain_);
        std::swap(charge_.bytes_, other.charge_.bytes_);
    }

private:
    http_client_response_memory_domain* domain_{nullptr};
    http_client_in_flight_charge charge_{};
};

// Heap-allocated optional mode charged to the response memory domain.
template <typename mode_type, typename deleter_type = std::default_delete<mode_type>>
class http_client_charged_box final {
public:
    http_client_charged_box() noexcept = default;
    template <typename... args_type>
    explicit http_client_charged_box(http_client_response_memory_domain& domain, args_type&&... args) :
        reservation_(&domain) {
        reservation_.resize_to(sizeof(mode_type));
        value_.reset(new mode_type(std::forward<args_type>(args)...));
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
    std::unique_ptr<mode_type, deleter_type> value_{};
};

inline std::uint64_t next_nonzero_id(std::uint64_t& value) noexcept {
    if (++value == 0) {
        ++value;
    }
    return value;
}

// Owned by the response memory domain, not by a connection/session arena.
// At most one application chunk is queued; wire drivers borrow it until their
// protocol cursor commits it. Terminal wakeups never free a pending SSL span.
class http_client_output_queue final {
public:
    explicit http_client_output_queue(const worker_ref& worker_value);
    void notify_chunk() noexcept;

    [[nodiscard]] bool chunk_ready() const noexcept {
        return !std::holds_alternative<std::monostate>(chunk_);
    }
    void publish_chunk(outbound_bytes&& bytes);

    // A relay or WebSocket writer must keep its source alive even after stop()
    // until the wire driver releases its last borrow.
    class borrowed_chunk final {
    public:
        borrowed_chunk(http_client_output_queue& output, std::string_view bytes);
        borrowed_chunk(const borrowed_chunk&) = delete;
        borrowed_chunk& operator=(const borrowed_chunk&) = delete;
        ~borrowed_chunk();
        [[nodiscard]] bool pending() const noexcept;

    private:
        http_client_output_queue& output_;
    };

    // Drivers may suspend with this view in a socket write or a flow-control
    // wait. Stopping the queue does not release that borrow.
    class chunk_lease final {
    public:
        explicit chunk_lease(http_client_output_queue& output) noexcept;
        chunk_lease(const chunk_lease&) = delete;
        chunk_lease& operator=(const chunk_lease&) = delete;
        ~chunk_lease();
        [[nodiscard]] std::string_view view() const noexcept;

    private:
        http_client_output_queue& output_;
    };

    void acknowledge_chunk() noexcept;
    void finish() noexcept;
    void stop(client_abort_reason reason = {}) noexcept;
    void retire() noexcept;

    worker_signal* stream_signal_{};
    worker_signal* write_signal_{};
    worker_signal chunk_signal_;
    worker_signal space_;
    stop_source* relay_stop_{};
    bool end_requested_{};
    bool completion_pending_{};
    bool ended_{};
    bool stopped_{};
    client_abort_reason abort_reason_{};
    bool operation_active_{};

private:
    void require_space() const;

    std::variant<std::monostate, outbound_bytes, std::string_view> chunk_;
    bool chunk_in_flight_{};

public:
    capability_scope output_scope_;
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
    static task<void> run_redirect(http_client_response pin);

    capability_scope scope_;
    bool taken_{false};
    bool active_{false};
};

// Optional heavy mode for CONNECT, CONNECT-UDP, HTTP/1.1 Upgrade and WebSocket.
class http_client_tunnel_state final {
public:
    http_client_tunnel_state(http_client_response_state& response, http_client_tunnel_config config, bool udp);
    static void require_write(http_client_response_state& state);
    static bool begin_finish(http_client_response_state& state, http_client_response&);
#ifdef RUVIA_ENABLE_HTTP3
    using http3_datagram_box = http_client_charged_box<http3_datagram_queue<http_client_in_flight_reservation>, http3_datagram_queue_deleter>;
    void bind_native_datagrams() noexcept;
    [[nodiscard]] std::optional<std::string> take_http3_datagram() noexcept;
#endif
    http_client_output_queue output_;
    http_client_tunnel_config config_;
#ifdef RUVIA_ENABLE_HTTP3
    http3_datagram_box http3_datagrams_{};
    bool http3_native_datagrams_{false};
#endif
    bool udp_;
    bool accepted_{};
    bool receive_ended_{};
    std::uint64_t bytes_received_{0};
    std::uint64_t bytes_sent_{0};
    http_tunnel stream_;

private:
    static task<tl::expected<std::optional<std::span<const std::byte>>, std::error_code>> read(void* target, operation_options operation);
    static task<tl::expected<std::optional<std::span<const std::byte>>, std::error_code>> read_pinned(http_client_response pin, operation_options operation);
    static task<tl::expected<void, std::error_code>> write(void* target, outbound_bytes&& bytes, operation_options operation);
    static task<tl::expected<void, std::error_code>> finish(void* target, operation_options operation);
    static void abort(void* target, bool malformed) noexcept;
    static http_tunnel::status_snapshot status(const void* target) noexcept;
#ifdef RUVIA_ENABLE_HTTP3
    static task<tl::expected<std::optional<http_tunnel_input>, std::error_code>> read_datagram(void* target, operation_options operation);
    static task<tl::expected<bool, std::error_code>> write_datagram(void* target, std::string_view bytes, operation_options operation);
#endif
};

// One upload redirect chain may outlive an interrupted response() wait.
// nullptr denotes the original response, which must not own a pin to itself.
struct http_client_upload_redirect final {
    stop_source stop_;
    std::variant<std::monostate, std::nullptr_t, http_client_response, http_client_failure, std::exception_ptr> result_;
};

// Optional heavy mode for streaming request-body uploads.
class http_client_upload_state final {
public:
    http_client_upload_state(const worker_ref& worker_value, http_client_upload_config config);
    http_client_upload_state(worker_ref&&, http_client_upload_config) = delete;
    http_client_upload_state(const worker_ref&&, http_client_upload_config) = delete;

    http_client_output_queue output_;
    http_client_upload_config config_;
    http_header_block trailers_;
    bool abandoned_{};
    std::exception_ptr failure_;
    bool content_released_{};
    http_client_response_handoff response_;
    operation_deadline redirect_deadline_;
    std::unique_ptr<http_client_request> redirect_request_;
    http_client_charged_box<http_client_upload_redirect> redirect_;
};

// A response borrows exactly one live driver. HTTP/1 waits on the exchange's
// space signal; a multiplexed driver owns its own credit and detaches before
// unregistering. An escaped response never keeps a connection or stream alive.
struct http_client_attempt final {
    http_client_attempt() = default;
    explicit http_client_attempt(const worker_ref& worker) :
        flow_(std::in_place_type<worker_signal>, worker) {}
    http_client_attempt(worker_ref&&) = delete;
    http_client_attempt(const worker_ref&&) = delete;

    [[nodiscard]] worker_signal& space_signal() noexcept {
        return std::get<worker_signal>(flow_);
    }

    std::variant<std::monostate, worker_signal
#ifdef RUVIA_ENABLE_HTTP2
        ,
        http2_client_stream*
#endif
#ifdef RUVIA_ENABLE_HTTP3
        ,
        http3_client_stream*
#endif
        >
        flow_;
    http_field_section_budget informational_budget_{};
    std::size_t informational_heap_{0};
    std::size_t informational_delivered_{0};
    stop_source informational_abort_;
#ifdef RUVIA_ENABLE_HTTP3
    std::optional<std::time_t> alt_svc_request_time_{};
    bool suppress_http3_data_{false};
#endif
    bool body_write_complete_{false};
    bool response_started_{false};
};

// Stop requests and explicit response abandonment share the current attempt's
// action. Abandonment remains possible even if the token cannot stop.
class http_client_response_cancellation final {
public:
    http_client_response_cancellation(http_client_response_state& response, function_ref<void() noexcept> cancel) noexcept;
    http_client_response_cancellation(const http_client_response_cancellation&) = delete;
    http_client_response_cancellation& operator=(const http_client_response_cancellation&) = delete;
    ~http_client_response_cancellation();

    void arm(const stop_token& stop);
    void cancel() noexcept;

private:
    http_client_response_state& response_;
    function_ref<void() noexcept> cancel_;
    worker_cancellation_registration registration_;
};

// Lives in the request coroutine or push driver, inside the response pin.
// Each attempt releases its stream, cancellation and lease before re-entry.
struct http_client_exchange_control_state final {
    [[nodiscard]] static http_client_in_flight_reservation reserve(http_client_response_state& response);
    http_client_exchange_control_state(http_client_response_state& response, http_client_in_flight_reservation charge, http_client_request_storage* request) noexcept;
    http_client_exchange_control_state(const http_client_exchange_control_state&) = delete;
    http_client_exchange_control_state& operator=(const http_client_exchange_control_state&) = delete;
    ~http_client_exchange_control_state();

    void prepare_retry();
    void finish_body_write() noexcept;

    http_client_response_state& response_;
    http_client_in_flight_reservation charge_;
    http_client_request_storage* request_;  // null for server push
    stop_token informational_stop_{};
    std::size_t connection_index_{0};
    std::uint64_t connection_serial_{0};
    http_client_response_cancellation* cancellation_{nullptr};
    std::optional<http_client_attempt> attempt_{};
    bool release_mode_{false};
};

// Short fragments stay in the empty string's inline capacity. Once they
// spill, all protocols use the same byte vector as owned DATA and bytes().
class http_client_body_buffer final {
    using byte_storage = std::vector<std::byte>;

public:
    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view view() const&& = delete;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept;
    [[nodiscard]] std::size_t heap_bytes() const noexcept;

    void adopt(byte_storage&& bytes) noexcept;
    void reserve(std::size_t target);
    // The response has already reserved room and charged its capacity.
    void append(std::string_view chunk);
    void erase_prefix(std::size_t count) noexcept;
    void clear_retaining_small(std::size_t retained_bytes) noexcept;
    void discard() noexcept;
    [[nodiscard]] std::string take_string_from(std::size_t offset);
    [[nodiscard]] byte_storage collect(std::string_view prefix, std::size_t offset) &&;
    void swap(http_client_body_buffer& other) noexcept;

private:
    std::variant<std::string, byte_storage> storage_;
};

[[nodiscard]] std::string_view http_gateway_via(http_protocol_version received) noexcept;

struct http_client_forwarded_response final {
    context& context_;
    http_known_method request_method_;
    http_protocol_version protocol_version_;
};

struct http_client_response_output final {
    response_stream_channel& writer_;
    std::optional<http_client_forwarded_response> forwarded_{};
};

// Cohesive response head metadata, field blocks, and their domain-less
// in-flight charges (sharing http_client_response_state::memory_domain_).
struct response_head_state final {
    http_received_status status_{http_status::ok};
    http_known_method request_method_{http_known_method::unknown};
    http_protocol_version protocol_version_{http_protocol_version::http11};
    http_client_response_framing framing_{http_client_response_framing::none};
    std::optional<std::uint64_t> content_length_{};
    std::time_t received_at_{-1};
    http_client_connection_info connection_info_{};
    std::vector<http_client_informational_response> informational_{};
    http_header_block headers_{};
    http_header_block trailers_{};
    http_client_in_flight_charge headers_charge_{};
    http_client_in_flight_charge trailers_charge_{};
    http_client_in_flight_charge informational_charge_{};

    void set_headers(http_client_response_memory_domain& domain, http_header_block&& fields);
    void set_trailers(http_client_response_memory_domain& domain, http_header_block&& fields);
    [[nodiscard]] http_header_block take_headers(http_client_response_memory_domain& domain) noexcept;
    [[nodiscard]] http_header_block take_trailers(http_client_response_memory_domain& domain) noexcept;
    void release_charges(http_client_response_memory_domain& domain) noexcept;
};

// Buffered and delivered slices retain their memory charge independently of
// the connection's DATA credit and of separately owned bytes()/JSON results.
struct response_body_buffer final {
    http_client_body_buffer buffered_{};
    http_client_body_buffer pending_{};
    std::size_t offset_{0};
    std::size_t pending_offset_{0};
    std::uint64_t consumed_bytes_{0};
    std::size_t buffered_limit_{default_max_buffered_body_bytes};
    std::optional<std::size_t> collection_limit_{};
    std::unique_ptr<http_client_content_decoder, http_client_content_decoder_deleter> content_decoder_{};
    http_client_in_flight_charge charge_{};

    [[nodiscard]] std::size_t unread_pending_bytes() const noexcept {
        return pending_.size() - pending_offset_;
    }
    [[nodiscard]] std::string_view buffered_view() const noexcept;
    [[nodiscard]] bool has_available_bytes() const noexcept {
        return offset_ < buffered_.size() || !pending_.empty();
    }
    [[nodiscard]] bool has_pending_decoder_work() const noexcept;
    [[nodiscard]] bool exceeds_limit(std::size_t limit) const noexcept;
    [[nodiscard]] bool collecting() const noexcept;
    [[nodiscard]] bool collecting_wire() const noexcept;
    [[nodiscard]] bool awaiting_space() const noexcept;
    void shrink_charge(http_client_response_memory_domain& domain) noexcept;
    void append_in_flight(http_client_response_memory_domain& domain, std::string_view chunk, std::optional<std::uint64_t> content_length);
    void adopt_pending(http_client_response_memory_domain& domain, std::vector<std::byte>&& owned);
    void recycle(http_client_response_memory_domain& domain, http_client_body_buffer& buffer, http_protocol_version protocol_version) noexcept;
    void discard(http_client_response_memory_domain& domain) noexcept;
};

// Cohesive response lifecycle and transport flags. Addressable flags used as
// cancellation/lane targets stay ordinary booleans; the rest pack into one byte.
struct response_lifecycle_flags final {
    bool abandoned_{false};
    bool body_operation_active_{false};
    // A multiplexed callback can still be unwinding after its stream detaches.
    bool informational_active_{false};
    bool request_written_ : 1 {false};
    bool pool_closed_ : 1 {false};
    bool head_ready_ : 1 {false};
    bool complete_ : 1 {false};
    bool body_decoded_ : 1 {false};
    bool taken_headers_no_transform_ : 1 {false};
    bool informational_failed_ : 1 {false};

    void mark_pool_closed() noexcept {
        if (!complete_) {
            pool_closed_ = true;
            complete_ = true;
        }
    }
};

// The consumer and its cold operations pin this address. Only modes with a
// separate public handle need extra storage; the exchange is a scoped borrow.
class http_client_response_state final {
    friend struct http_client_exchange_control_state;
    using mode_variant = std::variant<
        std::monostate,
        http_client_charged_box<http_client_tunnel_state>,
        http_client_charged_box<http_client_upload_state>
#ifdef RUVIA_ENABLE_HTTP2
        ,
        http_client_charged_box<http_client_push_state, http_client_push_state_deleter>
#endif
        >;
    mode_variant mode_;
    http_client_exchange_control_state* exchange_{};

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
    [[noreturn]] void rethrow_stored_failure(const std::exception_ptr& failure) const;
    [[nodiscard]] const http_client_connection_info* bound_connection_info() const noexcept {
        return head_.connection_info_.id_ != 0 ? &head_.connection_info_ : nullptr;
    }
    [[nodiscard]] http_client_failure make_response_failure(std::error_code code, std::string_view message, std::optional<http_status_code> status = std::nullopt, std::vector<validation_issue> issues = {}) const;
    [[nodiscard]] client_failure_exception make_response_error(std::error_code code, std::string_view message, std::optional<http_status_code> status = std::nullopt) const;
    [[nodiscard]] bool read_interrupted() const noexcept {
        return read_operation_ != nullptr && read_operation_->interrupted();
    }
    void throw_if_read_interrupted() const;
    void throw_if_tunnel_aborted() const;
    void throw_if_output_interrupted() const;
    [[noreturn]] void throw_output_stopped() const;
    [[nodiscard]] operation_options downstream_step(const operation_steps& steps) const;
    [[noreturn]] void rethrow_downstream_failure(const operation_steps& steps) const;
    void discard_response_body() noexcept;
    void discard_failed_encoded_response() noexcept;
    [[nodiscard]] task<void> dispatch_informational(const operation_deadline& timeout);

    [[nodiscard]] http_client_exchange_control_state* exchange_control() noexcept {
        return exchange_;
    }
    [[nodiscard]] const http_client_exchange_control_state* exchange_control() const noexcept {
        return exchange_;
    }
    [[nodiscard]] bool uses_http1() const noexcept {
        return exchange_ && exchange_->attempt_ && std::holds_alternative<worker_signal>(exchange_->attempt_->flow_);
    }
    template <typename stream_type>
    [[nodiscard]] stream_type* bound_stream() const noexcept {
        if (!exchange_ || !exchange_->attempt_) {
            return nullptr;
        }
        const auto* binding = std::get_if<stream_type*>(&exchange_->attempt_->flow_);
        return binding ? *binding : nullptr;
    }
    template <typename visitor_type>
    bool visit_stream(visitor_type&& visit) const {
        if (!exchange_ || !exchange_->attempt_) {
            return false;
        }
        return std::visit([&visit](const auto& binding) {
            if constexpr (std::is_pointer_v<std::remove_cvref_t<decltype(binding)>>) {
                visit(*binding);
                return true;
            } else {
                return false;
            }
        }, exchange_->attempt_->flow_);
    }
    void release_response_credit() noexcept;
    // Only a registered protocol driver can access its live attempt.
    [[nodiscard]] http_client_attempt& attempt() noexcept {
        return *exchange_->attempt_;
    }

    // Once the public mode owner retires, only the driver may still borrow
    // its queues. Neither owner is needed to read a handed-off response.
    void release_mode() noexcept;
    [[nodiscard]] http_client_tunnel_state& emplace_tunnel_mode(http_client_tunnel_config config, bool udp);
    [[nodiscard]] http_client_upload_state& emplace_upload_mode(http_client_upload_config config);
#ifdef RUVIA_ENABLE_HTTP2
    [[nodiscard]] http_client_push_state& emplace_push_mode(http2_push_request&& request);
    [[nodiscard]] http_client_push_state* push() noexcept {
        return mode_ptr<http_client_push_state, http_client_push_state_deleter>();
    }
    [[nodiscard]] const http_client_push_state* push() const noexcept {
        return mode_ptr<http_client_push_state, http_client_push_state_deleter>();
    }
#endif

    [[nodiscard]] bool has_informational_callback() const noexcept;
    [[nodiscard]] bool informational_active() const noexcept {
        return flags_.informational_active_;
    }
    void request_informational_stop() noexcept;

    [[nodiscard]] static constexpr std::size_t saturating_mul(std::size_t left, std::size_t right) noexcept {
        return right != 0 && left > (std::numeric_limits<std::size_t>::max)() / right ? (std::numeric_limits<std::size_t>::max)() : left * right;
    }

    void shrink_body_in_flight() noexcept {
        body_.shrink_charge(memory_domain_);
    }
    void append_in_flight_body(std::string_view chunk) {
        body_.append_in_flight(memory_domain_, chunk, head_.content_length_);
    }
    void set_headers(http_header_block&& fields) {
        head_.set_headers(memory_domain_, std::move(fields));
    }
    void set_trailers(http_header_block&& fields) {
        head_.set_trailers(memory_domain_, std::move(fields));
    }
#ifdef RUVIA_ENABLE_HTTP3
    void note_alt_svc_request_start() noexcept;
#endif
    void recycle_body_buffer(http_client_body_buffer& buffer) noexcept;
    void release_consumed_body_prefix();
    [[nodiscard]] std::string_view buffered_body() const noexcept;
    void promote_pending_body(std::optional<std::size_t> collection_limit = std::nullopt);
    [[nodiscard]] bool has_available_body_bytes() const noexcept {
        return body_.has_available_bytes();
    }
    // Promotes pending wire bytes and drains all unread buffered bytes into
    // `target` (used by WebSocket tunnel consumers). Returns true when bytes
    // were appended.
    [[nodiscard]] bool drain_available(http_io_buffer& target);
    [[nodiscard]] bool has_pending_decoder_work() const noexcept;
    void finish_decoder_at_eof();
    [[nodiscard]] std::size_t unread_pending_bytes() const noexcept {
        return body_.unread_pending_bytes();
    }
    [[nodiscard]] bool exceeds_body_limit(std::size_t limit) const noexcept {
        return body_.exceeds_limit(limit);
    }
    [[nodiscard]] bool collecting_body() const noexcept {
        return body_.collecting();
    }
    [[nodiscard]] bool collecting_wire_body() const noexcept {
        return body_.collecting_wire();
    }
    [[nodiscard]] bool awaiting_body_space() const noexcept {
        return body_.awaiting_space();
    }
    [[nodiscard]] bool awaiting_body_delivery() const noexcept;
    [[nodiscard]] bool admit_body_bytes(std::size_t count);
    [[nodiscard]] bool append_received_body(std::string_view chunk);
    [[nodiscard]] bool append_received_data_event(http_stream_data_event& event);

    void retain_informational(http_client_response_head&& received, std::optional<http_client_request_content_signal> request_content_signal);

    [[nodiscard]] http_client_upload_state* upload() noexcept {
        return mode_ptr<http_client_upload_state>();
    }
    [[nodiscard]] const http_client_upload_state* upload() const noexcept {
        return mode_ptr<http_client_upload_state>();
    }
    [[nodiscard]] http_client_tunnel_state* tunnel() noexcept {
        return mode_ptr<http_client_tunnel_state>();
    }
    [[nodiscard]] const http_client_tunnel_state* tunnel() const noexcept {
        return mode_ptr<http_client_tunnel_state>();
    }
    [[nodiscard]] http_client_tunnel_state* accepted_tunnel() noexcept {
        return find_accepted_tunnel();
    }
    [[nodiscard]] const http_client_tunnel_state* accepted_tunnel() const noexcept {
        return find_accepted_tunnel();
    }
    [[nodiscard]] bool has_output() const noexcept {
        return tunnel() != nullptr || upload() != nullptr;
    }
    [[nodiscard]] http_client_output_queue* output() noexcept {
        return find_output();
    }
    [[nodiscard]] const http_client_output_queue* output() const noexcept {
        return find_output();
    }
    [[nodiscard]] bool tunnel_receive_ended() const noexcept {
        const auto* value = tunnel();
        return value && value->accepted_ && value->receive_ended_;
    }
    [[nodiscard]] bool receive_complete() const noexcept {
        return flags_.complete_ || tunnel_receive_ended();
    }
    [[nodiscard]] http_client_response_memory_domain& memory_domain() noexcept {
        return memory_domain_;
    }

    worker_signal head_signal_;
    worker_signal body_signal_;
    http_client_pool* pool_{nullptr};
    response_head_state head_{};
    response_body_buffer body_{};
    std::exception_ptr failure_;
    std::size_t references_{1};
    std::size_t redirect_hops_{};
    const operation_abort_guard* read_operation_{};
    const operation_abort_guard* output_operation_{};
    response_lifecycle_flags flags_{};
    // Declared after every field a body coroutine borrows, so the operation
    // scope closes while they are alive.
    capability_scope body_operation_scope_;

private:
    template <typename mode_type, typename deleter_type = std::default_delete<mode_type>>
    [[nodiscard]] mode_type* mode_ptr() const noexcept {
        const auto* box = std::get_if<http_client_charged_box<mode_type, deleter_type>>(&mode_);
        return box != nullptr ? box->get() : nullptr;
    }
    [[nodiscard]] http_client_tunnel_state* find_accepted_tunnel() const noexcept {
        auto* value = mode_ptr<http_client_tunnel_state>();
        return value && value->accepted_ ? value : nullptr;
    }
    [[nodiscard]] http_client_output_queue* find_output() const noexcept {
        if (auto* value = mode_ptr<http_client_tunnel_state>()) {
            return &value->output_;
        }
        auto* value = mode_ptr<http_client_upload_state>();
        return value ? &value->output_ : nullptr;
    }
    void detach_transport_bindings() noexcept;

    http_client_response_memory_domain& memory_domain_;
    http_client_response_state* previous_memory_state_{};
    http_client_response_state* next_memory_state_{};

    friend class http_client_response_memory_domain;
};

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
    void interrupt() noexcept;

    http_client_response_state& state_;
    http_client_operation_lane lane_;
    operation_abort_guard interrupt_;
};

}  // namespace ruvia::detail
