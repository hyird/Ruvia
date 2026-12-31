#include "ruvia/static_root.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "file/response_file.h"
#include "file/static_root_index.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_date.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_response_body.h"
#include "ruvia/url_encoding.h"
#include "ruvia/worker_ref.h"

namespace ruvia {
namespace {

inline void http_assign_native_path(http_native_path_string& output, const std::filesystem::path& path) {
    const http_native_path_view native(path.native());
    output.assign(native.data(), native.size());
}

[[nodiscard]] inline std::filesystem::path http_make_path_from_native_path(const http_native_path_string& path) {
    return std::filesystem::path(path.c_str());
}

struct static_precompression_sidecar final {
    std::string_view suffix_;
    http_content_coding content_coding_;
};

constexpr std::array<static_precompression_sidecar, 3> static_precompression_sidecars{{
    {".br", http_content_coding::brotli},
    {".zst", http_content_coding::zstd},
    {".gz", http_content_coding::gzip},
}};

enum class static_path_match : std::uint8_t { file,
    directory,
    either };

struct static_path_key final {
    std::string_view text_;
    std::uint64_t hash_;
    static_path_match match_;
    bool backslashes_{false};

    [[nodiscard]] bool matches(std::string_view indexed) const noexcept {
        if (!backslashes_) {
            return text_ == indexed;
        }
        return std::ranges::equal(text_, indexed, [](char input, char stored) noexcept {
            return (input == '\\' ? '/' : input) == stored;
        });
    }
};

// Validate decoded segments and hash the normalized bytes in the same pass.
// Only resolve folds separators; find uses the exact bytes of the URL key.
[[nodiscard]] std::optional<static_path_key> normalize_static_relative_path(std::string_view input RUVIA_LIFETIMEBOUND) noexcept {
    static_path_key key{input, detail::fnv1a_offset_basis, static_path_match::either};
    if (input.empty()) {
        return key;
    }
    const auto first = input.front();
    if (input.size() >= 2 && input[1] == ':' && ((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z'))) {
        return std::nullopt;
    }
    const auto invalid_segment = [](std::string_view segment) noexcept {
        return segment.empty() || segment == "." || segment == "..";
    };
    std::size_t begin = 0;
    for (std::size_t i = 0; i < input.size(); ++i) {
        auto byte = input[i];
        if (byte == '\0') {
            return std::nullopt;
        }
        if (byte == '/' || byte == '\\') {
            if (invalid_segment(input.substr(begin, i - begin))) {
                return std::nullopt;
            }
            begin = i + 1;
            if (begin == input.size()) {
                key.text_.remove_suffix(1);
                key.match_ = static_path_match::directory;
                return key;
            }
            key.backslashes_ |= byte == '\\';
            byte = '/';
        }
        key.hash_ = detail::fnv1a_accumulate_byte(key.hash_, static_cast<unsigned char>(byte));
    }
    if (invalid_segment(input.substr(begin))) {
        return std::nullopt;
    }
    return key;
}

constexpr auto vacant_path = std::string_view::npos;

[[nodiscard]] const detail::static_root_entry* find_static_root_entry(const detail::static_root_state& state, const static_path_key& key) noexcept {
    const auto& slots = state.path_slots_;
    if (slots.empty()) {
        return nullptr;
    }
    const auto mask = slots.size() - 1;
    for (auto slot = static_cast<std::size_t>(key.hash_) & mask; slots[slot] != vacant_path; slot = (slot + 1) & mask) {
        const auto index = slots[slot];
        if (index < state.entries_.size()) {
            const auto& file = state.entries_[index];
            if (key.match_ != static_path_match::directory && key.matches(file.relative_path_)) {
                return &file;
            }
        } else {
            const auto& directory = state.directories_[index - state.entries_.size()];
            if (key.match_ != static_path_match::file && key.matches(directory.relative_path_)) {
                return directory.index_;
            }
        }
    }
    return nullptr;
}

// A relative path (generic '/'-separated form) whose first component or any
// component after a '/' begins with '.' is hidden. Serving these by default
// leaks .env, .git/config, .htpasswd and similar secrets that happen to sit
// under a document root.
[[nodiscard]] bool has_hidden_path_segment(std::string_view relative_generic) noexcept {
    return relative_generic.starts_with('.') || (relative_generic.find("/.") != std::string_view::npos);
}

[[nodiscard]] std::filesystem::path canonical_static_root_path(const std::filesystem::path& root) {
    std::error_code ec;
    auto canonical_root = std::filesystem::weakly_canonical(root, ec);
    if (ec || !std::filesystem::is_directory(canonical_root, ec)) {
        throw std::invalid_argument("static file root not found");
    }
    return canonical_root;
}

// Paths and configuration determine the MIME type and visibility. Validators,
// directory links and encoded bytes are derived after change detection.
[[nodiscard]] bool same_static_root_entry_metadata(const detail::static_root_entry& left, const detail::static_root_entry& right) noexcept {
    const auto& a = left.snapshot_;
    const auto& b = right.snapshot_;
    return left.relative_path_ == right.relative_path_ && a.identity_ == b.identity_ && a.size_ == b.size_ && a.modified_token_ == b.modified_token_ && a.modified_seconds_ == b.modified_seconds_;
}

[[nodiscard]] const detail::static_root_variant* find_variant(const detail::static_root_entry& entry, http_content_coding coding) noexcept {
    const auto it = std::ranges::find(entry.variants_, coding, &detail::static_root_variant::content_coding_);
    return it == entry.variants_.end() ? nullptr : &*it;
}

// Directory indexes and fresh sidecars are properties of the snapshot, not
// the request. Resolve both only once, after the entry vector stops moving.
void link_static_files(detail::static_root_state& state) {
    auto path_count = state.servable_count_;
    for (const auto& entry : state.entries_) {
        const std::string_view path = entry.relative_path_;
        const auto& index = state.config_.index_file_;
        if (entry.directly_servable_ && !index.empty() && path.ends_with(index)) {
            const auto prefix = path.substr(0, path.size() - index.size());
            if (prefix.empty() || prefix.ends_with('/')) {
                const auto parent = prefix.empty() ? prefix : prefix.substr(0, prefix.size() - 1);
                const auto dir = std::ranges::lower_bound(state.directories_, parent, {}, &detail::static_root_directory::relative_path_);
                // A concurrent directory change must not bind an index to
                // the next lexicographic neighbour.
                if (dir != state.directories_.end() && dir->relative_path_ == parent) {
                    dir->index_ = &entry;
                    ++path_count;
                }
            }
        }

        for (const auto& sidecar : static_precompression_sidecars) {
            if (!path.ends_with(sidecar.suffix_)) {
                continue;
            }
            const auto stem = path.substr(0, path.size() - sidecar.suffix_.size());
            const auto base = std::ranges::lower_bound(state.entries_, stem, {}, &detail::static_root_entry::relative_path_);
            if (base != state.entries_.end() && base->relative_path_ == stem && base->directly_servable_) {
                const auto& encoded = entry.snapshot_;
                const auto& plain = base->snapshot_;
                if (std::tie(encoded.modified_seconds_, encoded.modified_token_) >= std::tie(plain.modified_seconds_, plain.modified_token_)) {
                    base->variants_.push_back({sidecar.content_coding_, &entry});
                    base->codings_.include(sidecar.content_coding_);
                }
            }
            break;
        }
    }

    // Keep URL order for residency and refresh. Only build the request index
    // when publishing a changed snapshot; probing always has a vacant slot.
    if (path_count == 0) {
        return;
    }
    auto& slots = state.path_slots_;
    slots.assign(std::bit_ceil(path_count + path_count / 2 + 1), vacant_path);
    const auto mask = slots.size() - 1;
    const auto insert = [&](std::string_view path, std::size_t index) noexcept {
        auto slot = static_cast<std::size_t>(detail::fnv1a_accumulate(detail::fnv1a_offset_basis, path)) & mask;
        while (slots[slot] != vacant_path) {
            slot = (slot + 1) & mask;
        }
        slots[slot] = index;
    };
    for (std::size_t i = 0; i < state.entries_.size(); ++i) {
        const auto& file = state.entries_[i];
        if (file.directly_servable_) {
            insert(file.relative_path_, i);
        }
    }
    for (std::size_t i = 0; i < state.directories_.size(); ++i) {
        const auto& directory = state.directories_[i];
        if (directory.index_ != nullptr) {
            insert(directory.relative_path_, state.entries_.size() + i);
        }
    }
    if (!state.config_.spa_fallback_file_.empty()) {
        if (const auto key = normalize_static_relative_path(state.config_.spa_fallback_file_)) {
            const auto* entry = find_static_root_entry(state, *key);
            if (entry != nullptr && entry->directly_servable_) {
                state.spa_fallback_entry_ = entry;
            }
        }
    }
}

// POSIX opens beneath the retained root descriptor. Windows opens the
// canonical native path and checks the resulting handle against the index.
[[nodiscard]] detail::native_file_descriptor open_static_root_file([[maybe_unused]] const detail::static_root_state& state, const detail::static_root_entry& entry, std::error_code& ec) noexcept {
#if !defined(_WIN32)
    return detail::open_native_file_beneath(state.root_directory_->get(), entry.relative_path_.c_str(), ec);
#else
    return detail::open_native_file(entry.file_path_.c_str(), ec);
#endif
}

// A changed file loses its in-memory variants and stays file-backed.
[[nodiscard]] std::optional<std::string> read_static_root_entry_bytes(const detail::static_root_state& state_value, const detail::static_root_entry& entry_value) {
    const auto& snapshot = entry_value.snapshot_;
    if (snapshot.size_ > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)())) {
        throw std::runtime_error("static file is too large to buffer");
    }
    const auto size = static_cast<std::size_t>(snapshot.size_);
    // Read and revalidate through one handle: the kept bytes are exactly those
    // of the indexed snapshot, with no path re-resolution in between.
    std::error_code ec;
    const auto input = open_static_root_file(state_value, entry_value, ec);
    if (ec || detail::validate_native_file(input.get(), snapshot.identity_, snapshot.size_)) {
        return std::nullopt;
    }
    std::string bytes;
    bytes.resize(size);
    if ((size != 0 && detail::read_native_file_at(input.get(), 0, bytes.data(), size)) || detail::validate_native_file(input.get(), snapshot.identity_, snapshot.size_)) {
        return std::nullopt;
    }
    return bytes;
}

}  // namespace

detail::static_root_access::lookup_result detail::static_root_access::resolve(const static_root_snapshot& root, std::string_view relative) noexcept {
    const auto key = normalize_static_relative_path(relative);
    if (!key) {
        return {.status_ = static_root_lookup_status::invalid_path};
    }
    const auto& state = *root.state_;
    if (relative.empty() && state.config_.index_file_.empty()) {
        return {.status_ = static_root_lookup_status::no_directory_index};
    }
    if (const auto* entry = find_static_root_entry(state, *key)) {
        return {.status_ = static_root_lookup_status::found, .entry_ = entry};
    }
    return {};
}

const detail::static_root_entry* detail::static_root_access::resolve_request(const static_root_snapshot& root, std::string_view request_path, bool allow_spa) noexcept {
    // The router supplies a decoded origin path. A missing index may fall
    // back to the SPA, but a malformed path must never reach it.
    const auto match = resolve(root, request_path.substr(1));
    const auto& state = *root.state_;
    if (match.entry_ || !allow_spa || state.spa_fallback_entry_ == nullptr || match.status_ == static_root_lookup_status::invalid_path) {
        return match.entry_;
    }
    // Missing asset requests (last path segment contains '.') stay 404.
    const auto slash = request_path.rfind('/');
    const auto last_segment = request_path.substr(slash + 1);
    if (last_segment.find('.') != std::string_view::npos) {
        return nullptr;
    }
    for (const auto& prefix : state.config_.spa_fallback_exclude_prefixes_) {
        if (prefix == "/") {
            return nullptr;
        }
        if (request_path.starts_with(prefix) && (request_path.size() == prefix.size() || request_path[prefix.size()] == '/')) {
            return nullptr;
        }
    }
    return state.spa_fallback_entry_;
}

namespace {

void install_entry_variants(const detail::static_root_state& state, detail::static_root_entry& entry, const detail::static_root_entry* previous, const detail::static_root_precompression_options& options) {
    std::optional<std::string> plain;
    const std::string* plain_bytes = entry.resident_bytes_.get();
    const auto sidecar_count = entry.variants_.size();
    for (const auto& sidecar : static_precompression_sidecars) {
        const auto coding = sidecar.content_coding_;
        if (!options.enabled(coding) || entry.codings_.contains(coding)) {
            continue;
        }
        if (previous != nullptr) {
            // A sidecar pointer is local to the old snapshot. Only a generated
            // variant can be shared when the identity file is unchanged.
            const auto* variant = find_variant(*previous, coding);
            if (variant != nullptr && std::holds_alternative<detail::static_root_memory_variant>(variant->source_)) {
                entry.variants_.push_back(*variant);
                continue;
            }
        }
        if (plain_bytes == nullptr) {
            plain = read_static_root_entry_bytes(state, entry);
            if (!plain) {
                entry.variants_.resize(sidecar_count);
                return;
            }
            plain_bytes = &*plain;
        }
        if (plain_bytes->empty()) {
            continue;
        }
        auto encoded = encode_http_content(coding, *plain_bytes, {.max_encoded_bytes_ = plain_bytes->size() - 1});
        if (encoded) {
            detail::static_root_memory_variant variant;
            variant.bytes_ = std::make_shared<const std::string>(std::move(*encoded));
            if (entry.etag_) {
                variant.etag_ = detail::format_static_file_snapshot_etag(variant.bytes_->size(), entry.snapshot_.modified_token_, entry.snapshot_.identity_, coding);
            }
            entry.variants_.push_back({coding, std::move(variant)});
        }
    }
    for (auto i = sidecar_count; i < entry.variants_.size(); ++i) {
        entry.codings_.include(entry.variants_[i].content_coding_);
    }
}

}  // namespace

void detail::static_root_access::seal(static_root_snapshot& root, const static_root_snapshot* previous, const static_root_resident_options& resident, const static_root_precompression_options& precompression) {
    auto& state = *root.state_;
    link_static_files(state);
    const bool keep_resident = resident.enabled();
    const bool prepare_compressed = precompression.enabled();
    const bool emit_validators = state.config_.response_validators_ == static_response_validator_policy::emit;
    const auto prior = previous != nullptr && previous->state_->root_ == state.root_ ? std::span<const static_root_entry>(previous->state_->entries_) : std::span<const static_root_entry>{};
    std::size_t cursor = 0;
    auto remaining = resident.budget_bytes_;
    for (auto& entry : state.entries_) {
        // Both generations are in URL order. Merge them without a separate
        // binary search for every file retained across a refresh.
        while (cursor < prior.size() && prior[cursor].relative_path_ < entry.relative_path_) {
            ++cursor;
        }
        const auto* reusable = cursor < prior.size() && same_static_root_entry_metadata(entry, prior[cursor]) ? &prior[cursor] : nullptr;
        const auto& snapshot = entry.snapshot_;
        if (emit_validators) {
            if (reusable != nullptr) {
                entry.etag_ = reusable->etag_;
                entry.last_modified_ = reusable->last_modified_;
            } else {
                entry.etag_ = format_static_file_snapshot_etag(snapshot.size_, snapshot.modified_token_, snapshot.identity_);
                entry.last_modified_ = format_http_date(snapshot.modified_seconds_);
            }
        }
        if (keep_resident && snapshot.size_ <= resident.max_file_bytes_ && snapshot.size_ <= remaining) {
            if (reusable != nullptr && reusable->resident_bytes_) {
                entry.resident_bytes_ = reusable->resident_bytes_;
            } else if (auto bytes = read_static_root_entry_bytes(state, entry)) {
                entry.resident_bytes_ = std::make_shared<const std::string>(std::move(*bytes));
            }
            if (entry.resident_bytes_) {
                remaining -= static_cast<std::size_t>(snapshot.size_);
            }
        }
        if (prepare_compressed && entry.directly_servable_ && snapshot.size_ >= precompression.min_bytes_ && snapshot.size_ <= precompression.max_bytes_ && is_http_media_type_compressible(entry.content_type_)) {
            install_entry_variants(state, entry, reusable, precompression);
        }
    }
}

bool detail::static_root_access::same_snapshot(const static_root_snapshot& left, const static_root_snapshot& right) noexcept {
    const auto& lhs = *left.state_;
    const auto& rhs = *right.state_;
    constexpr auto directory_path = &static_root_directory::relative_path_;
    if (lhs.root_ != rhs.root_ || lhs.entries_.size() != rhs.entries_.size() || !std::ranges::equal(lhs.directories_, rhs.directories_, {}, directory_path, directory_path)) {
        return false;
    }
#if !defined(_WIN32)
    if (lhs.root_identity_ != rhs.root_identity_) {
        return false;
    }
#endif
    if (lhs.config_ != rhs.config_) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.entries_.size(); ++i) {
        if (!same_static_root_entry_metadata(lhs.entries_[i], rhs.entries_[i])) {
            return false;
        }
    }
    return true;
}

