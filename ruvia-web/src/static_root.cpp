#include "ruvia/static_root.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "fnv1a.h"
#include "response_file.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_date.h"
#include "ruvia/http_header.h"
#include "ruvia/http_response_body.h"
#include "ruvia/worker_ref.h"
#include "static_root_index.h"

// servable file recorded with the metadata a response needs, and lookups after
// that touch only the index. A request never walks or stats the tree: a
// file-backed response opens its one indexed entry on the blocking pool and
// checks the handle against the indexed identity.

namespace ruvia {
namespace {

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

[[nodiscard]] const detail::static_root_entry* find_static_root_entry(const std::vector<detail::static_root_entry>& entries, std::string_view relative_path, std::string_view suffix = {}) noexcept {
    return detail::find_static_index_entry(entries, relative_path, [](const detail::static_root_entry& entry_value) noexcept {
        return std::string_view(entry_value.relative_path_);
    }, suffix);
}

[[nodiscard]] bool contains_static_directory(const std::vector<std::string>& directories, std::string_view relative_path) noexcept {
    return detail::find_static_index_entry(directories, relative_path, [](const std::string& directory) noexcept {
        return std::string_view(directory);
    }) != nullptr;
}

[[nodiscard]] detail::static_file_version static_root_entry_version(const detail::static_root_entry& entry_value) noexcept {
    return {entry_value.modified_seconds_, entry_value.modified_token_};
}

[[nodiscard]] bool same_static_root_entry_metadata(const detail::static_root_entry& left, const detail::static_root_entry& right) noexcept {
    return left.relative_path_ == right.relative_path_ && left.file_path_ == right.file_path_ && left.content_type_ == right.content_type_ && left.size_ == right.size_ && left.identity_ == right.identity_ && left.modified_token_ == right.modified_token_ && left.modified_seconds_ == right.modified_seconds_ && left.etag_ == right.etag_ && left.last_modified_ == right.last_modified_ && left.directly_servable_ == right.directly_servable_;
}

[[nodiscard]] const detail::static_root_entry* find_fresh_sidecar_entry(const detail::static_root_state& state, std::string_view relative_path, detail::static_file_version identity, std::string_view suffix) noexcept {
    const auto* variant = find_static_root_entry(state.entries_, relative_path, suffix);
    if (variant == nullptr || !static_root_entry_version(*variant).at_least_as_new_as(identity)) {
        return nullptr;
    }
    return variant;
}

[[nodiscard]] const detail::static_root_memory_variant* find_memory_variant(const detail::static_root_entry& entry_value, http_content_coding coding) noexcept {
    for (const auto& variant : entry_value.memory_variants_) {
        if (variant.content_coding_ == coding) {
            return &variant;
        }
    }
    return nullptr;
}

// Reuses an unchanged file's encoded bytes from the previous snapshot. The
// buffer is immutable, so the new snapshot shares it instead of copying it.
void share_memory_variant(detail::static_root_entry& entry_value, const detail::static_root_memory_variant& source_value) {
    auto& stored = entry_value.memory_variants_.emplace_back();
    stored.content_coding_ = source_value.content_coding_;
    stored.bytes_ = source_value.bytes_;
    stored.modified_token_ = source_value.modified_token_;
    stored.modified_seconds_ = source_value.modified_seconds_;
    stored.etag_ = source_value.etag_;
    stored.last_modified_ = source_value.last_modified_;
}

// The path an indexed file is opened by: on POSIX the part beneath the
// retained root handle (every entry path is the canonical root joined with
// its relative path, so it starts right after the root and its separator),
// on Windows the canonical path itself.
[[nodiscard]] const http_native_path_char* static_root_open_path([[maybe_unused]] const detail::static_root_state& state_value, const http_native_path_char* file_path) noexcept {
#if defined(__unix__)
    const auto& root_path = state_value.root_;
    return file_path + root_path.size() + (root_path.ends_with('/') ? 0 : 1);
#else
    return file_path;
#endif
}

// Opens an indexed file the way every use does (static_root_entry_open is the
// per-request form). On POSIX it is opened beneath the retained root handle
// without following a symlink in any component, so a path swapped after
// indexing cannot reach outside the root. Windows opens the canonical path;
// the identity check against the index is its guard.
[[nodiscard]] detail::native_file_descriptor open_static_root_file(const detail::static_root_state& state_value, const http_native_path_char* file_path, std::error_code& ec) noexcept {
#if defined(__unix__)
    return detail::open_native_file_beneath(state_value.root_directory_->get(), static_root_open_path(state_value, file_path), ec);
#else
    return detail::open_native_file(static_root_open_path(state_value, file_path), ec);
#endif
}

// A file that changed (or vanished) since it was indexed yields nothing: only
// that entry loses its variants and stays file-backed, validated per request.
[[nodiscard]] std::optional<std::string> read_static_root_entry_bytes(const detail::static_root_state& state_value, const detail::static_root_entry& entry_value) {
    if (entry_value.size_ > static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)())) {
        throw std::runtime_error("static file is too large to buffer");
    }
    const auto size = static_cast<std::size_t>(entry_value.size_);
    // Read and revalidate through one handle: the kept bytes are exactly those
    // of the indexed snapshot, with no path re-resolution in between.
    std::error_code ec;
    const auto input = open_static_root_file(state_value, entry_value.file_path_.c_str(), ec);
    if (ec || detail::validate_native_file(input.get(), entry_value.identity_, entry_value.size_)) {
        return std::nullopt;
    }
    std::string bytes;
    bytes.resize(size);
    if ((size != 0 && detail::read_native_file_at(input.get(), 0, bytes.data(), size)) || detail::validate_native_file(input.get(), entry_value.identity_, entry_value.size_)) {
        return std::nullopt;
    }
    return bytes;
}

