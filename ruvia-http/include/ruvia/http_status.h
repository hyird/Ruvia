#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/checked_integer.h"

namespace ruvia {

namespace detail {
struct http_status_code_policy final {
    static constexpr bool implicit_conversion = false;
    static constexpr const char* invalid_value_message = "HTTP status code must be in 100..599";

    template <detail::standard_integer integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return std::cmp_greater_equal(value, 100) && std::cmp_less_equal(value, 599);
    }
};
}  // namespace detail

// A validated HTTP status-code value. The complete 100..599 extension space is
// representable, while arbitrary integers cannot leak into protocol APIs.
class http_status_code final : public checked_integer<http_status_code, std::uint16_t, detail::http_status_code_policy> {
public:
    using checked_integer::checked_integer;

    [[nodiscard]] constexpr bool is_informational() const noexcept {
        return value() < 200;
    }

    [[nodiscard]] constexpr bool is_successful() const noexcept {
        return value() >= 200 && value() < 300;
    }

    [[nodiscard]] constexpr bool is_redirection() const noexcept {
        return value() >= 300 && value() < 400;
    }

    [[nodiscard]] constexpr bool is_client_error() const noexcept {
        return value() >= 400 && value() < 500;
    }

    [[nodiscard]] constexpr bool is_server_error() const noexcept {
        return value() >= 500;
    }

    [[nodiscard]] constexpr bool is_error() const noexcept {
        return value() >= 400;
    }

    [[nodiscard]] constexpr bool is_final() const noexcept {
        return value() >= 200;
    }
};

static_assert(std::is_trivially_copyable_v<http_status_code>);
static_assert(sizeof(http_status_code) == sizeof(std::uint16_t));

// Stable RFC-assigned names are defined once here. Unknown extension codes and
// temporary draft registrations remain available through the checked
// constructor and try_from_value() without turning an unstable name into
// framework API.
namespace http_status {

inline constexpr auto continue_ = http_status_code(100);
inline constexpr auto switching_protocols = http_status_code(101);
inline constexpr auto processing = http_status_code(102);
inline constexpr auto early_hints = http_status_code(103);

inline constexpr auto ok = http_status_code(200);
inline constexpr auto created = http_status_code(201);
inline constexpr auto accepted = http_status_code(202);
inline constexpr auto non_authoritative_information = http_status_code(203);
inline constexpr auto no_content = http_status_code(204);
inline constexpr auto reset_content = http_status_code(205);
inline constexpr auto partial_content = http_status_code(206);
inline constexpr auto multi_status = http_status_code(207);
inline constexpr auto already_reported = http_status_code(208);
inline constexpr auto im_used = http_status_code(226);

inline constexpr auto multiple_choices = http_status_code(300);
inline constexpr auto moved_permanently = http_status_code(301);
inline constexpr auto found = http_status_code(302);
inline constexpr auto see_other = http_status_code(303);
inline constexpr auto not_modified = http_status_code(304);
inline constexpr auto use_proxy = http_status_code(305);
inline constexpr auto temporary_redirect = http_status_code(307);
inline constexpr auto permanent_redirect = http_status_code(308);

inline constexpr auto bad_request = http_status_code(400);
inline constexpr auto unauthorized = http_status_code(401);
inline constexpr auto payment_required = http_status_code(402);
inline constexpr auto forbidden = http_status_code(403);
inline constexpr auto not_found = http_status_code(404);
inline constexpr auto method_not_allowed = http_status_code(405);
inline constexpr auto not_acceptable = http_status_code(406);
inline constexpr auto proxy_authentication_required = http_status_code(407);
inline constexpr auto request_timeout = http_status_code(408);
inline constexpr auto conflict = http_status_code(409);
inline constexpr auto gone = http_status_code(410);
inline constexpr auto length_required = http_status_code(411);
inline constexpr auto precondition_failed = http_status_code(412);
inline constexpr auto content_too_large = http_status_code(413);
inline constexpr auto uri_too_long = http_status_code(414);
inline constexpr auto unsupported_media_type = http_status_code(415);
inline constexpr auto range_not_satisfiable = http_status_code(416);
inline constexpr auto expectation_failed = http_status_code(417);
inline constexpr auto misdirected_request = http_status_code(421);
inline constexpr auto unprocessable_content = http_status_code(422);
inline constexpr auto locked = http_status_code(423);
inline constexpr auto failed_dependency = http_status_code(424);
inline constexpr auto too_early = http_status_code(425);
inline constexpr auto upgrade_required = http_status_code(426);
inline constexpr auto precondition_required = http_status_code(428);
inline constexpr auto too_many_requests = http_status_code(429);
inline constexpr auto request_header_fields_too_large = http_status_code(431);
inline constexpr auto unavailable_for_legal_reasons = http_status_code(451);

inline constexpr auto internal_server_error = http_status_code(500);
inline constexpr auto not_implemented = http_status_code(501);
inline constexpr auto bad_gateway = http_status_code(502);
inline constexpr auto service_unavailable = http_status_code(503);
inline constexpr auto gateway_timeout = http_status_code(504);
inline constexpr auto http_version_not_supported = http_status_code(505);
inline constexpr auto variant_also_negotiates = http_status_code(506);
inline constexpr auto insufficient_storage = http_status_code(507);
inline constexpr auto loop_detected = http_status_code(508);
inline constexpr auto not_extended = http_status_code(510);
inline constexpr auto network_authentication_required = http_status_code(511);

}  // namespace http_status

