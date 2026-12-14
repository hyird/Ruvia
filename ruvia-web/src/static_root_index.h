#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "fnv1a.h"
#include "response_file.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_date.h"
#include "ruvia/http_header.h"
#include "ruvia/http_response_body.h"
#include "ruvia/static_root.h"

namespace ruvia::detail {

enum class static_root_lookup_status : std::uint8_t {
    found,
    not_found,
    no_directory_index,
    invalid_path,
};

struct static_root_mime_type_storage final {
    friend bool operator==(const static_root_mime_type_storage&, const static_root_mime_type_storage&) = default;

    std::string extension_;
    std::string content_type_;
};

// Validated, normalized, owning static-root policy.
struct static_root_config_storage final {
    static_root_config_storage(const std::filesystem::path& root, const static_root_options& options);
    static_root_config_storage(const static_root_config_storage&) = default;
    static_root_config_storage(static_root_config_storage&&) noexcept = default;
    static_root_config_storage& operator=(const static_root_config_storage&) = delete;
    static_root_config_storage& operator=(static_root_config_storage&&) noexcept = default;

    friend bool operator==(const static_root_config_storage&, const static_root_config_storage&) = default;

    [[nodiscard]] bool file_type_allowed(std::string_view extension) const noexcept;
    [[nodiscard]] std::string_view content_type_for(std::string_view extension) const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view content_type_for(std::string_view) const&& = delete;

    std::string cache_control_;
    std::string index_file_;
    std::string default_content_type_;
    std::vector<static_root_mime_type_storage> mime_types_;
    static_file_type_policy::kind file_type_kind_{static_file_type_policy::kind::defaults};
    std::vector<std::string> file_type_extensions_;
    static_range_request_policy range_requests_{static_range_request_policy::honor};
    static_response_validator_policy response_validators_{static_response_validator_policy::emit};
    static_dotfile_policy dotfiles_{static_dotfile_policy::deny};
};

struct static_root_precompression_options final {
    bool gzip_{false};
    bool brotli_{false};
    bool zstd_{false};
    std::size_t min_bytes_{1024};
    std::size_t max_bytes_{std::size_t{256} * 1024};

    [[nodiscard]] constexpr bool enabled() const noexcept {
        return gzip_ || brotli_ || zstd_;
    }

    [[nodiscard]] constexpr bool enabled(http_content_coding coding) const noexcept {
        switch (coding) {
            case http_content_coding::gzip:
                return gzip_;
            case http_content_coding::brotli:
                return brotli_;
            case http_content_coding::zstd:
                return zstd_;
            default:
                return false;
        }
    }
};

// Document-root snapshots keep the bytes of files up to max_file_bytes_, within
// budget_bytes_ for the whole snapshot, so those responses never touch the
// filesystem. Zero for either disables it.
struct static_root_resident_options final {
    std::size_t max_file_bytes_{0};
    std::size_t budget_bytes_{0};

    [[nodiscard]] constexpr bool enabled() const noexcept {
        return max_file_bytes_ != 0 && budget_bytes_ != 0;
    }
};

inline constexpr std::size_t static_file_etag_size = 2U + 2U * sizeof(std::uint64_t);

template <std::size_t width>
[[nodiscard]] std::string_view static_validator_text(const std::optional<std::array<char, width>>& bytes RUVIA_LIFETIMEBOUND) noexcept {
    return bytes ? std::string_view(bytes->data(), width) : std::string_view{};
}

struct static_root_entry;

// Encoded bytes can be shared with a later snapshot. Their modification
// time is always the identity file's, but their strong ETag is not.
struct static_root_memory_variant final {
    std::shared_ptr<const std::string> bytes_;
    std::optional<std::array<char, static_file_etag_size>> etag_;
};

struct static_root_variant final {
    http_content_coding content_coding_;
    std::variant<const static_root_entry*, static_root_memory_variant> source_;
};

// Borrows one sealed snapshot. A sidecar supplies its own file metadata;
// a generated variant shares the identity file's metadata.
struct static_file_representation final {
    const static_root_entry& entry_;
    http_content_coding content_coding_{http_content_coding::identity};
    const static_root_memory_variant* memory_variant_{nullptr};
};

struct static_root_entry final {
    http_native_path_string file_path_;
#if defined(__unix__)
    // The URL key is a suffix of the native path. Store the offset, not a
    // self-reference that would break when sorting short strings.
    std::size_t relative_offset_{0};
#else
    std::string relative_path_;
#endif
    // Borrows a literal or the nonmovable snapshot's sealed configuration.
    std::string_view content_type_;
    response_file_snapshot snapshot_;
    std::optional<std::array<char, static_file_etag_size>> etag_;
    std::optional<std::array<char, http_imf_fixdate_size>> last_modified_;
    bool directly_servable_{true};
    http_response_coding_candidates codings_{http_response_coding_candidates::identity_only()};
    std::vector<static_root_variant> variants_;
    std::shared_ptr<const std::string> resident_bytes_;

