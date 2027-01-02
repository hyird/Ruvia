#include "ruvia/redis_subscription.h"

#include <algorithm>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "redis/command/redis_codec.h"
#include "redis/connection/redis_pool.h"
#include "redis/connection/redis_subscription_internal.h"
#include "ruvia/function_ref.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "transport/tcp/client_tcp_transport.h"
#include "transport/tls/client_tls.h"

namespace ruvia::detail {

namespace {

// An argument-less PING, answered ["pong", ""] while subscribed.
constexpr std::string_view redis_ping_request = "*1\r\n$4\r\nPING\r\n";

}  // namespace

redis_subscription_connection::redis_subscription_connection(redis_subscription_set& owner, operation_options options) :
    owner_(owner),
    options_(std::move(options)),
    connection_(owner.io_context_, owner.tls_context_, owner.worker_, owner.config_, owner.wire_counters_),
    ping_written_(owner.worker_),
    scope_(owner.worker_) {
    if (!owner_.worker_.is_current()) {
        throw std::logic_error("redis subscription must open on its worker");
    }
    owner_.link(*this);
    if (owner_.closing_) {
        closed_ = true;
        closed_reason_ = client_abort_reason::closing;
        scope_.seal();
    }
    // Publish the connection and its closing state before an inline stop.
    try {
        cancellation_.arm(owner_.worker_, options_.stop_token_, function_ref<void() noexcept>::from_member<&redis_subscription_connection::cancel>(*this));
    } catch (...) {
        owner_.unlink(*this);
        throw;
    }
}

redis_subscription_connection::~redis_subscription_connection() {
    if (has_active_operations() || !owner_.worker_.is_current()) {
        std::terminate();
    }
    cancellation_.reset();
    scope_.close();
    owner_.unlink(*this);
}

const worker_ref& redis_subscription_connection::worker() const noexcept {
    return owner_.worker_;
}

bool redis_subscription_connection::observe_closed() noexcept {
    // A foreign stop is visible before its worker callback runs. Do not
    // submit another command or consume a buffered push during that gap.
    if (!closed_ && options_.stop_token_.stop_requested()) {
        cancel();
    }
    return closed_;
}

void redis_subscription_connection::throw_if_closed() {
    if (!observe_closed()) {
        return;
    }
    switch (closed_reason_) {
        case client_abort_reason::cancelled:
            throw redis_error(backend_error_code::cancelled, "redis subscription cancelled");
        case client_abort_reason::closing:
        case client_abort_reason::timeout:
        case client_abort_reason::none:
            break;
    }
    throw redis_error(backend_error_code::closing, "redis subscription is closed");
}

void redis_subscription_connection::fail() noexcept {
    if (!closed_) {
        closed_ = true;
        connection_.close();
    }
}

void redis_subscription_connection::abort(client_abort_reason reason) noexcept {
    if (closed_) {
        return;
    }
    closed_ = true;
    closed_reason_ = reason;
    connection_.abort(reason);
}

struct redis_subscription_set::active_operation final {
    explicit active_operation(redis_subscription_set& owner) noexcept :
        owner_(owner) {
        ++owner_.active_operations_;
    }
    active_operation(const active_operation&) = delete;
    active_operation& operator=(const active_operation&) = delete;
    ~active_operation() {
        if (--owner_.active_operations_ == 0 && owner_.closing_) {
            owner_.idle_.notify();
        }
    }