void store_precompressed_variant(detail::static_root_entry& entry_value, http_content_coding coding, std::string encoded, bool emit_response_validators) {
    auto bytes = std::make_shared<const std::string>(std::move(encoded));
    auto& variant = entry_value.memory_variants_.emplace_back();
    variant.content_coding_ = coding;
    variant.modified_token_ = entry_value.modified_token_;
    variant.modified_seconds_ = entry_value.modified_seconds_;
    variant.bytes_ = std::move(bytes);
    if (emit_response_validators) {
        variant.etag_ = detail::make_static_file_snapshot_etag(variant.bytes_->size(), entry_value.modified_token_, entry_value.identity_, coding);
        variant.last_modified_ = entry_value.last_modified_;
    }
}

template <typename t_type>
void hash_value(std::uint64_t& hash, t_type value) noexcept {
    static_assert(std::is_integral_v<t_type>);
    hash = detail::fnv1a_accumulate_integer(hash, static_cast<std::uint64_t>(value));
}

[[nodiscard]] std::uint64_t static_root_fingerprint(const detail::static_root_state& state_value) noexcept {
    std::uint64_t hash = detail::fnv1a_offset_basis;
#if defined(__unix__)
    // A root directory replaced by another one with an identical index is
    // still a different snapshot: requests open entries relative to it.
    hash_value(hash, state_value.root_identity_.device_);
    hash_value(hash, state_value.root_identity_.inode_);
#endif
    hash_value(hash, state_value.entries_.size());
    for (const auto& entry : state_value.entries_) {
        hash = detail::fnv1a_accumulate(hash, entry.relative_path_);
        hash_value(hash, entry.size_);
        hash_value(hash, entry.modified_token_);
        hash_value(hash, entry.modified_seconds_);
        hash_value(hash, entry.identity_.requires_validation());
        for (const auto word : entry.identity_.words()) {
            hash_value(hash, word);
        }
        hash_value(hash, entry.directly_servable_);
    }
    return hash;
}

}  // namespace

detail::static_root_config_storage detail::static_root_access::copy_config(const static_root& root) {
    return static_root_config_storage(root.state_->config_);
}

std::string_view detail::static_root_access::index_file(const static_root& root) noexcept {
    return root.state_->config_.index_file_;
}

bool detail::static_root_access::has_directory_index(const static_root& root) noexcept {
    return !root.state_->config_.index_file_.empty();
}

