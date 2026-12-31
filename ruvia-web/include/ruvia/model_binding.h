#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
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
    input,
};

template <typename parse_options_type>
struct request_model_parse_options final {
    parse_options_type parse_{};
    http_status_code validation_error_status_{http_status::bad_request};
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

[[nodiscard]] task<tl::expected<std::string_view, request_bind_error>> try_read_unscoped_request_body_text(context& context_value, operation_options operation);

[[nodiscard]] std::optional<validation_target> request_body_media_type(context_request request, validation_target target);

[[nodiscard]] request_bind_error invalid_content_type_bind_error(validation_target target);

[[nodiscard]] request_bind_error make_request_bind_error(model_parse_error&& error, http_status_code validation_status);

void validate_request_parse_limits_and_status(const model_parse_limits& limits, http_status_code validation_error_status);

template <validation_target target>
struct target_parse_options final {
    using type = model_parse_limits;
};

template <>
struct target_parse_options<validation_target::json> final {
    using type = json_parse_options;
};

template <>
struct target_parse_options<validation_target::form> final {
    using type = form_parse_options;
};

template <>
struct target_parse_options<validation_target::query> final {
    using type = form_parse_options;
};

template <>
struct target_parse_options<validation_target::body> final {
    using type = body_parse_options;
};

template <>
struct target_parse_options<validation_target::input> final {
    using type = body_parse_options;
};

template <validation_target target>
using target_parse_options_t = typename target_parse_options<target>::type;

template <validation_target target>
inline constexpr bool reads_request_body = target == validation_target::json || target == validation_target::form || target == validation_target::body || target == validation_target::input;

template <typename model_type>
[[nodiscard]] consteval bool unique_case_insensitive_wire_and_alias_names() {
    constexpr auto naming = model_type::ruvia_model_naming;
    return []<typename... descriptor_types>(model_schema<descriptor_types...>) consteval {
        std::size_t total = 0;
        ((total += 1, descriptor_types::options_type::for_each_alias([&total](std::string_view) {
            ++total;
        })),
            ...);
        std::vector<std::string_view> all;
        all.reserve(total);
        ((all.push_back(descriptor_types::template effective_wire_name_value<naming>.view()),
             descriptor_types::options_type::for_each_alias([&all](std::string_view alias) {
            all.push_back(alias);
        })),
            ...);
        for (std::size_t left = 0; left < all.size(); ++left) {
            for (std::size_t right = left + 1; right < all.size(); ++right) {
                if (http_ascii_equals_ignore_case(all[left], all[right])) {
                    return false;
                }
            }
        }
        return true;
    }(typename model_type::ruvia_model_schema_type{});
}

template <validation_target target>
[[nodiscard]] request_fields_input request_fields(context_request request) {
    if constexpr (target == validation_target::query) {
        return {request.query_fields().entries()};
    } else if constexpr (target == validation_target::param) {
        return {request.param_fields().entries()};
    } else if constexpr (target == validation_target::header) {
        return {request.header_fields().entries(), true};
    } else {
        static_assert(target == validation_target::cookie);
        return {request.cookie_fields().entries()};
    }
}

template <typename model_type>
struct request_model_reader final {
    static constexpr bool json_input = std::same_as<model_type, std::remove_cvref_t<model_type>> && model_input_field<model_type>;
    static constexpr bool object_input = json_input && ruvia_model<model_type>;
    static constexpr bool form_input = object_input && is_form_parsable_model<model_type>;

    template <validation_target target>
        requires(!reads_request_body<target>)
    [[nodiscard]] static tl::expected<model_type, request_bind_error> read_fields_sync(context_request request, const request_model_parse_options<target_parse_options_t<target>>& options) {
        validate_request_parse_limits_and_status(extract_parse_limits(options.parse_), options.validation_error_status_);
        input<target> source(request);
        return source.parse(options);
    }

    template <validation_target target, typename result_type = model_type>
    [[nodiscard]] static auto read_scoped(context& c, ::ruvia::capability_scope& scope, operation_options operation, const request_model_parse_options<target_parse_options_t<target>>& options) {
        validate_request_parse_limits_and_status(extract_parse_limits(options.parse_), options.validation_error_status_);
        return scope.attach(read<target, result_type>(c, std::move(operation), options));
    }

    template <validation_target target>
    [[nodiscard]] static task<void> bind(context& c, next& next_value, request_model_parse_options<target_parse_options_t<target>> options) {
        input<target> source(c.request());
        if constexpr (reads_request_body<target>) {
            if (source.type_) {
                source.body_ = co_await try_read_unscoped_request_body_text(c, {});
            }
        }
        auto parsed = source.parse(options);
        if (!parsed) {
            co_await c.response().respond_error(parsed.error());
            co_return;
        }
        auto binding = bind_validated_model(c, *parsed);
        co_await next_value();
    }

private:
    template <validation_target target>
    struct input final {
        using parse_options_type = target_parse_options_t<target>;