    redis_subscription_set& owner_;
};

task<void> redis_subscription_connection::send(redis_owned_command command, bool subscribes) {
    redis_subscription_set::active_operation active(owner_);
    auto lease = acquire_lane(write_active_, "redis subscription command is already in progress");
    throw_if_closed();
    const operation_deadline operation_timeout_value(options_.timeout_);
    try {
        // An idle probe's PING may hold the transport's write lane; it ends
        // within one interval or with the connection.
        while (ping_writing_) {
            co_await ping_written_.wait();
            throw_if_closed();
        }
        // A subscribed connection receives pushes at any time, so the pool's
        // idle probe cannot judge it: connect only while still closed.
        if (!connection_.connected()) {
            co_await connection_.connect(operation_timeout_value, owner_.config_.command_timeout_);
            throw_if_closed();
        }
        redis_pool::prepare_write_buffer(connection_.write_buffer(), command);
        // Stamped before the write: the reply may arrive before this
        // coroutine resumes and must still count as newer than the request.
        last_request_ = clock_type::now();
        co_await connection_.write_request(operation_timeout_value.constrained_by(owner_.config_.command_timeout_));
        throw_if_closed();
        subscription_written_ |= subscribes;
    } catch (...) {
        fail();
        throw;
    }
}

bool redis_subscription_connection::accept_reply(redis_value& current_reply, redis_value&& reply) {
    if (pending_pings_ != 0 && is_redis_subscription_pong(reply)) {
        --pending_pings_;
        return false;
    }
    current_reply = std::move(reply);
    return true;
}

task<std::optional<redis_pubsub_event>> redis_subscription_connection::read(redis_value& current_reply, operation_options operation) {
    redis_subscription_set::active_operation active(owner_);
    auto lease = acquire_lane(read_active_, "redis subscription read is already in progress");
    if (observe_closed()) {
        co_return std::nullopt;
    }
    if (!subscription_written_) {
        throw std::logic_error("redis subscription must finish writing a subscribe command before reading");
    }
    // Recheck at read admission: the subscription may have outlived the
    // source, but a per-read timeout or token still bounds this operation.
    if (!operation.timeout_) {
        require_bounded_redis_wait(options_, operation.stop_token_, "redis subscription read requires a stop_token or finite operation timeout");
    }
    std::optional<operation_abort_guard> read_stop;
    try {
        read_stop.emplace(owner_.worker_, operation_options{.stop_token_ = operation.stop_token_}, function_ref<void() noexcept>::from_member<&redis_subscription_connection::cancel>(*this), "redis subscription read");
    } catch (const std::system_error& error) {
        if (error.code() == std::errc::operation_canceled) {
            if (observe_closed()) {
                co_return std::nullopt;
            }
            // Only the read token stopped: nothing was read, the subscription stays open.
            throw redis_error(backend_error_code::cancelled, "redis subscription read cancelled");
        }
        throw;
    }
    if (observe_closed()) {
        co_return std::nullopt;
    }
    const operation_deadline timeout_value(override_operation_options(options_, {.timeout_ = operation.timeout_}).timeout_);
    // Release the previous event's storage before checking the deadline or
    // attempting to receive another reply.
    current_reply = redis_types_access::null_value();
    bool buffered_reply = false;
    try {
        for (;;) {
            if (timeout_value.expired()) {
                throw redis_error(backend_error_code::timeout, "redis subscription read timed out");
            }
            auto buffered = connection_.try_read_buffered_reply();
            if (!buffered) {
                break;
            }
            if (accept_reply(current_reply, std::move(*buffered))) {
                buffered_reply = true;
                break;
            }
        }
    } catch (...) {
        fail();
        throw;
    }
    if (!buffered_reply) {
        std::exception_ptr failure;
        task_group ping_writes(owner_.worker_);
        begin_idle_probe(ping_writes, timeout_value);
        try {
            for (;;) {
                if (accept_reply(current_reply, co_await connection_.read_reply(timeout_value, &last_input_))) {
                    break;
                }
            }
        } catch (...) {
            failure = std::current_exception();
        }
        end_idle_probe();
        // A failed read closes first so an in-flight PING write wakes at once.
        if (failure != nullptr) {
            fail();
        }
        // A PING write never outlives its read: its deadline is the earlier of
        // one interval and this read's own deadline, and any close ends it sooner.
        co_await ping_writes.join();
        // An internal probe failure (allocation, timer) closed the connection; it
        // outranks the closed-connection error the read observed.
        if (probe_failure_ != nullptr) {
            std::rethrow_exception(std::exchange(probe_failure_, nullptr));
        }
        // An unanswered idle probe closed the connection; whatever the pending
        // read observed, the subscription failed by timing out.
        if (closed_ && closed_reason_ == client_abort_reason::timeout) {
            throw redis_error(backend_error_code::timeout, "redis subscription idle probe timed out");
        }
        // A subscription stop ends the stream even if the same token also
        // interrupted this read. Only a read-specific stop is a failed read.
        if (read_stop->interrupted() && closed_reason_ == client_abort_reason::cancelled && !options_.stop_token_.stop_requested()) {
            throw redis_error(backend_error_code::cancelled, "redis subscription read cancelled");
        }
        if (failure != nullptr) {
            try {
                std::rethrow_exception(failure);
            } catch (const redis_error& error) {
                // The owner ended the subscription: a normal end of the event stream.
                if (error.code() == backend_error_code::cancelled || error.code() == backend_error_code::closing) {
                    co_return std::nullopt;
                }
                throw;
            }
        }
    }
    // Decoding a buffered push or joining a PING can outlast the deadline
    // or a foreign stop whose callback is still queued on this worker.
    if (observe_closed() && (closed_reason_ == client_abort_reason::closing || closed_reason_ == client_abort_reason::cancelled)) {
        co_return std::nullopt;
    }
    if (operation.stop_token_.stop_requested()) {
        cancel();
        throw redis_error(backend_error_code::cancelled, "redis subscription read cancelled");
    }
    if (timeout_value.expired()) {
        fail();
        throw redis_error(backend_error_code::timeout, "redis subscription read timed out");
    }
    // A rejected command (for example a denied channel) leaves the stream in
    // step: nothing was subscribed, and later pushes still parse.
    if (current_reply.is_error()) {
        throw redis_server_error(current_reply.error());
    }
    try {
        co_return decode_redis_pubsub_event(current_reply);
    } catch (...) {
        fail();
        throw;
    }
}

void redis_subscription_connection::begin_idle_probe(task_group& ping_writes, const operation_deadline& read_timeout) noexcept {
    const auto& interval = owner_.config_.subscription_ping_interval_;
    if (!interval.has_value()) {
        return;
    }
    ping_writes_ = &ping_writes;
    read_timeout_ = &read_timeout;
    // Only a waiting read observes input, so the idle clock starts with it.
    read_started_ = clock_type::now();
    probe_started_.reset();
    arm_idle_probe(deadline_after(read_started_, interval->value()));
}

void redis_subscription_connection::end_idle_probe() noexcept {
    idle_probe_timer_.cancel();
    ping_writes_ = nullptr;
    read_timeout_ = nullptr;
}

void redis_subscription_connection::arm_idle_probe(clock_type::time_point deadline) noexcept {
    idle_probe_timer_.cancel();
    try {
        // The read that armed the timer cancels it before returning, so the
        // completion never outlives this connection.
        (void)idle_probe_timer_.schedule(owner_.worker_, deadline, [this](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                idle_probe_expired();
            }
        });
    } catch (...) {
        // A read the probe cannot bound must not wait unobserved.
        fail_idle_probe();
    }
}

