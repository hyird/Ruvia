#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_message.h"
#include "ruvia/http_status.h"
#include "ruvia/outbound_bytes.h"

namespace ruvia {

// Opaque driver-owned response body (such as a file slice). ruvia-http frames
// Content-Length, Range, HEAD and multipart/byteranges using length_ alone and
// keeps payload_ alive until the owning response or sequence is destroyed or
// replaced.
struct http_external_body final {
    std::uint64_t length_{0};
    std::shared_ptr<const void> payload_{};
};

// Borrowed view of one http_external_body segment. Valid while the owning
// response or sequence remains alive and unmodified.
struct http_external_body_segment final {
    std::uint64_t length_{0};
    const void* payload_{nullptr};
};

class http_response;
class response_body_sequence;

// A borrowed view of one response-body segment (either bytes or an opaque
// external body segment). Bytes, shared owners and external payloads are
// borrowed from the owning response or sequence and remain valid only while it
// is alive and unmodified.
class http_response_body_segment_view final {
public:
    constexpr http_response_body_segment_view() noexcept = default;
    constexpr explicit http_response_body_segment_view(std::string_view bytes) noexcept :
        http_response_body_segment_view(bytes, nullptr) {}
    constexpr explicit http_response_body_segment_view(http_external_body_segment external) noexcept :
        value_(external) {}

    [[nodiscard]] constexpr bool is_external() const noexcept {
        return std::holds_alternative<http_external_body_segment>(value_);
    }
    [[nodiscard]] constexpr std::string_view text() const noexcept {
        const auto* value = std::get_if<byte_segment>(&value_);
        return value != nullptr ? value->bytes_ : std::string_view{};
    }
    [[nodiscard]] byte_view bytes() const noexcept {
        return as_bytes(text());
    }
    // Copy *shared() to retain a shared range independently of its owner.
    [[nodiscard]] constexpr const shared_bytes* shared() const noexcept {
        const auto* value = std::get_if<byte_segment>(&value_);
        return value != nullptr ? value->shared_ : nullptr;
    }
    [[nodiscard]] constexpr const http_external_body_segment* external() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_external_body_segment>(&value_);
    }
    const http_external_body_segment* external() const&& = delete;

private:
    friend class http_response;
    friend class response_body_sequence;

    struct byte_segment final {
        std::string_view bytes_;
        const shared_bytes* shared_;
    };

    constexpr http_response_body_segment_view(std::string_view bytes, const shared_bytes* shared) noexcept :
        value_(byte_segment{bytes, shared}) {}

    std::variant<byte_segment, http_external_body_segment> value_{byte_segment{}};
};

enum class http_response_content_semantics : std::uint8_t {
    informational,
    protocol_switch,
    connect_tunnel,
    without_content,
    with_content,
};

class http_response_body_plan final {
public:
    [[nodiscard]] constexpr http_known_method request_method() const noexcept {
        return request_method_;
    }
    [[nodiscard]] constexpr http_status_code response_status() const noexcept {
        return response_status_;
    }
    [[nodiscard]] constexpr http_response_content_semantics content_semantics() const noexcept {
        return semantics_;
    }
    [[nodiscard]] constexpr bool status_allows_body() const noexcept {
        return status_allows_body_;
    }
    [[nodiscard]] constexpr bool body_suppressed() const noexcept {
        return body_suppressed_;
    }
    [[nodiscard]] constexpr bool auto_content_length_allowed() const noexcept {
        return auto_content_length_allowed_;
    }
    [[nodiscard]] constexpr bool explicit_content_length_allowed() const noexcept {
        return explicit_content_length_allowed_;
    }
    [[nodiscard]] constexpr bool transfer_encoding_allowed() const noexcept {
        return transfer_encoding_allowed_;
    }
    [[nodiscard]] std::uint64_t buffered_representation_length(const http_response& response) const noexcept;

private:
    friend http_response_body_plan plan_http_response_body(http_known_method, http_status_code) noexcept;
    constexpr http_response_body_plan(http_known_method method, http_status_code status, http_response_content_semantics semantics, bool status_allows_body, bool body_suppressed, bool auto_content_length_allowed, bool explicit_content_length_allowed, bool transfer_encoding_allowed) noexcept :
        request_method_(method),
        response_status_(status),
        semantics_(semantics),
        status_allows_body_(status_allows_body),
        body_suppressed_(body_suppressed),
        auto_content_length_allowed_(auto_content_length_allowed),
        explicit_content_length_allowed_(explicit_content_length_allowed),
        transfer_encoding_allowed_(transfer_encoding_allowed) {}

