#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/context.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_status.h"
#include "ruvia/middleware.h"
#include "ruvia/model_form.h"
#include "ruvia/model_json.h"
#include "ruvia/task.h"

namespace ruvia {

enum class validation_target : std::uint8_t {
    json,
    form,
    query,
    param,
    header,
    cookie,
};

enum class unknown_field_policy : std::uint8_t {
    ignore,
    reject,
};

// Structural NTTP wrapper ensuring route model validation error status codes
// are checked 4xx/5xx http_status_code values at compile time.
struct validation_error_status final {
    std::uint16_t raw_value_{http_status::bad_request.value()};

    consteval validation_error_status(http_status_code status) :
        raw_value_(status.is_error() ? status.value() : throw std::invalid_argument("validation error status must be a 4xx or 5xx HTTP status code")) {}

    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return http_status_code(raw_value_);
    }
};

namespace detail {

// Validates optional Content-Type parameters: if a `charset` parameter is
// present, only UTF-8 is accepted (RFC 8259 §8.1 / WHATWG URL form encoding).
[[nodiscard]] inline bool content_type_parameters_allow_utf8(std::string_view content_type) noexcept {
    const auto first_semi = content_type.find(';');
    if (first_semi == std::string_view::npos) {
        return true;
    }
    auto rest = content_type.substr(first_semi + 1);
    while (!rest.empty()) {
        std::size_t idx = 0;
        bool in_quotes = false;
        while (idx < rest.size()) {
            const char ch = rest[idx];
            if (in_quotes) {
                if (ch == '\\' && idx + 1 < rest.size()) {
                    idx += 2;
                    continue;
                }
                if (ch == '"') {
                    in_quotes = false;
                }
            } else if (ch == '"') {
                in_quotes = true;
            } else if (ch == ';') {
                break;
            }
            ++idx;
        }
        const auto param = http_trim_ows(rest.substr(0, idx));
        rest = idx < rest.size() ? rest.substr(idx + 1) : std::string_view{};
        if (param.empty()) {
            continue;
        }
        const auto eq = param.find('=');
        if (eq == std::string_view::npos) {
            return false;
        }
        const auto name = param.substr(0, eq);
        auto value = param.substr(eq + 1);
        if (!http_ascii_equals_ignore_case(name, "charset")) {
            continue;
        }
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
            constexpr std::string_view expected = "utf-8";
            std::size_t matched = 0;
            for (std::size_t pos = 0; pos < value.size(); ++pos) {
                char ch = value[pos];
                if (ch == '\\') {
                    if (pos + 1 >= value.size()) {
                        return false;
                    }
                    ch = value[++pos];
                }
                if (matched == expected.size() || http_ascii_to_lower(static_cast<unsigned char>(ch)) != static_cast<unsigned char>(expected[matched])) {
                    return false;
                }
                ++matched;
            }
            if (matched != expected.size()) {
                return false;
            }
        } else if (!http_ascii_equals_ignore_case(value, "utf-8")) {
            return false;
        }
    }
    return true;
}

}  // namespace detail

// Matches `application/json` and structured syntax suffixes `application/*+json`
// (RFC 6838 §4.2.8), requiring valid Content-Type grammar and UTF-8 if charset is named.
[[nodiscard]] inline bool is_json_media_type(std::string_view content_type) noexcept {
    if (!is_valid_http_content_type_field_value(content_type) || !detail::content_type_parameters_allow_utf8(content_type)) {
        return false;
    }
    const auto media = http_media_type_only(content_type);
    if (http_ascii_equals_ignore_case(media, "application/json")) {
        return true;
    }
    constexpr std::string_view prefix = "application/";
    constexpr std::string_view suffix = "+json";
    return media.size() > prefix.size() + suffix.size() && http_ascii_equals_ignore_case(media.substr(0, prefix.size()), prefix) && http_ascii_equals_ignore_case(media.substr(media.size() - suffix.size()), suffix);
}