bool detail::static_root_access::has_sidecars(const static_root& root) noexcept {
    return root.state_->has_sidecars_;
}

std::optional<detail::static_root_entry_view> detail::static_root_access::find(const static_root& root, std::string_view relative_path) noexcept {
    const auto& state = *root.state_;
    const auto* entry = find_static_root_entry(state.entries_, relative_path);
    if (entry == nullptr || !entry->directly_servable_) {
        return std::nullopt;
    }
    return entry_view(state, *entry);
}

std::optional<detail::static_root_entry_view> detail::static_root_access::find_fresh_sidecar(const static_root& root, std::string_view relative_path, static_file_version identity, std::string_view suffix) noexcept {
    const auto& state = *root.state_;
    if (const auto* entry = find_fresh_sidecar_entry(state, relative_path, identity, suffix)) {
        return entry_view(state, *entry);
    }
    return std::nullopt;
}

detail::static_root_entry_view detail::static_root_access::entry_view(const static_root_state& state, const static_root_entry& entry) noexcept {
    return static_root_entry_view(entry.file_path_.c_str(), entry.content_type_, state.config_.cache_control_, entry.etag_, entry.last_modified_, entry.size_, entry.identity_, entry.modified_token_, entry.modified_seconds_, state.config_.range_requests_, state.config_.response_validators_, entry.directly_servable_, &entry.memory_variants_, entry.resident_bytes_ ? &entry.resident_bytes_ : nullptr);
}

bool detail::static_root_access::is_indexed_directory(const static_root& root, std::string_view relative_path) noexcept {
    if (!has_directory_index(root)) {
        return false;
    }
    return contains_static_directory(root.state_->directories_, relative_path);
}

namespace {

[[nodiscard]] std::optional<detail::static_root_entry_view> resolve_normalized_static_root_entry(const static_root& root, bool directory_slash, std::string_view& relative, std::string& storage) {
    auto entry_value = directory_slash ? std::optional<detail::static_root_entry_view>{} : detail::static_root_access::find(root, relative);
    if (!entry_value.has_value() && detail::static_root_access::is_indexed_directory(root, relative)) {
        // A normalized path never ends with '/'.
        const auto index = detail::static_root_access::index_file(root);
        // reserve() may invalidate a normalized path borrowed from storage.
        const bool copy_relative = relative.data() != storage.data();
        storage.reserve(relative.size() + (relative.empty() ? 0U : 1U) + index.size());
        if (copy_relative) {
            storage.assign(relative.data(), relative.size());
        }
        if (!storage.empty()) {
            storage.push_back('/');
        }
        storage.append(index.data(), index.size());
        relative = storage;
        entry_value = detail::static_root_access::find(root, relative);
    }
    return entry_value;
}

}  // namespace

detail::static_root_access::lookup_result detail::static_root_access::resolve(const static_root& root, std::string_view& relative, std::string& storage) {
    const bool directory_slash = !relative.empty() && (relative.back() == '/' || relative.back() == '\\');
    const auto normalized = normalize_static_relative_path(relative, storage);
    if (!normalized.has_value()) {
        return {.status_ = static_root_lookup_status::invalid_path};
    }
    relative = *normalized;
    if (relative.empty() && !has_directory_index(root)) {
        return {.status_ = static_root_lookup_status::no_directory_index};
    }
    auto entry_value = resolve_normalized_static_root_entry(root, directory_slash, relative, storage);
    if (!entry_value.has_value()) {
        return {.status_ = static_root_lookup_status::not_found};
    }
    return {.status_ = static_root_lookup_status::found, .entry_ = std::move(entry_value)};
}

std::uint64_t detail::static_root_access::fingerprint(const static_root& root) noexcept {
    return root.state_->fingerprint_;
}