    http_known_method request_method_;
    http_status_code response_status_;
    http_response_content_semantics semantics_;
    bool status_allows_body_;
    bool body_suppressed_;
    bool auto_content_length_allowed_;
    bool explicit_content_length_allowed_;
    bool transfer_encoding_allowed_;
};

[[nodiscard]] http_response_body_plan plan_http_response_body(http_known_method request_method, http_status_code response_status) noexcept;

namespace detail {

// A buffered response sends payload bytes only when its method/status permit a
// body and the representation is non-empty.
[[nodiscard]] constexpr bool http_buffered_response_sends_body(const http_response_body_plan& body_plan, std::uint64_t content_length) noexcept {
    return !body_plan.body_suppressed() && content_length != 0;
}

}  // namespace detail

// The buffered-response decision: the method/status body plan and the
// representation length captured when it was planned.
class http_buffered_response_write_plan final {
public:
    [[nodiscard]] http_response_body_plan body_plan() const noexcept {
        return body_plan_;
    }
    [[nodiscard]] std::uint64_t content_length() const noexcept {
        return content_length_;
    }
    [[nodiscard]] bool send_body() const noexcept {
        return detail::http_buffered_response_sends_body(body_plan_, content_length_);
    }
    [[nodiscard]] bool matches_response(const http_response& response) const noexcept;

private:
    friend http_buffered_response_write_plan plan_buffered_http_response_write(http_known_method, const http_response&) noexcept;
    http_buffered_response_write_plan(http_response_body_plan body_plan, std::uint64_t content_length) noexcept :
        body_plan_(body_plan),
        content_length_(content_length) {}

    http_response_body_plan body_plan_;
    std::uint64_t content_length_;
};

[[nodiscard]] http_buffered_response_write_plan plan_buffered_http_response_write(http_known_method request_method, const http_response& response) noexcept;

namespace detail {

class http_response_body;

class http_empty_response_body final {
public:
    [[nodiscard]] constexpr bool head_metadata_only() const noexcept {
        return head_metadata_only_;
    }

private:
    friend class http_response_body;
    explicit constexpr http_empty_response_body(bool head_metadata_only = false) noexcept :
        head_metadata_only_(head_metadata_only) {}

    bool head_metadata_only_{false};
};

class http_static_response_bytes final {
public:
    [[nodiscard]] constexpr std::string_view bytes() const noexcept {
        return bytes_;
    }

private:
    friend class http_response_body;

    explicit constexpr http_static_response_bytes(std::string_view bytes_value) noexcept :
        bytes_(bytes_value) {}

    std::string_view bytes_;
};

class http_owned_response_bytes final {
public:
    [[nodiscard]] std::string_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return bytes_.text();
    }
    [[nodiscard]] std::string_view bytes() const&& = delete;

    [[nodiscard]] constexpr bool fixed_representation() const noexcept {
        return fixed_representation_;
    }

private:
    friend class http_response_body;
    friend class ::ruvia::http_response;

    http_owned_response_bytes(outbound_bytes&& bytes_value, bool fixed_representation) noexcept :
        bytes_(std::move(bytes_value)),
        fixed_representation_(fixed_representation) {}

    outbound_bytes bytes_;
    bool fixed_representation_{false};
};

}  // namespace detail

// A fixed-length representation in send order. Moving leaves the source empty
// and reusable. Appending may invalidate earlier segment views.
class response_body_sequence final {
public:
    response_body_sequence() noexcept = default;
    response_body_sequence(const response_body_sequence&) = delete;
    response_body_sequence& operator=(const response_body_sequence&) = delete;
    response_body_sequence(response_body_sequence&& other) noexcept;
    response_body_sequence& operator=(response_body_sequence&& other) noexcept;

    // Empty byte ranges are ignored. External segments retain their payload
    // even at length zero. Length overflow throws std::length_error; a failed
    // append leaves existing segments unchanged.
    void append(outbound_bytes bytes);
    void append_shared(shared_bytes snapshot, std::size_t offset, std::size_t count);
    void append_external(http_external_body external);

    [[nodiscard]] std::uint64_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] std::size_t segment_count() const noexcept {
        return segments_.size();
    }
    [[nodiscard]] bool has_external() const noexcept {
        return has_external_;
    }
    [[nodiscard]] http_response_body_segment_view segment(std::size_t index) const& RUVIA_LIFETIMEBOUND;
    http_response_body_segment_view segment(std::size_t index) const&& = delete;

private:
    friend class detail::http_response_body;

    std::vector<std::variant<outbound_bytes, http_external_body>> segments_;
    std::uint64_t size_{0};
    bool has_external_{false};
};

