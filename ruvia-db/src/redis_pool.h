#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

struct redisReader;

#include <asio/fwd.hpp>
#include <asio/io_context.hpp>
#include <asio/ssl/context.hpp>

#include "config_validation.h"
#include "redis_codec.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/client_tcp_transport.h"
#include "ruvia/client_tls.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/function_ref.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_orm.h"
#include "ruvia/server_observation.h"
#include "ruvia/slot_pool.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"

namespace ruvia::detail {

inline void validate_redis_config(const redis_config& config) {
    validate_client_tls_config(config.tls_);
    validate_client_origin_host(config.host_, "redis host must not be empty", "redis host is invalid");
    detail::ensure_non_zero_port(config.port_.value(), "redis port must not be zero");
    detail::ensure_positive_size(config.pool_size_per_worker_.value(), "redis pool size must be greater than zero");
    detail::ensure_positive_size(config.blocking_pool_size_per_worker_.value(), "redis blocking pool size must be greater than zero");
    detail::ensure_positive_optional_durations("configured redis timeouts must be greater than zero", config.connect_timeout_, config.command_timeout_, config.acquire_timeout_);
    detail::ensure_positive_size(config.max_array_depth_.value(), "redis max array depth must be greater than zero");
    const std::optional<std::size_t> max_reply_bytes = config.max_reply_bytes_ ? std::optional<std::size_t>(config.max_reply_bytes_->value()) : std::nullopt;
    detail::ensure_positive_optional_size(max_reply_bytes, "configured redis reply byte limit must be greater than zero");
    validate_client_tcp_config(config.tcp_);
    detail::ensure_positive_optional_duration(config.subscription_ping_interval_, "redis subscription ping interval must be greater than zero");
    if (config.protocol_version_.has_value() && *config.protocol_version_ != redis_protocol_version::resp2 && *config.protocol_version_ != redis_protocol_version::resp3) {
        throw std::invalid_argument("redis protocol version is invalid");
    }
}

// Owning runtime form of the ordinary public redis_config value.
struct redis_config_storage final {
    redis_config_storage(const redis_config& source_value) :
        redis_config_storage(validated_config_tag_type{}, validate(source_value)) {}

    std::string host_;
    std::uint16_t port_;
    std::string username_;
    std::string password_;
    client_tls_config_storage tls_;
    std::uint32_t database_;
    std::size_t pool_size_per_worker_;
    std::size_t blocking_pool_size_per_worker_;
    std::optional<timeout_duration> connect_timeout_;
    std::optional<timeout_duration> command_timeout_;
    std::optional<timeout_duration> acquire_timeout_;
    std::optional<std::size_t> max_reply_bytes_;
    std::size_t max_array_depth_;
    client_tcp_config tcp_;
    std::optional<timeout_duration> subscription_ping_interval_;
    std::optional<redis_protocol_version> protocol_version_;

private:
    struct validated_config_tag_type final {};

    [[nodiscard]] static const redis_config& validate(const redis_config& source_value) {
        validate_redis_config(source_value);
        return source_value;
    }