    [[nodiscard]] std::string_view relative_path() const& noexcept RUVIA_LIFETIMEBOUND {
#if defined(__unix__)
        return {file_path_.data() + relative_offset_, file_path_.size() - relative_offset_};
#else
        return relative_path_;
#endif
    }
    std::string_view relative_path() const&& = delete;

    [[nodiscard]] std::optional<static_file_representation> select(const http_response_coding_selection& selection) const& noexcept;
    std::optional<static_file_representation> select(const http_response_coding_selection&) const&& = delete;
};

struct static_root_directory final {
    std::string relative_path_;
    const static_root_entry* index_{nullptr};
};

struct static_root_state final {
    http_native_path_string root_;
    const static_root_config_storage config_;
    // Directory and sidecar links are bound after the final sort. Never
    // relocate entries after that point, even while preparing resident bytes.
    std::vector<static_root_entry> entries_;
    std::vector<static_root_directory> directories_;
    std::size_t servable_count_{0};
#if defined(__unix__)
    // The indexed root, opened once: the index snapshot and each request
    // open entries beneath it. Shared with every static_root_entry_open, so
    // an open still running on the blocking pool after its request gave up
    // never uses a descriptor this snapshot already closed.
    std::shared_ptr<const native_file_descriptor> root_directory_;
    // The directory instance root_directory_ names; the index was built from
    // the same one.
    native_directory_identity root_identity_{};
#endif

    explicit static_root_state(static_root_config_storage configured_policy) noexcept :
        config_(std::move(configured_policy)) {}

    static_root_state(const static_root_state&) = delete;
    static_root_state& operator=(const static_root_state&) = delete;
    static_root_state(static_root_state&&) = delete;
    static_root_state& operator=(static_root_state&&) = delete;
};

// One indexed file's open for a response, owning everything it reads: it runs
// on the blocking pool and may outlive the request -- and the snapshot -- that
// started it. On POSIX it opens beneath the snapshot's retained root directory
// without following a symlink in any component; on Windows it opens the
// canonical path, the identity check against the index being its guard.
class static_root_entry_open final {
public:
    // The opened handle; empty when the open failed or, for a checked open,
    // when the handle no longer holds the indexed identity and size.
    [[nodiscard]] http_response_file_descriptor operator()() const noexcept;

private:
    friend class static_root_access;

#if defined(__unix__)
    static_root_entry_open(std::shared_ptr<const native_file_descriptor> root_directory, http_native_path_string open_path, http_response_file_identity identity, std::uint64_t size, bool checked) noexcept :
        root_directory_(std::move(root_directory)),
        open_path_(std::move(open_path)),
        identity_(identity),
        size_(size),
        checked_(checked) {}
#else
    static_root_entry_open(http_native_path_string open_path, http_response_file_identity identity, std::uint64_t size, bool checked) noexcept :
        open_path_(std::move(open_path)),
        identity_(identity),
        size_(size),
        checked_(checked) {}
#endif

#if defined(__unix__)
    std::shared_ptr<const native_file_descriptor> root_directory_;
#endif
    // Beneath the root on POSIX, the canonical path on Windows; in the
    // synchronized process resource, since the pool thread may free it.
    http_native_path_string open_path_;
    http_response_file_identity identity_;
    std::uint64_t size_;
    bool checked_;
};

class static_root_access final {
public:
    [[nodiscard]] static static_root make(const std::filesystem::path& root, static_root_config_storage config);
    [[nodiscard]] static const static_root_config_storage& config(const static_root& root RUVIA_LIFETIMEBOUND) noexcept {
        return root.state_->config_;
    }

    // Only the snapshot is borrowed. Neither the request path nor any
    // normalization scratch is needed after lookup.
    struct lookup_result final {
        static_root_lookup_status status_{static_root_lookup_status::not_found};
        const static_root_entry* entry_{nullptr};
    };
    [[nodiscard]] static lookup_result resolve(const static_root& root RUVIA_LIFETIMEBOUND, std::string_view relative);
    [[nodiscard]] static bool same_snapshot(const static_root& left, const static_root& right) noexcept;
    // Bind directory and encoding links once, then populate validators and
    // resident bytes. Only matching files can reuse previously published bytes.
    static void seal(static_root& root, const static_root* previous, const static_root_resident_options& resident, const static_root_precompression_options& precompression);
    [[nodiscard]] static std::shared_ptr<const static_root_state> state_owner(const static_root& root) noexcept {
        return root.state_;
    }
    // The open of the entry's file for one response, run by the caller on the
    // blocking pool. `checked` also verifies the opened handle against the
    // indexed identity and size, for a response that sends none of its bytes
    // and so is never checked by the transport.
    [[nodiscard]] static static_root_entry_open entry_open(const static_root_state& state_value, const static_root_entry& entry, bool checked);
};

template <typename char_value_type>
[[nodiscard]] inline std::basic_string_view<char_value_type> static_file_extension(std::basic_string_view<char_value_type> path) noexcept {
    for (std::size_t i = path.size(); i > 0; --i) {
        const auto c = path[i - 1];
        if (c == static_cast<char_value_type>('/') || c == static_cast<char_value_type>('\\')) {
            return {};
        }
        if (c == static_cast<char_value_type>('.')) {
            return path.substr(i - 1);
        }
    }
    return {};
}

[[nodiscard]] inline std::string_view guess_static_file_content_type_from_extension(std::string_view lower_extension) noexcept {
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

template <typename char_value_type>
[[nodiscard]] inline std::string_view guess_static_file_content_type_from_path_view(std::basic_string_view<char_value_type> path) noexcept {
    const auto extension = static_file_extension(path);
    std::array<char, 12> lower;
    if (extension.size() < 3U || extension.size() > lower.size()) {
        return "application/octet-stream";
    }
    for (std::size_t i = 0; i < extension.size(); ++i) {
        const auto c = extension[i];
        if (c < static_cast<char_value_type>(0) || c > static_cast<char_value_type>(0x7f)) {
            return "application/octet-stream";
        }
        lower[i] = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(c)));
    }
    return guess_static_file_content_type_from_extension(std::string_view(lower.data(), extension.size()));
}