[[nodiscard]] inline bool is_form_urlencoded_media_type(std::string_view content_type) noexcept {
    if (!is_valid_http_content_type_field_value(content_type) || !detail::content_type_parameters_allow_utf8(content_type)) {
        return false;
    }
    return http_ascii_equals_ignore_case(http_media_type_only(content_type), "application/x-www-form-urlencoded");
}

namespace detail {

template <validation_target target>
[[nodiscard]] bool request_has_body_media_type(std::optional<std::string_view> content_type) noexcept {
    if (!content_type.has_value()) {
        return false;
    }
    if constexpr (target == validation_target::json) {
        return is_json_media_type(*content_type);
    } else if constexpr (target == validation_target::form) {
        return is_form_urlencoded_media_type(*content_type);
    } else {
        static_assert(always_false<std::integral_constant<validation_target, target>>, "unsupported body validation target");
    }
}

template <validation_target target>
[[nodiscard]] request_bind_error invalid_content_type_bind_error() {
    if constexpr (target == validation_target::json) {
        return request_bind_error(http_status::unsupported_media_type, request_bind_error_code::unsupported_media_type, "unsupported_media_type", "request body must be application/json");
    } else if constexpr (target == validation_target::form) {
        return request_bind_error(http_status::unsupported_media_type, request_bind_error_code::unsupported_media_type, "unsupported_media_type", "request body must be application/x-www-form-urlencoded");
    } else {
        static_assert(always_false<std::integral_constant<validation_target, target>>, "unsupported body validation target");
    }
}

[[nodiscard]] inline request_bind_error make_request_bind_error(model_parse_error&& error, http_status_code validation_status, std::string_view invalid_format_message = {}) {
    if (error.code() == model_parse_error::code_type::validation_failed || !error.issues().empty()) {
        return request_bind_error(validation_status, request_bind_error_code::validation_failed, "validation_failed", "request validation failed", {}, std::move(error).take_issues());
    }
    return request_bind_error(http_status::bad_request, request_bind_error_code::invalid_format, "invalid_request", invalid_format_message.empty() ? std::move(error).take_message() : std::string(invalid_format_message), {}, std::move(error).take_issues());
}

inline void validate_request_model_parse_options(const request_model_parse_options& options) {
    validate_model_parse_options(options.parse_);
    if (!options.validation_error_status_.is_error()) {
        throw std::invalid_argument("request model validation error status must be a 4xx or 5xx HTTP status code");
    }
}

template <validation_target target, typename body_type>
[[nodiscard]] tl::expected<body_type, request_bind_error> parse_and_validate_request_model(std::string_view body, request_model_parse_options options = {}) {
    validate_request_model_parse_options(options);
    if constexpr (target == validation_target::json) {
        static_assert(is_model_json_value<body_type>, "JSON request binding requires a RUVIA_MODEL, tagged_variant, array, json_value, or json_object");
        auto parsed = parse_json<body_type>(body, options.parse_);
        if (!parsed) {
            return tl::unexpected(make_request_bind_error(std::move(parsed).error(), options.validation_error_status_, "invalid json body"));
        }
        return std::move(*parsed);
    } else if constexpr (target == validation_target::form) {
        static_assert(is_model<body_type>, "form request binding requires a RUVIA_MODEL");
        auto parsed = parse_form<body_type>(body, options.parse_);
        if (!parsed) {
            return tl::unexpected(make_request_bind_error(std::move(parsed).error(), options.validation_error_status_));
        }
        return std::move(*parsed);
    } else {
        static_assert(always_false<std::integral_constant<validation_target, target>>, "unsupported body validation target");
    }
}

template <validation_target target, typename body_type>
[[nodiscard]] tl::expected<body_type, request_bind_error> parse_and_validate_request_model(std::span<const http_header_view> fields, request_model_parse_options options = {}) {
    static_assert(is_model<body_type>, "request parameter/header/cookie binding requires a RUVIA_MODEL");
    static_assert(target == validation_target::query || target == validation_target::param || target == validation_target::header || target == validation_target::cookie, "unsupported field validation target");
    validate_request_model_parse_options(options);
    std::vector<validation_issue> issues;
    bool had_parse_issues = false;
    constexpr bool ignore_case = target == validation_target::header;
    auto parsed = model_form_access::parse<body_type>(request_fields_input{.fields_ = fields, .case_insensitive_names_ = ignore_case}, options.parse_, &issues, &had_parse_issues);
    if (!parsed) {
        if (had_parse_issues) {
            return tl::unexpected(make_request_bind_error(make_model_validation_error(false, std::move(issues)), options.validation_error_status_));
        }
        return tl::unexpected(request_bind_error(http_status::bad_request, request_bind_error_code::invalid_format, "invalid_request", "request field quota exceeded"));
    }
    auto finished = finish_model_parse(std::move(*parsed), std::move(issues), had_parse_issues);
    if (!finished) {
        return tl::unexpected(make_request_bind_error(std::move(finished).error(), options.validation_error_status_));
    }
    return std::move(*finished);
}

}  // namespace detail