namespace {

void install_entry_variants(const detail::static_root_state& state, detail::static_root_entry& entry, const detail::static_root_entry* previous, const detail::static_root_precompression_options& options, bool emit_response_validators) {
    std::optional<std::string> plain;
    const std::string* plain_bytes = entry.resident_bytes_.get();
    const auto identity = static_root_entry_version(entry);
    for (const auto& sidecar : detail::static_precompression_sidecars) {
        const auto coding = sidecar.content_coding_;
        if (!options.enabled(coding) || (state.has_sidecars_ && find_fresh_sidecar_entry(state, entry.relative_path_, identity, sidecar.suffix_) != nullptr)) {
            continue;
        }
        if (previous != nullptr) {
            if (const auto* variant = find_memory_variant(*previous, coding)) {
                share_memory_variant(entry, *variant);
                continue;
            }
        }
        if (plain_bytes == nullptr) {
            plain = read_static_root_entry_bytes(state, entry);
            if (!plain) {
                entry.memory_variants_.clear();
                return;
            }
            plain_bytes = &*plain;
        }
        if (plain_bytes->empty()) {
            continue;
        }
        auto encoded = encode_http_content(coding, *plain_bytes, {.max_encoded_bytes_ = plain_bytes->size() - 1});
        if (encoded) {
            store_precompressed_variant(entry, coding, std::move(*encoded), emit_response_validators);
        }
    }
}

}  // namespace

void detail::static_root_access::prepare_bodies(static_root& root, const static_root* previous, const static_root_resident_options& resident, const static_root_precompression_options& precompression) {
    const bool keep_resident = resident.enabled();
    const bool prepare_compressed = precompression.enabled();
    if (!keep_resident && !prepare_compressed) {
        return;
    }
    auto& state = *root.state_;
    const auto* previous_state = previous == nullptr ? nullptr : previous->state_.get();
    const bool emit_response_validators = state.config_.response_validators_ == static_response_validator_policy::emit;
    auto remaining = resident.budget_bytes_;
    for (auto& entry : state.entries_) {
        const bool retain = keep_resident && entry.size_ <= resident.max_file_bytes_ && entry.size_ <= remaining;
        const bool compress = prepare_compressed && entry.directly_servable_ && entry.size_ >= precompression.min_bytes_ && entry.size_ <= precompression.max_bytes_ && is_http_media_type_compressible(entry.content_type_);
        if (!retain && !compress) {
            continue;
        }

        const auto* prior = previous_state != nullptr ? find_static_root_entry(previous_state->entries_, entry.relative_path_) : nullptr;
        const auto* reusable = prior != nullptr && (compress || prior->resident_bytes_) && same_static_root_entry_metadata(entry, *prior) ? prior : nullptr;

        if (retain) {
            if (reusable != nullptr && reusable->resident_bytes_) {
                entry.resident_bytes_ = reusable->resident_bytes_;
            } else if (auto bytes = read_static_root_entry_bytes(state, entry)) {
                entry.resident_bytes_ = std::make_shared<const std::string>(std::move(*bytes));
            }
            if (entry.resident_bytes_) {
                remaining -= static_cast<std::size_t>(entry.size_);
            }
        }
        if (compress) {
            install_entry_variants(state, entry, reusable, precompression, emit_response_validators);
        }
    }
}

detail::static_root_entry_open detail::static_root_access::entry_open(const static_root_state& state_value, const static_root_entry_view& entry, bool checked) {
    http_native_path_string open_path(static_root_open_path(state_value, entry.file_path()));
#if defined(__unix__)
    return static_root_entry_open(state_value.root_directory_, std::move(open_path), entry.identity(), entry.size(), checked);
#else
    return static_root_entry_open(std::move(open_path), entry.identity(), entry.size(), checked);
#endif
}

detail::static_root_entry_open detail::static_root_access::entry_open(const static_root& root, const static_root_entry_view& entry, bool checked) {
    return entry_open(*root.state_, entry, checked);
}

http_response_file_descriptor detail::static_root_entry_open::operator()() const noexcept {
    std::error_code ec;
#if defined(__unix__)
    auto input = detail::open_native_file_beneath(root_directory_->get(), open_path_.c_str(), ec);
#else
    auto input = detail::open_native_file(open_path_.c_str(), ec);
#endif
    if (ec || (checked_ && detail::validate_native_file(input.get(), identity_, size_))) {
        return {};
    }
    return adopt_response_file_descriptor(std::move(input));
}

