#include "static_root_publisher.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include "config_validation.h"
#include "connection_lifecycle.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/failure_report.h"
#include "ruvia/static_root.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "server_options.h"
#include "static_root_index.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] std::filesystem::path anchor_refresh_root(const std::filesystem::path& root) {
    // Keep resolving the configured symlink on each refresh, but resolve
    // relative paths from the same working directory as the initial scan.
    return root.is_absolute() ? root : std::filesystem::absolute(root);
}

[[nodiscard]] document_root_snapshot build_initial_snapshot(const std::filesystem::path& root, static_root_config_storage config, const static_root_precompression_options& precompression, const static_root_resident_options& resident) {
    auto initial = static_root_access::make(root, std::move(config));
    static_root_access::seal(initial, nullptr, resident, precompression);
    return std::make_shared<const static_root_snapshot>(std::move(initial));
}

[[nodiscard]] document_root_snapshot rebuild_snapshot(const std::filesystem::path& root, const static_root_snapshot& previous, const static_root_precompression_options& precompression, const static_root_resident_options& resident, const stop_token& stop = {}) {
    auto candidate = static_root_access::make(root, static_root_access::config(previous));
    if (stop.stop_requested() || static_root_access::same_snapshot(candidate, previous)) {
        return {};
    }
    static_root_access::seal(candidate, &previous, resident, precompression);
    return std::make_shared<const static_root_snapshot>(std::move(candidate));
}

[[nodiscard]] static_root_precompression_options make_precompression_options(const static_root_publisher_config& options) {
    ensure_positive_size(options.precompress_min_bytes_, "document root precompression minimum size must be greater than zero");
    if (options.precompress_max_bytes_ < options.precompress_min_bytes_) {
        throw std::invalid_argument("document root precompression maximum size must not be smaller than the minimum size");
    }
    return static_root_precompression_options{
        .gzip_ = options.precompress_gzip_,
        .brotli_ = options.precompress_brotli_,
        .zstd_ = options.precompress_zstd_,
        .min_bytes_ = options.precompress_min_bytes_,
        .max_bytes_ = options.precompress_max_bytes_,
    };
}

}  // namespace

document_root_config_storage::document_root_config_storage(static_root_publisher_config&& config) :
    static_options_(config.root_, config.static_options_),
    root_(std::move(config.root_)),
    refresh_interval_(config.refresh_interval_),
    precompression_(make_precompression_options(config)),
    resident_(make_static_root_resident_options(config.static_options_)) {
    if (root_.empty()) {
        throw std::invalid_argument("document root must not be empty");
    }
    ensure_positive_optional_duration(refresh_interval_, "document root refresh interval must be greater than zero");
}

static_root_publisher::static_root_publisher(const std::filesystem::path& root, const static_root_config_storage& config, std::optional<timeout_duration> interval, static_root_precompression_options precompression, static_root_resident_options resident, std::size_t worker_count) :
    root_(anchor_refresh_root(root)),
    interval_(interval),
    precompression_(precompression),
    resident_(resident),
    current_(build_initial_snapshot(root_, config, precompression_, resident_)),
    mailboxes_(worker_count) {}

static_root_publisher::~static_root_publisher() = default;

static_root_publisher::mailbox::~mailbox() {
    // The graph has joined every worker before destroying the mailbox host.
    const generation_owner superseded(pending_.exchange(nullptr, std::memory_order_acq_rel));
}

static_root_publisher::mailbox& static_root_publisher::register_worker() noexcept {
    if (registered_workers_ == mailboxes_.size()) {
        std::terminate();
    }
    return mailboxes_[registered_workers_++];
}

void static_root_publisher::record_failure(std::exception_ptr failure) noexcept {
    failures_.fetch_add(1, std::memory_order_relaxed);
    ruvia::report_unhandled_failure("document root refresh", std::move(failure));
}

void static_root_publisher::publish(document_root_snapshot snapshot) {
    std::vector<generation_owner> publication;
    publication.reserve(mailboxes_.size());
    for (std::size_t i = 0; i < mailboxes_.size(); ++i) {
        publication.push_back(std::make_unique<document_root_generation>(snapshot));
    }
    // Every allocation has succeeded before any worker can see this snapshot.
    commit_publication(std::move(snapshot), publication);
}