    redis_config_storage(validated_config_tag_type, const redis_config& source_value) :
        host_(source_value.host_),
        port_(source_value.port_.value()),
        username_(source_value.username_),
        password_(source_value.password_),
        tls_(source_value.tls_),
        database_(source_value.database_),
        pool_size_per_worker_(source_value.pool_size_per_worker_.value()),
        blocking_pool_size_per_worker_(source_value.blocking_pool_size_per_worker_.value()),
        connect_timeout_(source_value.connect_timeout_),
        command_timeout_(source_value.command_timeout_),
        acquire_timeout_(source_value.acquire_timeout_),
        max_reply_bytes_(source_value.max_reply_bytes_ ? std::optional<std::size_t>(source_value.max_reply_bytes_->value()) : std::nullopt),
        max_array_depth_(source_value.max_array_depth_.value()),
        tcp_(source_value.tcp_),
        subscription_ping_interval_(source_value.subscription_ping_interval_),
        protocol_version_(source_value.protocol_version_) {}
};

using redis_definition_type = named_capability_definition<redis_config_storage>;

struct redis_reader_deleter final {
    void operator()(redisReader* reader) const noexcept;
};

inline constexpr std::size_t redis_read_buffer_bytes = 8192;
// Serialized request capacity retained after a write's transport borrow ends.
// Larger buffers are released, including on failure.
inline constexpr std::size_t redis_retained_write_buffer_bytes = std::size_t{64} * 1024;

// A credential request (AUTH) is wiped from the write buffer once written, so
// the retained buffer never holds a password after the write completes.
enum class redis_request_content : bool { ordinary,
    credential };

// One Redis connection: the shared outbound transport plus the RESP request
// and reply buffers. Pool slots and subscriptions each own one. Address-stable:
// the transport's pending I/O and timers and the reader's object functions
// borrow it. The owner serializes requests into write_buffer(), sends them
// with write_request() and reads replies one at a time; a subscription keeps
// reading pushed replies without writing.
//
// Every failed transport result is mapped to redis_error here. An owner
// abort (cancelled or closing) is recorded on the transport and checked
// after each wait, so cancellation and shutdown never surface as I/O errors;
// an aborted result without an owner reason is an expired deadline.
class redis_connection final {
public:
    redis_connection(asio::io_context& io_context, asio::ssl::context& tls_context, const worker_ref& worker_value, const redis_config_storage& config, client_wire_counters& counters);
    redis_connection(asio::io_context&, asio::ssl::context&, worker_ref&&, const redis_config_storage&, client_wire_counters&) = delete;
    redis_connection(asio::io_context&, asio::ssl::context&, const worker_ref&&, const redis_config_storage&, client_wire_counters&) = delete;
    redis_connection(asio::io_context&, asio::ssl::context&, const worker_ref&, redis_config_storage&&, client_wire_counters&) = delete;
    redis_connection(asio::io_context&, asio::ssl::context&, const worker_ref&, const redis_config_storage&&, client_wire_counters&) = delete;
    ~redis_connection();

    redis_connection(const redis_connection&) = delete;
    redis_connection& operator=(const redis_connection&) = delete;

    class request_buffer_guard final {
    public:
        request_buffer_guard(std::string& buffer, redis_request_content content) noexcept :
            buffer_(buffer),
            content_(content) {}
        request_buffer_guard(const request_buffer_guard&) = delete;
        request_buffer_guard& operator=(const request_buffer_guard&) = delete;
        ~request_buffer_guard() noexcept;

    private:
        std::string& buffer_;
        redis_request_content content_;
    };

    [[nodiscard]] bool connected() const noexcept {
        return connected_;
    }
    [[nodiscard]] bool reply_in_progress() const noexcept {
        return reply_in_progress_;
    }
    void detach_direct_sink() noexcept {
        if (reply_builder_.has_value()) {
            reply_builder_->detach_direct_sink();
        }
    }
    [[nodiscard]] bool reusable_idle() noexcept;
    void retain_dns_during_shutdown() noexcept {
        transport_.retain_dns_during_shutdown();
    }

    // Connects when closed. A connected connection whose peer closed it or
    // sent unsolicited bytes would desynchronize the next reply, so it is
    // replaced. The optional operation deadline bounds establishment together
    // with connect_timeout; AUTH, HELLO and SELECT replies also honor command_timeout.
    task<void> connect(const operation_deadline* operation_timeout_value, std::optional<timeout_duration> command_timeout);
    // Serialized request storage: append RESP commands, then write_request().
    [[nodiscard]] std::string& write_buffer() noexcept {
        return write_buffer_;
    }
    [[nodiscard]] task<client_transport_result> start_transport_write(const operation_deadline& timeout) {
        return transport_.write(write_buffer_, timeout);
    }
    void finish_transport_write(const client_transport_result& written) const;
    // Sends and releases an ordinary serialized request.
    task<void> write_request(const operation_deadline& timeout);
    // Consumes one already-buffered complete reply without suspending, or
    // returns std::nullopt when more socket bytes are needed.
    [[nodiscard]] std::optional<redis_value> try_read_buffered_reply();
    // Reads one complete reply directly into `sink` without allocating a
    // redis_value tree. Returns true when a full reply was consumed; captures
    // per-reply sink/command errors into `sink_failure` while leaving the wire synced.
    [[nodiscard]] bool try_read_buffered_reply_direct(redis_direct_sink* sink, std::exception_ptr& sink_failure);
    // Reads one complete reply into owned nodes. Throws
    // redis_error(io_error) when the connection is or becomes closed. A
    // non-null `input_time` receives the time of every socket read that
    // delivered bytes, so a subscription's idle clock restarts on partial
    // replies too.
    task<redis_value> read_reply(const operation_deadline& timeout, std::chrono::steady_clock::time_point* input_time = nullptr);
    task<void> read_reply_direct(redis_direct_sink* sink, const operation_deadline& timeout, std::exception_ptr& sink_failure);