bool detail::static_root_access::same_snapshot(const static_root& left, const static_root& right) noexcept {
    const auto& lhs = *left.state_;
    const auto& rhs = *right.state_;
    if (lhs.root_ != rhs.root_ || lhs.directories_ != rhs.directories_ || lhs.entries_.size() != rhs.entries_.size()) {
        return false;
    }
#if defined(__unix__)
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
#if defined(__unix__)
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
        state_value.directories_.push_back({});
    }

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
        auto relative = detail::static_file_utf8_string(file_path.lexically_relative(canonical_root));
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
                state_value.directories_.push_back(std::move(relative));
            }
            continue;
        }
        if (!std::filesystem::is_regular_file(status)) {
            continue;
        }
        const auto extension = detail::lower_static_file_extension_from_utf8(relative);
        const bool is_sidecar_extension = detail::is_precompressed_sidecar_extension(extension);
        const bool directly_servable = detail::file_type_allowed(extension, config);
        bool usable_as_sidecar = false;
        if (!directly_servable && is_sidecar_extension) {
            const auto stem_view = std::string_view(relative).substr(0, relative.size() - extension.size());
            usable_as_sidecar = detail::file_type_allowed(detail::lower_static_file_extension_from_utf8(stem_view), config);
        }
        if (!directly_servable && !usable_as_sidecar) {
            continue;
        }
        // The entry is opened beneath the retained root, the way a request
        // opens it: a directory swapped for a symlink after it was listed
        // fails the snapshot instead of indexing a file outside the root.
        http_native_path_string native_path;
        http_assign_native_path(native_path, file_path);
        ec.clear();
        const auto snapshot = [&] {
            const auto input = open_static_root_file(state_value, native_path.c_str(), ec);
            return ec ? detail::response_file_snapshot{} : detail::snapshot_native_file(input.get(), ec);
        }();
        if (ec) {
            throw std::filesystem::filesystem_error("snapshot static file root entry", file_path, ec);
        }
        const auto emit_response_validators = config.response_validators_ == static_response_validator_policy::emit;
        detail::static_root_entry entry;
        entry.relative_path_ = std::move(relative);
        entry.file_path_ = std::move(native_path);
        entry.content_type_ = detail::content_type_for(extension, config);
        entry.size_ = snapshot.size_;
        entry.identity_ = snapshot.identity_;
        entry.modified_token_ = snapshot.modified_token_;
        entry.modified_seconds_ = snapshot.modified_seconds_;
        entry.directly_servable_ = directly_servable;
        if (emit_response_validators) {
            entry.etag_ = detail::make_static_file_snapshot_etag(snapshot.size_, snapshot.modified_token_, snapshot.identity_);
            if (const auto date = format_http_date(snapshot.modified_seconds_)) {
                entry.last_modified_.assign(date->data(), date->size());
            }
        }
        if (state_value.entries_.empty()) {
            state_value.entries_.reserve(8);
        }
        if (is_sidecar_extension) {
            state_value.has_sidecars_ = true;
        }
        if (directly_servable) {
            ++state_value.servable_count_;
        }
        state_value.entries_.push_back(std::move(entry));
    }
    if (ec) {
        throw std::filesystem::filesystem_error("iterate static file root", canonical_root, ec);
    }
    std::ranges::sort(state_value.entries_, [](const detail::static_root_entry& left, const detail::static_root_entry& right) {
        return left.relative_path_ < right.relative_path_;
    });
    std::ranges::sort(state_value.directories_);
    state_value.directories_.erase(std::ranges::unique(state_value.directories_).begin(), state_value.directories_.end());
#if defined(__unix__)
    // The walk resolved the root by path. Publish only when that path still
    // names the retained directory, so requests open entries in the indexed
    // directory rather than in one swapped in while the index was built.
    if (detail::native_directory_path_identity(state_value.root_.c_str(), ec) != state_value.root_identity_ || ec) {
        throw std::filesystem::filesystem_error("static file root changed while it was indexed", canonical_root, ec ? ec : std::make_error_code(std::errc::state_not_recoverable));
    }
