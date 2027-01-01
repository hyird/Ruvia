#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_message.h"

namespace ruvia {

class set_cookie_plan;

// Route plans already own the extension tokens. Borrow them without allocating.
class http_methods_view final {
public:
    constexpr http_methods_view() noexcept = default;
    constexpr http_methods_view(std::uint32_t known, borrowed_span<std::string_view> extensions) noexcept :
        known_(known),
        extensions_(extensions) {}

    [[nodiscard]] constexpr std::uint32_t known_mask() const noexcept {
        return known_;
    }
    [[nodiscard]] constexpr std::span<const std::string_view> extensions() const noexcept {
        return extensions_.view();
    }
    [[nodiscard]] constexpr bool empty() const noexcept {
        return known_ == 0 && extensions_.empty();
    }
    [[nodiscard]] constexpr bool contains(http_known_method method) const noexcept {
        return (known_ & http_known_method_bit(method)) != 0;
    }
    [[nodiscard]] bool contains(std::string_view token) const noexcept;

private:
    std::uint32_t known_{};
    borrowed_span<std::string_view> extensions_{};
};

class http_methods final {
public:
    http_methods() noexcept = default;
    explicit http_methods(http_methods_view methods);
    http_methods(const http_methods& other);
    http_methods& operator=(const http_methods& other);
    http_methods(http_methods&& other) noexcept;
    http_methods& operator=(http_methods&& other) noexcept;

    void add(http_known_method method);
    void add(std::string_view token);
    [[nodiscard]] operator http_methods_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return {known_, views_};
    }
    operator http_methods_view() const&& = delete;

private:
    std::uint32_t known_{};
    std::vector<std::string> tokens_;
    std::vector<std::string_view> views_;
};

enum class http_response_header_mode : std::uint8_t {
    replace,
    append,
};

enum class http_response_header_transfer : std::uint8_t {
    merge,
    assign,
    apply,
};

// Content-Type values whose field lines are constants of this library. Setting
// one shares a static descriptor: no allocation and no grammar re-validation.
enum class http_content_type : std::uint8_t {
    text_plain_utf8,   // text/plain; charset=UTF-8
    text_html_utf8,    // text/html; charset=UTF-8
    application_json,  // application/json
};

struct http_content_range_spec final {
    http_content_length offset_{0};
    http_content_length length_{0};
    http_content_length total_{0};
};

namespace detail {

struct http_response_body_access;
struct http_response_header_batch_access;
struct http_response_header_access;
struct http_response_header_state_access;

}  // namespace detail

struct http_response_header final {
public:
    [[nodiscard]] std::string_view name() const noexcept {
        return bytes_ == nullptr ? std::string_view{} : std::string_view(bytes_, name_size_);
    }

    [[nodiscard]] std::string_view value() const noexcept {
        return bytes_ == nullptr ? std::string_view{} : std::string_view(bytes_ + name_size_, value_size_);
    }

    [[nodiscard]] bool forwarded() const noexcept {
        return received_;
    }

private:
    friend class http_response;
    friend class http_response_headers;
    friend struct detail::http_response_header_access;

    http_response_header() noexcept = default;

    const char* bytes_{nullptr};
    std::uint32_t name_size_{0};
    std::uint32_t value_size_{0};
    std::uint32_t known_bit_{0};
    bool owned_{false};
    bool append_{false};
    // Received metadata keeps its wire grammar until replaced by the application.
    bool received_{false};
};

static_assert(std::is_trivially_copyable_v<http_response_header>);
static_assert(sizeof(http_response_header) <= 24);

// Owns a response header block: descriptor storage, the known-header index, every
// field mutation rule, and descriptor staging. A clone is a header-only
// transaction: edit it around external operations, then publish it with
// http_response::commit_headers.
class http_response_headers final {
public:
    using value_type = http_response_header;
    using const_iterator = const http_response_header*;