    void close() noexcept;
    // Cancellation/shutdown: records the reason so a resolve completing after
    // this point starts no connect or handshake, then closes the connection.
    void abort(client_abort_reason reason) noexcept;
    // Throws the redis_error of a recorded owner abort (cancelled or closing).
    void throw_if_aborted() const;

private:
    void ensure_reader();
    [[nodiscard]] bool step_buffered_reply(bool direct_mode, redis_direct_sink* sink, std::optional<redis_value>* value_out, std::exception_ptr* sink_failure);
    task<void> read_reply_until_complete(bool direct_mode, redis_direct_sink* sink, const operation_deadline& timeout, std::chrono::steady_clock::time_point* input_time, std::optional<redis_value>* value_out, std::exception_ptr* sink_failure);
    // Runs a connection-setup command (AUTH, SELECT), requiring its OK reply.
    task<void> exchange_control_command(std::span<const std::string_view> args, operation_deadline deadline, redis_request_content content);
    // Runs HELLO <2|3>, accepting a RESP3 map or RESP2 array reply.
    task<void> exchange_hello_command(redis_protocol_version version, operation_deadline deadline);

    const redis_config_storage& config_;
    client_tcp_transport transport_;
    std::string write_buffer_;
    std::array<char, redis_read_buffer_bytes> read_buffer_;
    // The reader borrows the builder and callback table, including at destruction.
    std::optional<redis_reply_builder> reply_builder_;
    std::unique_ptr<redisReader, redis_reader_deleter> reader_;
    std::size_t reply_bytes_{0};
    bool reply_in_progress_{false};
    bool connected_{false};
};

using redis_request_wire = std::variant<std::string, borrowed_text>;

class redis_pool final {
public:
    static constexpr std::size_t pipeline_depth = 32;

    // `tls_context` is borrowed from the owning runtime and shared by every
    // pool of the alias; it is configured only when TLS is enabled.
    redis_pool(asio::io_context& io_context, const redis_config_storage& config, asio::ssl::context& tls_context, std::optional<timeout_duration> command_timeout, std::size_t pool_size, const worker_ref& worker_value, bool allow_sharing = false);
    redis_pool(asio::io_context&, redis_config_storage&&, asio::ssl::context&, std::optional<timeout_duration>, std::size_t, const worker_ref&, bool = false) = delete;
    redis_pool(asio::io_context&, const redis_config_storage&&, asio::ssl::context&, std::optional<timeout_duration>, std::size_t, const worker_ref&, bool = false) = delete;
    redis_pool(asio::io_context&, const redis_config_storage&, asio::ssl::context&, std::optional<timeout_duration>, std::size_t, worker_ref&&, bool = false) = delete;
    redis_pool(asio::io_context&, const redis_config_storage&, asio::ssl::context&, std::optional<timeout_duration>, std::size_t, const worker_ref&&, bool = false) = delete;
    ~redis_pool();

    redis_pool(const redis_pool&) = delete;
    redis_pool& operator=(const redis_pool&) = delete;

