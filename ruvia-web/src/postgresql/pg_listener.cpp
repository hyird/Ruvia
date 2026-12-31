#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <libpq-fe.h>

#include "postgresql/postgresql_driver_internal.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_pg_listener.h"
#include "ruvia/db_result.h"
#include "ruvia/failure_report.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_completion_node.h"
#include "sql/execution/db_config_storage.h"
#include "sql/execution/db_pool.h"
#include "sql/execution/db_slot_socket.h"
#include "sql/query/db_sql_dialect.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] db_error listener_closed() {
    return db_error(backend_error_code::closing, db_driver::postgresql, "PostgreSQL listener closed");
}

void check_bounds(const operation_deadline& deadline, const stop_token& stop) {
    if (stop.stop_requested()) {
        throw db_error(backend_error_code::cancelled, db_driver::postgresql, "PostgreSQL listener operation cancelled");
    }
    if (deadline.expired()) {
        throw db_error(backend_error_code::timeout, db_driver::postgresql, "PostgreSQL listener operation timed out");
    }
}

[[nodiscard]] std::string subscription_sql(std::string_view verb, std::string_view channel) {
    validate_db_identifier(channel, postgresql_dialect_policy);
    std::string sql;
    sql.reserve(verb.size() + channel.size() + 2);
    sql.append(verb);
    append_db_quoted_identifier(sql, channel, postgresql_dialect_policy);
    return sql;
}

[[nodiscard]] std::optional<pg_notification> take_notification(pg_conn& connection) {
    const std::unique_ptr<PGnotify, decltype(&PQfreemem)> notify(PQnotifies(&connection), &PQfreemem);
    if (!notify) {
        return std::nullopt;
    }
    return pg_notification{
        .channel_ = notify->relname,
        .payload_ = notify->extra,
        .backend_pid_ = static_cast<std::int32_t>(notify->be_pid),
    };
}

}  // namespace

// A private, never leased slot shares the driver's startup, TLS/DNS error
// mapping, readiness waits and timers. There is no pool admission, automatic
// reconnect or connection sharing: only connect() may replace this session.
struct pg_listener_session final {
    enum class operation : std::uint8_t {
        command,
        receive,
    };
    using cancellation_target = worker_cancellation_target<pg_listener_session>;
    using cancellation_guard = worker_cancellation_registration<cancellation_target>;

    pg_listener_session(const worker_ref& worker, const db_config_storage& config) :
        pool_(asio_context(worker), worker, config) {}

    ~pg_listener_session() {
        if (cancellation_) {
            cancellation_->detach(*this);
        }
    }

    pg_listener_session(const pg_listener_session&) = delete;
    pg_listener_session& operator=(const pg_listener_session&) = delete;

    void start(operation kind, cancellation_guard& cancellation, const operation_deadline& deadline, const stop_token& stop) {
        check_bounds(deadline, stop);
        if (!stop.stoppable()) {
            return;
        }
        if (!cancellation_) {
            cancellation_ = make_worker_cancellation_target(*this, pool_.worker());
        }
        operation_ = kind;
        cancellation.bind(cancellation_, operation_id_);
        cancellation.arm(stop);
        // Registration can deliver a stop inline, before any wait exists.
        // A later foreign request is queued behind this worker's submission.
        check_bounds(deadline, stop);
    }

    void cancel_operation_by_id(std::uint64_t id) noexcept {
        auto& slot = pool_.slot(0);
        if (id != operation_id_ || !slot.wait_active_) {
            return;
        }
        if (operation_ == operation::receive) {
            slot.wait_socket_.cancel();
        } else {
            // A submitted statement cannot be abandoned and then reused.
            // close_slot keeps the transport alive until its handler retires.
            pool_.close_slot(0);
        }
    }

    postgresql_pool pool_;

private:
    std::shared_ptr<cancellation_target> cancellation_;
    std::uint64_t operation_id_{0};
    operation operation_{operation::command};
};

class pg_listener_state final : public std::enable_shared_from_this<pg_listener_state>, private worker_completion_node {
    enum class phase : std::uint8_t {
        disconnected,
        connecting,
        connected,
        closed,
        retired,
    };

public:
    pg_listener_state(worker_ref worker, const db_config& config) :
        worker_completion_node{nullptr, &finish_shutdown},
        worker_(std::move(worker)),
        config_(dedicated_config(config)) {
        if (!worker_.valid()) {
            throw std::invalid_argument("pg_listener requires a valid worker_ref");
        }
    }