void static_root_publisher::commit_publication(document_root_snapshot snapshot, std::vector<generation_owner>& publication) noexcept {
    current_.swap(snapshot);
    for (std::size_t i = 0; i < mailboxes_.size(); ++i) {
        const generation_owner superseded(mailboxes_[i].pending_.exchange(publication[i].release(), std::memory_order_acq_rel));
    }
    // Unread nodes are reclaimed by the next publish; adopted snapshots live
    // only as long as a worker's current generation or request leases need them.
}

task<void> static_root_publisher::refresh(const worker_ref& worker, const http_server_worker_state& state, stop_token stop) {
    try {
        // The blocking job owns its inputs so it can finish safely even if
        // cancellation retires the worker before preparation returns.
        auto rebuilt = co_await ruvia::run_blocking(worker, [previous = current_, root = root_, precompression = precompression_, resident = resident_, stop] {
            return rebuild_snapshot(root, *previous, precompression, resident, stop);
        }, {.stop_token_ = stop});
        if (rebuilt.failed()) {
            record_failure(rebuilt.error());
            co_return;
        }
        if (!rebuilt.completed() || stop.stop_requested() || !http_server_worker_running(state)) {
            co_return;
        }
        if (auto candidate = std::move(rebuilt).take_value()) {
            publish(std::move(candidate));
        }
    } catch (...) {
        record_failure(std::current_exception());
    }
}

static_root_runtime::static_root_runtime(http_server_options& options, const worker_ref& worker_value, const http_server_worker_state& state_value) :
    options_(options),
    publisher_(options.document_root_.publisher()),
    mailbox_(publisher_ == nullptr ? nullptr : &publisher_->register_worker()),
    worker_(worker_value),
    state_(state_value),
    pending_(nullptr),
    current_(nullptr),
    retired_(),
    refreshes_(publisher_ != nullptr && mailbox_ == publisher_->mailboxes_.data()) {
    if (publisher_ != nullptr) {
        // Worker construction is serialized before startup; no publisher can
        // replace this shared_ptr while its initial reference is copied.
        current_ = std::make_unique<document_root_generation>(publisher_->current_);
        options_.document_root_.publish(*current_);
    }
}

static_root_runtime::~static_root_runtime() = default;

void static_root_runtime::adopt_published() {
    if (auto* published = mailbox_->pending_.exchange(nullptr, std::memory_order_acq_rel); published != nullptr) {
        pending_.reset(published);
    }
    if (pending_ == nullptr) {
        return;
    }
    if (current_->leased()) {
        // If vector growth fails both current_ and pending_ remain owned here;
        // adoption retries next interval, or skips to a newer mailbox node.
        retired_.push_back(std::move(current_));
    }
    current_ = std::move(pending_);
    options_.document_root_.publish(*current_);
}

task<void> static_root_runtime::refresh(stop_token stop) {
    if (publisher_ == nullptr) {
        std::terminate();
    }
    const auto interval = publisher_->interval();
    if (!interval.has_value()) {
        co_return;
    }
    for (;;) {
        if (!http_server_worker_running(state_)) {
            co_return;
        }
        if (co_await sleep_for(worker_, *interval, stop) != sleep_status::elapsed) {
            co_return;
        }
        if (!http_server_worker_running(state_)) {
            co_return;
        }

        std::erase_if(retired_, [](const generation_owner& generation) {
            return !generation->leased();
        });

        if (refreshes_) {
            co_await publisher_->refresh(worker_, state_, stop);
            if (!http_server_worker_running(state_)) {
                co_return;
            }
        }
        try {
            adopt_published();
        } catch (...) {
            // This worker keeps serving its last generation and retains the
            // exclusively claimed publication node for the next interval.
            publisher_->record_failure(std::current_exception());
        }
    }
}

enum class refresh_flight_outcome : std::uint8_t {
    pending,
    unchanged,
    changed,
    failed,
    cancelled,
};

struct standalone_document_root_publisher_state::refresh_flight final {
    std::mutex mutex_;
    stop_source done_;
    refresh_flight_outcome outcome_{refresh_flight_outcome::pending};

    void finish(refresh_flight_outcome result) noexcept {
        {
            const std::lock_guard lock(mutex_);
            outcome_ = result;
        }
        done_.request_stop();
    }