        explicit input(context_request request) :
            request_(request) {
            // Mixed input must decode the body before checking its media type.
            if constexpr (reads_request_body<target> && target != validation_target::input) {
                type_ = request_body_media_type(request, target);
            }
        }

        template <typename result_type = model_type>
        [[nodiscard]] tl::expected<result_type, request_bind_error> parse(const request_model_parse_options<parse_options_type>& options) {
            if constexpr (reads_request_body<target>) {
                if (!body_) {
                    return tl::unexpected(std::move(body_).error());
                }
                if constexpr (target == validation_target::input) {
                    type_ = body_->empty() ? validation_target::query : request_body_media_type(request_, target);
                    if constexpr (std::same_as<result_type, std::optional<model_type>>) {
                        if (!type_) {
                            return std::nullopt;
                        }
                    }
                }
                if (!type_) {
                    return tl::unexpected(invalid_content_type_bind_error(target));
                }
            }
            auto parsed = parse_source(options.parse_);
            if (!parsed) {
                return tl::unexpected(make_request_bind_error(std::move(parsed).error(), options.validation_error_status_));
            }
            return std::move(*parsed);
        }

        [[nodiscard]] tl::expected<model_type, model_parse_error> parse_source(const parse_options_type& options) const {
            if constexpr (!reads_request_body<target>) {
                if constexpr (std::same_as<parse_options_type, form_parse_options>) {
                    return form_model_parser<model_type>::parse(request_fields<target>(request_), options);
                } else {
                    return form_model_parser<model_type>::parse(request_fields<target>(request_), form_parse_options{.limits_ = options});
                }
            } else if constexpr (target == validation_target::json) {
                return parse_json_with_budget<model_type>(*body_, options);
            } else if constexpr (target == validation_target::form) {
                return form_model_parser<model_type>::parse(*body_, options);
            } else {
                if constexpr (target == validation_target::input) {
                    if (*type_ == validation_target::query) {
                        return form_model_parser<model_type>::parse(request_fields<validation_target::query>(request_), options.form_options());
                    }
                }
                return *type_ == validation_target::json ? parse_json_with_budget<model_type>(*body_, options.json_options()) : form_model_parser<model_type>::parse(*body_, options.form_options());
            }
        }

        context_request request_;
        std::optional<validation_target> type_{target};
        tl::expected<std::string_view, request_bind_error> body_;
    };

    template <validation_target target, typename result_type>
    [[nodiscard]] static task<tl::expected<result_type, request_bind_error>> read(context& c, operation_options operation, request_model_parse_options<target_parse_options_t<target>> options) {
        input<target> source(c.request());
        if constexpr (target == validation_target::input && std::same_as<result_type, std::optional<model_type>>) {
            const auto content_type = c.request().header("Content-Type");
            if (content_type && !content_type->empty() && !request_body_media_type(c.request(), target)) {
                co_return std::nullopt;
            }
            source.body_ = co_await try_read_unscoped_request_body_text(c, std::move(operation));
        } else if (source.type_) {
            source.body_ = co_await try_read_unscoped_request_body_text(c, std::move(operation));
        } else if constexpr (std::same_as<result_type, std::optional<model_type>>) {
            // A conditional miss must leave the body untouched for the next reader.
            co_return std::nullopt;
        }
        co_return source.template parse<result_type>(options);
    }
};

template <typename t_type>
concept request_json_input = request_model_reader<t_type>::json_input;

template <typename t_type>
concept request_object_input = request_model_reader<t_type>::object_input;

template <typename t_type>
concept request_form_input = request_model_reader<t_type>::form_input;

template <typename t_type>
concept request_header_input = request_form_input<t_type> && unique_case_insensitive_wire_and_alias_names<t_type>();

template <validation_target target, typename body_type>
consteval bool valid_binder_body() noexcept {
    if constexpr (target == validation_target::json) {
        return request_json_input<body_type>;
    } else if constexpr (target == validation_target::header) {
        return request_header_input<body_type>;
    } else {
        return request_form_input<body_type>;
    }
}

}  // namespace detail

template <validation_target target, typename body_type, detail::target_parse_options_t<target> options = detail::target_parse_options_t<target>{}, validation_error_status error_status = http_status::bad_request>
    requires(detail::valid_binder_body<target, body_type>() &&
        detail::extract_parse_limits(options).max_array_elements_ > 0 &&
        detail::extract_parse_limits(options).max_representation_bytes_ > 0 &&
        detail::extract_parse_limits(options).max_scanned_tokens_ > 0 &&
        error_status.status().is_error())