    task<void> connect(operation_options options = {});
    void retain_dns_during_shutdown() noexcept;
    void close_now() noexcept;
    task<void> join();
    // `reply_timeout` starts when the command is written, so a server-side
    // block window is not consumed by slot acquisition or a lazy connect.
    // `io_metrics` is the request's counter block, or null outside a request.
    template <typename result_type, typename source_type, typename decoder_type>
    [[nodiscard]] task<result_type> execute_decoded(source_type source, decoder_type decoder, operation_options options = {}, std::optional<timeout_duration> reply_timeout = std::nullopt, request_io_metrics* io_metrics = nullptr);
    task<redis_value> execute(redis_owned_command command, operation_options options = {}, std::optional<timeout_duration> reply_timeout = std::nullopt, request_io_metrics* io_metrics = nullptr);
    task<redis_value> execute(std::vector<std::string> args, operation_options options = {}, std::optional<timeout_duration> reply_timeout = std::nullopt, request_io_metrics* io_metrics = nullptr);
    // A borrowed command must stay alive and unchanged until this task
    // completes. Only pool-owned buffers are passed to transport writes.
    task<redis_value> execute_wire(redis_request_wire wire, const operation_deadline& deadline, stop_token stop, std::optional<timeout_duration> reply_timeout = std::nullopt);
    task<void> execute_direct(redis_owned_command command, redis_direct_sink& sink, operation_options options, request_io_metrics* io_metrics);
    task<bool> execute_watched_transaction(redis_owned_command watch_command, function_ref<task<void>(redis_watched_transaction&)> callback, operation_options options, request_io_metrics* io_metrics);
    task<std::vector<redis_value>> execute_pipeline(std::vector<redis_owned_command> commands, operation_options options, request_io_metrics* io_metrics, redis_batch_mode mode);
    static void prepare_write_buffer(std::string& write_buffer, redis_owned_command& source);

    void cancel_operation_by_id(std::uint64_t cancellation_id) noexcept;

private:
    enum class shared_phase : std::uint8_t {
        admitting,
        parked,
        in_flight,
        settled,
    };
    enum class shared_event : std::uint8_t {
        none,
        admitted,
        completed,
        failed,
        acquire_timed_out,
        command_timed_out,
        cancelled,
        closing,
    };
    enum class shared_join_role : std::uint8_t {
        new_slot,
        existing_group,
    };
    enum class shared_write_start : std::uint8_t {
        immediate,
        scheduled,
    };

    struct shared_member;
    struct shared_slot_group;
    class exclusive_wait;
    class exclusive_acquire;

    // Borrows inline bytes from the caller's frame, or transfers heap storage.
    [[nodiscard]] static redis_request_wire wire_for_send(redis_owned_command& source) noexcept;
    [[nodiscard]] static redis_request_wire wire_for_send(std::vector<std::string>& source);

    friend class redis_watched_session;

    task<redis_value> execute_exclusive_wire(redis_request_wire wire, operation_deadline operation_timeout_value, std::optional<timeout_duration> reply_timeout, stop_token stop_token_value);
    task<void> execute_exclusive_direct(redis_request_wire wire, redis_direct_sink& sink, operation_deadline operation_timeout_value, stop_token stop_token_value);
    task<redis_value> execute_shared_wire(redis_request_wire wire, operation_deadline operation_timeout_value, stop_token stop_token_value);
    task<void> execute_shared_direct(redis_request_wire wire, redis_direct_sink& sink, operation_deadline operation_timeout_value, stop_token stop_token_value);

    [[nodiscard]] std::uint64_t next_arrival() noexcept {
        return ++arrivals_;
    }
    [[nodiscard]] std::optional<std::uint64_t> oldest_exclusive_arrival() const noexcept;
    [[nodiscard]] bool may_share(std::uint64_t arrival) const noexcept;
    [[nodiscard]] std::optional<std::size_t> roomiest_shared_slot() const noexcept;
    [[nodiscard]] bool admit_shared_member(shared_member& member);
    void join_shared_slot(shared_member& member, std::size_t slot, shared_join_role role);
    void park_shared_member(shared_member& member, const operation_deadline& admission_deadline);
    void unpark_shared_member(shared_member& member) noexcept;
    bool try_join_parked_member(shared_member& member, std::size_t slot, shared_join_role role) noexcept;
    [[nodiscard]] shared_member* next_waiter() noexcept;
    void dispatch_shareable() noexcept;
    void release_slot(std::size_t slot) noexcept;
    void settle_shared_member(shared_member& member, shared_event event) noexcept;
    void unlink_shared_member(shared_member& member) noexcept;
    void abandon_shared_member(shared_member& member, client_abort_reason abort_if_empty) noexcept;
    void retire_shared_member(shared_member& member) noexcept;
    void fail_shared_group(std::size_t slot, const std::exception_ptr& failure) noexcept;
    task<void> flush_shared_writes(std::size_t slot, shared_write_start start);
    task<void> run_shared_slot(std::size_t slot);