namespace {

[[nodiscard]] std::shared_ptr<detail::static_root_state> build_static_root_state(const std::filesystem::path& root, detail::static_root_config_storage config_storage) {
    const auto canonical_root = canonical_static_root_path(root);
    auto state = std::make_shared<detail::static_root_state>(std::move(config_storage));
    std::error_code ec;
    auto& state_value = *state;
    http_assign_native_path(state_value.root_, canonical_root);
#if !defined(_WIN32)
    {
        auto root_directory = detail::open_native_directory(state_value.root_.c_str(), ec);
        if (ec) {
            throw std::filesystem::filesystem_error("open static file root", canonical_root, ec);
        }
        state_value.root_identity_ = detail::native_directory_handle_identity(root_directory.get(), ec);
        if (ec) {
            throw std::filesystem::filesystem_error("inspect static file root", canonical_root, ec);
        }
        state_value.root_directory_ = std::make_shared<detail::native_file_descriptor>(std::move(root_directory));
    }
#endif

    const auto& config = state_value.config_;
    const bool serve_dotfiles = config.dotfiles_ == static_dotfile_policy::serve;
    if (!config.index_file_.empty()) {
        state_value.directories_.emplace_back();
    }
#if !defined(_WIN32)
    const auto relative_offset = state_value.root_.size() + (state_value.root_.ends_with('/') ? 0U : 1U);
#endif

    // Index construction is transactional. A directory may change while it is
    // being walked, but publishing a partial snapshot would turn one transient
    // filesystem error into arbitrary 404s. Let the caller keep the previous
    // root during polling, and fail startup when there is no previous snapshot.
    std::filesystem::recursive_directory_iterator iter(canonical_root, ec);
    if (ec) {
        throw std::filesystem::filesystem_error("iterate static file root", canonical_root, ec);
    }
    const std::filesystem::recursive_directory_iterator end;
    for (; !ec && iter != end; iter.increment(ec)) {
        const auto& file_path = iter->path();
        ec.clear();
        const auto status = iter->symlink_status(ec);
        if (ec) {
            throw std::filesystem::filesystem_error("inspect static file root entry", file_path, ec);
        }
        if (std::filesystem::is_symlink(status)) {
            continue;
        }
#if !defined(_WIN32)
        // The iterator appends each component to the canonical root. Native
        // POSIX separators already match the byte-exact URL index.
        const auto relative = std::string_view(file_path.native()).substr(relative_offset);
#else
        const auto utf8 = file_path.lexically_relative(canonical_root).generic_u8string();
        std::string relative(reinterpret_cast<const char*>(utf8.data()), utf8.size());
#endif
        if (relative.empty() || relative.starts_with("../")) {
            continue;
        }
        // Default-deny hidden paths: skip dotfiles and do not descend into
        // dot-directories (.git, .ssh, ...) so their contents are never indexed.
        if (!serve_dotfiles && has_hidden_path_segment(relative)) {
            if (std::filesystem::is_directory(status)) {
                iter.disable_recursion_pending();
            }
            continue;
        }
        if (std::filesystem::is_directory(status)) {
            if (!config.index_file_.empty()) {
                state_value.directories_.push_back({.relative_path_ = std::string(relative)});
            }
            continue;
        }
        if (!std::filesystem::is_regular_file(status)) {
            continue;
        }
        const auto extension = http_ascii_lowercase(detail::static_file_extension(std::string_view(relative)));
        const bool directly_servable = config.file_type_allowed(extension);
        if (!directly_servable) {
            if (std::ranges::find(static_precompression_sidecars, extension, &static_precompression_sidecar::suffix_) == static_precompression_sidecars.end()) {
                continue;
            }
            const auto stem = std::string_view(relative).substr(0, relative.size() - extension.size());
            if (!config.file_type_allowed(http_ascii_lowercase(detail::static_file_extension(stem)))) {
                continue;
            }
        }
        // The entry is opened beneath the retained root, the way a request
        // opens it: a directory swapped for a symlink after it was listed
        // fails the snapshot instead of indexing a file outside the root.
        detail::static_root_entry entry;
#if !defined(_WIN32)
        entry.relative_path_ = relative;
#else
        entry.relative_path_ = std::move(relative);
        http_assign_native_path(entry.file_path_, file_path);
#endif
        ec.clear();
        {
            const auto input = open_static_root_file(state_value, entry, ec);
            if (!ec) {
                entry.snapshot_ = detail::snapshot_native_file(input.get(), ec);
            }
        }
        if (ec) {
            throw std::filesystem::filesystem_error("snapshot static file root entry", file_path, ec);
        }
        entry.content_type_ = config.content_type_for(extension);
        entry.directly_servable_ = directly_servable;
        if (state_value.entries_.empty()) {
            state_value.entries_.reserve(8);
        }
        if (directly_servable) {
            ++state_value.servable_count_;
        }
        state_value.entries_.push_back(std::move(entry));
    }
    if (ec) {
        throw std::filesystem::filesystem_error("iterate static file root", canonical_root, ec);
    }
    std::ranges::sort(state_value.entries_, {}, &detail::static_root_entry::relative_path_);
    constexpr auto directory_path = &detail::static_root_directory::relative_path_;
    std::ranges::sort(state_value.directories_, {}, directory_path);
    state_value.directories_.erase(std::ranges::unique(state_value.directories_, {}, directory_path).begin(), state_value.directories_.end());
#if !defined(_WIN32)
    // The walk resolved the root by path. Publish only when that path still
    // names the retained directory, so requests open entries in the indexed
    // directory rather than in one swapped in while the index was built.
    if (detail::native_directory_path_identity(state_value.root_.c_str(), ec) != state_value.root_identity_ || ec) {
        throw std::filesystem::filesystem_error("static file root changed while it was indexed", canonical_root, ec ? ec : std::make_error_code(std::errc::state_not_recoverable));
    }
#endif
    return state;
}

}  // namespace