// A status code received by a client. RFC 9110 section 15 makes a three-digit
// code outside 100..599 invalid for senders, but a client that receives one
// SHOULD process the response as if it had a 5xx status, so status() is 500
// for a received 000..099 or 600..999 while value() keeps the code as
// received; for 100..599 both agree.
class http_received_status final {
public:
    // Validate the original integer before narrowing the three-digit code.
    template <detail::standard_integer integer_type>
    [[nodiscard]] static constexpr std::optional<http_received_status> try_from_value(integer_type value) noexcept {
        if (std::cmp_less(value, 0) || std::cmp_greater(value, 999)) {
            return std::nullopt;
        }
        const auto wire_value = static_cast<std::uint16_t>(value);
        if (const auto status = http_status_code::try_from_value(wire_value)) {
            return http_received_status(*status, wire_value);
        }
        return http_received_status(http_status::internal_server_error, wire_value);
    }

    // Parses the received status-code = 3DIGIT of an HTTP/1 status line or an
    // HTTP/2 :status value: exactly three ASCII digits, no sign or spaces.
    [[nodiscard]] static constexpr std::optional<http_received_status> try_parse(std::string_view digits) noexcept {
        if (digits.size() != 3) {
            return std::nullopt;
        }
        std::uint16_t value = 0;
        for (const char digit : digits) {
            if (digit < '0' || digit > '9') {
                return std::nullopt;
            }
            value = static_cast<std::uint16_t>(value * 10 + (digit - '0'));
        }
        return try_from_value(value);
    }

    template <detail::standard_integer integer_type>
    explicit constexpr http_received_status(integer_type value) :
        http_received_status(checked_from_value(value)) {}

    explicit constexpr http_received_status(std::string_view digits) :
        http_received_status(checked_parse(digits)) {}

    constexpr http_received_status(http_status_code status) noexcept :
        status_(status),
        value_(status.value()) {}

    // The status the response is processed as.
    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }

    // The three-digit code as received.
    [[nodiscard]] constexpr std::uint16_t value() const noexcept {
        return value_;
    }

    friend constexpr bool operator==(http_received_status, http_received_status) = default;

private:
    template <detail::standard_integer integer_type>
    [[nodiscard]] static constexpr http_received_status checked_from_value(integer_type value) {
        const auto parsed = try_from_value(value);
        if (!parsed) {
            throw std::invalid_argument("received HTTP status code must be in 0..999");
        }
        return *parsed;
    }

    [[nodiscard]] static constexpr http_received_status checked_parse(std::string_view digits) {
        const auto parsed = try_parse(digits);
        if (!parsed) {
            throw std::invalid_argument("received HTTP status code must be three ASCII digits");
        }
        return *parsed;
    }

    constexpr http_received_status(http_status_code status, std::uint16_t value) noexcept :
        status_(status),
        value_(value) {}

    http_status_code status_;
    std::uint16_t value_;
};

static_assert(std::is_trivially_copyable_v<http_received_status>);