void redis_subscription_connection::fail_idle_probe() noexcept {
    if (probe_failure_ == nullptr) {
        probe_failure_ = std::current_exception();
    }
    fail();
}

// Re-armed lazily: input only records its time, and an expiry that finds
// newer input moves the deadline instead of acting.
void redis_subscription_connection::idle_probe_expired() noexcept {
    if (ping_writes_ == nullptr || observe_closed()) {
        return;
    }
    const auto interval = saturating_duration_cast(owner_.config_.subscription_ping_interval_->value());
    const auto now = clock_type::now();
    const auto idle_since = (std::max)(last_input_, read_started_);
    if (probe_started_.has_value() && *probe_started_ <= idle_since) {
        // Input after the probe began answered it.
        probe_started_.reset();
    }
    if (probe_started_.has_value()) {
        const auto probe_deadline = deadline_after(*probe_started_, interval);
        if (now < probe_deadline) {
            arm_idle_probe(probe_deadline);
            return;
        }
        abort(client_abort_reason::timeout);
        return;
    }
    const auto idle_deadline = deadline_after(idle_since, interval);
    if (now < idle_deadline) {
        arm_idle_probe(idle_deadline);
        return;
    }
    probe_started_ = now;
    // A request still being written, or written since the last input, owes a
    // reply that proves liveness as well as a PING would.
    if (!write_active_ && !ping_writing_ && last_request_ <= last_input_) {
        ping_writing_ = true;
        last_request_ = now;
        try {
            // The PING must leave within one interval, as its reply must
            // arrive, and never past the deadline of the read joining it.
            ping_writes_->spawn(write_ping(read_timeout_->constrained_by(owner_.config_.subscription_ping_interval_)));
        } catch (...) {
            ping_writing_ = false;
            fail_idle_probe();
        }
    }
    if (!closed_) {
        arm_idle_probe(deadline_after(now, interval));
    }
}

void redis_subscription_connection::cancel() noexcept {
    abort(client_abort_reason::cancelled);
}

task<void> redis_subscription_connection::write_ping(operation_deadline timeout) {
    try {
        connection_.write_buffer().assign(redis_ping_request);
        ++pending_pings_;
        co_await connection_.write_request(timeout);
    } catch (const redis_error& error) {
        // No caller awaits the PING: its failure closes the connection and
        // the pending read reports it. A stalled write is the probe timing out.
        if (error.code() == backend_error_code::timeout) {
            abort(client_abort_reason::timeout);
        } else if (!closed_) {
            fail_idle_probe();
        }
    } catch (...) {
        fail_idle_probe();
    }
    ping_writing_ = false;
    ping_written_.notify();
}

