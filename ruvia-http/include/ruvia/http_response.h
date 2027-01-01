#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_head_error.h"
#include "ruvia/http_response_headers.h"
#include "ruvia/http_status.h"
#include "ruvia/outbound_bytes.h"

namespace ruvia {

class http_request;
enum class http_connect_udp_error : std::uint8_t;

// Composes one header block with one body. Header rules belong to
// http_response_headers; this type only publishes body and headers together.
class http_response final {
public:
    http_response() noexcept;

    http_response(const http_response&) = delete;
    http_response& operator=(const http_response&) = delete;
    // Moving transfers headers and body. The source remains reusable with
    // empty headers and body.
    http_response(http_response&& other) noexcept;
    http_response& operator=(http_response&& other) noexcept;

    [[nodiscard]] http_status_code status() const noexcept;
    [[nodiscard]] http_response_headers& headers() & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const http_response_headers& headers() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const http_response_headers& headers() const&& = delete;
    // Transfers the header block without copying field bytes. Status and body stay unchanged.
    [[nodiscard]] http_response_headers take_headers() && noexcept;
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const&& = delete;
    [[nodiscard]] http_unique_field_lookup unique_header(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    http_unique_field_lookup unique_header(std::string_view name) const&& = delete;
    // A generic http_response is always final (200..599). Interim 1xx progress
    // messages use http_interim_response_head; 101 uses a dedicated protocol driver.
    void status(http_status_code status_code);
    // Header mutations follow http_response_headers.
    void header(std::string_view key, std::string_view value, http_response_header_mode mode = http_response_header_mode::replace);
    void content_type(http_content_type type);
    // Format Allow from known-method bits followed by extension method values.
    // Extension methods must be nonempty HTTP tokens and may borrow current headers.
    // The resulting field is owned by this response; refresh views after mutation.
    void allow_methods(std::uint32_t method_mask, argument_list<std::string_view> extension_methods = {});
    void remove_header(std::string_view key) noexcept;
    void clear_headers() noexcept;
    void set_cookie(const set_cookie_plan& plan);
    // Copy the source's application headers with RFC-aware append and cookie semantics.
    // Assignment preserves the destination Content-Type.
    void transfer_headers_from(const http_response& source, http_response_header_transfer mode);
    // Publish a header-only transaction staged from headers().clone() without
    // allocation. The staged block is left empty and independent.
    void commit_headers(http_response_headers&& staged) noexcept;
    // Borrowed contiguous representation; segmented and empty bodies return an empty view.
    [[nodiscard]] std::string_view body() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view body() const&& = delete;
    [[nodiscard]] std::span<const std::byte> body_bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::as_bytes(std::span<const char>(body()));
    }
    [[nodiscard]] std::span<const std::byte> body_bytes() const&& = delete;
    // Both extractions empty the body on success. Segmented bodies require a driver
    // and throw without changing the response.
    // Transfers an owned string; copies other byte representations.
    [[nodiscard]] std::string take_body() &&;
    // Transfers owned or shared bytes in O(1); copies static bytes.
    [[nodiscard]] outbound_bytes take_body_bytes() &&;
    // Borrow the shared owner when present. Copy *shared_body() to retain it.
    [[nodiscard]] const shared_bytes* shared_body() const& noexcept RUVIA_LIFETIMEBOUND;
    const shared_bytes* shared_body() const&& = delete;
    [[nodiscard]] bool has_body() const noexcept {
        return body_.has_representation();
    }
    [[nodiscard]] std::uint64_t body_size() const noexcept {
        return body_.size();
    }
    [[nodiscard]] const http_external_body* external_body() const& noexcept RUVIA_LIFETIMEBOUND;
    const http_external_body* external_body() const&& = delete;
    [[nodiscard]] bool has_external_body() const noexcept;
    [[nodiscard]] bool has_sequence_body() const noexcept;
    // An external body or explicit sequence requires segment traversal rather
    // than body(), including when its representation length is zero.
    [[nodiscard]] bool has_segmented_body() const noexcept;
    // True for external bodies, sequences containing an external body, and
    // bytes marked as a pre-framed fixed representation.
    [[nodiscard]] bool has_fixed_representation() const noexcept;
    // Replaces the body with an empty head-metadata-only body describing a
    // HEAD representation, preserving headers and releasing previous body
    // resources. HEAD serialization keeps an explicit Content-Length and does
    // not synthesize zero when absent. Transfers on move; setting a new body
    // clears it, and GET/other methods are unaffected.
    void mark_head_metadata_only() noexcept;
    [[nodiscard]] bool has_head_metadata_only() const noexcept;
    // External segments retain their payload even when their length is zero.
    // Empty byte bodies have no segments. An index outside
    // [0, body_segment_count()) throws std::out_of_range.
    [[nodiscard]] std::size_t body_segment_count() const noexcept;
    [[nodiscard]] http_response_body_segment_view body_segment(std::size_t index) const& RUVIA_LIFETIMEBOUND;
    http_response_body_segment_view body_segment(std::size_t index) const&& = delete;
    void body(outbound_bytes value) noexcept {
        body_.set_owned(std::move(value));
    }
    // Transfer a complete fixed-length sequence without flattening it.
    template <std::same_as<response_body_sequence> sequence_type>
    void body(sequence_type&& value) noexcept {
        body_.replace(std::move(value));
    }
    // References static-storage bytes without copying.
    void static_body(static_text value) noexcept;
    void static_body(static_bytes value) noexcept {
        body_.set_static(as_chars(value.view()));
    }
    // Own pre-framed bytes (such as cached static or multipart representations)
    // whose representation is authoritative even when empty.
    void fixed_representation_body(std::string&& value) noexcept;
    // The owner must keep the backing string alive and immutable.
    void fixed_representation_body(std::shared_ptr<const std::string> value);
    // Attach an opaque driver-owned body framed by length_ alone.
    void external_body(http_external_body body);
    void content_range(http_content_range_spec range);
    void content_range_unsatisfied(http_content_length total);
    void add_vary_token(std::string_view token);
    void reserve_headers(std::size_t count);
    // Apply a streaming coding, or atomically replace a buffered representation
    // and its coding-dependent metadata. The coding must be a nonempty HTTP coding list;
    // outer SP/HTAB are removed before storing its field value.
    // Both set Content-Encoding, weaken a strong ETag, drop an ETag that is not a
    // quoted entity-tag, and drop Accept-Ranges and the previous content
    // and representation digests (RFC 9530 §§2–3). The replacement sets
    // Content-Length, the streaming form removes it. A failed replacement leaves
    // this response unchanged.
    void apply_content_encoding(std::string_view content_encoding);
    void replace_body_with_content_encoding(std::string&& value, std::string_view content_encoding);

private:
    friend class editable_http_headers;
    friend struct detail::http_response_body_access;
    friend struct detail::http_response_header_batch_access;