template <validation_target target, typename body_type, unknown_field_policy unknown_fields = unknown_field_policy::ignore, validation_error_status error_status = http_status::bad_request>
class request_model_binder final {
public:
    using ruvia_validation_body_type = body_type;

    [[nodiscard]] task<void> invoke(context& c, next& next_value);
};

template <typename body_type, unknown_field_policy unknown_fields = unknown_field_policy::ignore, validation_error_status error_status = http_status::bad_request>
using json_body = request_model_binder<validation_target::json, body_type, unknown_fields, error_status>;

template <typename body_type, validation_error_status error_status = http_status::bad_request>
using strict_json_body = json_body<body_type, unknown_field_policy::reject, error_status>;

template <typename body_type, unknown_field_policy unknown_fields = unknown_field_policy::ignore, validation_error_status error_status = http_status::bad_request>
using form_body = request_model_binder<validation_target::form, body_type, unknown_fields, error_status>;

template <typename body_type, validation_error_status error_status = http_status::bad_request>
using strict_form_body = form_body<body_type, unknown_field_policy::reject, error_status>;

template <typename body_type, unknown_field_policy unknown_fields = unknown_field_policy::ignore, validation_error_status error_status = http_status::bad_request>
using query_model = request_model_binder<validation_target::query, body_type, unknown_fields, error_status>;

template <typename body_type, validation_error_status error_status = http_status::bad_request>
using strict_query_model = query_model<body_type, unknown_field_policy::reject, error_status>;

template <typename body_type, unknown_field_policy unknown_fields = unknown_field_policy::ignore, validation_error_status error_status = http_status::bad_request>
using path_model = request_model_binder<validation_target::param, body_type, unknown_fields, error_status>;

template <typename body_type, validation_error_status error_status = http_status::bad_request>
using strict_path_model = path_model<body_type, unknown_field_policy::reject, error_status>;

template <typename body_type, unknown_field_policy unknown_fields = unknown_field_policy::ignore, validation_error_status error_status = http_status::bad_request>
using header_model = request_model_binder<validation_target::header, body_type, unknown_fields, error_status>;

template <typename body_type, validation_error_status error_status = http_status::bad_request>
using strict_header_model = header_model<body_type, unknown_field_policy::reject, error_status>;

template <typename body_type, unknown_field_policy unknown_fields = unknown_field_policy::ignore, validation_error_status error_status = http_status::bad_request>
using cookie_model = request_model_binder<validation_target::cookie, body_type, unknown_fields, error_status>;

template <typename body_type, validation_error_status error_status = http_status::bad_request>
using strict_cookie_model = cookie_model<body_type, unknown_field_policy::reject, error_status>;