static_root_snapshot detail::static_root_access::make(const std::filesystem::path& root, static_root_config_storage config) {
    return static_root_snapshot(build_static_root_state(root, std::move(config)));
}

static_root_snapshot::static_root_snapshot(std::shared_ptr<detail::static_root_state> state) noexcept :
    state_(std::move(state)) {}

static_root_snapshot::static_root_snapshot(const std::filesystem::path& root, static_root_options options) :
    state_([&] {
        if (worker_ref::current().valid()) {
            throw std::logic_error("synchronous static_root_snapshot construction must not run on an active worker; use static_root_snapshot::open_async()");
        }
        return build_static_root_state(root, {root, options});
    }()) {
    detail::static_root_access::seal(*this, nullptr, detail::make_static_root_resident_options(options), {});
}

static_root_snapshot::static_root_snapshot(static_root_snapshot&&) noexcept = default;
static_root_snapshot& static_root_snapshot::operator=(static_root_snapshot&&) noexcept = default;
static_root_snapshot::~static_root_snapshot() = default;

namespace {

[[nodiscard]] task<static_root_snapshot> take_static_root(task<blocking_result<static_root_snapshot>> opening) {
    auto result = co_await std::move(opening);
    co_return std::move(result).take_value();
}

// Bind the pool and own all borrowed options before returning a cold task.
[[nodiscard]] task<static_root_snapshot> open_static_root_offloaded(blocking_pool* pool, worker_ref worker, std::filesystem::path root, const static_root_options& options, operation_options operation) {
    detail::static_root_config_storage config(root, options);
    auto work = [root_path = std::move(root), cfg = std::move(config), resident = detail::make_static_root_resident_options(options)]() mutable {
        auto built = detail::static_root_access::make(root_path, std::move(cfg));
        detail::static_root_access::seal(built, nullptr, resident, {});
        return built;
    };
    return take_static_root(pool != nullptr ? run_blocking(*pool, std::move(worker), std::move(work), std::move(operation)) : run_blocking(std::move(worker), std::move(work), std::move(operation)));
}

}  // namespace

