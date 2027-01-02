#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "fields/http_date_parts.h"
#include "fields/http_field_kind.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_proxy_forwarding.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_status.h"

namespace ruvia::detail {

// RFC 9297 §3.2: these successful responses cannot start the Capsule Protocol.
[[nodiscard]] constexpr bool forbids_capsule_protocol(http_status_code status) noexcept {
    return status == http_status::no_content || status == http_status::reset_content || status == http_status::partial_content;
}

// RFC 5322 §§3.2, 3.4.1. Read unfolded bytes through the terminator
// (-1 for EOF). MIME continuations need not be contiguous.
inline constexpr std::string_view mailbox_specials = " \t()<>[]:;@\\,.\"";

template <typename reader_type>
[[nodiscard]] bool consume_addr_spec(reader_type next, int terminator = -1) noexcept {
    int ch = next();
    const auto printable = [&] {
        return ch == '\t' || (ch >= 32 && ch <= 126);
    };
    const auto spacing = [&] {
        std::size_t depth = 0;
        while (depth || ch == '(' || ch == ' ' || ch == '\t') {
            if (ch == '(') {
                ++depth;
            } else if (ch == ')') {
                --depth;
            } else if (ch == '\\') {
                ch = next();
            }
            if (!printable()) {
                return false;
            }
            ch = next();
        }
        return true;
    };
    const auto dot_atom = [&] {
        bool atom = false;
        while (printable()) {
            if (ch == '.' && atom) {
                atom = false;
            } else if (mailbox_specials.find(static_cast<char>(ch)) == std::string_view::npos) {
                atom = true;
            } else {
                break;
            }
            ch = next();
        }
        return atom;
    };
    if (!spacing()) {
        return false;
    }
    if (ch == '"') {
        while ((ch = next()) != '"') {
            if (ch == '\\') {
                ch = next();
            }
            if (!printable()) {
                return false;
            }
        }
        ch = next();
    } else if (!dot_atom()) {
        return false;
    }
    if (!spacing() || ch != '@') {
        return false;
    }
    ch = next();
    if (!spacing()) {
        return false;
    }
    if (ch == '[') {
        while ((ch = next()) != ']') {
            if (!printable() || ch == '[' || ch == '\\') {
                return false;
            }
        }
        ch = next();
    } else if (!dot_atom()) {
        return false;
    }
    return spacing() && ch == terminator;
}

[[nodiscard]] bool valid_language_tag(std::string_view tag) noexcept;
[[nodiscard]] bool valid_extended_parameter(std::string_view value) noexcept;
[[nodiscard]] bool valid_generated_link(std::string_view value) noexcept;

// RFC 10025 §4.1.1: the server grammar, not the user-agent parser.
[[nodiscard]] bool valid_generated_set_cookie(std::string_view value) noexcept;

// Per-field grammar checked before insertion. The owning block and the
// unframed writer enforce singletons across the complete field section.
[[nodiscard]] bool valid_response_field_value(const http_field_classification& field, std::string_view value, http_field_list_role role = http_field_list_role::sender) noexcept;

// Repeated lines of a structured Dictionary share one key space. Individual
// lines have already passed sender grammar; only a split map needs a rescan.
[[nodiscard]] bool unique_dictionary_keys(std::string_view name, const http_header_range_view& fields, const http_header_range_view& prior) noexcept;

class generated_dictionary_fields final {
public:
    void observe(http_field_kind kind, bool has_generated_line = true) noexcept {
        const auto bit = http_field_kind_known_bit(kind);
        if (has_generated_line) {
            repeated_ |= seen_ & bit;
        }
        seen_ |= bit;
    }

    [[nodiscard]] bool valid(const http_header_range_view& fields, const http_header_range_view& prior = {}) const noexcept;

private:
    std::uint64_t seen_{0};
    std::uint64_t repeated_{0};
};

// RFC 9110 §§5.3, 6.5.1, 8.8.3: ETag is a singleton across both sections.
// A rejected field commits neither its charge nor its presence.
struct request_trailer_state final {
    http_field_section_budget budget_{http_trailer_section_budget()};
    bool has_etag_{false};
    generated_dictionary_fields dictionaries_{};