namespace detail {

template <validation_target target, typename model_type>
[[nodiscard]] task<tl::expected<model_type, request_bind_error>> parse_required_request_model(context& context_value, operation_options operation, request_model_parse_options parse_options) {
    if (!request_has_body_media_type<target>(context_value.request().header("Content-Type"))) {
        co_return tl::unexpected(invalid_content_type_bind_error<target>());
    }
    const auto request_body = co_await try_read_unscoped_request_body_text(context_value, std::move(operation));
    if (!request_body) {
        co_return tl::unexpected(request_body.error());
    }
    co_return parse_and_validate_request_model<target, model_type>(*request_body, parse_options);
}

template <validation_target target, typename model_type>
[[nodiscard]] task<tl::expected<std::optional<model_type>, request_bind_error>> parse_optional_request_model(context& context_value, operation_options operation, request_model_parse_options parse_options) {
    if (!request_has_body_media_type<target>(context_value.request().header("Content-Type"))) {
        co_return std::optional<model_type>{};
    }
    auto parsed = co_await parse_required_request_model<target, model_type>(context_value, std::move(operation), parse_options);
    if (!parsed) {
        co_return tl::unexpected(std::move(parsed).error());
    }
    co_return std::optional<model_type>{std::move(*parsed)};
}

template <validation_target target>
[[nodiscard]] const request_name_value_list& validation_target_fields(context& c) {
    if constexpr (target == validation_target::query) {
        return c.request().query_fields();
    } else if constexpr (target == validation_target::param) {
        return c.request().param_fields();
    } else if constexpr (target == validation_target::header) {
        return c.request().header_fields();
    } else if constexpr (target == validation_target::cookie) {
        return c.request().cookie_fields();
    } else {
        static_assert(always_false<std::integral_constant<validation_target, target>>, "unsupported validator target");
    }
}

}  // namespace detail

template <validation_target target, typename body_type, unknown_field_policy unknown_fields, validation_error_status error_status>
task<void> request_model_binder<target, body_type, unknown_fields, error_status>::invoke(context& c, next& next_value) {
    const request_model_parse_options parse_options{
        .parse_ = {.reject_unknown_fields_ = unknown_fields == unknown_field_policy::reject},
        .validation_error_status_ = error_status.status(),
    };
    if constexpr (target == validation_target::json || target == validation_target::form) {
        auto parsed = co_await detail::parse_required_request_model<target, body_type>(c, {}, parse_options);
        if (!parsed) {
            co_await c.respond_error(parsed.error());
            co_return;
        }
        auto binding = detail::bind_validated_model(c, *parsed);
        co_await next_value();
    } else {
        auto parsed = detail::parse_and_validate_request_model<target, body_type>(detail::validation_target_fields<target>(c).entries(), parse_options);
        if (!parsed) {
            co_await c.respond_error(parsed.error());
            co_return;
        }
        auto binding = detail::bind_validated_model(c, *parsed);
        co_await next_value();
    }
}

template <typename t_type>
task<tl::expected<t_type, request_bind_error>> context::read_json(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(model_field_type<t_type>, "JSON body type must be a RUVIA_MODEL, tagged_variant, array, json_value, or json_object");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope_.attach(detail::parse_required_request_model<validation_target::json, t_type>(*this, std::move(operation), parse_options));
}

template <typename t_type>
task<tl::expected<t_type, request_bind_error>> context::read_form(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(ruvia_model<t_type>, "form body type must use RUVIA_MODEL");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope_.attach(detail::parse_required_request_model<validation_target::form, t_type>(*this, std::move(operation), parse_options));
}

template <typename t_type>
task<tl::expected<std::optional<t_type>, request_bind_error>> context::read_json_if(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(model_field_type<t_type>, "JSON body type must be a RUVIA_MODEL, tagged_variant, array, json_value, or json_object");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope_.attach(detail::parse_optional_request_model<validation_target::json, t_type>(*this, std::move(operation), parse_options));
}

template <typename t_type>
task<tl::expected<std::optional<t_type>, request_bind_error>> context::read_form_if(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(ruvia_model<t_type>, "form body type must use RUVIA_MODEL");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope_.attach(detail::parse_optional_request_model<validation_target::form, t_type>(*this, std::move(operation), parse_options));
}

}  // namespace ruvia