task<static_root_snapshot> static_root_snapshot::open_async(blocking_pool& pool, std::filesystem::path root, static_root_options options, operation_options operation) {
    auto worker = worker_ref::current();
    if (!worker.valid()) {
        throw std::logic_error("static_root::open_async requires an active worker context");
    }
    return open_static_root_offloaded(&pool, std::move(worker), std::move(root), options, std::move(operation));
}

task<static_root_snapshot> static_root_snapshot::open_async(worker_ref worker, std::filesystem::path root, static_root_options options, operation_options operation) {
    if (!worker.valid()) {
        throw std::invalid_argument("static_root::open_async requires a valid worker");
    }
    return open_static_root_offloaded(nullptr, std::move(worker), std::move(root), options, std::move(operation));
}

task<static_root_snapshot> static_root_snapshot::open_async(std::filesystem::path root, static_root_options options, operation_options operation) {
    auto worker = worker_ref::current();
    if (!worker.valid()) {
        throw std::logic_error("static_root::open_async without worker_ref must run on an active worker");
    }
    return open_static_root_offloaded(nullptr, std::move(worker), std::move(root), options, std::move(operation));
}

std::filesystem::path static_root_snapshot::path() const {
    return state_ ? http_make_path_from_native_path(state_->root_) : std::filesystem::path{};
}