    // Every deadline belongs to a connection's transport; the slot pool only
    // leases slots and routes cancellation.
    struct slot_policy final {
        using owner_type = redis_pool;
        enum class deadline_kind_type : std::uint8_t { none };

        [[noreturn]] static void throw_acquire_failure(const redis_pool& pool, wait_status status);
        [[noreturn]] static void throw_aborted(const redis_pool& pool, pool_slot_abort_reason reason);
        static void expire_slot(redis_pool&, std::size_t, deadline_kind_type) noexcept {}
        static void cancel_slot(redis_pool& pool, std::size_t slot) noexcept;
    };
    using slot_pool_type = slot_pool<slot_policy>;
    using connection_owner_type = std::unique_ptr<redis_connection>;
    using shared_cancellation_target_type = worker_cancellation_target<redis_pool>;

    const redis_config_storage& config_;
    std::optional<timeout_duration> command_timeout_;
    bool allow_sharing_{false};
    bool joined_{false};
    client_wire_counters wire_counters_;
    slot_pool_type slots_;
    // Declared after the slot pool, whose worker every transport borrows.
    std::vector<connection_owner_type> connections_;
    std::vector<std::unique_ptr<shared_slot_group>> shared_groups_;
    std::uint64_t arrivals_{0};
    intrusive_waiter_fifo<exclusive_wait> exclusive_waits_;
    shared_member* parked_head_{nullptr};
    shared_member* parked_tail_{nullptr};
    shared_member* shared_members_{nullptr};
    std::shared_ptr<shared_cancellation_target_type> shared_cancellation_target_;
    task_scope io_tasks_;
};

template <typename result_type, typename source_type, typename decoder_type>
task<result_type> redis_pool::execute_decoded(source_type source, decoder_type decoder, operation_options options, std::optional<timeout_duration> reply_timeout, request_io_metrics* io_metrics) {
    scoped_request_io_timer timer(io_metrics, "redis");
    const operation_deadline deadline(options.timeout_);
    redis_value reply = co_await execute_wire(wire_for_send(source), deadline, std::move(options.stop_token_), reply_timeout);
    if constexpr (std::is_void_v<result_type>) {
        decoder(std::move(reply));
    } else {
        co_return decoder(std::move(reply));
    }
}

class redis_subscription_set;

// The connection behind one redis_subscription. Address-stable and
// worker-affine; the set links every live connection so shutdown and the
// subscription's stop token can abort it, and the connection unlinks itself
// when destroyed. Closing is terminal: a failed, aborted or cancelled
// connection never reconnects.
//
// While read() waits, subscription_ping_interval drives an idle probe: an
// interval without input sends PING unless a request written since the last
// input still awaits its reply, and a further interval without input closes
// the connection with reason timeout. The probe timer and every PING write
// belong to the read that started them and end before it returns.
class redis_subscription_connection final {
public:
    redis_subscription_connection(redis_subscription_set& owner, operation_options options);
    ~redis_subscription_connection();

    redis_subscription_connection(const redis_subscription_connection&) = delete;
    redis_subscription_connection& operator=(const redis_subscription_connection&) = delete;

    // Writes one subscription command, connecting first when needed. The
    // write is bound by the operation timeout and command_timeout, and waits
    // for a PING write of the idle probe that holds the transport's write lane.
    task<void> send(redis_owned_command command, bool subscribes);
    // Reads the next pushed reply, consuming PING replies. Views of the
    // returned event borrow current_reply_ until the next read() releases it.
    // `operation` tightens the read deadline; its stop request closes the
    // connection and fails this read with cancelled.
    task<std::optional<redis_pubsub_event>> read(operation_options operation);
    void abort(client_abort_reason reason) noexcept;

    [[nodiscard]] const worker_ref& worker() const noexcept;
    [[nodiscard]] operation_scope& scope() noexcept {
        return scope_;
    }
    [[nodiscard]] bool has_active_operations() const noexcept {
        return read_active_ || write_active_;
    }

private:
    friend class redis_subscription_set;

    using clock_type = std::chrono::steady_clock;

