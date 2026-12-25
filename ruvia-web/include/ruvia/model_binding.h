#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <tl/expected.hpp>

#include "ruvia/context.h"
#include "ruvia/http_error.h"
#include "ruvia/http_status.h"
#include "ruvia/middleware.h"
#include "ruvia/model_form.h"
#include "ruvia/model_json.h"
#include "ruvia/task.h"

namespace ruvia {

enum class validation_target : std::uint8_t {
    json,
    form,
    body,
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

// Matches `application/json` and structured syntax suffixes `application/*+json`
// (RFC 6838 §4.2.8), requiring valid Content-Type grammar and UTF-8 if charset is named.
[[nodiscard]] bool is_json_media_type(std::string_view content_type) noexcept;

[[nodiscard]] bool is_form_urlencoded_media_type(std::string_view content_type) noexcept;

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
    } else if constexpr (target == validation_target::body) {
        return is_json_media_type(*content_type) || is_form_urlencoded_media_type(*content_type);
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
    } else if constexpr (target == validation_target::body) {
        return request_bind_error(http_status::unsupported_media_type, request_bind_error_code::unsupported_media_type, "unsupported_media_type", "request body must be application/json or application/x-www-form-urlencoded");
    } else {
        static_assert(always_false<std::integral_constant<validation_target, target>>, "unsupported body validation target");
    }
}

[[nodiscard]] request_bind_error make_request_bind_error(model_parse_error&& error, http_status_code validation_status, std::string_view invalid_format_message = {});

void validate_request_model_parse_options(const request_model_parse_options& options);

}  // namespace detail

template <validation_target target, typename body_type, unknown_field_policy unknown_fields = unknown_field_policy::ignore, validation_error_status error_status = http_status::bad_request>
    requires model_input_field<body_type>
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
using body_model = request_model_binder<validation_target::body, body_type, unknown_fields, error_status>;

template <typename body_type, validation_error_status error_status = http_status::bad_request>
using strict_body_model = body_model<body_type, unknown_field_policy::reject, error_status>;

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

template <validation_target target, typename model_type, typename result_type = model_type>
    requires(std::same_as<result_type, model_type> || std::same_as<result_type, std::optional<model_type>>)