redis_subscription_set::redis_subscription_set(asio::io_context& io_context, asio::ssl::context& tls_context, const redis_config_storage& config, const worker_ref& worker_value) :
    io_context_(io_context),
    tls_context_(tls_context),
    config_(config),
    worker_(worker_value),
    idle_(worker_) {
    if (!worker_.valid()) {
        throw std::invalid_argument("redis subscriptions require a valid worker");
    }
}

redis_subscription_set::~redis_subscription_set() {
    if (head_ != nullptr) {
        std::terminate();
    }
}

redis_subscription_set::connection_owner_type redis_subscription_set::open(operation_options options) {
    return std::make_unique<redis_subscription_connection>(*this, std::move(options));
}

void redis_subscription_set::close_now() noexcept {
    if (std::exchange(closing_, true)) {
        return;
    }
    for (auto* connection = head_; connection != nullptr; connection = connection->next_) {
        connection->scope_.seal();
        connection->abort(client_abort_reason::closing);
    }
}

task<void> redis_subscription_set::join() {
    while (active_operations_ != 0) {
        co_await idle_.wait();
    }
}

void redis_subscription_set::link(redis_subscription_connection& connection) noexcept {
    connection.previous_ = nullptr;
    connection.next_ = head_;
    if (head_ != nullptr) {
        head_->previous_ = &connection;
    }
    head_ = &connection;
}

void redis_subscription_set::unlink(redis_subscription_connection& connection) noexcept {
    if (connection.previous_ != nullptr) {
        connection.previous_->next_ = connection.next_;
    } else {
        head_ = connection.next_;
    }
    if (connection.next_ != nullptr) {
        connection.next_->previous_ = connection.previous_;
    }
    connection.previous_ = nullptr;
    connection.next_ = nullptr;
}

}  // namespace ruvia::detail

namespace ruvia {
namespace {

// Each frame can belong to only one scope. The inner scope retires cold
// operations on handle destruction; the outer scope keeps host teardown
// from expiring the handle while its connection is still doing I/O.
template <typename result_type>
task<result_type> join_subscription_operation(task<result_type> operation) {
    co_return co_await std::move(operation);
}

}  // namespace

redis_subscription::redis_subscription(detail::redis_subscription_set& subscriptions, ::ruvia::capability_scope& scope, const operation_options& options, const stop_token& request_stop) :
    cancellation_(options, request_stop),
    connection_(subscriptions.open(cancellation_.options())),
    registration_(scope, *this) {
    registration_.require_active();
}

redis_subscription::~redis_subscription() = default;

void redis_subscription::expire_capability() noexcept {
    if (connection_) {
        connection_->scope().close();
        connection_->abort(client_abort_reason::closing);
        connection_.reset();
    }
}

task<void> redis_subscription::send(std::string_view command, std::span<const std::string_view> names, bool subscribes) {
    registration_.require_active();
    if (!connection_) {
        throw std::logic_error("redis subscription has expired");
    }
    if (subscribes && names.empty()) {
        throw std::invalid_argument("redis subscription requires at least one channel or pattern");
    }
    auto command_task = connection_->scope().attach(connection_->send(detail::make_owned_redis_command(command, names), subscribes));
    return registration_.attach(join_subscription_operation(std::move(command_task)));
}

task<void> redis_subscription::subscribe(std::span<const std::string_view> channels) & {
    return send("SUBSCRIBE", channels, true);
}

task<void> redis_subscription::psubscribe(std::span<const std::string_view> patterns) & {
    return send("PSUBSCRIBE", patterns, true);
}

task<void> redis_subscription::unsubscribe(std::span<const std::string_view> channels) & {
    return send("UNSUBSCRIBE", channels, false);
}

task<void> redis_subscription::punsubscribe(std::span<const std::string_view> patterns) & {
    return send("PUNSUBSCRIBE", patterns, false);
}

task<std::optional<redis_pubsub_event>> redis_subscription::read(operation_options operation) & {
    registration_.require_active();
    if (!connection_) {
        throw std::logic_error("redis subscription has expired");
    }
    auto read_task = connection_->scope().attach(connection_->read(current_reply_, std::move(operation)));
    return registration_.attach(join_subscription_operation(std::move(read_task)));
}

void redis_subscription::abort() noexcept {
    if (!connection_) {
        return;
    }
    if (!connection_->worker().is_current()) {
        std::terminate();
    }
    connection_->abort(client_abort_reason::closing);
}

}  // namespace ruvia