class request_model_binder final {
public:
    using ruvia_validation_body_type = body_type;
    static constexpr bool ruvia_reads_request_body = detail::reads_request_body<target>;

    [[nodiscard]] task<void> invoke(context& c, next& next_value) {
        return detail::request_model_reader<body_type>::template bind<target>(c, next_value, {.parse_ = options, .validation_error_status_ = error_status.status()});
    }
};

template <typename body_type, json_parse_options options = json_parse_options{}, validation_error_status error_status = http_status::bad_request>
using json_body = request_model_binder<validation_target::json, body_type, options, error_status>;

template <typename body_type, form_parse_options options = form_parse_options{}, validation_error_status error_status = http_status::bad_request>
using form_body = request_model_binder<validation_target::form, body_type, options, error_status>;

template <typename body_type, body_parse_options options = body_parse_options{}, validation_error_status error_status = http_status::bad_request>
using body_model = request_model_binder<validation_target::body, body_type, options, error_status>;

// Only a successfully decoded, empty body selects the query. Never merge sources.
template <typename body_type, body_parse_options options = body_parse_options{}, validation_error_status error_status = http_status::bad_request>
using request_input = request_model_binder<validation_target::input, body_type, options, error_status>;

template <typename body_type, form_parse_options options = form_parse_options{}, validation_error_status error_status = http_status::bad_request>
using query_model = request_model_binder<validation_target::query, body_type, options, error_status>;

template <typename body_type, model_parse_limits options = model_parse_limits{}, validation_error_status error_status = http_status::bad_request>
using path_model = request_model_binder<validation_target::param, body_type, options, error_status>;

template <typename body_type, model_parse_limits options = model_parse_limits{}, validation_error_status error_status = http_status::bad_request>
using header_model = request_model_binder<validation_target::header, body_type, options, error_status>;

template <typename body_type, model_parse_limits options = model_parse_limits{}, validation_error_status error_status = http_status::bad_request>
using cookie_model = request_model_binder<validation_target::cookie, body_type, options, error_status>;

template <typename context_type>
concept has_context_request =
    std::same_as<std::remove_cvref_t<context_type>, context_request> ||
    requires(const context_type& value) {
        { value.request() } -> std::same_as<context_request>;
    };

namespace detail {

template <typename context_type>
concept has_body_exchange_context =
    !std::is_const_v<context_type> &&
    requires(context_type& value) {
        { detail::exchange_context(value) } -> std::same_as<context&>;
        { detail::context_operation_scope(value) } -> std::same_as<::ruvia::capability_scope&>;
    };

template <has_context_request source_type>
[[nodiscard]] inline context_request extract_context_request(const source_type& source) noexcept {
    if constexpr (std::same_as<std::remove_cvref_t<source_type>, context_request>) {
        return source;
    } else {
        return source.request();
    }
}

template <has_body_exchange_context context_type>
inline void require_readable_body_context(const context_type& c) {
    if constexpr (requires { c.tunnel_requested(); }) {
        if (c.tunnel_requested()) {
            throw std::logic_error("a tunnel request carries no content: its bytes belong to accept_tunnel()");
        }
    }
}

}  // namespace detail

// Free-function typed model readers over any HTTP request context (`context`,
// `buffered_context`, `stream_context`, `request_stream`, and for metadata-only
// readers also `upgraded_context` and `context_request`). Conditional `_if`
// readers leave an unmatched body untouched. Only `read_input` falls back to
// query fields, and only when the successfully decoded body is empty.
template <detail::request_json_input t_type, detail::has_body_exchange_context context_type>
[[nodiscard]] inline task<tl::expected<t_type, request_bind_error>> read_json(context_type& c, operation_options operation = {}, request_model_parse_options<json_parse_options> parse_options = {}) {
    detail::require_readable_body_context(c);
    return detail::request_model_reader<t_type>::template read_scoped<validation_target::json>(detail::exchange_context(c), detail::context_operation_scope(c), std::move(operation), parse_options);
}

template <detail::request_form_input t_type, detail::has_body_exchange_context context_type>
[[nodiscard]] inline task<tl::expected<t_type, request_bind_error>> read_form(context_type& c, operation_options operation = {}, request_model_parse_options<form_parse_options> parse_options = {}) {
    detail::require_readable_body_context(c);
    return detail::request_model_reader<t_type>::template read_scoped<validation_target::form>(detail::exchange_context(c), detail::context_operation_scope(c), std::move(operation), parse_options);
}