[[nodiscard]] task<tl::expected<result_type, request_bind_error>> read_request_model(context& context_value, operation_options operation, request_model_parse_options options) {
    // A conditional miss must leave the body untouched for the next reader.
    const auto content_type = context_value.request().header("Content-Type");
    if (!request_has_body_media_type<target>(content_type)) {
        if constexpr (std::same_as<result_type, model_type>) {
            co_return tl::unexpected(invalid_content_type_bind_error<target>());
        } else {
            co_return std::nullopt;
        }
    }
    const bool use_json = target == validation_target::json || (target == validation_target::body && is_json_media_type(*content_type));
    auto body = co_await try_read_unscoped_request_body_text(context_value, std::move(operation));
    if (!body) {
        co_return tl::unexpected(std::move(body).error());
    }
    auto parsed = [&] {
        if constexpr (target == validation_target::json) {
            return parse_json_with_budget<model_type>(*body, options.parse_);
        } else if constexpr (target == validation_target::body) {
            return use_json ? parse_json_with_budget<model_type>(*body, options.parse_) : form_model_parser<model_type>::parse(*body, options.parse_);
        } else {
            return form_model_parser<model_type>::parse(*body, options.parse_);
        }
    }();
    if (!parsed) {
        const std::string_view message = use_json ? std::string_view("invalid json body") : std::string_view{};
        co_return tl::unexpected(make_request_bind_error(std::move(parsed).error(), options.validation_error_status_, message));
    }
    co_return std::move(*parsed);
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
    requires model_input_field<body_type>
task<void> request_model_binder<target, body_type, unknown_fields, error_status>::invoke(context& c, next& next_value) {
    static_assert(error_status.status().is_error(), "validation_error_status must be a 4xx or 5xx HTTP status code");
    const request_model_parse_options parse_options{
        .parse_ = {.reject_unknown_fields_ = unknown_fields == unknown_field_policy::reject},
        .validation_error_status_ = error_status.status(),
    };
    if constexpr (target == validation_target::json || target == validation_target::form || target == validation_target::body) {
        if constexpr (target == validation_target::body) {
            static_assert(ruvia_model<body_type>, "body_model requires a RUVIA_MODEL type");
        }
        auto parsed = co_await detail::read_request_model<target, body_type>(c, {}, parse_options);
        if (!parsed) {
            co_await c.respond_error(parsed.error());
            co_return;
        }
        auto binding = detail::bind_validated_model(c, *parsed);
        co_await next_value();
    } else {
        const detail::request_fields_input input{
            .fields_ = detail::validation_target_fields<target>(c).entries(),
            .case_insensitive_names_ = target == validation_target::header,
        };
        auto parsed = detail::form_model_parser<body_type>::parse(input, parse_options.parse_);
        if (!parsed) {
            const auto error = detail::make_request_bind_error(std::move(parsed).error(), parse_options.validation_error_status_);
            co_await c.respond_error(error);
            co_return;
        }
        auto binding = detail::bind_validated_model(c, *parsed);
        co_await next_value();
    }
}

template <json_parsable t_type>
task<tl::expected<t_type, request_bind_error>> context::read_json(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(model_input_field<t_type>, "JSON body type must be a readable model field without model_string_view");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope().attach(detail::read_request_model<validation_target::json, t_type>(*this, std::move(operation), parse_options));
}

template <json_parsable t_type>
    requires requires { typename t_type::ruvia_model_schema_type; }
task<tl::expected<t_type, request_bind_error>> context::read_form(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(ruvia_model<t_type> && model_input_field<t_type>, "form body type must be a readable RUVIA_MODEL without model_string_view");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope().attach(detail::read_request_model<validation_target::form, t_type>(*this, std::move(operation), parse_options));
}

template <json_parsable t_type>
    requires requires { typename t_type::ruvia_model_schema_type; }
task<tl::expected<t_type, request_bind_error>> context::read_body_model(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(ruvia_model<t_type> && model_input_field<t_type>, "body model type must be a readable RUVIA_MODEL without model_string_view");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope().attach(detail::read_request_model<validation_target::body, t_type>(*this, std::move(operation), parse_options));
}

template <json_parsable t_type>
task<tl::expected<std::optional<t_type>, request_bind_error>> context::read_json_if(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(model_input_field<t_type>, "JSON body type must be a readable model field without model_string_view");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope().attach(detail::read_request_model<validation_target::json, t_type, std::optional<t_type>>(*this, std::move(operation), parse_options));
}

template <json_parsable t_type>
    requires requires { typename t_type::ruvia_model_schema_type; }
task<tl::expected<std::optional<t_type>, request_bind_error>> context::read_form_if(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(ruvia_model<t_type> && model_input_field<t_type>, "form body type must be a readable RUVIA_MODEL without model_string_view");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope().attach(detail::read_request_model<validation_target::form, t_type, std::optional<t_type>>(*this, std::move(operation), parse_options));
}

template <json_parsable t_type>
    requires requires { typename t_type::ruvia_model_schema_type; }
task<tl::expected<std::optional<t_type>, request_bind_error>> context::read_body_model_if(operation_options operation, request_model_parse_options parse_options) & {
    static_assert(ruvia_model<t_type> && model_input_field<t_type>, "body model type must be a readable RUVIA_MODEL without model_string_view");
    detail::validate_request_model_parse_options(parse_options);
    return operation_scope().attach(detail::read_request_model<validation_target::body, t_type, std::optional<t_type>>(*this, std::move(operation), parse_options));
}

}  // namespace ruvia
