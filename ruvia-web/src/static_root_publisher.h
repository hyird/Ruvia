#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "connection_lifecycle.h"
#include "ruvia/static_root.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "static_root_index.h"

// The application's document-root refresher and each worker's adopted
// document-root generations.
namespace ruvia::detail {

struct http_server_options;

struct document_root_config_storage final {
    explicit document_root_config_storage(static_root_publisher_config&& config);

    static_root_config_storage static_options_;
    std::filesystem::path root_;
    std::optional<timeout_duration> refresh_interval_;
    static_root_precompression_options precompression_;
    static_root_resident_options resident_;
};

// The application's one document-root refresher. The first registered worker
// walks the root, reads small files into the snapshot and precompresses changed files
// once per interval; every worker adopts the published immutable snapshot on
// its own thread. The runtime graph owns this object, so it outlives every
// worker and their joined refresh tasks.
class static_root_publisher final {
public:
    // Builds the initial snapshot; a failure here fails application startup.
    static_root_publisher(const std::filesystem::path& root, const static_root_config_storage& config, std::optional<timeout_duration> interval, static_root_precompression_options precompression, static_root_resident_options resident, std::size_t worker_count);
    ~static_root_publisher();

    static_root_publisher(const static_root_publisher&) = delete;
    static_root_publisher& operator=(const static_root_publisher&) = delete;

    [[nodiscard]] std::optional<timeout_duration> interval() const noexcept {
        return interval_;
    }

    [[nodiscard]] std::size_t failures() const noexcept {
        return failures_.load(std::memory_order_relaxed);
    }

    // Counts a failed refresh pass or adoption and reports its cause through
    // the rate-limited unhandled-failure sink; the last complete snapshot
    // stays published.
    void record_failure(std::exception_ptr failure) noexcept;

    // One rebuild pass on the refresher. A changed tree is published; a
    // failed pass is counted and the last complete snapshot stays published.
    [[nodiscard]] task<void> refresh(const worker_ref& worker, const http_server_worker_state& state, stop_token stop = {});

private:
    friend class static_root_runtime;

    using generation_owner = std::unique_ptr<document_root_generation>;

    struct mailbox final {
        ~mailbox();

        // The generation is unleased until a worker takes it. An exchange
        // transfers exclusive ownership to the worker or to the reclaimer.
        std::atomic<document_root_generation*> pending_{nullptr};
    };

    static_assert(std::atomic<document_root_generation*>::is_always_lock_free);

    // The coordinator registers every worker before starting any of them.
    // The fixed mailbox storage then outlives all workers and joined tasks.
    // The first mailbox identifies the one refresher.
    [[nodiscard]] mailbox& register_worker() noexcept;

    void publish(document_root_snapshot snapshot);
    void commit_publication(document_root_snapshot snapshot, std::vector<generation_owner>& publication) noexcept;

    // The configured path, not the snapshot's canonical one: a refresh must
    // re-resolve symlinks so a retargeted root (atomic deploy) is followed.
    std::filesystem::path root_;
    std::optional<timeout_duration> interval_;
    static_root_precompression_options precompression_;
    static_root_resident_options resident_;
    // Only the first registered worker reads or replaces current_ after startup.
    document_root_snapshot current_;
    std::vector<mailbox> mailboxes_;
    std::size_t registered_workers_{0};
    std::atomic<std::size_t> failures_{0};
};

// One worker's adopted document-root generations. Request bindings lease the
// current generation with a plain counter; a superseded generation stays until
// its leases drain, so a long request pins only the snapshot it borrows. The
// worker joins refresh() before teardown.
class static_root_runtime final {
public:
    static_root_runtime(http_server_options& options, const worker_ref& worker_value, const http_server_worker_state& state_value);
    ~static_root_runtime();
    static_root_runtime(const static_root_runtime&) = delete;
    static_root_runtime& operator=(const static_root_runtime&) = delete;

    [[nodiscard]] bool enabled() const noexcept {
        return publisher_ != nullptr;
    }

    // Once per interval while the worker admits work: reclaim drained
    // generations, run the application's rebuild if this worker claimed it,
    // then adopt the published snapshot.
    [[nodiscard]] task<void> refresh(stop_token stop = {});

private:
    using generation_owner = static_root_publisher::generation_owner;

    void adopt_published();

    http_server_options& options_;
    static_root_publisher* publisher_;
    static_root_publisher::mailbox* mailbox_;
    const worker_ref& worker_;
    const http_server_worker_state& state_;
    // Retained if retirement cannot reserve space for the leased generation;
    // a later publication may supersede it.
    generation_owner pending_;
    generation_owner current_;
    std::vector<generation_owner> retired_;
    const bool refreshes_;
};

// Shared state backing the public ruvia::static_root_publisher handle.
// Decoupled from application(), supporting on-demand refresh without polling,
// synchronous/async refresh_now(), direct snapshot() consumption and
// standalone router mounting.
class standalone_document_root_publisher_state final {
public:
    explicit standalone_document_root_publisher_state(document_root_config_storage config);

    standalone_document_root_publisher_state(const standalone_document_root_publisher_state&) = delete;
    standalone_document_root_publisher_state& operator=(const standalone_document_root_publisher_state&) = delete;

    [[nodiscard]] std::filesystem::path path() const {
        return root_;
    }

    [[nodiscard]] std::optional<timeout_duration> interval() const noexcept {
        return interval_;
    }

    [[nodiscard]] std::size_t failures() const noexcept {
        return failures_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t generation() const noexcept {
        return generation_.load(std::memory_order_acquire);
    }

    [[nodiscard]] document_root_snapshot snapshot() const noexcept;

    [[nodiscard]] bool refresh_sync();

    [[nodiscard]] static task<bool> refresh_async(std::shared_ptr<standalone_document_root_publisher_state> self, worker_ref worker, stop_token stop);

    [[nodiscard]] static task<void> run_periodic(std::shared_ptr<standalone_document_root_publisher_state> self, worker_ref worker, stop_token stop);

private:
    struct refresh_flight;
    class flight_lead;

    void record_failure(std::exception_ptr failure) noexcept;
    [[nodiscard]] bool try_publish(const document_root_snapshot& previous, document_root_snapshot next) noexcept;
    [[nodiscard]] std::pair<std::shared_ptr<refresh_flight>, bool> claim_or_join_async_flight();

    std::filesystem::path root_;
    std::optional<timeout_duration> interval_;
    static_root_precompression_options precompression_;
    static_root_resident_options resident_;
    std::atomic<document_root_snapshot> current_;
    std::mutex publish_mutex_;
    std::mutex flight_mutex_;
    std::shared_ptr<refresh_flight> active_async_flight_;
    std::atomic<std::uint64_t> generation_{1};
    std::atomic<std::size_t> failures_{0};
};

struct document_root_publisher_access final {
    [[nodiscard]] static std::shared_ptr<standalone_document_root_publisher_state> state(const ::ruvia::static_root_publisher& publisher) noexcept {
        return publisher.state_;
    }
};

}  // namespace ruvia::detail
