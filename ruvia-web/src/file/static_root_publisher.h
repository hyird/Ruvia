#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

#include "atomic_snapshot.h"
#include "file/static_root_index.h"
#include "ruvia/static_root.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

struct document_root_config_storage final {
    explicit document_root_config_storage(static_root_publisher_config&& config);

    static_root_config_storage static_options_;
    std::filesystem::path root_;
    std::optional<timeout_duration> refresh_interval_;
    static_root_precompression_options precompression_;
    static_root_resident_options resident_;
};

using document_root_snapshot = std::shared_ptr<const static_root_snapshot>;

// A publisher owns the scan policy and one complete snapshot. It never needs
// to know which hosts or how many workers have mounted it.
class static_root_publisher_state final {
public:
    explicit static_root_publisher_state(document_root_config_storage config);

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

    [[nodiscard]] document_root_snapshot snapshot() const noexcept {
        return current_.load();
    }

    [[nodiscard]] bool refresh_sync();
    [[nodiscard]] static task<bool> refresh_async(std::shared_ptr<static_root_publisher_state> self, worker_ref worker, stop_token stop);
    [[nodiscard]] static task<void> run_periodic(std::shared_ptr<static_root_publisher_state> self, worker_ref worker, stop_token stop);

private:
    struct refresh_flight;
    class flight_lead;

    void record_failure(std::exception_ptr failure) noexcept;
    [[nodiscard]] bool try_publish(const document_root_snapshot& previous, document_root_snapshot next);
    [[nodiscard]] std::pair<std::shared_ptr<refresh_flight>, bool> claim_or_join_async_flight();

    // Keep the configured path, not its canonical target: an atomic deploy
    // may retarget the symlink between scans.
    std::filesystem::path root_;
    std::optional<timeout_duration> interval_;
    static_root_precompression_options precompression_;
    static_root_resident_options resident_;
    atomic_snapshot<static_root_snapshot> current_;
    std::mutex publish_mutex_;
    std::mutex flight_mutex_;
    std::shared_ptr<refresh_flight> active_async_flight_;
    std::atomic<std::uint64_t> generation_{1};
    std::atomic<std::size_t> failures_{0};
};

struct document_root_publisher_access final {
    [[nodiscard]] static std::shared_ptr<static_root_publisher_state> state(const ::ruvia::static_root_publisher& publisher) noexcept {
        return publisher.state_;
    }
};

}  // namespace ruvia::detail