namespace {

[[nodiscard]] static_file_metadata to_static_file_metadata(const detail::static_root_state& state, const detail::static_root_entry& entry) noexcept {
    return {
        .content_type_ = entry.content_type_,
        .cache_control_ = state.config_.cache_control_,
        .etag_ = detail::static_validator_text(entry.etag_),
        .last_modified_ = detail::static_validator_text(entry.last_modified_),
        .size_ = entry.snapshot_.size_,
        .directly_servable_ = entry.directly_servable_,
    };
}

}  // namespace

std::size_t static_root_snapshot::entry_count() const noexcept {
    return state_ ? state_->servable_count_ : 0;
}

std::optional<static_file_metadata> static_root_snapshot::find(std::string_view relative_path) const& noexcept {
    if (!state_) {
        return std::nullopt;
    }
    const auto* entry = find_static_root_entry(*state_, {relative_path, detail::fnv1a_accumulate(detail::fnv1a_offset_basis, relative_path), static_path_match::file});
    return entry ? std::optional<static_file_metadata>(to_static_file_metadata(*state_, *entry)) : std::nullopt;
}

std::optional<static_file_metadata> static_root_snapshot::resolve(std::string_view relative_path) const& {
    if (!state_) {
        return std::nullopt;
    }
    const auto resolved = detail::static_root_access::resolve(*this, relative_path);
    return resolved.entry_ ? std::optional<static_file_metadata>(to_static_file_metadata(*state_, *resolved.entry_)) : std::nullopt;
}