// Strong validator for one file snapshot: a quoted 64-bit FNV-1a digest of the
// size, modification token, file identity and (for a stored non-identity
// representation) content coding, so any change to one of them yields a new
// ETag. Hashing keeps the field short and does not disclose the volume and
// file index the identity words carry.
[[nodiscard]] inline std::array<char, static_file_etag_size> format_static_file_snapshot_etag(std::uint64_t size, std::uint64_t modified_token, http_response_file_identity identity, http_content_coding coding = http_content_coding::identity) noexcept {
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

[[nodiscard]] constexpr static_root_resident_options make_static_root_resident_options(const static_root_options& options) noexcept {
    if (!options.resident_max_bytes_.has_value() || !options.resident_budget_bytes_.has_value()) {
        return {};
    }
    return {
        .max_file_bytes_ = *options.resident_max_bytes_,
        .budget_bytes_ = *options.resident_budget_bytes_,
    };
}

enum class static_file_selection_mode : std::uint8_t {
    identity_only,
    precompressed,
};

}  // namespace ruvia::detail

namespace ruvia {

class static_root;

namespace detail {

// One immutable document-root snapshot. The application's refresher builds it
// once and every worker shares it; reference counting happens only when a
// snapshot is published, adopted, or retired, never per request.
using document_root_snapshot = std::shared_ptr<const static_root>;

// One worker's adopted snapshot plus that worker's request leases on it. Only
// the owning worker touches the counter, so leasing stays a plain increment.
// The worker keeps a superseded generation until its leases drain, which keeps
// the snapshot alive for requests that still borrow it.
class document_root_generation final {
public:
    explicit document_root_generation(document_root_snapshot root) noexcept :
        root_(std::move(root)) {}

    ~document_root_generation() {
        if (leases_ != 0) {
            // A binding still points into this generation. Destroying it would
            // leave the request with a dangling root and counter.
            std::terminate();
        }
    }

    document_root_generation(const document_root_generation&) = delete;
    document_root_generation& operator=(const document_root_generation&) = delete;

    [[nodiscard]] const static_root* root() const noexcept {
        return root_.get();
    }

    [[nodiscard]] bool leased() const noexcept {
        return leases_ != 0;
    }

private:
    friend class document_root_binding;

    document_root_snapshot root_;
    std::size_t leases_{0};
};

// A request-time view of the configured document root. The object is
// deliberately not default-constructible or aggregate-initializable: callers
// choose between no root and a worker's current generation. It is move-only
// because a configured binding is also the request's lease on that generation;
// copying the view would make that ownership boundary ambiguous and could
// reintroduce a dangling static_root after a refresh.
class document_root_binding final {
public:
    [[nodiscard]] static document_root_binding none() noexcept {
        return document_root_binding(nullptr);
    }

    [[nodiscard]] static document_root_binding configured(document_root_generation& generation) noexcept {
        ++generation.leases_;
        return document_root_binding(&generation);
    }

    ~document_root_binding() {
        reset();
    }

    document_root_binding(const document_root_binding&) = delete;
    document_root_binding& operator=(const document_root_binding&) = delete;

    document_root_binding(document_root_binding&& other) noexcept :
        generation_(std::exchange(other.generation_, nullptr)) {}

    document_root_binding& operator=(document_root_binding&& other) noexcept {
        if (this != &other) {
            reset();
            generation_ = std::exchange(other.generation_, nullptr);
        }
        return *this;
    }

    [[nodiscard]] const static_root* root() const noexcept {
        return generation_ == nullptr ? nullptr : generation_->root();
    }

private:
    explicit document_root_binding(document_root_generation* generation) noexcept :
        generation_(generation) {}

    void reset() noexcept {
        auto* const generation = std::exchange(generation_, nullptr);
        if (generation != nullptr) {
            if (generation->leases_ == 0) {
                std::terminate();
            }
            --generation->leases_;
        }
    }

    document_root_generation* generation_;
};

}  // namespace detail
}  // namespace ruvia