    void throw_if_closed() const;
    void fail() noexcept;
    [[nodiscard]] bool accept_reply(redis_value&& reply);
    // Idle probe of one read(); `ping_writes` is that read's scope and
    // `read_timeout` its overall deadline, both borrowed until
    // end_idle_probe().
    void begin_idle_probe(task_scope& ping_writes, const operation_deadline& read_timeout) noexcept;
    void end_idle_probe() noexcept;
    void arm_idle_probe(clock_type::time_point deadline) noexcept;
    void idle_probe_expired() noexcept;
    // Records the exception being handled for the read, then closes.
    void fail_idle_probe() noexcept;
    // Bounded by `timeout`: one interval, capped by the joining read's deadline.
    task<void> write_ping(operation_deadline timeout);
    static void cancel_read(void* connection) noexcept;

    redis_subscription_set& owner_;
    operation_options options_;
    redis_connection connection_;
    redis_value current_reply_;
    redis_subscription_connection* previous_{nullptr};
    redis_subscription_connection* next_{nullptr};
    std::uint64_t cancellation_id_{0};
    bool read_active_{false};
    bool write_active_{false};
    // A SUBSCRIBE or PSUBSCRIBE command has finished writing.
    bool subscription_written_{false};
    bool closed_{false};
    // A PING write holds the transport's write lane; send() waits on
    // ping_written_ until it ends.
    bool ping_writing_{false};
    // PING replies still owed by the server, consumed by read() in wire order.
    std::size_t pending_pings_{0};
    // The read()'s scope its PING writes join and that read's deadline; null
    // while no read waits.
    task_scope* ping_writes_{nullptr};
    const operation_deadline* read_timeout_{nullptr};
    // Idle clock: the latest received bytes, the start of the waiting read,
    // the latest request written (a command or PING whose reply is owed when
    // it is newer than the input) and the start of the current probe.
    clock_type::time_point last_input_{};
    clock_type::time_point read_started_{};
    clock_type::time_point last_request_{};
    std::optional<clock_type::time_point> probe_started_{};
    // An internal probe failure no caller observed yet; the waiting read
    // rethrows it.
    std::exception_ptr probe_failure_{};
    worker_signal ping_written_;
    // Why the connection closed: none for a failed operation, timeout for an
    // unanswered idle probe.
    client_abort_reason closed_reason_{client_abort_reason::none};
    // Armed only while a read() waits and cancelled before it returns; its
    // completion addresses this connection.
    worker_timer_registration idle_probe_timer_;
    // Routes the stop request of the waiting read().
    operation_interrupt_source read_stops_;
    // Owned scope for cold tasks of this subscription so destroying the
    // subscription discards unstarted cold frames before connection teardown.
    operation_scope scope_;
    // Declared last: it is armed with the stop token once the connection is
    // linked and is released before any other member is destroyed.
    worker_cancellation_registration<worker_cancellation_target<redis_subscription_set>> cancellation_;
};

// The live Pub/Sub connections of one alias on one worker. Owned by
// redis_client_runtime next to the command pools; close_now() aborts every
// connection, and each connection is joined by the scope that owns its
// redis_subscription. Destroying the set with live connections terminates.
class redis_subscription_set final {
public:
    redis_subscription_set(asio::io_context& io_context, asio::ssl::context& tls_context, const redis_config_storage& config, const worker_ref& worker_value);
    redis_subscription_set(asio::io_context&, asio::ssl::context&, const redis_config_storage&, worker_ref&&) = delete;
    redis_subscription_set(asio::io_context&, asio::ssl::context&, const redis_config_storage&, const worker_ref&&) = delete;
    redis_subscription_set(asio::io_context&, asio::ssl::context&, redis_config_storage&&, const worker_ref&) = delete;
    redis_subscription_set(asio::io_context&, asio::ssl::context&, const redis_config_storage&&, const worker_ref&) = delete;
    ~redis_subscription_set();

    redis_subscription_set(const redis_subscription_set&) = delete;
    redis_subscription_set& operator=(const redis_subscription_set&) = delete;

    using connection_owner_type = std::unique_ptr<redis_subscription_connection>;

    // A closed set opens connections that are already closing, so a late
    // subscription observes shutdown instead of connecting.
    [[nodiscard]] connection_owner_type open(operation_options options);
    void close_now() noexcept;
    [[nodiscard]] task<void> join();

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    // worker_cancellation_target hook; runs on the worker.
    void cancel_operation_by_id(std::uint64_t cancellation_id) noexcept;

private:
    friend class redis_subscription_connection;