namespace detail {
namespace {

void lowercase_ascii(std::string& value) noexcept {
    for (char& character : value) {
        character = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(character)));
    }
}

constexpr auto default_static_file_types = std::to_array<std::string_view>({
    "apng",
    "avif",
    "bmp",
    "css",
    "cur",
    "eot",
    "gif",
    "htm",
    "html",
    "ico",
    "jpeg",
    "jpg",
    "js",
    "json",
    "map",
    "mjs",
    "otf",
    "png",
    "svg",
    "ttf",
    "txt",
    "wasm",
    "webmanifest",
    "webp",
    "woff",
    "woff2",
    "xml",
    "xsl",
});

const static_root_mime_type_storage* find_static_mime_type(const std::vector<static_root_mime_type_storage>& mime_types, std::string_view extension) noexcept {
    constexpr std::size_t linear_lookup_limit = 8;
    constexpr auto key = &static_root_mime_type_storage::extension_;
    if (mime_types.size() <= linear_lookup_limit) {
        const auto it = std::ranges::find(mime_types, extension, key);
        return it != mime_types.end() ? &*it : nullptr;
    }
    const auto it = std::ranges::lower_bound(mime_types, extension, {}, key);
    return it != mime_types.end() && it->extension_ == extension ? &*it : nullptr;
}

[[nodiscard]] bool valid_static_name(std::string_view name) noexcept {
    using namespace std::string_view_literals;
    return name != "." && name != ".." && name.find_first_of("/\\\0"sv) == std::string_view::npos;
}

}  // namespace

