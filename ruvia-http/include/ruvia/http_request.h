#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_uri.h"
namespace ruvia {

// Request fields the HTTP protocol layer generates or interprets itself when it
// frames and transports a request: Host (RFC 9110 section 7.2), message framing
// (Content-Length, Transfer-Encoding, Trailer; RFC 9110 sections 6.5 and 8.6),
// Expect (RFC 9110 section 10.1.1), and connection management (Connection and
// the connection-specific Keep-Alive, Proxy-Connection, TE and Upgrade; RFC
// 9110 section 7.6.1). A component that builds a request on an application's
// behalf owns these fields and must not accept them from the application.
// Field names are matched case-insensitively.
[[nodiscard]] bool is_http_protocol_managed_request_field(std::string_view name) noexcept;

// Validates a single application-supplied outbound request header without
// allocating. The field name must be a token, the value must follow RFC 9110
// §5.5 normalized syntax (no leading or trailing SP/HTAB), and known fields
// must pass sender-side request writer validation; valid unknown extensions
// may have an empty value. Rejects the protocol-managed fields above
// case-insensitively, so no HTTP version parameter is needed. Not a response
// or recipient validator; callers remain responsible for duplicates and
// whole-message constraints. Retains no input or cross-call state.
[[nodiscard]] bool is_valid_http_request_application_field(std::string_view name, std::string_view value) noexcept;

enum class http_request_trailer_status : unsigned char {
    accepted,
    invalid_field,
    forbidden_field,
    section_too_large,
};

// Owns decoded terminal request fields, separately from the initial head.
// Drivers populate this object before reporting successful body completion.
// The section must fit the http_field_section_budget byte and field-count rule,
// starting from http_trailer_section_budget(). Retained field names are
// lowercase whichever append overload or protocol supplied them.
// Pre-validated trailer section transferred from a multiplexed stream end event
// to http_request_trailers::adopt_validated().
class http_validated_request_trailers final {
public:
    http_validated_request_trailers() noexcept = default;
    http_validated_request_trailers(const http_validated_request_trailers&) = delete;
    http_validated_request_trailers& operator=(const http_validated_request_trailers&) = delete;
    http_validated_request_trailers(http_validated_request_trailers&& other) noexcept :
        fields_(std::move(other.fields_)),
        budget_(std::exchange(other.budget_, http_trailer_section_budget())) {}
    http_validated_request_trailers& operator=(http_validated_request_trailers&&) = delete;

    [[nodiscard]] const http_header_block& fields() const& noexcept RUVIA_LIFETIMEBOUND {
        return fields_;
    }
    const http_header_block& fields() const&& = delete;
    [[nodiscard]] http_header_block take_fields() && noexcept {
        budget_ = http_trailer_section_budget();
        return std::move(fields_);
    }
    [[nodiscard]] constexpr const http_field_section_budget& budget() const& noexcept RUVIA_LIFETIMEBOUND {
        return budget_;
    }
    const http_field_section_budget& budget() const&& = delete;

private:
    friend class http_stream_message_end_event;
    friend class http_request_trailers;

    http_validated_request_trailers(http_header_block&& fields, http_field_section_budget budget) noexcept :
        fields_(std::move(fields)),
        budget_(budget) {}