    void link(redis_subscription_connection& connection) noexcept;
    void unlink(redis_subscription_connection& connection) noexcept;
    [[nodiscard]] bool has_in_flight_operations() const noexcept;

    asio::io_context& io_context_;
    asio::ssl::context& tls_context_;
    const redis_config_storage& config_;
    worker_ref worker_;
    client_wire_counters wire_counters_;
    worker_signal idle_;
    std::shared_ptr<worker_cancellation_target<redis_subscription_set>> cancellation_target_;
    redis_subscription_connection* head_{nullptr};
    bool closing_{false};
};

// The single backend owner used by standalone clients and application registrations.
// Both pools and the Pub/Sub connections borrow this stable owner's normalized
// configuration, TLS context and worker.
class redis_client_runtime final {
public:
    redis_client_runtime(asio::io_context& io_context, const worker_ref& worker_value, redis_config_storage config);
    redis_client_runtime(asio::io_context&, worker_ref&&, redis_config_storage) = delete;
    ~redis_client_runtime();

    redis_client_runtime(const redis_client_runtime&) = delete;
    redis_client_runtime& operator=(const redis_client_runtime&) = delete;

    [[nodiscard]] task<void> connect(operation_options options = {});
    void close_now() noexcept;
    [[nodiscard]] task<void> join();
    // An application-registry handle; `io_metrics` is the request's counter
    // block, or null outside a request.
    [[nodiscard]] redis_executor executor(operation_scope& scope, request_io_metrics* io_metrics);
    // A standalone client handle, which never belongs to a request.
    [[nodiscard]] redis_executor executor(operation_scope& scope, operation_options options);

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    [[nodiscard]] const redis_config_storage& config() const noexcept {
        return config_;
    }
    // The configuration of the runtime behind an active executor, for a
    // consumer that sizes its own use of that store (the DB query cache).
    [[nodiscard]] static const redis_config_storage& executor_config(const redis_executor& executor) noexcept {
        return executor.runtime_->config();
    }
    [[nodiscard]] redis_pool& general() noexcept {
        return general_;
    }
    [[nodiscard]] redis_pool& blocking() noexcept {
        return blocking_;
    }
    [[nodiscard]] redis_subscription_set& subscriptions() noexcept {
        return subscriptions_;
    }

private:
    redis_config_storage config_;
    worker_ref worker_;
    // One client TLS context per alias, borrowed by every connection of both
    // pools and every subscription; configured only when TLS is enabled.
    asio::ssl::context tls_context_;
    redis_pool general_;
    redis_pool blocking_;
    redis_subscription_set subscriptions_;
    stop_source preparation_stop_;
};

// Pre-encoded EVALSHA call plus its trailing argument offset (see
// redis_encoded_script_call). `io_metrics` is null outside a request.
[[nodiscard]] task<redis_value> execute_redis_script(redis_pool& pool, redis_script script, redis_encoded_script_call call, request_io_metrics* io_metrics, operation_options options);

}  // namespace ruvia::detail

#ifdef RUVIA_ENABLE_REDIS

namespace ruvia::detail {

class redis_registry final {
public:
    redis_registry(asio::io_context& io_context, std::span<const redis_definition_type> redis, worker_ref worker_value);
    ~redis_registry();

    redis_registry(const redis_registry&) = delete;
    redis_registry& operator=(const redis_registry&) = delete;

    task<void> connect(operation_options options = {});
    void close_now() noexcept;
    task<void> join();

    [[nodiscard]] bool empty() const noexcept;
    // `io_metrics` is the request's counter block, or null outside a request.
    [[nodiscard]] redis_executor get(operation_scope& operation_scope, request_io_metrics* io_metrics) const;
    [[nodiscard]] redis_executor get(std::string_view alias, operation_scope& operation_scope, request_io_metrics* io_metrics) const;
    [[nodiscard]] redis_client_runtime& runtime_for(std::string_view alias) const;

private:
    using entry_type = std::unique_ptr<redis_client_runtime>;

    std::vector<entry_type> runtimes_;
    named_capability_index alias_index_;
};

}  // namespace ruvia::detail

#endif
