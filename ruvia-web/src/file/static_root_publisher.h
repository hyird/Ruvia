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

#include "atomic_snapshot.h"
#include "file/static_root_index.h"
#include "ruvia/static_root.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "server/connection/connection_lifecycle.h"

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

// Shared state backing both the public ruvia::static_root_publisher handle and
// application's per-worker document-root publisher. Supports atomic
// snapshot() reads, monotonic try_publish(), synchronous/async singleflight
// refresh, periodic refresh, and optional per-worker mailbox fan-out.
class standalone_document_root_publisher_state final {
public:
    using generation_owner = std::unique_ptr<document_root_generation>;

    struct mailbox final {
        ~mailbox();

        // The generation is unleased until a worker takes it. An exchange
        // transfers exclusive ownership to the worker or to the reclaimer.
        std::atomic<document_root_generation*> pending_{nullptr};
    };

    static_assert(std::atomic<document_root_generation*>::is_always_lock_free);

    explicit standalone_document_root_publisher_state(document_root_config_storage config);
    standalone_document_root_publisher_state(const std::filesystem::path& root, static_root_config_storage config, std::optional<timeout_duration> interval, static_root_precompression_options precompression, static_root_resident_options resident, std::size_t worker_count);
    ~standalone_document_root_publisher_state();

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

    void record_failure(std::exception_ptr failure) noexcept;

    [[nodiscard]] bool refresh_sync();

    [[nodiscard]] static task<bool> refresh_async(std::shared_ptr<standalone_document_root_publisher_state> self, worker_ref worker, stop_token stop, const http_server_worker_state* server_state = nullptr);

    [[nodiscard]] static task<void> run_periodic(std::shared_ptr<standalone_document_root_publisher_state> self, worker_ref worker, stop_token stop);

private:
    friend class static_root_runtime;
    struct refresh_flight;
    class flight_lead;

    [[nodiscard]] mailbox& register_worker() noexcept;
    [[nodiscard]] bool try_publish(const document_root_snapshot& previous, document_root_snapshot next);
    [[nodiscard]] std::pair<std::shared_ptr<refresh_flight>, bool> claim_or_join_async_flight();

    // The configured path, not the snapshot's canonical one: a refresh must
    // re-resolve symlinks so a retargeted root (atomic deploy) is followed.
    std::filesystem::path root_;
    std::optional<timeout_duration> interval_;
    static_root_precompression_options precompression_;
    static_root_resident_options resident_;
    atomic_snapshot<static_root_snapshot> current_;
    std::vector<mailbox> mailboxes_;
    std::size_t registered_workers_{0};
    std::mutex publish_mutex_;
    std::mutex flight_mutex_;
    std::shared_ptr<refresh_flight> active_async_flight_;
    std::atomic<std::uint64_t> generation_{1};
    std::atomic<std::size_t> failures_{0};
};

// Application-owned document-root refresher handle backed by the unified
// publisher state with per-worker mailbox fan-out.
class static_root_publisher final {
public:
    static_root_publisher(const std::filesystem::path& root, const static_root_config_storage& config, std::optional<timeout_duration> interval, static_root_precompression_options precompression, static_root_resident_options resident, std::size_t worker_count);
    ~static_root_publisher();

    static_root_publisher(const static_root_publisher&) = delete;
    static_root_publisher& operator=(const static_root_publisher&) = delete;

    [[nodiscard]] std::size_t failures() const noexcept {
        return state_->failures();
    }

private:
    friend class static_root_runtime;

    std::shared_ptr<standalone_document_root_publisher_state> state_;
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
    using generation_owner = standalone_document_root_publisher_state::generation_owner;

    void adopt_published();

    http_server_options& options_;
    standalone_document_root_publisher_state* publisher_;
    standalone_document_root_publisher_state::mailbox* mailbox_;
    const worker_ref& worker_;
    const http_server_worker_state& state_;
    // Retained if retirement cannot reserve space for the leased generation;
    // a later publication may supersede it.
    generation_owner pending_;
    generation_owner current_;
    std::vector<generation_owner> retired_;
    const bool refreshes_;
};

struct document_root_publisher_access final {
    [[nodiscard]] static std::shared_ptr<standalone_document_root_publisher_state> state(const ::ruvia::static_root_publisher& publisher) noexcept {
        return publisher.state_;
    }

    [[nodiscard]] static ::ruvia::static_root_publisher make(std::shared_ptr<standalone_document_root_publisher_state> state) noexcept {
        return ::ruvia::static_root_publisher(std::move(state));
    }
};

}  // namespace ruvia::detail