    http_header_block fields_;
    http_field_section_budget budget_{http_trailer_section_budget()};
};

class http_request_trailers final {
public:
    http_request_trailers() noexcept = default;
    http_request_trailers(const http_request_trailers&) = delete;
    http_request_trailers& operator=(const http_request_trailers&) = delete;
    http_request_trailers(http_request_trailers&& other) noexcept :
        fields_(std::move(other.fields_)),
        budget_(std::exchange(other.budget_, http_trailer_section_budget())) {
        other.fields_.clear();
    }
    http_request_trailers& operator=(http_request_trailers&& other) noexcept {
        if (this != &other) {
            fields_ = std::move(other.fields_);
            budget_ = std::exchange(other.budget_, http_trailer_section_budget());
            other.fields_.clear();
        }
        return *this;
    }
    // Appends one field or a header range all-or-nothing. A name not permitted
    // in request trailers (RFC 9110 section 6.5.1) reports forbidden_field.
    [[nodiscard]] http_request_trailer_status append(std::string_view name, std::string_view value);
    [[nodiscard]] http_request_trailer_status append(const http_header_range_view& fields);
    // Appends a received trailer section all-or-nothing, as decoded by any
    // protocol version (http1_chunked_body_decoder, HTTP/2 or HTTP/3 message
    // end events). Every field must be a valid regular field with a lowercase
    // name; a pseudo-header field makes the section malformed (RFC 9113
    // section 8.1, RFC 9114 section 4.3) and reports invalid_field. Every
    // received field is charged to the byte and field-count budgets; fields
    // not permitted in request trailers are discarded rather than retained
    // (RFC 9110 section 6.5.1, RFC 9112 section 7.1.2). Consumes the source
    // only on success, taking over its storage when the destination is empty.
    [[nodiscard]] http_request_trailer_status append_received(http_header_block&& fields);
    // Adopts trailers already validated and budgeted by a multiplexed stream.
    [[nodiscard]] http_request_trailer_status adopt_validated(http_validated_request_trailers&& validated);
    [[nodiscard]] http_header_block take_fields() && noexcept {
        budget_ = http_trailer_section_budget();
        return std::move(fields_);
    }
    [[nodiscard]] const http_header_block& fields() const& noexcept RUVIA_LIFETIMEBOUND {
        return fields_;
    }
    const http_header_block& fields() const&& = delete;
    // Case-insensitive; the first matching field line wins.
    [[nodiscard]] std::optional<std::string_view> field(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> field(std::string_view) const&& = delete;

private:
    http_header_block fields_;
    http_field_section_budget budget_{http_trailer_section_budget()};
};

// Borrowed decomposition of one RFC 9112 §3.2 request-target token (origin,
// absolute, authority or asterisk form). Views point into the parsed target.
struct http_request_target_view final {
    std::string_view scheme_{};
    std::string_view authority_{};
    std::string_view path_{};
    std::string_view query_{};
    http_request_target_form form_{http_request_target_form::origin};
};

[[nodiscard]] std::optional<http_request_target_view> parse_http_request_target(http_known_method method, borrowed_text target RUVIA_LIFETIMEBOUND, http_request_target_policy policy = http_request_target_policy::strict_rfc3986) noexcept;

namespace detail {

enum class http_field_kind : std::uint8_t;

struct http_request_access;

// Only one descriptor array is active. When views spill, their inline space
// holds all classification tags; the allocation contains only typed views.
class http_request_header_block final {
public:
    http_request_header_block() noexcept = default;
    http_request_header_block(const http_request_header_block&) = delete;
    http_request_header_block& operator=(const http_request_header_block&) = delete;
    http_request_header_block(http_request_header_block&& other) noexcept :
        storage_(std::move(other.storage_)),
        present_(std::exchange(other.present_, 0)),
        repeated_(std::exchange(other.repeated_, 0)),
        first_(other.first_),
        size_(std::exchange(other.size_, 0)) {}
    http_request_header_block& operator=(http_request_header_block&&) = delete;
    ~http_request_header_block() = default;

    [[nodiscard]] std::span<const http_header_view> fields() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* heap = std::get_if<heap_fields>(&storage_)) {
            return {heap->views_.get(), size_};
        }
        return {std::get<inline_fields>(storage_).views_.data(), size_};
    }
    std::span<const http_header_view> fields() const&& = delete;

    [[nodiscard]] http_field_kind kind_at(std::size_t index) const noexcept {
        if (const auto* heap = std::get_if<heap_fields>(&storage_)) {
            return heap->kinds_[index];
        }
        return std::get<inline_fields>(storage_).kinds_[index];
    }

    // Slots are known field kinds only. Index 255 is a real position, not
    // a sentinel; the presence mask distinguishes absence from position zero.
    [[nodiscard]] std::size_t first_index(std::size_t slot) const noexcept {
        return (present_ & (std::uint64_t{1} << slot)) != 0 ? first_[slot] : size_;
    }

    [[nodiscard]] bool has_repeated_known_slot(std::size_t slot) const noexcept {
        return (repeated_ & (std::uint64_t{1} << slot)) != 0;
    }

private:
    friend struct http_request_access;
    static constexpr std::size_t inline_capacity = 16;
    static constexpr std::size_t known_slots = 56;
    static_assert(max_http_header_fields - 1 <= (std::numeric_limits<std::uint8_t>::max)());

    struct inline_fields final {
        std::array<http_header_view, inline_capacity> views_;
        std::array<http_field_kind, inline_capacity> kinds_;
    };

    struct heap_fields final {
        struct release final {
            std::size_t capacity_;