#endif
    state_value.fingerprint_ = static_root_fingerprint(state_value);
    return state;
}

}  // namespace

static_root detail::static_root_access::make(const std::filesystem::path& root, static_root_config_storage config) {
    return static_root(build_static_root_state(root, std::move(config)));
}

static_root::static_root(std::shared_ptr<detail::static_root_state> state) noexcept :
    state_(std::move(state)) {}

static_root::static_root(const std::filesystem::path& root, static_root_options options) :
    state_([&] {
        if (worker_ref::current().valid()) {
            throw std::logic_error("synchronous static_root construction must not run on an active worker; use static_root::open_async()");
        }
        return build_static_root_state(root, {root, options});
    }()) {
    detail::static_root_access::prepare_bodies(*this, nullptr, detail::make_static_root_resident_options(options), {});
}

static_root::static_root(static_root&&) noexcept = default;
static_root& static_root::operator=(static_root&&) noexcept = default;
static_root::~static_root() = default;

namespace {

[[nodiscard]] task<static_root> open_static_root_offloaded(blocking_pool* pool, worker_ref worker, std::filesystem::path root, detail::static_root_config_storage config, detail::static_root_resident_options resident, operation_options operation) {
    auto work = [root_path = std::move(root), cfg = std::move(config), resident]() mutable {
        auto built = detail::static_root_access::make(root_path, std::move(cfg));
        detail::static_root_access::prepare_bodies(built, nullptr, resident, {});
        return built;
    };
    auto result = pool != nullptr ? co_await ruvia::run_blocking(*pool, std::move(worker), std::move(work), std::move(operation)) : co_await ruvia::run_blocking(std::move(worker), std::move(work), std::move(operation));
    co_return std::move(result).take_value();
}

}  // namespace

task<static_root> static_root::open_async(blocking_pool& pool, std::filesystem::path root, static_root_options options, operation_options operation) {
    const auto worker = worker_ref::current();
    if (!worker.valid()) {
        throw std::logic_error("static_root::open_async requires an active worker context");
    }
    detail::static_root_config_storage config(root, options);
    const auto resident = detail::make_static_root_resident_options(options);
    return open_static_root_offloaded(&pool, worker, std::move(root), std::move(config), resident, std::move(operation));
}

task<static_root> static_root::open_async(worker_ref worker, std::filesystem::path root, static_root_options options, operation_options operation) {
    if (!worker.valid()) {
        throw std::invalid_argument("static_root::open_async requires a valid worker");
    }
    detail::static_root_config_storage config(root, options);
    const auto resident = detail::make_static_root_resident_options(options);
    return open_static_root_offloaded(nullptr, std::move(worker), std::move(root), std::move(config), resident, std::move(operation));
}

task<static_root> static_root::open_async(std::filesystem::path root, static_root_options options, operation_options operation) {
    const auto worker = worker_ref::current();
    if (!worker.valid()) {
        throw std::logic_error("static_root::open_async without worker_ref must run on an active worker");
    }
    return open_async(worker, std::move(root), std::move(options), std::move(operation));
}

std::filesystem::path static_root::path() const {
    return state_ ? http_make_path_from_native_path(state_->root_) : std::filesystem::path{};
}

namespace {

[[nodiscard]] static_file_metadata to_static_file_metadata(const detail::static_root_entry_view& entry) noexcept {
    return {
        .content_type_ = entry.content_type(),
        .cache_control_ = entry.get_cache_control(),
        .etag_ = entry.etag(),
        .last_modified_ = entry.last_modified(),
        .size_ = entry.size(),
        .directly_servable_ = entry.directly_servable(),
    };
}

}  // namespace

std::size_t static_root::entry_count() const noexcept {
    return state_ ? state_->servable_count_ : 0;
}

std::optional<static_file_metadata> static_root::find(std::string_view relative_path) const& noexcept {
    if (!state_) {
        return std::nullopt;
    }
    const auto entry = detail::static_root_access::find(*this, relative_path);
    return entry ? std::optional<static_file_metadata>(to_static_file_metadata(*entry)) : std::nullopt;
}