    [[nodiscard]] http_request_trailer_status charge(std::string_view name, std::string_view value) noexcept;
};

[[nodiscard]] bool forbidden_request_trailer(std::string_view name, const http_field_classification& field) noexcept;
[[nodiscard]] bool forbidden_response_trailer(std::string_view name, const http_field_classification& field) noexcept;

// These lists are checked on insertion, before a response has a status.
[[nodiscard]] constexpr bool response_list_checked_on_insertion(http_field_kind kind) noexcept {
    return kind == http_field_kind::accept_patch || kind == http_field_kind::accept_query ||
        kind == http_field_kind::content_language || kind == http_field_kind::content_encoding || kind == http_field_kind::link || kind == http_field_kind::via ||
        kind == http_field_kind::authentication_info || kind == http_field_kind::proxy_authentication_info || kind == http_field_kind::alt_svc;
}

// No generated empty members (RFC 9110 §5.6.1.1). Alt-Svc's "clear" is
// an alternative to the entire list, never a member (RFC 7838 §3).
[[nodiscard]] constexpr bool exclusive_response_list_line(http_field_kind kind, std::string_view value) noexcept {
    return value.empty() || (kind == http_field_kind::alt_svc && value == "clear");
}

class generated_response_lists final {
public:
    [[nodiscard]] bool accept(http_field_kind kind, std::string_view value, http_field_list_role role = http_field_list_role::sender) noexcept {
        const bool dictionary = is_dictionary_field(kind);
        if (!dictionary && !response_list_checked_on_insertion(kind)) {
            return true;
        }
        const auto bit = http_field_kind_known_bit(kind);
        if (role == http_field_list_role::sender) {
            generated_ |= bit;
        }
        if (dictionary) {
            dictionaries_.observe(kind, (generated_ & bit) != 0);
            return true;
        }
        const bool exclusive = exclusive_response_list_line(kind, value);
        if ((generated_ & bit) != 0 && ((exclusive_ & bit) != 0 || (exclusive && (seen_ & bit) != 0))) {
            return false;
        }
        seen_ |= bit;
        if (exclusive) {
            exclusive_ |= bit;
        }
        return true;
    }

    [[nodiscard]] bool complete(const http_header_range_view& fields) const noexcept {
        return dictionaries_.valid(fields);
    }

private:
    generated_dictionary_fields dictionaries_;
    std::uint64_t seen_{0};
    std::uint64_t exclusive_{0};
    std::uint64_t generated_{0};
};

// Validate a section at the point of emission, after any representation
// transforms have replaced or removed staged metadata.
class response_metadata_state final {
public:
    [[nodiscard]] bool accept(std::uint32_t bit, std::string_view value, http_field_list_role role = http_field_list_role::sender) noexcept;
    [[nodiscard]] bool has_etag() const noexcept {
        return (seen_ & response_header_etag) != 0;
    }
    [[nodiscard]] bool has_set_cookie() const noexcept {
        return (seen_ & response_header_set_cookie) != 0;
    }
    [[nodiscard]] bool valid_range_units() const noexcept {
        return (seen_ & response_header_accept_ranges) == 0 || has_range_unit_;
    }
    // Authentication challenges have no response index bit. Parse the
    // combined list only if generated here or required by the status.
    void observe_generated_extension(std::string_view name) noexcept {
        www_authenticate_ = www_authenticate_ || http_ascii_equals_ignore_case(name, "WWW-Authenticate");
        proxy_authenticate_ = proxy_authenticate_ || http_ascii_equals_ignore_case(name, "Proxy-Authenticate");
    }
    template <typename headers_type>
    [[nodiscard]] bool complete(const headers_type& headers, http_status_code status) const;

private:
    std::uint32_t seen_{0};
    std::uint32_t exclusive_lists_{0};
    std::uint32_t generated_{0};
    bool has_range_unit_{false};
    bool www_authenticate_{false};
    bool proxy_authenticate_{false};
};

// Interim and WebSocket handshake responses share the same unframed
// sender rules. Recipients apply their version's message-boundary rules:
// framing advertisements on a 1xx do not establish content.
class http_unframed_response_sender_validator final {
public:
    [[nodiscard]] const http_field_classification* validate(const http_header_view& header) noexcept;
    [[nodiscard]] const http_field_classification* validate_interim(const http_header_view& header) noexcept;
    [[nodiscard]] bool complete(const http_header_range_view& headers) const;
    [[nodiscard]] std::string_view wire_value(const http_header_view& field, http_date_buffer& storage, std::string_view generated_date = {}) const noexcept;
    [[nodiscard]] bool has_date() const noexcept {
        return !date_.empty();
    }

private:
    response_metadata_state metadata_;
    std::string_view date_;
    std::uint64_t unindexed_singletons_{0};
    generated_response_lists lists_;
};

[[nodiscard]] inline bool http_is_weak_etag(std::string_view value) noexcept {
    return value.starts_with("W/");
}

[[nodiscard]] inline std::string_view http_trim_weak_etag_prefix(std::string_view value) noexcept {
    if (http_is_weak_etag(value)) {
        value.remove_prefix(2);
    }
    return value;
}

template <http_temporary_owning_char_string value_type>
std::string_view http_trim_weak_etag_prefix(value_type&&) = delete;

// RFC 9110 §8.8.3: return the prefix length, including both quotes, or zero on failure.
[[nodiscard]] std::size_t http_scan_etag_prefix(std::string_view value) noexcept;

[[nodiscard]] inline bool http_strong_etag_equals(std::string_view left, std::string_view right) noexcept {
    return !http_is_weak_etag(left) && !http_is_weak_etag(right) && left == right;
}

[[nodiscard]] inline bool http_weak_etag_equals(std::string_view left, std::string_view right) noexcept {
    return http_trim_weak_etag_prefix(left) == http_trim_weak_etag_prefix(right);
}

struct http_etag_list_match_result final {
    bool valid_;
    bool matched_;
};

// Senders check the list grammar; recipients also compare its tags.
[[nodiscard]] http_etag_list_match_result http_parse_etag_list(std::string_view values, http_field_list_role role, std::string_view expected = {}, bool strong = false) noexcept;

// RFC 9110 §11.2: validate the first part of an auth-param. The list
// walker owns quoted-string continuation and must check the final quote.
[[nodiscard]] std::string_view http_auth_param_name(std::string_view member, http_field_list_role role) noexcept;

// RFC 6454 §§7.1, 7.3: only senders must suppress consecutive duplicates.
[[nodiscard]] bool is_valid_http_origin_field_value(std::string_view value, http_field_list_role role) noexcept;

[[nodiscard]] constexpr bool is_valid_http_request_field_source(http_request_field_source source) noexcept {
    return source == http_request_field_source::generated || source == http_request_field_source::forwarded;
}

// The only version-dependent request-field semantics: HTTP/1.1 negotiates
// transfer codings through TE, while HTTP/2 permits only "trailers".
enum class request_field_framing : std::uint8_t { http1,
    binary };

enum class request_field_status : std::uint8_t {
    ok,
    // Grammar violation, or a second instance of a field that may occur once.
    invalid,
    // A client generated the field itself. Expect and Content-Length are
    // derived from the request plan on every HTTP version, so a raw field
    // would be a second source of truth for the body gate or the framing.
    managed_by_sender,
};

// An extension parameter can span several TE lines. Keep its coding's
// weight state until the next unquoted list separator (RFC 9110 §10.1.4).
struct http1_te_field_state final {
    bool quoted_{false};
    bool quality_seen_{false};
};

// One policy and one set of singleton bits per request header section.
// Writers check the source before starting the section, even for zero fields.
class request_field_state final {
public:
    explicit request_field_state(request_field_framing framing, http_field_list_role role, http_request_field_source source = http_request_field_source::generated, std::string_view method = {}) noexcept :
        framing_(framing),
        role_(role),
        application_role_(source == http_request_field_source::forwarded ? http_field_list_role::recipient : role),
        generating_trace_(application_role_ == http_field_list_role::sender && method == "TRACE") {}

