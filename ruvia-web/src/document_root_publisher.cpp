#include "document_root_publisher.h"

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

using snapshot_owner = std::unique_ptr<static_root>;

[[nodiscard]] std::filesystem::path anchor_refresh_root(const std::filesystem::path& root) {
    // Keep resolving the configured symlink on each refresh, but resolve
    // relative paths from the same working directory as the initial scan.
    return root.empty() || root.is_absolute() ? root : std::filesystem::absolute(root);
}

// Snapshots are released by whichever thread drops the last reference, so the
// control block and the root both come from the process resource.
[[nodiscard]] document_root_snapshot share_snapshot(snapshot_owner owner) {
    return document_root_snapshot(std::move(owner));
}

[[nodiscard]] document_root_snapshot build_initial_snapshot(const std::filesystem::path& root, const static_root_config_storage& config, const static_root_precompression_options& precompression, const static_root_resident_options& resident) {
    auto initial = static_root_access::make(root, config);
    static_root_access::install_resident_bodies(*initial, nullptr, resident);
    static_root_access::install_precompressed_variants(*initial, nullptr, precompression);
    return share_snapshot(std::move(initial));
}

[[nodiscard]] snapshot_owner rebuild_candidate_if_changed(const std::filesystem::path& root, const document_root_snapshot& previous) {
    auto built = static_root_access::make(root, static_root_access::copy_config(*previous));
    if (static_root_access::fingerprint(*built) == static_root_access::fingerprint(*previous) && static_root_access::same_snapshot(*built, *previous)) {
        built.reset();
    }
    return built;
}

[[nodiscard]] snapshot_owner install_snapshot_variants(snapshot_owner candidate, const document_root_snapshot& previous, const static_root_precompression_options& precompression, const static_root_resident_options& resident) {
    static_root_access::install_resident_bodies(*candidate, previous.get(), resident);
    static_root_access::install_precompressed_variants(*candidate, previous.get(), precompression);
    return candidate;
}

[[nodiscard]] snapshot_owner rebuild_snapshot(const std::filesystem::path& root, const document_root_snapshot& previous, const static_root_precompression_options& precompression, const static_root_resident_options& resident) {
    auto candidate = rebuild_candidate_if_changed(root, previous);
    if (candidate != nullptr) {
        candidate = install_snapshot_variants(std::move(candidate), previous, precompression, resident);
    }
    return candidate;
}