    [[nodiscard]] refresh_flight_outcome outcome() noexcept {
        const std::lock_guard lock(mutex_);
        return outcome_;
    }
};

class standalone_document_root_publisher_state::flight_lead final {
public:
    flight_lead(standalone_document_root_publisher_state& owner, std::shared_ptr<refresh_flight> flight) noexcept :
        owner_(owner),
        flight_(std::move(flight)) {}

    ~flight_lead() {
        complete(refresh_flight_outcome::cancelled);
    }

    flight_lead(const flight_lead&) = delete;
    flight_lead& operator=(const flight_lead&) = delete;

    void complete(refresh_flight_outcome outcome) noexcept {
        if (auto finished = std::move(flight_)) {
            {
                const std::lock_guard lock(owner_.flight_mutex_);
                if (owner_.active_async_flight_ == finished) {
                    owner_.active_async_flight_.reset();
                }
            }
            finished->finish(outcome);
        }
    }

private:
    standalone_document_root_publisher_state& owner_;
    std::shared_ptr<refresh_flight> flight_;
};

standalone_document_root_publisher_state::standalone_document_root_publisher_state(document_root_config_storage config) :
    root_(anchor_refresh_root(config.root_)),
    interval_(config.refresh_interval_),
    precompression_(config.precompression_),
    resident_(config.resident_),
    current_(build_initial_snapshot(root_, std::move(config.static_options_), precompression_, resident_)) {}

document_root_snapshot standalone_document_root_publisher_state::snapshot() const noexcept {
    return current_.load(std::memory_order_acquire);
}

void standalone_document_root_publisher_state::record_failure(std::exception_ptr failure) noexcept {
    failures_.fetch_add(1, std::memory_order_relaxed);
    ruvia::report_unhandled_failure("document root refresh", std::move(failure));
}

bool standalone_document_root_publisher_state::try_publish(const document_root_snapshot& previous, document_root_snapshot next) noexcept {
    const std::lock_guard lock(publish_mutex_);
    // Sync and async callers can finish out of order. Neither a changed nor
    // an unchanged result computed against a superseded snapshot is current.
    if (current_.load(std::memory_order_relaxed) != previous) {
        return false;
    }
    if (next != nullptr) {
        current_.store(std::move(next), std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_release);
    }
    return true;
}

std::pair<std::shared_ptr<standalone_document_root_publisher_state::refresh_flight>, bool> standalone_document_root_publisher_state::claim_or_join_async_flight() {
    {
        const std::lock_guard lock(flight_mutex_);
        if (active_async_flight_ != nullptr) {
            return {active_async_flight_, false};
        }
    }
    auto candidate = std::make_shared<refresh_flight>();
    const std::lock_guard lock(flight_mutex_);
    if (active_async_flight_ != nullptr) {
        return {active_async_flight_, false};
    }
    active_async_flight_ = candidate;
    return {std::move(candidate), true};
}

bool standalone_document_root_publisher_state::refresh_sync() {
    // Never block on an in-flight async refresh: callers may invoke
    // refresh_now() synchronously on the same worker thread that owns an
    // active async refresh, and try_publish() prevents a superseded async
    // scan from restoring an older snapshot.
    try {
        for (;;) {
            const auto previous = snapshot();
            auto next = rebuild_snapshot(root_, *previous, precompression_, resident_);
            const bool changed = next != nullptr;
            if (try_publish(previous, std::move(next))) {
                return changed;
            }
        }
    } catch (...) {
        record_failure(std::current_exception());
        return false;
    }
}