namespace detail {

// Owns exactly one legal buffered response-body representation. The common
// bytes()/external()/size() observations are derived from the active alternative.
class http_response_body final {
public:
    http_response_body() noexcept :
        value_(http_empty_response_body{}) {}

    http_response_body(const http_response_body&) = delete;
    http_response_body& operator=(const http_response_body&) = delete;
    http_response_body(http_response_body&& other) noexcept :
        value_(std::move(other.value_)) {
        other.set_empty();
    }
    http_response_body& operator=(http_response_body&&) = delete;

    [[nodiscard]] const http_static_response_bytes* static_bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_static_response_bytes>(&value_);
    }
    [[nodiscard]] const http_static_response_bytes* static_bytes() const&& = delete;

    [[nodiscard]] const http_owned_response_bytes* owned_bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_owned_response_bytes>(&value_);
    }
    [[nodiscard]] const http_owned_response_bytes* owned_bytes() const&& = delete;

    [[nodiscard]] const http_external_body* external_body() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_external_body>(&value_);
    }
    [[nodiscard]] const http_external_body* external_body() const&& = delete;

    [[nodiscard]] const response_body_sequence* sequence_body() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<response_body_sequence>(&value_);
    }
    [[nodiscard]] const response_body_sequence* sequence_body() const&& = delete;

    [[nodiscard]] bool segmented() const noexcept {
        return external_body() != nullptr || sequence_body() != nullptr;
    }

    // Fixed representations, external bodies and explicit sequences are
    // authoritative even at length zero. Only ordinary empty bytes can stand
    // in for missing content.
    [[nodiscard]] bool has_representation() const noexcept {
        if (const auto* body = owned_bytes()) {
            return body->fixed_representation() || !body->bytes().empty();
        }
        return !std::holds_alternative<http_empty_response_body>(value_);
    }

    [[nodiscard]] std::string_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* body = static_bytes()) {
            return body->bytes();
        }
        if (const auto* body = owned_bytes()) {
            return body->bytes();
        }
        return {};
    }
    [[nodiscard]] std::string_view bytes() const&& = delete;

    [[nodiscard]] bool has_external() const noexcept {
        if (const auto* body = sequence_body()) {
            return body->has_external();
        }
        return external_body() != nullptr;
    }

    [[nodiscard]] bool fixed_representation() const noexcept {
        if (const auto* body = owned_bytes()) {
            return body->fixed_representation();
        }
        return has_external();
    }

    [[nodiscard]] bool head_metadata_only() const noexcept {
        if (const auto* body = std::get_if<http_empty_response_body>(&value_)) {
            return body->head_metadata_only();
        }
        return false;
    }

    [[nodiscard]] std::uint64_t size() const noexcept {
        if (const auto* body = external_body()) {
            return body->length_;
        }
        if (const auto* body = sequence_body()) {
            return body->size();
        }
        return static_cast<std::uint64_t>(bytes().size());
    }

private:
    friend class ::ruvia::http_response;
    friend struct http_response_body_access;

    using value_type = std::variant<http_empty_response_body, http_static_response_bytes, http_owned_response_bytes, http_external_body, response_body_sequence>;
    static_assert(std::is_nothrow_move_constructible_v<value_type>);

    template <typename body_type>
    void replace(body_type&& body) noexcept {
        // Publish the complete alternative before a resource destructor can reenter.
        value_type retired(std::move(value_));
        value_.emplace<std::remove_cvref_t<body_type>>(std::forward<body_type>(body));
    }

    void set_empty() noexcept {
        replace(http_empty_response_body{});
    }

    void set_head_metadata_only() noexcept {
        replace(http_empty_response_body(true));
    }

    [[nodiscard]] outbound_bytes* extractable_bytes() {
        if (segmented()) {
            throw std::logic_error("segmented response body requires a transport");
        }
        auto* owned = std::get_if<http_owned_response_bytes>(&value_);
        return owned != nullptr ? &owned->bytes_ : nullptr;
    }

    void set_static(std::string_view bytes_value) noexcept {
        if (bytes_value.empty()) {
            set_empty();
            return;
        }
        replace(http_static_response_bytes(bytes_value));
    }

    void set_owned(outbound_bytes&& bytes_value, bool fixed_representation = false) noexcept {
        http_owned_response_bytes body(std::move(bytes_value), fixed_representation);
        replace(std::move(body));
    }

    value_type value_;
};

static_assert(std::is_nothrow_move_constructible_v<http_owned_response_bytes>);
static_assert(std::is_nothrow_move_constructible_v<http_external_body>);

}  // namespace detail

}  // namespace ruvia