// RFC 9112 reason-phrase is optional HTTP/1 presentation text, not response
// semantics. Stable RFC-assigned codes get a conventional phrase; temporary,
// extension, and unassigned codes deliberately get an empty phrase.
[[nodiscard]] inline constexpr std::string_view http_reason_phrase(http_status_code status) noexcept {
    switch (status.value()) {
        case http_status::continue_.value():
            return "Continue";
        case http_status::switching_protocols.value():
            return "Switching Protocols";
        case http_status::processing.value():
            return "Processing";
        case http_status::early_hints.value():
            return "Early Hints";
        case http_status::ok.value():
            return "OK";
        case http_status::created.value():
            return "Created";
        case http_status::accepted.value():
            return "Accepted";
        case http_status::non_authoritative_information.value():
            return "Non-Authoritative Information";
        case http_status::no_content.value():
            return "No Content";
        case http_status::reset_content.value():
            return "Reset Content";
        case http_status::partial_content.value():
            return "Partial Content";
        case http_status::multi_status.value():
            return "Multi-Status";
        case http_status::already_reported.value():
            return "Already Reported";
        case http_status::im_used.value():
            return "IM Used";
        case http_status::multiple_choices.value():
            return "Multiple Choices";
        case http_status::moved_permanently.value():
            return "Moved Permanently";
        case http_status::found.value():
            return "Found";
        case http_status::see_other.value():
            return "See Other";
        case http_status::not_modified.value():
            return "Not Modified";
        case http_status::use_proxy.value():
            return "Use Proxy";
        case http_status::temporary_redirect.value():
            return "Temporary Redirect";
        case http_status::permanent_redirect.value():
            return "Permanent Redirect";
        case http_status::bad_request.value():
            return "Bad Request";
        case http_status::unauthorized.value():
            return "Unauthorized";
        case http_status::payment_required.value():
            return "Payment Required";
        case http_status::forbidden.value():
            return "Forbidden";
        case http_status::not_found.value():
            return "Not Found";
        case http_status::method_not_allowed.value():
            return "Method Not Allowed";
        case http_status::not_acceptable.value():
            return "Not Acceptable";
        case http_status::proxy_authentication_required.value():
            return "Proxy Authentication Required";
        case http_status::request_timeout.value():
            return "Request Timeout";
        case http_status::conflict.value():
            return "Conflict";
        case http_status::gone.value():
            return "Gone";
        case http_status::length_required.value():
            return "Length Required";
        case http_status::precondition_failed.value():
            return "Precondition Failed";
        case http_status::content_too_large.value():
            return "Content Too Large";
        case http_status::uri_too_long.value():
            return "URI Too Long";
        case http_status::unsupported_media_type.value():
            return "Unsupported Media Type";
        case http_status::range_not_satisfiable.value():
            return "Range Not Satisfiable";
        case http_status::expectation_failed.value():
            return "Expectation Failed";
        case http_status::misdirected_request.value():
            return "Misdirected Request";
        case http_status::unprocessable_content.value():
            return "Unprocessable Content";
        case http_status::locked.value():
            return "Locked";
        case http_status::failed_dependency.value():
            return "Failed Dependency";
        case http_status::too_early.value():
            return "Too Early";
        case http_status::upgrade_required.value():
            return "Upgrade Required";
        case http_status::precondition_required.value():
            return "Precondition Required";
        case http_status::too_many_requests.value():
            return "Too Many Requests";
        case http_status::request_header_fields_too_large.value():
            return "Request Header Fields Too Large";
        case http_status::unavailable_for_legal_reasons.value():
            return "Unavailable For Legal Reasons";
        case http_status::internal_server_error.value():
            return "Internal Server Error";
        case http_status::not_implemented.value():
            return "Not Implemented";
        case http_status::bad_gateway.value():
            return "Bad Gateway";
        case http_status::service_unavailable.value():
            return "Service Unavailable";
        case http_status::gateway_timeout.value():
            return "Gateway Timeout";
        case http_status::http_version_not_supported.value():
            return "HTTP Version Not Supported";
        case http_status::variant_also_negotiates.value():
            return "Variant Also Negotiates";
        case http_status::insufficient_storage.value():
            return "Insufficient Storage";
        case http_status::loop_detected.value():
            return "Loop Detected";
        case http_status::not_extended.value():
            return "Not Extended";
        case http_status::network_authentication_required.value():
            return "Network Authentication Required";
        default:
            return {};
    }
}

// The redirect status codes whose Location a client may follow
// (RFC 9110 sections 15.4.2-15.4.4, 15.4.8, 15.4.9).
[[nodiscard]] inline constexpr bool is_http_redirect_status(http_status_code status) noexcept {
    return status == http_status::moved_permanently || status == http_status::found || status == http_status::see_other || status == http_status::temporary_redirect || status == http_status::permanent_redirect;
}

}  // namespace ruvia