    // RFC 9110 §§2.2, 5.6.1: forwarding reuses received value grammar,
    // not recipient rules for protocol ownership or repeated fields.
    [[nodiscard]] http_field_list_role application_role() const noexcept {
        return application_role_;
    }

    // Check direction even for fields without a request lookup slot.
    [[nodiscard]] request_field_status validate(const http_field_classification& field, std::string_view value) noexcept {
        if (application_role_ == http_field_list_role::sender && field.use_ == http_header_use::response) {
            return request_field_status::invalid;
        }
        return field.kind_ == http_field_kind::other ? request_field_status::ok : validate_known(field.kind_, value);
    }

    // Tracks validated singletons and sender lists with cross-line constraints.
    [[nodiscard]] bool seen(http_field_kind kind) const noexcept {
        return (seen_ & http_field_kind_known_bit(kind)) != 0;
    }

    // Only an empty Trailer list is exclusive; it declares no fields.
    [[nodiscard]] bool declares_trailers() const noexcept {
        return (seen_ & ~exclusive_lists_ & http_field_kind_known_bit(http_field_kind::trailer)) != 0;
    }

    [[nodiscard]] bool received_lists_complete() const noexcept {
        return !te_.quoted_ && (expectations_.flags_ & http_request_expectations::quoted_flag) == 0;
    }

    [[nodiscard]] http_request_expectations expectations() const noexcept {
        return expectations_;
    }

    // Only a complete section establishes the If-Range pair (RFC 9110
    // §13.1.5) and the scope of a Dictionary (RFC 9651 §3.2).
    [[nodiscard]] bool complete(std::span<const http_header_view> fields) const noexcept {
        return application_role_ == http_field_list_role::recipient || ((!seen(http_field_kind::if_range) || seen(http_field_kind::range)) && dictionaries_.valid(fields));
    }

private:
    [[nodiscard]] bool valid_value(http_field_kind kind, std::string_view value) noexcept;
    [[nodiscard]] request_field_status validate_known(http_field_kind kind, std::string_view value) noexcept;

    generated_dictionary_fields dictionaries_;
    std::uint64_t seen_{0};
    std::uint64_t exclusive_lists_{0};
    request_field_framing framing_;
    http_field_list_role role_;
    http_field_list_role application_role_;
    bool generating_trace_;
    http1_te_field_state te_;
    http_request_expectations expectations_;
};

}  // namespace ruvia::detail