template <detail::request_form_input t_type, detail::has_body_exchange_context context_type>
[[nodiscard]] inline task<tl::expected<t_type, request_bind_error>> read_body_model(context_type& c, operation_options operation = {}, request_model_parse_options<body_parse_options> parse_options = {}) {
    detail::require_readable_body_context(c);
    return detail::request_model_reader<t_type>::template read_scoped<validation_target::body>(detail::exchange_context(c), detail::context_operation_scope(c), std::move(operation), parse_options);
}

template <detail::request_form_input t_type, detail::has_body_exchange_context context_type>
[[nodiscard]] inline task<tl::expected<t_type, request_bind_error>> read_input(context_type& c, operation_options operation = {}, request_model_parse_options<body_parse_options> parse_options = {}) {
    detail::require_readable_body_context(c);
    return detail::request_model_reader<t_type>::template read_scoped<validation_target::input>(detail::exchange_context(c), detail::context_operation_scope(c), std::move(operation), parse_options);
}

template <detail::request_json_input t_type, detail::has_body_exchange_context context_type>
[[nodiscard]] inline task<tl::expected<std::optional<t_type>, request_bind_error>> read_json_if(context_type& c, operation_options operation = {}, request_model_parse_options<json_parse_options> parse_options = {}) {
    detail::require_readable_body_context(c);
    return detail::request_model_reader<t_type>::template read_scoped<validation_target::json, std::optional<t_type>>(detail::exchange_context(c), detail::context_operation_scope(c), std::move(operation), parse_options);
}

template <detail::request_form_input t_type, detail::has_body_exchange_context context_type>
[[nodiscard]] inline task<tl::expected<std::optional<t_type>, request_bind_error>> read_form_if(context_type& c, operation_options operation = {}, request_model_parse_options<form_parse_options> parse_options = {}) {
    detail::require_readable_body_context(c);
    return detail::request_model_reader<t_type>::template read_scoped<validation_target::form, std::optional<t_type>>(detail::exchange_context(c), detail::context_operation_scope(c), std::move(operation), parse_options);
}

template <detail::request_form_input t_type, detail::has_body_exchange_context context_type>
[[nodiscard]] inline task<tl::expected<std::optional<t_type>, request_bind_error>> read_body_model_if(context_type& c, operation_options operation = {}, request_model_parse_options<body_parse_options> parse_options = {}) {
    detail::require_readable_body_context(c);
    return detail::request_model_reader<t_type>::template read_scoped<validation_target::body, std::optional<t_type>>(detail::exchange_context(c), detail::context_operation_scope(c), std::move(operation), parse_options);
}

template <detail::request_form_input t_type, detail::has_body_exchange_context context_type>
[[nodiscard]] inline task<tl::expected<std::optional<t_type>, request_bind_error>> read_input_if(context_type& c, operation_options operation = {}, request_model_parse_options<body_parse_options> parse_options = {}) {
    detail::require_readable_body_context(c);
    return detail::request_model_reader<t_type>::template read_scoped<validation_target::input, std::optional<t_type>>(detail::exchange_context(c), detail::context_operation_scope(c), std::move(operation), parse_options);
}

template <detail::request_form_input t_type, has_context_request source_type>
[[nodiscard]] inline tl::expected<t_type, request_bind_error> read_query(const source_type& c, request_model_parse_options<form_parse_options> parse_options = {}) {
    return detail::request_model_reader<t_type>::template read_fields_sync<validation_target::query>(detail::extract_context_request(c), parse_options);
}

template <detail::request_form_input t_type, has_context_request source_type>
[[nodiscard]] inline tl::expected<t_type, request_bind_error> read_params(const source_type& c, request_model_parse_options<model_parse_limits> parse_options = {}) {
    return detail::request_model_reader<t_type>::template read_fields_sync<validation_target::param>(detail::extract_context_request(c), parse_options);
}

template <detail::request_header_input t_type, has_context_request source_type>
[[nodiscard]] inline tl::expected<t_type, request_bind_error> read_headers(const source_type& c, request_model_parse_options<model_parse_limits> parse_options = {}) {
    return detail::request_model_reader<t_type>::template read_fields_sync<validation_target::header>(detail::extract_context_request(c), parse_options);
}

template <detail::request_form_input t_type, has_context_request source_type>
[[nodiscard]] inline tl::expected<t_type, request_bind_error> read_cookies(const source_type& c, request_model_parse_options<model_parse_limits> parse_options = {}) {
    return detail::request_model_reader<t_type>::template read_fields_sync<validation_target::cookie>(detail::extract_context_request(c), parse_options);
}

}  // namespace ruvia