[[nodiscard]] static_root_precompression_options make_precompression_options(const document_root_publisher_options& options) {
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

document_root_publisher::document_root_publisher(const std::filesystem::path& root, const static_root_config_storage& config, timeout_duration interval, static_root_precompression_options precompression, static_root_resident_options resident, std::size_t worker_count) :
    root_(anchor_refresh_root(root)),
    interval_(interval),
    precompression_(precompression),
    resident_(resident),
    current_(build_initial_snapshot(root_, config, precompression_, resident_)),
    mailboxes_(worker_count) {}

document_root_publisher::~document_root_publisher() = default;

document_root_publisher::mailbox::~mailbox() {
    // The graph has joined every worker before destroying the mailbox host.
    const publication_owner superseded(pending_.exchange(nullptr, std::memory_order_acq_rel));
}

document_root_publisher::mailbox& document_root_publisher::register_worker() noexcept {
    if (registered_workers_ == mailboxes_.size()) {
        std::terminate();
    }
    return mailboxes_[registered_workers_++];
}

void document_root_publisher::record_failure(std::exception_ptr failure) noexcept {
    failures_.fetch_add(1, std::memory_order_relaxed);
    ruvia::report_unhandled_failure("document root refresh", std::move(failure));
}

void document_root_publisher::publish(document_root_snapshot snapshot) {
    std::vector<publication_owner> publication;
    publication.reserve(mailboxes_.size());
    for (std::size_t i = 0; i < mailboxes_.size(); ++i) {
        publication.push_back(std::make_unique<document_root_snapshot>(snapshot));
    }
    // Every allocation has succeeded before any worker can see this snapshot.
    commit_publication(std::move(snapshot), publication);
}

void document_root_publisher::commit_publication(document_root_snapshot snapshot, std::vector<publication_owner>& publication) noexcept {
    current_.swap(snapshot);
    for (std::size_t i = 0; i < mailboxes_.size(); ++i) {
        publication_owner superseded(mailboxes_[i].pending_.exchange(publication[i].release(), std::memory_order_acq_rel));
    }
    // Unread nodes are reclaimed by the next publish; adopted snapshots live
    // only as long as a worker's current generation or request leases need them.
}

task<void> document_root_publisher::refresh(const worker_ref& worker, const http_server_worker_state& state, stop_token stop) {
    // Shared ownership lets the blocking jobs read the previous snapshot while
    // workers keep serving it, and lets resident bytes and precompression
    // reuse its unchanged file versions.
    const auto previous = current_;
    snapshot_owner candidate(nullptr);
    try {
        // The unchanged-snapshot comparison walks every entry, so it runs on
        // the pool with the rebuild; an unchanged root yields no candidate.
        auto rebuilt = co_await ruvia::run_blocking(worker, [previous, root = root_] {
            return rebuild_candidate_if_changed(root, previous);
        }, {.stop_token_ = stop});
        if (!rebuilt.completed()) {
            // A refresh is transactional: keep serving the last complete
            // index, but expose filesystem/permission failures to metrics
            // instead of silently turning them into stale content. A rejected
            // offload (pool stopping) is not a refresh failure.
            if (rebuilt.failed()) {
                record_failure(rebuilt.error());
            }
            co_return;
        }
        candidate = std::move(rebuilt).take_value();
    } catch (...) {
        // The offload wrapper reports pool shutdown as a status, but creating
        // its one-shot channel or transporting a result can still throw.
        record_failure(std::current_exception());
        co_return;
    }

    if (candidate == nullptr || !http_server_worker_running(state)) {
        co_return;
    }

    if (precompression_.enabled() || resident_.enabled()) {
        try {
            auto prepared = co_await ruvia::run_blocking(worker, [candidate = std::move(candidate), previous, precompression = precompression_, resident = resident_]() mutable {
                return install_snapshot_variants(std::move(candidate), previous, precompression, resident);
            }, {.stop_token_ = stop});
            if (!prepared.completed()) {
                if (prepared.failed()) {
                    record_failure(prepared.error());
                }
                co_return;
            }
            candidate = std::move(prepared).take_value();
        } catch (...) {
            record_failure(std::current_exception());
            co_return;
        }
        if (!http_server_worker_running(state)) {
            co_return;
        }
    }

    try {
        publish(share_snapshot(std::move(candidate)));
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
    // The exchanged node is exclusively ours, so copying its shared_ptr cannot
    // race the publisher reclaiming or replacing the source object.
    auto next = std::make_unique<document_root_generation>(*pending_);
    if (current_->leased()) {
        // If vector growth fails both current_ and pending_ remain owned here;
        // adoption retries next interval, or skips to a newer mailbox node.
        retired_.push_back(std::move(current_));
    }
    current_ = std::move(next);
    options_.document_root_.publish(*current_);
    pending_.reset();
}

task<void> static_root_runtime::refresh(stop_token stop) {
    if (publisher_ == nullptr) {
        std::terminate();
    }
    const auto interval = publisher_->interval();
    if (interval.value().count() <= 0) {
        co_return;
    }
    for (;;) {
        if (!http_server_worker_running(state_)) {
            co_return;
        }
        if (co_await sleep_for(worker_, interval, stop) == sleep_status::stop_requested) {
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

standalone_document_root_publisher_state::standalone_document_root_publisher_state(const std::filesystem::path& root, const document_root_publisher_options& options) :
    root_(anchor_refresh_root(root)),
    interval_(options.refresh_interval_),
    precompression_(make_precompression_options(options)),
    resident_{
        .max_file_bytes_ = options.static_options_.resident_max_bytes_.value_or(std::size_t{64} * 1024),
        .budget_bytes_ = options.static_options_.resident_budget_bytes_.value_or(std::size_t{16} * 1024 * 1024),
    } {
    if (root_.empty()) {
        throw std::invalid_argument("document root must not be empty");
    }
    if (interval_.value().count() < 0) {
        throw std::invalid_argument("document root refresh interval must not be negative");
    }
    validate_static_root_options(options.static_options_);
    const auto stored_config = store_validated_static_root_config(options.static_options_);
    current_ = build_initial_snapshot(root_, stored_config, precompression_, resident_);
}

document_root_snapshot standalone_document_root_publisher_state::snapshot() const {
    std::lock_guard lock(snapshot_mutex_);
    return current_;
}

void standalone_document_root_publisher_state::record_failure(std::exception_ptr failure) noexcept {
    failures_.fetch_add(1, std::memory_order_relaxed);
    ruvia::report_unhandled_failure("document root refresh", std::move(failure));
}

bool standalone_document_root_publisher_state::try_publish(const document_root_snapshot& previous, document_root_snapshot next) noexcept {
    std::lock_guard lock(snapshot_mutex_);
    // Sync and async callers can finish out of order. Neither a changed nor
    // an unchanged result computed against a superseded snapshot is current.
    if (current_ != previous) {
        return false;
    }
    if (next != nullptr) {
        current_.swap(next);
        generation_.fetch_add(1, std::memory_order_release);
    }
    return true;
}

bool standalone_document_root_publisher_state::refresh_sync() {
    try {
        for (;;) {
            const auto previous = snapshot();
            auto next = share_snapshot(rebuild_snapshot(root_, previous, precompression_, resident_));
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
            const auto previous = self->snapshot();
            auto rebuilt = co_await ruvia::run_blocking(worker, [self, previous] {
                return rebuild_snapshot(self->root_, previous, self->precompression_, self->resident_);
            }, {.stop_token_ = stop});
            if (!rebuilt.completed()) {
                if (rebuilt.failed()) {
                    self->record_failure(rebuilt.error());
                }
                co_return false;
            }
            if (stop.stop_requested()) {
                co_return false;
            }
            auto next = share_snapshot(std::move(rebuilt).take_value());
            const bool changed = next != nullptr;
            if (self->try_publish(previous, std::move(next))) {
                co_return changed;
            }
        }
    } catch (...) {
        self->record_failure(std::current_exception());
    }
    co_return false;
}

task<void> standalone_document_root_publisher_state::run_periodic(std::shared_ptr<standalone_document_root_publisher_state> self, worker_ref worker, stop_token stop) {
    const auto interval = self->interval();
    if (interval.value().count() <= 0) {
        co_return;
    }
    for (;;) {
        if (stop.stop_requested() || !worker.accepting()) {
            co_return;
        }
        if (co_await sleep_for(worker, interval, stop) == sleep_status::stop_requested) {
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

[[nodiscard]] detail::standalone_document_root_publisher_state& require_publisher_state(const std::shared_ptr<detail::standalone_document_root_publisher_state>& state) {
    if (!state) {
        throw std::logic_error("document_root_publisher is empty");
    }
    return *state;
}

}  // namespace

document_root_publisher::document_root_publisher(const std::filesystem::path& root, document_root_publisher_options options) :
    state_(std::make_shared<detail::standalone_document_root_publisher_state>(root, options)) {}

document_root_publisher::~document_root_publisher() = default;

std::filesystem::path document_root_publisher::path() const {
    return require_publisher_state(state_).path();
}

timeout_duration document_root_publisher::refresh_interval() const noexcept {
    return state_ ? state_->interval() : timeout_duration{};
}

std::size_t document_root_publisher::refresh_failures() const noexcept {
    return state_ ? state_->failures() : 0;
}

std::uint64_t document_root_publisher::generation() const noexcept {
    return state_ ? state_->generation() : 0;
}

std::shared_ptr<const static_root> document_root_publisher::snapshot() const {
    return require_publisher_state(state_).snapshot();
}

bool document_root_publisher::refresh_now() {
    return require_publisher_state(state_).refresh_sync();
}

task<bool> document_root_publisher::refresh_now(const worker_ref& worker, const stop_token& stop) {
    (void)require_publisher_state(state_);
    if (!worker.valid()) {
        throw std::invalid_argument("document root refresh requires a valid worker");
    }
    return detail::standalone_document_root_publisher_state::refresh_async(state_, worker, stop);
}

task<void> document_root_publisher::run_periodic_refresh(const worker_ref& worker, const stop_token& stop) {
    (void)require_publisher_state(state_);
    if (!worker.valid()) {
        throw std::invalid_argument("document root refresh requires a valid worker");
    }
    return detail::standalone_document_root_publisher_state::run_periodic(state_, worker, stop);
}

}  // namespace ruvia