            void operator()(http_header_view* views) const noexcept {
                static_assert(std::is_trivially_destructible_v<http_header_view>);
                std::allocator<http_header_view>{}.deallocate(views, capacity_);
            }
        };

        using allocation = std::unique_ptr<http_header_view[], release>;

        explicit heap_fields(allocation views) noexcept :
            views_(std::move(views)) {}

        allocation views_;
        std::array<http_field_kind, max_http_header_fields> kinds_{};
    };

    std::variant<inline_fields, heap_fields> storage_;
    std::uint64_t present_{0};
    std::uint64_t repeated_{0};
    std::array<std::uint8_t, known_slots> first_{};
    std::uint16_t size_{0};
};

}  // namespace detail

// RFC 9110 §16.7: match registered protocol names case-insensitively and
// send the preferred spelling. Unknown names still borrow the original text.
[[nodiscard]] constexpr std::string_view http_canonical_extended_connect_protocol(borrowed_text protocol RUVIA_LIFETIMEBOUND) noexcept {
    const auto name = protocol.view();
    if (http_ascii_equals_ignore_case(name, "websocket")) {
        return "websocket";
    }
    if (http_ascii_equals_ignore_case(name, "connect-udp")) {
        return "connect-udp";
    }
    return http_ascii_equals_ignore_case(name, "connect-ip") ? std::string_view("connect-ip") : name;
}

class http_request final {
public:
    // Owns the compact descriptor block; field text still borrows protocol input.
    // Moving transfers it.
    http_request(const http_request&) = delete;
    http_request& operator=(const http_request&) = delete;
    http_request(http_request&&) noexcept = default;
    http_request& operator=(http_request&& other) noexcept;

    [[nodiscard]] std::string_view method() const& noexcept RUVIA_LIFETIMEBOUND {
        return method_;
    }
    std::string_view method() const&& = delete;

    [[nodiscard]] http_known_method known_method() const noexcept {
        return known_method_;
    }

    [[nodiscard]] std::string_view target() const& noexcept RUVIA_LIFETIMEBOUND {
        return target_;
    }
    std::string_view target() const&& = delete;

    [[nodiscard]] std::string_view scheme() const& noexcept RUVIA_LIFETIMEBOUND {
        return scheme_;
    }
    std::string_view scheme() const&& = delete;

    [[nodiscard]] std::string_view authority() const& noexcept RUVIA_LIFETIMEBOUND {
        return authority_;
    }
    std::string_view authority() const&& = delete;