    void apply_encoded_representation(std::string_view content_encoding, std::string* body);

    http_status_code status_code_{http_status::ok};
    http_response_headers headers_;
    detail::http_response_body body_;
};

// Immutable, bodyless response-head view for 1xx progress messages that precede
// a final response. 101 is deliberately excluded: switching protocols transfers
// connection ownership and therefore requires its dedicated protocol driver.
// Header elements and their strings are borrowed and must remain stable through
// the synchronous sans-I/O submit call.
class http_interim_response_head final {
public:
    explicit http_interim_response_head(http_status_code status_code, borrowed_response_headers headers = {});

    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_code_;
    }

    [[nodiscard]] http_header_range_view headers() const noexcept {
        return headers_.view();
    }

    // Includes both borrowed field text and any borrowed descriptor array.
    [[nodiscard]] bool overlaps(std::string_view output) const noexcept;

private:
    http_status_code status_code_;
    borrowed_response_headers headers_;
};

class http1_upgrade_response_head;

[[nodiscard]] tl::expected<http1_upgrade_response_head, http_response_head_error> prepare_http1_upgrade_response_head(const http_response& response, const http_request& request);
[[nodiscard]] tl::expected<http1_upgrade_response_head, http_connect_udp_error> prepare_http1_connect_udp_response(http_response response);

// Owned, bodyless HTTP/1.1 101 Switching Protocols response head, produced
// only by dedicated protocol upgrade planners (prepare_http1_upgrade_response_head
// and prepare_http1_connect_udp_response). Generic http_response stays strictly
// final (200..599).
class http1_upgrade_response_head final {
public:
    http1_upgrade_response_head(const http1_upgrade_response_head&) = delete;
    http1_upgrade_response_head& operator=(const http1_upgrade_response_head&) = delete;
    http1_upgrade_response_head(http1_upgrade_response_head&&) noexcept = default;
    http1_upgrade_response_head& operator=(http1_upgrade_response_head&&) = delete;

    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return http_status::switching_protocols;
    }

    [[nodiscard]] const http_response_headers& headers() const& noexcept RUVIA_LIFETIMEBOUND {
        return headers_;
    }
    const http_response_headers& headers() const&& = delete;

    [[nodiscard]] http_response_headers take_headers() && noexcept {
        return std::move(headers_);
    }

private:
    friend tl::expected<http1_upgrade_response_head, http_response_head_error> prepare_http1_upgrade_response_head(const http_response&, const http_request&);
    friend tl::expected<http1_upgrade_response_head, http_connect_udp_error> prepare_http1_connect_udp_response(http_response);

    explicit http1_upgrade_response_head(http_response_headers&& headers) noexcept :
        headers_(std::move(headers)) {}

    http_response_headers headers_;
};

}  // namespace ruvia
