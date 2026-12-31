#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"

namespace ruvia {

class blocking_pool;
class static_root_snapshot;
class worker_ref;

struct static_mime_type final {
    borrowed_text extension_{};
    borrowed_text content_type_{};
};

struct static_file_type_policy final {
    enum class kind : std::uint8_t {
        defaults,
        all,
        only,
    };

    kind kind_{kind::defaults};
    std::vector<std::string> extensions_{};
};

enum class static_range_request_policy : std::uint8_t {
    ignore,
    honor,
};

enum class static_response_validator_policy : std::uint8_t {
    omit,
    emit,
};

enum class static_dotfile_policy : std::uint8_t {
    deny,
    serve,
};

struct static_root_options final {
    borrowed_text cache_control_{};
    borrowed_text index_file_{"index.html"};
    borrowed_text default_content_type_{"application/octet-stream"};
    std::vector<static_mime_type> mime_types_{};
    static_file_type_policy file_types_{};
    static_range_request_policy range_requests_{static_range_request_policy::honor};
    static_response_validator_policy response_validators_{static_response_validator_policy::emit};
    // Serve files and directories whose name begins with '.' (dotfiles). Off by
    // default so a .env, .git/config, or .htpasswd sitting under the document
    // root is never exposed. Enable it only for a root that intentionally
    // publishes hidden paths (for example .well-known/ for ACME).
    static_dotfile_policy dotfiles_{static_dotfile_policy::deny};
    // Keep the bytes of files up to resident_max_bytes_, at most
    // resident_budget_bytes_ in total (in index order). Enabled by default at
    // 64 KiB per file and 16 MiB total; std::nullopt disables residency, 0
    // throws std::invalid_argument, and resident_max_bytes_ <= resident_budget_bytes_
    // is enforced when both are set. Resident files are served as indexed until
    // the next snapshot, even after a disk edit.
    std::optional<std::size_t> resident_max_bytes_{std::size_t{64} * 1024};
    std::optional<std::size_t> resident_budget_bytes_{std::size_t{16} * 1024 * 1024};
    // Optional SPA fallback file (relative to root, e.g. "index.html") served
    // for unmatched GET/HEAD navigation paths that have no file extension in
    // their final segment and do not start with any excluded prefix.
    std::optional<std::string> spa_fallback_file_{};
    // URL path prefixes excluded from SPA fallback (e.g. "/api", "/ws"). Each
    // prefix must start with '/'. Matches exact prefix or prefix + '/'.
    std::vector<std::string> spa_fallback_exclude_prefixes_{};
};

namespace detail {

class static_root_access;
struct static_root_state;
class standalone_document_root_publisher_state;
struct document_root_publisher_access;

}  // namespace detail

// An immutable index of a static root, built once by this constructor and
// never refreshed directly. For a configured static root the application's
// one refresher rebuilds a replacement off the workers, and each worker adopts
// it between requests.
// Relative URL keys use the generic UTF-8 form on every platform; filesystem
// I/O keeps native paths.
// Each entry records the file's size, ETag, Last-Modified and an
// identity (device, inode, modification time); serving a request looks the file
// up in that index rather than touching the directory again, so the immutable
// path costs no directory syscalls.
//
// For a standalone static_root_snapshot, changing the tree does not take effect and is
// not silently tolerated either:
//
//   - A modified file fails its identity check when opened, and that request
//     errors out. Serving it from the stale index would mean sending the old
//     size for new content -- a truncated or misaligned body -- so the check
//     fails closed on purpose.
//   - A newly added file is not in the index and answers 404.
//   - A deleted file fails to open and errors out.
//   - If any filesystem operation fails while an index is being built, the
//     build fails as a whole. Refresh therefore keeps the previous complete
//     index instead of publishing a partial one.
//
// These states persist until a new static_root_snapshot is constructed. application document
// roots replace it after the next successful refresh (every second by default);
// a standalone static_root_snapshot does not. Resident files are served from the
// snapshot's memory until that refresh instead of failing closed on a disk
// edit. Both owners configure residency through static_root_options;
// a standalone static_root_snapshot never owns refresh or compression.
struct static_file_metadata final {
    std::string_view content_type_{};
    std::string_view cache_control_{};
    std::string_view etag_{};
    std::string_view last_modified_{};
    std::uint64_t size_{0};
    bool directly_servable_{true};
};

class static_root_snapshot final {
public:
    // Synchronous directory scan & ETag indexing. Must not be called on an
    // active worker event loop thread (throws std::logic_error); use
    // open_async() inside worker coroutines.
    explicit static_root_snapshot(const std::filesystem::path& root, static_root_options options = {});

    // Offloads directory traversal, identity capture, ETag computation, and
    // resident preloading onto `pool` (or the current/explicit worker's pool)
    // and resumes on the calling worker. If the explicit pool retires before
    // submission, awaiting the task throws blocking_operation_rejected.
    [[nodiscard]] static task<static_root_snapshot> open_async(blocking_pool& pool, std::filesystem::path root, static_root_options options = {}, operation_options operation = {});
    static task<static_root_snapshot> open_async(blocking_pool&&, std::filesystem::path, static_root_options = {}, operation_options = {}) = delete;
    [[nodiscard]] static task<static_root_snapshot> open_async(worker_ref worker, std::filesystem::path root, static_root_options options = {}, operation_options operation = {});
    [[nodiscard]] static task<static_root_snapshot> open_async(std::filesystem::path root, static_root_options options = {}, operation_options operation = {});