    pg_listener_state(worker_ref worker, db_config_storage config, const operation_options& options, const stop_token& request_stop) :
        worker_completion_node{nullptr, &finish_shutdown},
        worker_(std::move(worker)),
        config_(normalize_storage(std::move(config))),
        cancellation_(std::in_place, options, request_stop),
        bound_options_(cancellation_->options()) {
        if (!worker_.valid()) {
            throw std::invalid_argument("pg_listener requires a valid worker_ref");
        }
    }

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

    [[nodiscard]] bool connected() const noexcept {
        return phase_.load(std::memory_order_acquire) == phase::connected;
    }

    // Shutdown notification is synchronous on the requesting thread. This
    // one-shot node has its own pin even if a foreign close is still publishing
    // its cleanup. The completion lane drains before the worker detaches.
    void worker_stopping() noexcept {
        phase_.store(phase::retired, std::memory_order_release);
        shutdown_pin_ = shared_from_this();
        worker().enqueue_completion_or_terminate(*this);
    }

    void close(bool retire) noexcept {
        auto previous = phase_.load(std::memory_order_acquire);
        const auto requested = retire ? phase::retired : phase::closed;
        do {
            if (previous == phase::retired || previous == requested) {
                return;
            }
        } while (!phase_.compare_exchange_weak(previous, requested, std::memory_order_acq_rel));

        if (previous != phase::connecting && previous != phase::connected) {
            return;
        }
        if (worker().is_current()) {
            close_on_worker();
            return;
        }
        try {
            // Refusal is possible only after stop cleanup has taken ownership.
            (void)worker_.defer_cleanup([self = shared_from_this()]() noexcept {
                if (self->closed()) {
                    self->close_on_worker();
                }
            });
        } catch (...) {
            report_unhandled_failure("PostgreSQL listener cleanup", std::current_exception());
            std::terminate();
        }
    }

    static task<void> connect(std::shared_ptr<pg_listener_state> self, operation_options options) {
        operation_guard guard(*self);
        const auto effective_timeout = override_operation_options(self->bound_options_, {.timeout_ = options.timeout_}).timeout_;
        optional_operation_link stop_link(operation_options{.timeout_ = effective_timeout, .stop_token_ = std::move(options.stop_token_)}, self->bound_options_.stop_token_);
        auto linked = stop_link.options();
        const auto deadline = operation_deadline(linked.timeout_).constrained_by(self->config_.connect_timeout_);
        auto previous = self->phase_.load(std::memory_order_acquire);
        do {
            if (previous == phase::retired || !self->worker().accepting()) {
                throw listener_closed();
            }
            check_bounds(deadline, linked.stop_token_);
        } while (!self->phase_.compare_exchange_weak(previous, phase::connecting, std::memory_order_acq_rel));

        if (!self->registered_) {
            if (!self->worker().register_shutdown(self, &pg_listener_state::shutdown_registration_)) {
                throw listener_closed();
            }
            self->registered_ = true;
        }
        if (self->session_) {
            self->session_->pool_.disconnect_all();
        } else {
            self->session_.emplace(self->worker_, self->config_);
        }
        if (self->closed()) {
            throw listener_closed();
        }
        linked.timeout_ = deadline.timeout();
        try {
            co_await self->session_->pool_.connect(linked);
        } catch (const db_error&) {
            // A TLS file read must be joined even when its original caller
            // stopped. The read can complete ahead of the queued cancellation.
            if (self->closed()) {
                throw listener_closed();
            }
            check_bounds(deadline, linked.stop_token_);
            throw;
        }
        check_bounds(deadline, linked.stop_token_);
        auto connecting = phase::connecting;
        if (!self->worker().accepting() || !self->phase_.compare_exchange_strong(connecting, phase::connected, std::memory_order_acq_rel)) {
            throw listener_closed();
        }
    }