std::optional<static_file_metadata> static_root::resolve(std::string_view relative_path) const& {
    if (!state_) {
        return std::nullopt;
    }
    std::string storage;
    const auto resolved = detail::static_root_access::resolve(*this, relative_path, storage);
    return resolved.entry_ ? std::optional<static_file_metadata>(to_static_file_metadata(*resolved.entry_)) : std::nullopt;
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
    return find_static_index_entry(mime_types, extension, [](const static_root_mime_type_storage& mime) noexcept {
        return std::string_view(mime.extension_);
    });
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

bool file_type_allowed(std::string_view extension, const static_root_config_storage& config) {
    if (config.file_type_kind_ == static_file_type_policy::kind::all) {
        return true;
    }

    if (extension.empty() || extension == ".") {
        return false;
    }
    const auto value = extension.substr(1);
    if (config.file_type_kind_ == static_file_type_policy::kind::defaults) {
        return std::ranges::binary_search(default_static_file_types, value);
    }
    return std::ranges::binary_search(config.file_type_extensions_, value);
}

std::string content_type_for(std::string_view extension, const static_root_config_storage& config) {
    if (const auto* const mime = find_static_mime_type(config.mime_types_, extension); mime != nullptr) {
        return std::string(mime->content_type_);
    }

    const auto guessed = guess_static_file_content_type_from_extension(extension);
    if (guessed != std::string_view("application/octet-stream") || config.default_content_type_.empty()) {
        return std::string(guessed);
    }
    return std::string(config.default_content_type_);
}

std::optional<static_file_representation> select_static_file_representation(const static_root& root, std::string_view relative, const http_response_coding_selection& selection, static_root_entry_view identity) {
    if (!selection.acceptable()) {
        return std::nullopt;
    }
    const bool has_sidecars = static_root_access::has_sidecars(root);
    if ((!has_sidecars && !identity.has_memory_variants()) || (!selection.accepts(http_content_coding::brotli) && !selection.accepts(http_content_coding::zstd) && !selection.accepts(http_content_coding::gzip))) {
        if (selection.identity_accepted()) {
            return static_file_representation(identity, http_content_coding::identity);
        }
        return std::nullopt;
    }

    struct candidate final {
        http_content_coding content_coding_;
        std::optional<static_root_entry_view> entry_;
        std::optional<static_root_memory_variant_view> memory_variant_;
    };
    std::array<candidate, static_precompression_sidecars.size()> candidates{};
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        candidates[i].content_coding_ = static_precompression_sidecars[i].content_coding_;
    }

    auto available = http_response_coding_candidates::identity_only();
    const static_file_version identity_version{identity.modified_seconds(), identity.modified_token()};
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        auto& candidate = candidates[i];
        if (!selection.accepts(candidate.content_coding_)) {
            continue;
        }
        if (has_sidecars) {
            const auto suffix = static_precompression_sidecars[i].suffix_;
            if (const auto entry_value = static_root_access::find_fresh_sidecar(root, relative, identity_version, suffix)) {
                candidate.entry_ = *entry_value;
                available.include(candidate.content_coding_);
                continue;
            }
        }
        if (auto memory_variant = identity.memory_variant(candidate.content_coding_); memory_variant.has_value()) {
            candidate.memory_variant_ = *memory_variant;
            available.include(candidate.content_coding_);
        }
    }

    if (const auto chosen = selection.select(available); chosen.acceptable()) {
        if (chosen.coding() == http_content_coding::identity) {
            return static_file_representation(identity, http_content_coding::identity);
        }
        for (const auto& candidate : candidates) {
            if (candidate.content_coding_ == chosen.coding() && candidate.entry_.has_value()) {
                return static_file_representation(*candidate.entry_, candidate.content_coding_);
            }
            if (candidate.content_coding_ == chosen.coding() && candidate.memory_variant_.has_value()) {
                return static_file_representation(identity, *candidate.memory_variant_, candidate.content_coding_);
            }
        }
    }

    return std::nullopt;
}

}  // namespace detail

}  // namespace ruvia