    http_response_headers() noexcept;
    // Moving transfers every descriptor and the index. The source remains
    // usable, independent, and empty.
    http_response_headers(http_response_headers&& other) noexcept;
    http_response_headers(const http_response_headers&) = delete;
    http_response_headers& operator=(const http_response_headers&) = delete;
    http_response_headers& operator=(http_response_headers&&) = delete;
    ~http_response_headers();

    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return data();
    }
    [[nodiscard]] const_iterator begin() const&& = delete;

    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return data() + size();
    }
    [[nodiscard]] const_iterator end() const&& = delete;

    [[nodiscard]] const_iterator cbegin() const& noexcept RUVIA_LIFETIMEBOUND {
        return begin();
    }
    [[nodiscard]] const_iterator cbegin() const&& = delete;

    [[nodiscard]] const_iterator cend() const& noexcept RUVIA_LIFETIMEBOUND {
        return end();
    }
    [[nodiscard]] const_iterator cend() const&& = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return spilled_ ? heap_.size() : size_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return size() == 0;
    }

    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const&& = delete;
    [[nodiscard]] unique_lookup<std::string_view> unique_header(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    unique_lookup<std::string_view> unique_header(std::string_view name) const&& = delete;
    // Copies caller bytes, or uses a library constant with the same content.
    // Inputs may borrow current header storage. Refresh views after mutation.
    void header(std::string_view key, std::string_view value, http_response_header_mode mode = http_response_header_mode::replace);
    // Replaces Content-Type with a library constant.
    void content_type(http_content_type type);
    void remove_header(std::string_view key) noexcept;
    void clear() noexcept;
    // Replace all Set-Cookie lines for the same case-sensitive wire name,
    // regardless of Domain, Path or Partitioned (RFC 10025 §4.1.1).
    void set_cookie(const set_cookie_plan& plan);
    void allow_methods(http_methods_view methods);
    void content_range(http_content_range_spec range);
    void content_range_unsatisfied(http_content_length total);
    void add_vary_token(std::string_view token);
    void reserve(std::size_t count);
    // Self-transfer is a no-op. Failure preserves existing iterators and views.
    void transfer_from(const http_response_headers& source, http_response_header_transfer mode);
    // Owned bytes are copied so either block may change or be destroyed;
    // library constants are shared. Reserves room for additional_headers more fields.
    // Throws length_error before cloning if the total field count cannot fit.
    [[nodiscard]] http_response_headers clone(std::size_t additional_headers = 0) const;

private:
    friend class editable_http_headers;
    friend class http_response;
    friend struct detail::http_response_header_batch_access;
    friend struct detail::http_response_header_state_access;

    using iterator = http_response_header*;

    static constexpr std::size_t known_header_count = 22;
    static constexpr std::size_t inline_capacity = 8;

    // Mutable iteration for the owning block and its friends. Named apart from
    // the public const begin()/end() so a non-const block still iterates
    // through the public overloads.
    [[nodiscard]] iterator mutable_begin() & noexcept {
        return data();
    }

    [[nodiscard]] iterator mutable_end() & noexcept {
        return data() + size();
    }

    // Header-only transaction publication. `staged` is left empty and independent.
    void commit(http_response_headers&& staged) noexcept;
    void apply_content_encoding_headers(std::string_view content_encoding, std::optional<std::size_t> encoded_body_size);
    // Replaces the field's line with `prepared`, or appends it; ownership of
    // `prepared` transfers either way.
    void publish_header(http_response_header prepared);
    // Releases `existing`, adopts `prepared` in its slot, and collapses the
    // field's other lines when `existing` was one of several.
    http_response_header& replace_header(http_response_header& existing, http_response_header prepared) noexcept;

    // Field rules and the known-header index.
    void record_known_header_index(std::uint32_t known_bit, std::size_t index) noexcept;
    void rebuild_known_header_index() noexcept;
    [[nodiscard]] std::optional<std::size_t> find_header_index(std::string_view key, std::uint32_t known_bit) const noexcept;
    template <typename mutation_type>
    http_response_header& upsert_header(std::string_view key, std::uint32_t known_bit, mutation_type&& mutate);
    http_response_header& prepare_header_value_storage(std::string_view key, std::size_t value_size, std::uint32_t known_bit);
    void append_occurrence(http_response_header prepared);
    [[nodiscard]] http_response_header& collapse_response_headers(http_response_header& retained, std::uint32_t known_bit) noexcept;
    bool remove_header_validated(std::string_view key, std::uint32_t known_bit) noexcept;
    bool remove_known_headers(std::uint32_t bits) noexcept;
    void remove_headers_if(void* context, bool (*matches)(void*, std::string_view) noexcept) noexcept;
    template <typename predicate_type>
    bool erase_headers_if(iterator first, predicate_type matches) noexcept;
    void write_field(std::string_view key, std::string_view value, std::uint32_t known_bit, bool append);
    void transfer_from_impl(const http_response_headers& source, http_response_header_transfer mode, http_response_headers* donor);
    struct batch_builder;
    [[nodiscard]] http_response_header* find_set_cookie_header(std::string_view name, std::string_view prefix = {}) noexcept;
    void finish_cookie_replacement(http_response_header& retained) noexcept;
    // Descriptor storage.
    [[nodiscard]] http_response_header* data() noexcept;
    [[nodiscard]] const http_response_header* data() const noexcept;
    [[nodiscard]] http_response_header make_header(std::string_view name, std::string_view value, std::uint32_t known_bit);
    [[nodiscard]] http_response_header make_owned_header(std::string_view name, std::string_view value, std::uint32_t known_bit);
    [[nodiscard]] http_response_header copy_header(const http_response_header& source);
    [[nodiscard]] http_response_header make_uninitialized_header(std::string_view name, std::size_t value_size, std::uint32_t known_bit);
    [[nodiscard]] static std::optional<http_response_header> make_static_header(std::string_view name, std::string_view value, std::uint32_t known_bit) noexcept;
    http_response_header& append_header(http_response_header header);
    void assign(http_response_header& header, std::string_view name, std::string_view value, std::uint32_t known_bit);
    http_response_header& assign_uninitialized_value(http_response_header& header, std::string_view name, std::size_t value_size, std::uint32_t known_bit);
    static void release_header(http_response_header& header) noexcept;
    // Drops every header from new_end onward; the dropped headers must
    // already be released.
    void truncate(iterator new_end) noexcept;
    http_response_header& append_prepared_header(http_response_header header) noexcept;
    void move_from(http_response_headers&& other) noexcept;

    std::vector<http_response_header> heap_;
    std::array<http_response_header, inline_capacity> inline_{};
    std::size_t size_{0};
    bool spilled_{false};
    // Only the owning preparation boundary records a proof. Mutable descriptor
    // access or insertion invalidates it; const serialization never writes.
    std::uint16_t validated_status_{};
    std::uint32_t known_header_bits_{0};
    std::array<std::int16_t, known_header_count> known_header_indexes_{};
};

}  // namespace ruvia