static_root_config_storage::static_root_config_storage(const std::filesystem::path& root, const static_root_options& options) :
    file_type_kind_(options.file_types_.kind_),
    range_requests_(options.range_requests_),
    response_validators_(options.response_validators_),
    dotfiles_(options.dotfiles_) {
    if (root.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos) {
        throw std::invalid_argument("static file root contains a null character");
    }
    if (dotfiles_ != static_dotfile_policy::deny && dotfiles_ != static_dotfile_policy::serve) {
        throw std::invalid_argument("invalid static dotfile policy");
    }
    if (range_requests_ != static_range_request_policy::ignore && range_requests_ != static_range_request_policy::honor) {
        throw std::invalid_argument("invalid static range request policy");
    }
    if (response_validators_ != static_response_validator_policy::omit && response_validators_ != static_response_validator_policy::emit) {
        throw std::invalid_argument("invalid static response validator policy");
    }
    if (!is_valid_http_header_value(options.cache_control_.view()) || (!options.default_content_type_.view().empty() && !is_valid_http_content_type_field_value(options.default_content_type_.view()))) {
        throw std::invalid_argument("invalid static file header value");
    }
    if (!valid_static_name(options.index_file_.view())) {
        throw std::invalid_argument("invalid static file index name");
    }
    if (options.resident_max_bytes_ == 0U) {
        throw std::invalid_argument("static file resident max bytes must be greater than zero; use std::nullopt to disable residency");
    }
    if (options.resident_budget_bytes_ == 0U) {
        throw std::invalid_argument("static file resident budget bytes must be greater than zero; use std::nullopt to disable residency");
    }
    if (options.resident_max_bytes_ && options.resident_budget_bytes_ && *options.resident_max_bytes_ > *options.resident_budget_bytes_) {
        throw std::invalid_argument("static file resident max bytes must not exceed total resident budget");
    }

    cache_control_ = options.cache_control_.view();
    index_file_ = options.index_file_.view();
    default_content_type_ = options.default_content_type_.view();
    if (options.spa_fallback_file_.has_value()) {
        std::string_view fallback_file = *options.spa_fallback_file_;
        while (fallback_file.starts_with('/')) {
            fallback_file.remove_prefix(1);
        }
        if (fallback_file.empty() || !normalize_static_relative_path(fallback_file).has_value()) {
            throw std::invalid_argument("invalid static SPA fallback file path");
        }
        spa_fallback_file_.assign(fallback_file);
        std::ranges::replace(spa_fallback_file_, '\\', '/');
    }
    spa_fallback_exclude_prefixes_.reserve(options.spa_fallback_exclude_prefixes_.size());
    for (std::string_view prefix : options.spa_fallback_exclude_prefixes_) {
        while (prefix.size() > 1 && prefix.ends_with('/')) {
            prefix.remove_suffix(1);
        }
        // The document-root probe compares decoded path bytes, not URL
        // spellings. Decode once, before sorting and deduplicating.
        auto& stored = spa_fallback_exclude_prefixes_.emplace_back();
        const auto path = decode_url_component(prefix, stored, url_decode_mode::path);
        if (!path || !path->starts_with('/') || prefix.find_first_of("\\?#") != std::string_view::npos || !normalize_static_relative_path(path->substr(1))) {
            throw std::invalid_argument("invalid static SPA fallback exclude prefix");
        }
        if (stored.empty()) {
            stored.assign(*path);
        }
    }
    std::ranges::sort(spa_fallback_exclude_prefixes_);
    spa_fallback_exclude_prefixes_.erase(std::ranges::unique(spa_fallback_exclude_prefixes_).begin(), spa_fallback_exclude_prefixes_.end());
    mime_types_.reserve(options.mime_types_.size());
    for (const auto& mime : options.mime_types_) {
        const auto extension = mime.extension_.view();
        if (extension.empty() || !valid_static_name(extension) || mime.content_type_.view().empty() || !is_valid_http_content_type_field_value(mime.content_type_.view())) {
            throw std::invalid_argument("invalid static file mime type");
        }
        auto& stored = mime_types_.emplace_back();
        if (!extension.starts_with('.')) {
            stored.extension_.push_back('.');
        }
        stored.extension_.append(extension);
        lowercase_ascii(stored.extension_);
        stored.content_type_ = mime.content_type_.view();
    }
    constexpr auto extension_key = &static_root_mime_type_storage::extension_;
    std::ranges::sort(mime_types_, {}, extension_key);
    if (std::ranges::adjacent_find(mime_types_, {}, extension_key) != mime_types_.end()) {
        throw std::invalid_argument("duplicate static file mime extension");
    }

    const auto& extensions = options.file_types_.extensions_;
    switch (file_type_kind_) {
        case static_file_type_policy::kind::defaults:
        case static_file_type_policy::kind::all:
            if (!extensions.empty()) {
                throw std::invalid_argument("static file type extensions require only mode");
            }
            break;
        case static_file_type_policy::kind::only:
            if (extensions.empty()) {
                throw std::invalid_argument("static file type allow-list must not be empty");
            }
            file_type_extensions_.reserve(extensions.size());
            for (std::string_view extension : extensions) {
                if (extension.empty() || !valid_static_name(extension)) {
                    throw std::invalid_argument("invalid static file type");
                }
                if (extension.starts_with('.')) {
                    extension.remove_prefix(1);
                }
                lowercase_ascii(file_type_extensions_.emplace_back(extension));
            }
            std::ranges::sort(file_type_extensions_);
            file_type_extensions_.erase(std::ranges::unique(file_type_extensions_).begin(), file_type_extensions_.end());
            break;
        default:
            throw std::invalid_argument("invalid static file type mode");
    }
}

