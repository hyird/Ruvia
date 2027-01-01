#pragma once

#include <cstdint>
#include <string_view>
#include <type_traits>

#include "ruvia/http_protocol.h"
#include "ruvia/http_status.h"

namespace ruvia {

namespace detail {
class request_field_state;
}

// Transport-independent sender policy for RFC 9110's only standardized
// request expectation. Every writer owns generation of the Expect field so
// callers cannot create a wire/state-machine mismatch.
enum class http_client_request_expectation : std::uint8_t {
    none,
    continue_,
};

// Whether the framing/lifecycle owner has established that request content will
// follow the initial head. Keep this typed: HTTP/1 derives it from its body plan,
// while HTTP/2 combines its receive-half and remaining-content states so an open
// metadata-only or known-empty stream cannot masquerade as pending content.
enum class http_request_content_indication : std::uint8_t { no_content,
    will_follow };

// RFC 9110 Section 10.1.1 forbids a client from generating 100-continue when
// the request has no content. Keep this sender check next to the recipient-side
// expectation state so HTTP/1 and HTTP/2 cannot derive different answers.
[[nodiscard]] constexpr bool is_valid_http_client_expectation(http_client_request_expectation expectation, http_request_content_indication content) noexcept {
    switch (expectation) {
        case http_client_request_expectation::none:
            return true;
        case http_client_request_expectation::continue_:
            return content == http_request_content_indication::will_follow;
    }
    return false;
}

// Whether the product accepts unknown expectation extensions. Expect remains
// valid syntax either way; the HTTP contract owns the protocol response chosen
// by the explicit rejection policy.
enum class http_unsupported_expectation_policy : std::uint8_t { ignore,
    reject };

enum class http_server_expectation_plan : std::uint8_t {
    no_action,
    send_continue,
    reject_unsupported,
};

// Client-side manual release of an `Expect: 100-continue` gate once the
// caller's 100-continue wait timer expires (RFC 9110 §10.1.1).
enum class http_request_content_release_status : std::uint8_t {
    released,
    not_pending,
    closed,
};

[[nodiscard]] inline http_protocol_error make_http_unsupported_expectation_error() noexcept {
    return http_protocol_error(http_status::expectation_failed, static_text{"unsupported_expectation"}, "unsupported Expect header");
}

// Incremental recipient-side state for the RFC 9110 Expect #list. Repeated field
// lines extend the same logical list, empty members are ignored, and all state is
// fixed-size. The only standardized member is 100-continue; every other non-empty
// member is retained as the single semantic fact "unsupported" for product policy.
class http_request_expectations final {
public:
    void update(std::string_view value) noexcept;

    [[nodiscard]] bool has_continue() const noexcept {
        return (flags_ & continue_flag) != 0;
    }

    [[nodiscard]] bool has_unsupported() const noexcept {
        return (flags_ & unsupported_flag) != 0;
    }

    // RFC 9110 requires an HTTP/1.0 recipient to ignore 100-continue. Preserve
    // the independent unsupported-member fact so the Web product can still apply
    // its chosen extension-support policy.
    void ignore_continue() noexcept {
        flags_ &= static_cast<std::uint8_t>(~continue_flag);
    }

    [[nodiscard]] http_server_expectation_plan server_plan(http_request_content_indication content, http_unsupported_expectation_policy unsupported_policy) const noexcept {
        if (has_unsupported() && unsupported_policy == http_unsupported_expectation_policy::reject) {
            return http_server_expectation_plan::reject_unsupported;
        }
        if (has_continue() && content == http_request_content_indication::will_follow) {
            return http_server_expectation_plan::send_continue;
        }
        return http_server_expectation_plan::no_action;
    }

    // RFC 9110 section 7.8: a server that receives both Upgrade and an Expect
    // field with 100-continue MUST send 100 (Continue) before 101 (Switching
    // Protocols), even when no content follows the head. Unsupported members
    // are planned by server_plan() before the upgrade is accepted.
    [[nodiscard]] bool continue_before_switching_protocols() const noexcept {
        return has_continue();
    }

private:
    friend class detail::request_field_state;

    // HTTP/1 also validates the grammar while collecting the expectation flags.
    [[nodiscard]] bool update_field(std::string_view value, bool check_syntax) noexcept;

    static constexpr std::uint8_t continue_flag = 1U << 0;
    static constexpr std::uint8_t unsupported_flag = 1U << 1;
    static constexpr std::uint8_t quoted_flag = 1U << 2;

    std::uint8_t flags_{0};
};

static_assert(std::is_trivially_copyable_v<http_request_expectations>);
static_assert(sizeof(http_request_expectations) <= 1);
static_assert(std::is_trivially_copyable_v<http_server_expectation_plan>);
static_assert(sizeof(http_server_expectation_plan) <= 2);

}  // namespace ruvia