    static task<void> execute_command(std::shared_ptr<pg_listener_state> self, std::string sql, operation_options options) {
        operation_guard guard(*self);
        if (self->closed()) {
            throw listener_closed();
        }
        auto& session = self->require_session();
        const auto effective_timeout = override_operation_options(self->bound_options_, {.timeout_ = options.timeout_}).timeout_;
        optional_operation_link stop_link(operation_options{.timeout_ = effective_timeout, .stop_token_ = std::move(options.stop_token_)}, self->bound_options_.stop_token_);
        const auto linked = stop_link.options();
        const auto deadline = operation_deadline(linked.timeout_).constrained_by(self->config_.command_timeout_);
        pg_listener_session::cancellation_guard cancellation;
        session.start(pg_listener_session::operation::command, cancellation, deadline, linked.stop_token_);
        try {
            // The dedicated driver operation leaves pipeline mode only after
            // Sync. Only a fully drained server rejection can preserve LISTENs.
            (void)co_await postgresql_driver::execute(session.pool_, 0, sql, {}, deadline, db_statement_policy::unnamed_one_shot);
        } catch (const db_error& error) {
            if (error.code() != backend_error_code::command_failed || !postgresql_driver::reusable_connection(*session.pool_.slot(0).connection_)) {
                self->disconnect();
            }
            if (self->closed()) {
                throw listener_closed();
            }
            if (error.code() == backend_error_code::closing) {
                check_bounds(deadline, linked.stop_token_);
            }
            throw;
        } catch (...) {
            self->disconnect();
            throw;
        }
    }

    static task<std::optional<pg_notification>> receive(std::shared_ptr<pg_listener_state> self, operation_options options) {
        operation_guard guard(*self);
        if (self->closed()) {
            co_return std::nullopt;
        }
        if (self->bound_options_.stop_token_.stop_requested()) {
            self->close(false);
            co_return std::nullopt;
        }
        auto& session = self->require_session();
        const auto effective_timeout = override_operation_options(self->bound_options_, {.timeout_ = options.timeout_}).timeout_;
        if (!self->bound_options_.stop_token_.stoppable() &&
            !options.stop_token_.stoppable() &&
            !effective_timeout.has_value() &&
            !self->config_.read_timeout_.has_value()) {
            throw std::invalid_argument("PostgreSQL listener receive requires a stop_token, finite operation timeout, or db_config::read_timeout_");
        }
        const operation_deadline deadline(effective_timeout);
        optional_operation_link stop_link(operation_options{.timeout_ = effective_timeout, .stop_token_ = options.stop_token_}, self->bound_options_.stop_token_);
        const auto linked = stop_link.options();
        pg_listener_session::cancellation_guard cancellation;
        try {
            session.start(pg_listener_session::operation::receive, cancellation, deadline, linked.stop_token_);
        } catch (const db_error&) {
            if (self->bound_options_.stop_token_.stop_requested() && !options.stop_token_.stop_requested()) {
                self->close(false);
                co_return std::nullopt;
            }
            throw;
        }
        auto& connection = *session.pool_.slot(0).connection_;
        // libpq already owns a FIFO, including notifications read during a
        // command. Check cancellation before taking any entry from that FIFO.
        if (auto queued = take_notification(connection)) {
            co_return queued;
        }
        try {
            for (;;) {
                // Drain bytes already available to libpq (including decrypted
                // TLS data) before asking the OS for another readiness event.
                (void)exchange_postgresql_io(connection, false);
                if (auto next = take_notification(connection)) {
                    co_return next;
                }
                co_await wait_for_postgresql(session.pool_, 0, db_socket_readiness::read, deadline);
                if (self->closed()) {
                    co_return std::nullopt;
                }
                if (self->bound_options_.stop_token_.stop_requested() && !options.stop_token_.stop_requested()) {
                    self->close(false);
                    co_return std::nullopt;
                }
                check_bounds(deadline, options.stop_token_);
            }
        } catch (const db_error& error) {
            if (self->closed() || error.code() == backend_error_code::closing) {
                co_return std::nullopt;
            }
            if (self->bound_options_.stop_token_.stop_requested() && !options.stop_token_.stop_requested()) {
                self->close(false);
                co_return std::nullopt;
            }
            if (error.code() != backend_error_code::cancelled && error.code() != backend_error_code::timeout) {
                self->disconnect();
            }
            throw;
        }
    }

private:
    struct operation_guard final {
        explicit operation_guard(pg_listener_state& state) :
            state_(state) {
            if (!state.worker().is_current()) {
                throw std::logic_error("pg_listener operations must run on its bound worker");
            }
            if (std::exchange(state.busy_, true)) {
                throw std::logic_error("PostgreSQL listener already has an operation in flight");
            }
        }
        ~operation_guard() {
            state_.busy_ = false;
            if (!state_.connected()) {
                auto connecting = phase::connecting;
                (void)state_.phase_.compare_exchange_strong(connecting, phase::disconnected, std::memory_order_acq_rel);
                state_.session_.reset();
            }
        }
        operation_guard(const operation_guard&) = delete;
        operation_guard& operator=(const operation_guard&) = delete;