    // The HTTP/2 :protocol pseudo-field (RFC 8441 extended CONNECT). Empty for
    // HTTP/1 requests and for HTTP/2 requests that carry no :protocol.
    [[nodiscard]] std::string_view protocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return protocol_;
    }
    std::string_view protocol() const&& = delete;

    [[nodiscard]] http_request_target_form target_form() const noexcept {
        return target_form_;
    }

    [[nodiscard]] std::string_view path() const& noexcept RUVIA_LIFETIMEBOUND {
        return path_;
    }
    std::string_view path() const&& = delete;

    // Bytes after the first '?', borrowing the target without decoding '%' or '+'.
    [[nodiscard]] std::string_view raw_query() const& noexcept RUVIA_LIFETIMEBOUND {
        return query_string_;
    }
    std::string_view raw_query() const&& = delete;

    [[nodiscard]] http_protocol_version protocol_version() const noexcept {
        return protocol_version_;
    }

    // Semantic regular fields, not a byte-for-byte copy of the wire header
    // block. HTTP/1 preserves accepted field-name spelling but removes field
    // framing/OWS and replaces a conflicting Host value for absolute- or
    // authority-form targets. HTTP/2 names are lowercase, pseudo-fields are
    // exposed through method()/scheme()/authority()/protocol()/target(), split Cookie
    // fields are coalesced, and Host is synthesized from a valid :authority
    // when absent. Repeated regular fields retain wire order.
    // Content-Type is retained as metadata without parsing media-type syntax;
    // interpreting or rejecting that media type belongs to the application.
    // Content-Encoding likewise remains metadata at admission; content-coding
    // parsers validate the complete stack before a decoder is selected.
    // Origin and CORS preflight fields are metadata, not transport framing.
    // Applications validate them before deriving any cross-origin permission.
    [[nodiscard]] std::span<const http_header_view> headers() const& noexcept RUVIA_LIFETIMEBOUND {
        return headers_.fields();
    }
    [[nodiscard]] std::span<const http_header_view> headers() const&& = delete;

    [[nodiscard]] std::string_view body() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::string_view(reinterpret_cast<const char*>(body_.data()), body_.size());
    }
    std::string_view body() const&& = delete;

    [[nodiscard]] std::span<const std::byte> body_bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return body_;
    }
    [[nodiscard]] std::span<const std::byte> body_bytes() const&& = delete;

    // Case-insensitive semantic lookup; the first field line wins. Use
    // unique_header() where a repeated field must not resolve to one line.
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> header(std::string_view) const&& = delete;
    // Case-insensitive three-state lookup: repeated when two or more field
    // lines carry `name`, found with the single value otherwise. O(1) for
    // known field kinds. The value borrows the request's header text.
    [[nodiscard]] http_unique_field_lookup unique_header(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    http_unique_field_lookup unique_header(std::string_view) const&& = delete;
    // Exact raw lookup over the encoded query string. Both `raw_name` and the
    // returned value retain their percent-encoded bytes; no application/x-www-
    // form-urlencoded `+` conversion is applied. Later duplicate fields win.
    [[nodiscard]] std::optional<std::string_view> last_raw_query_value(std::string_view raw_name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> last_raw_query_value(std::string_view) const&& = delete;
    // Case-sensitive Cookie lookup; the first matching pair across field lines
    // (in wire order) wins. The returned view borrows the header text.
    [[nodiscard]] std::optional<std::string_view> cookie(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> cookie(std::string_view) const&& = delete;

private:
    friend struct detail::http_request_access;

    http_request() noexcept = default;

    std::string_view method_;
    std::string_view target_;
    std::string_view scheme_;
    std::string_view authority_;
    std::string_view protocol_;
    std::string_view path_;
    std::string_view query_string_;
    http_known_method known_method_{http_known_method::unknown};
    http_protocol_version protocol_version_{http_protocol_version::http11};
    http_request_target_form target_form_{http_request_target_form::origin};
    detail::http_request_header_block headers_{};
    std::span<const std::byte> body_{};
};

// Constructs a semantic request directly, without parsing a wire-format head.
// Header names/values and body bytes are borrowed from the caller; the exact
// header span count is used to allocate descriptors. The caller must keep all
// supplied text/body storage alive while the returned request is in use.
// An invalid method, target, or header field returns its http_parse_error.
// Header fields pass the same recipient field rules as the HTTP/1 and HTTP/2
// parsers, so a repeated singleton field such as Range or If-Range is rejected
// instead of resolving to one of its lines. A header section outside the
// http_field_section_budget rule (max_http_header_bytes, max_http_header_fields)
// returns header_too_large. Body framing fields are intentionally
// not interpreted because this API represents an already-parsed request.
struct http_request_options final {
    borrowed_text method_{};
    borrowed_text target_{};
    http_protocol_version protocol_version_{http_protocol_version::http11};
    borrowed_text scheme_{};
    borrowed_text authority_{};
    borrowed_text protocol_{};
    borrowed_http_headers headers_{};
    borrowed_bytes body_{};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
};

[[nodiscard]] tl::expected<http_request, http_parse_error> make_http_request(borrowed_text method RUVIA_LIFETIMEBOUND, borrowed_text target RUVIA_LIFETIMEBOUND, argument_list<http_header_view> headers = {}, borrowed_span<std::byte> body RUVIA_LIFETIMEBOUND = {});
[[nodiscard]] tl::expected<http_request, http_parse_error> make_http_request(const http_request_options& options);

// RFC 9110 CONNECT authority-form requires a nonempty host and explicit port.
[[nodiscard]] bool is_valid_http_connect_authority(std::string_view authority) noexcept;

// Validates an HTTP origin-form request target without allocating. The same
// protocol rule applies to server routes and outbound HTTP/websocket clients.
[[nodiscard]] bool is_valid_http_origin_form_target(std::string_view target, http_request_target_policy policy = http_request_target_policy::strict_rfc3986) noexcept;

// Case-sensitive Cookie lookups borrowing the request's field text; the vector
// owns only descriptors.
[[nodiscard]] http_unique_field_lookup unique_request_cookie(const http_request& request RUVIA_LIFETIMEBOUND, std::string_view name) noexcept;
[[nodiscard]] std::vector<http_header_view> request_cookie_fields(const http_request& request RUVIA_LIFETIMEBOUND);

}  // namespace ruvia