bool static_root_config_storage::file_type_allowed(std::string_view extension) const noexcept {
    if (file_type_kind_ == static_file_type_policy::kind::all) {
        return true;
    }

    if (extension.empty() || extension == ".") {
        return false;
    }
    const auto value = extension.substr(1);
    if (file_type_kind_ == static_file_type_policy::kind::defaults) {
        return std::ranges::binary_search(default_static_file_types, value);
    }
    return std::ranges::binary_search(file_type_extensions_, value);
}

std::string_view static_root_config_storage::content_type_for(std::string_view extension) const& noexcept {
    if (const auto* mime = find_static_mime_type(mime_types_, extension)) {
        return mime->content_type_;
    }
    const auto guessed = guess_static_file_content_type_from_extension(extension);
    if (guessed != "application/octet-stream" || default_content_type_.empty()) {
        return guessed;
    }
    return default_content_type_;
}

std::optional<static_file_representation> static_root_entry::select(const http_response_coding_selection& selection) const& noexcept {
    if (!selection.acceptable()) {
        return std::nullopt;
    }
    const auto chosen = selection.select(codings_);
    if (!chosen.acceptable()) {
        return std::nullopt;
    }
    if (chosen.coding() == http_content_coding::identity) {
        return static_file_representation{*this};
    }
    const auto& source = find_variant(*this, chosen.coding())->source_;
    if (const auto* sidecar = std::get_if<const static_root_entry*>(&source)) {
        return static_file_representation{**sidecar, chosen.coding()};
    }
    return static_file_representation{*this, chosen.coding(), &std::get<static_root_memory_variant>(source)};
}

std::string_view guess_static_file_content_type_from_extension(std::string_view lower_extension) noexcept {
    switch (lower_extension.size()) {
        case 3U:
            if (lower_extension == ".js") {
                return "text/javascript; charset=utf-8";
            }
            break;
        case 4U:
            if (lower_extension == ".htm") {
                return "text/html; charset=utf-8";
            }
            if (lower_extension == ".css") {
                return "text/css; charset=utf-8";
            }
            if (lower_extension == ".mjs") {
                return "text/javascript; charset=utf-8";
            }
            if (lower_extension == ".txt" || lower_extension == ".log") {
                return "text/plain; charset=utf-8";
            }
            if (lower_extension == ".png") {
                return "image/png";
            }
            if (lower_extension == ".jpg") {
                return "image/jpeg";
            }
            if (lower_extension == ".gif") {
                return "image/gif";
            }
            if (lower_extension == ".svg") {
                return "image/svg+xml";
            }
            if (lower_extension == ".bmp") {
                return "image/bmp";
            }
            if (lower_extension == ".ico" || lower_extension == ".cur") {
                return "image/vnd.microsoft.icon";
            }
            if (lower_extension == ".ttf") {
                return "font/ttf";
            }
            if (lower_extension == ".otf") {
                return "font/otf";
            }
            if (lower_extension == ".eot") {
                return "application/vnd.ms-fontobject";
            }
            if (lower_extension == ".xml" || lower_extension == ".xsl") {
                return "text/xml; charset=utf-8";
            }
            if (lower_extension == ".map") {
                return "application/json; charset=utf-8";
            }
            break;
        case 5U:
            if (lower_extension == ".html") {
                return "text/html; charset=utf-8";
            }
            if (lower_extension == ".json") {
                return "application/json; charset=utf-8";
            }
            if (lower_extension == ".jpeg") {
                return "image/jpeg";
            }
            if (lower_extension == ".wasm") {
                return "application/wasm";
            }
            if (lower_extension == ".apng") {
                return "image/apng";
            }
            if (lower_extension == ".avif") {
                return "image/avif";
            }
            if (lower_extension == ".webp") {
                return "image/webp";
            }
            if (lower_extension == ".woff") {
                return "font/woff";
            }
            break;
        case 6U:
            if (lower_extension == ".woff2") {
                return "font/woff2";
            }
            break;
        case 12U:
            if (lower_extension == ".webmanifest") {
                return "application/manifest+json; charset=utf-8";
            }
            break;
        default:
            break;
    }
    return "application/octet-stream";
}

std::array<char, static_file_etag_size> format_static_file_snapshot_etag(std::uint64_t size, std::uint64_t modified_token, http_response_file_identity identity, http_content_coding coding) noexcept {
    auto hash = fnv1a_accumulate_integer(fnv1a_offset_basis, size);
    hash = fnv1a_accumulate_integer(hash, modified_token);
    for (const auto word : identity.words()) {
        hash = fnv1a_accumulate_integer(hash, word);
    }
    if (coding != http_content_coding::identity) {
        hash = fnv1a_accumulate(hash, http_content_coding_token(coding));
    }
    std::array<std::byte, sizeof(hash)> digest{};
    for (std::size_t i = 0; i < digest.size(); ++i) {
        digest[i] = static_cast<std::byte>(hash >> ((digest.size() - 1 - i) * 8U));
    }
    std::array<char, static_file_etag_size> output{};
    output.front() = '"';
    (void)encode_lower_hex(std::span<char>(output).subspan(1, 2U * digest.size()), digest);
    output.back() = '"';
    return output;
}

}  // namespace detail

}  // namespace ruvia