task<bool> standalone_document_root_publisher_state::refresh_async(std::shared_ptr<standalone_document_root_publisher_state> self, worker_ref worker, stop_token stop) {
    try {
        while (!stop.stop_requested() && worker.accepting()) {
            auto [flight, leading] = self->claim_or_join_async_flight();
            if (!leading) {
                const auto done_token = flight->done_.token();
                if (!done_token.stop_requested()) {
                    stop_group wake{stop, done_token};
                    (void)co_await sleep_until(worker, (std::chrono::steady_clock::time_point::max)(), wake.token());
                }
                if (!done_token.stop_requested()) {
                    co_return false;
                }
                const auto outcome = flight->outcome();
                if (outcome == refresh_flight_outcome::cancelled) {
                    continue;
                }
                co_return outcome == refresh_flight_outcome::changed;
            }
            flight_lead lead(*self, std::move(flight));
            try {
                while (!stop.stop_requested() && worker.accepting()) {
                    const auto previous = self->snapshot();
                    auto rebuilt = co_await ruvia::run_blocking(worker, [self, previous, stop] {
                        return rebuild_snapshot(self->root_, *previous, self->precompression_, self->resident_, stop);
                    }, {.stop_token_ = stop});
                    if (!rebuilt.completed()) {
                        if (rebuilt.failed()) {
                            self->record_failure(rebuilt.error());
                            lead.complete(refresh_flight_outcome::failed);
                        } else {
                            lead.complete(refresh_flight_outcome::cancelled);
                        }
                        co_return false;
                    }
                    if (stop.stop_requested()) {
                        lead.complete(refresh_flight_outcome::cancelled);
                        co_return false;
                    }
                    auto next = std::move(rebuilt).take_value();
                    const bool changed = next != nullptr;
                    if (self->try_publish(previous, std::move(next))) {
                        lead.complete(changed ? refresh_flight_outcome::changed : refresh_flight_outcome::unchanged);
                        co_return changed;
                    }
                }
                lead.complete(refresh_flight_outcome::cancelled);
                co_return false;
            } catch (...) {
                self->record_failure(std::current_exception());
                lead.complete(refresh_flight_outcome::failed);
                co_return false;
            }
        }
    } catch (...) {
        self->record_failure(std::current_exception());
    }
    co_return false;
}

task<void> standalone_document_root_publisher_state::run_periodic(std::shared_ptr<standalone_document_root_publisher_state> self, worker_ref worker, stop_token stop) {
    const auto interval = self->interval();
    if (!interval.has_value()) {
        co_return;
    }
    for (;;) {
        if (stop.stop_requested() || !worker.accepting()) {
            co_return;
        }
        if (co_await sleep_for(worker, *interval, stop) != sleep_status::elapsed) {
            co_return;
        }
        if (stop.stop_requested() || !worker.accepting()) {
            co_return;
        }
        (void)co_await refresh_async(self, worker, stop);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

namespace {

[[nodiscard]] detail::standalone_document_root_publisher_state& require_publisher_state(detail::standalone_document_root_publisher_state* state) {
    if (!state) {
        throw std::logic_error("static_root_publisher is empty");
    }
    return *state;
}

}  // namespace

static_root_publisher::static_root_publisher(static_root_publisher_config config) :
    state_(std::make_shared<detail::standalone_document_root_publisher_state>(detail::document_root_config_storage(std::move(config)))) {}

static_root_publisher::~static_root_publisher() = default;

std::filesystem::path static_root_publisher::path() const {
    return require_publisher_state(state_.get()).path();
}

std::optional<timeout_duration> static_root_publisher::refresh_interval() const noexcept {
    return state_ ? state_->interval() : std::nullopt;
}

std::size_t static_root_publisher::refresh_failures() const noexcept {
    return state_ ? state_->failures() : 0;
}

std::uint64_t static_root_publisher::generation() const noexcept {
    return state_ ? state_->generation() : 0;
}

std::shared_ptr<const static_root_snapshot> static_root_publisher::snapshot() const {
    return require_publisher_state(state_.get()).snapshot();
}

bool static_root_publisher::refresh_now() {
    return require_publisher_state(state_.get()).refresh_sync();
}

task<bool> static_root_publisher::refresh_now(const worker_ref& worker, const stop_token& stop) {
    (void)require_publisher_state(state_.get());
    if (!worker.valid()) {
        throw std::invalid_argument("document root refresh requires a valid worker");
    }
    return detail::standalone_document_root_publisher_state::refresh_async(state_, worker, stop);
}

task<void> static_root_publisher::run_periodic_refresh(const worker_ref& worker, const stop_token& stop) {
    (void)require_publisher_state(state_.get());
    if (!worker.valid()) {
        throw std::invalid_argument("document root refresh requires a valid worker");
    }
    return detail::standalone_document_root_publisher_state::run_periodic(state_, worker, stop);
}

}  // namespace ruvia