    ~static_root_snapshot();

    static_root_snapshot(const static_root_snapshot&) = delete;
    static_root_snapshot& operator=(const static_root_snapshot&) = delete;
    static_root_snapshot(static_root_snapshot&&) noexcept;
    static_root_snapshot& operator=(static_root_snapshot&&) noexcept;

    [[nodiscard]] bool valid() const noexcept {
        return state_ != nullptr;
    }
    [[nodiscard]] std::filesystem::path path() const;
    [[nodiscard]] std::size_t entry_count() const noexcept;
    // Exact normalized relative-path lookup (e.g. "assets/app.js"); borrows this static_root_snapshot.
    [[nodiscard]] std::optional<static_file_metadata> find(std::string_view relative_path) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<static_file_metadata> find(std::string_view) const&& = delete;
    // Normalizes `relative_path` and resolves directory index files; returns nullopt
    // on dot-segment/invalid paths or unindexed entries without touching the filesystem.
    [[nodiscard]] std::optional<static_file_metadata> resolve(std::string_view relative_path) const& RUVIA_LIFETIMEBOUND;
    std::optional<static_file_metadata> resolve(std::string_view) const&& = delete;

private:
    explicit static_root_snapshot(std::shared_ptr<detail::static_root_state> state) noexcept;
    friend class detail::static_root_access;

    std::shared_ptr<detail::static_root_state> state_;
};

// Shared static-root configuration for both application::set_static_root() and
// standalone static_root_publisher. When refresh_interval_ is std::nullopt,
// periodic full-tree rebuilds are disabled (snapshots update only when
// refresh_now() is invoked); when set, refresh_interval_ must be > 0.
struct static_root_publisher_config final {
    std::filesystem::path root_{};
    static_root_options static_options_{};
    std::optional<timeout_duration> refresh_interval_{std::chrono::seconds(1)};
    bool precompress_gzip_{false};
    bool precompress_brotli_{false};
    bool precompress_zstd_{false};
    std::size_t precompress_min_bytes_{1024};
    std::size_t precompress_max_bytes_{std::size_t{256} * 1024};
};

// Composable, thread-safe publisher of immutable static_root_snapshot snapshots,
// independent of application(). Copies share one publisher state and may be
// mounted onto per-worker routers (router::set_static_root) or consumed
// directly via snapshot() inside http_server callbacks.
//
// Resident limits default to 64 KiB per file and 16 MiB total; std::nullopt
// disables residency and 0 throws std::invalid_argument. When refresh_interval_
// is std::nullopt, no background full-tree scan runs and snapshots change only
// on explicit refresh_now() calls. Failed refreshes keep the previous complete
// snapshot active and increment refresh_failures().
class static_root_publisher final {
public:
    // Synchronous directory scan, resident preloading, and precompression.
    // Must not be called on an active worker event loop thread (throws
    // std::logic_error); use open_async() inside worker coroutines.
    explicit static_root_publisher(static_root_publisher_config config);

    // Offloads initial directory scan, resident preloading, and precompression
    // onto `worker`'s blocking pool and resumes on `worker`.
    [[nodiscard]] static task<static_root_publisher> open_async(const worker_ref& worker, static_root_publisher_config config, operation_options options = {});

    static_root_publisher(const static_root_publisher&) noexcept = default;
    static_root_publisher& operator=(const static_root_publisher&) noexcept = default;
    static_root_publisher(static_root_publisher&&) noexcept = default;
    static_root_publisher& operator=(static_root_publisher&&) noexcept = default;
    ~static_root_publisher();

    [[nodiscard]] bool valid() const noexcept {
        return state_ != nullptr;
    }

    [[nodiscard]] std::filesystem::path path() const;
    [[nodiscard]] std::optional<timeout_duration> refresh_interval() const noexcept;
    [[nodiscard]] std::size_t refresh_failures() const noexcept;
    // Monotonic snapshot generation starting at 1; advances only when a rebuild
    // publishes a changed tree.
    [[nodiscard]] std::uint64_t generation() const noexcept;

    // Returns the currently published immutable snapshot. Safe from any thread.
    [[nodiscard]] std::shared_ptr<const static_root_snapshot> snapshot() const;

    // Rebuilds the root synchronously on the calling thread and atomically
    // publishes the new snapshot if the tree changed. Returns true when a new
    // snapshot was published, false when unchanged or when the rebuild failed.
    // Must not be called on an active worker thread (throws std::logic_error);
    // use refresh_now(worker, stop) inside worker coroutines.
    [[nodiscard]] bool refresh_now();

    // Rebuilds the root off the worker on its blocking pool and atomically
    // publishes the new snapshot if the tree changed.
    [[nodiscard]] task<bool> refresh_now(const worker_ref& worker, const stop_token& stop = {});

    // Periodic refresh loop for caller-managed runtimes. Returns immediately
    // without arming a timer when refresh_interval() is std::nullopt.
    [[nodiscard]] task<void> run_periodic_refresh(const worker_ref& worker, const stop_token& stop = {});

private:
    explicit static_root_publisher(std::shared_ptr<detail::standalone_document_root_publisher_state> state) noexcept;
    friend struct detail::document_root_publisher_access;

    std::shared_ptr<detail::standalone_document_root_publisher_state> state_;
};

}  // namespace ruvia