        pg_listener_state& state_;
    };

    [[nodiscard]] static db_config_storage normalize_storage(db_config_storage storage) {
        if (storage.driver_ != db_driver::postgresql) {
            throw std::invalid_argument("pg_listener requires db_driver::postgresql");
        }
        storage.pool_size_per_worker_ = 1;
        storage.reconnect_ = false;
        return storage;
    }

    [[nodiscard]] static db_config_storage dedicated_config(const db_config& config) {
        if (config.driver_ != db_driver::postgresql) {
            throw std::invalid_argument("pg_listener requires db_driver::postgresql");
        }
        return normalize_storage(db_config_storage(config));
    }

    [[nodiscard]] bool closed() const noexcept {
        const auto current = phase_.load(std::memory_order_acquire);
        return current == phase::closed || current == phase::retired || !worker().accepting();
    }

    [[nodiscard]] pg_listener_session& require_session() {
        if (!session_) {
            throw std::logic_error("PostgreSQL listener is not connected");
        }
        return *session_;
    }

    void disconnect() noexcept {
        auto connected = phase::connected;
        (void)phase_.compare_exchange_strong(connected, phase::disconnected, std::memory_order_acq_rel);
    }

    static void finish_shutdown(worker_completion_node* node) noexcept {
        auto self = std::move(static_cast<pg_listener_state*>(node)->shutdown_pin_);
        self->close_on_worker();
    }

    void close_on_worker() noexcept {
        if (busy_ && session_) {
            session_->pool_.close_now();
        } else {
            session_.reset();
        }
    }

    worker_shutdown_registration shutdown_registration_;
    worker_ref worker_;
    db_config_storage config_;
    std::optional<linked_operation_options> cancellation_;
    operation_options bound_options_{};
    std::atomic<phase> phase_{phase::disconnected};
    std::shared_ptr<pg_listener_state> shutdown_pin_;
    // Nothing in this worker-only session survives a failed connect, a
    // disconnect or retirement, even if an unstarted task retains the state.
    std::optional<pg_listener_session> session_;
    bool registered_{false};
    bool busy_{false};
};

}  // namespace ruvia::detail

namespace ruvia {

pg_listener::pg_listener(worker_ref worker, const db_config& config) :
    state_(std::make_shared<detail::pg_listener_state>(std::move(worker), config)) {}

pg_listener::pg_listener(detail::pg_listener_binding&& binding) :
    state_(std::make_shared<detail::pg_listener_state>(std::move(binding.worker_), std::move(binding.config_), binding.options_, binding.request_stop_)) {
    if (binding.scope_ != nullptr) {
        registration_.bind(*binding.scope_, *this);
    }
}

pg_listener::~pg_listener() {
    if (state_) {
        state_->close(true);
    }
}

void pg_listener::expire_capability() noexcept {
    if (state_) {
        state_->close(true);
    }
}

bool pg_listener::connected() const noexcept {
    return state_->connected();
}

const worker_ref& pg_listener::worker() const& noexcept {
    return state_->worker();
}

task<void> pg_listener::connect(operation_options options) & {
    return detail::pg_listener_state::connect(state_, std::move(options));
}

task<void> pg_listener::listen(std::string_view channel, operation_options options) & {
    return detail::pg_listener_state::execute_command(state_, detail::subscription_sql("LISTEN ", channel), std::move(options));
}

task<void> pg_listener::unlisten(std::string_view channel, operation_options options) & {
    return detail::pg_listener_state::execute_command(state_, detail::subscription_sql("UNLISTEN ", channel), std::move(options));
}

task<void> pg_listener::unlisten_all(operation_options options) & {
    return detail::pg_listener_state::execute_command(state_, "UNLISTEN *", std::move(options));
}

task<std::optional<pg_notification>> pg_listener::receive(operation_options options) & {
    return detail::pg_listener_state::receive(state_, std::move(options));
}

void pg_listener::close() noexcept {
    state_->close(false);
}

pg_listener pg_listen(const db_executor& db, operation_options options) {
    return pg_listener(detail::make_pg_listener_binding(db, std::move(options)));
}

}  // namespace ruvia
