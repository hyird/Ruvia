#include "ruvia/http_error.h"

#include <cstddef>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "context/context_access.h"
#include "context/context_services.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/json_codec.h"
#include "ruvia/task.h"
#include "ruvia/utf8.h"
#include "transport/inbound_buffer.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia {

namespace {

[[nodiscard]] http_error_view normalize_http_error_view(http_error_view error) {
    auto status = error.status();
    if (!status.is_error()) {
        throw std::invalid_argument("HTTP error status must be 4xx or 5xx");
    }
    auto status_text = error.status_text();
    if (status_text.empty() || !is_valid_http_header_value(status_text)) {
        status_text = http_reason_phrase(status);
        if (status_text.empty()) {
            // Application error presentation remains a Web concern. Do not
            // invent an HTTP/1 reason phrase for an extension status code.
            status_text = "HTTP Error";
        }
    }
    auto code = error.code();
    if (code.empty()) {
        code = default_error_code(status);
    }
    auto message = error.message();
    if (message.empty()) {
        message = status_text;
    }
    error.status_ = status;
    error.code_ = code;
    error.message_ = message;
    error.status_text_ = status_text;
    return error;
}

[[nodiscard]] std::string serialize_error_response(http_error_view error) {
    const auto phrase = http_reason_phrase(error.status());
    const auto title = phrase.empty() ? std::string_view("HTTP Error") : phrase;
    const auto issues = error.validation_issues();
    const auto details = error.details();
    std::size_t reserve_size = 66U + json_string_size_hint(title) + json_string_size_hint(error.message()) + json_string_size_hint(error.code());
    if (!details.empty()) {
        reserve_size += 12U + json_string_size_hint(details);
    }
    for (const auto& issue : issues) {
        reserve_size += 30U + json_string_size_hint(issue.field()) + json_string_size_hint(issue.code()) + json_string_size_hint(issue.message());
    }
    std::string out;
    out.reserve(reserve_size);
    out.append("{\"type\":\"about:blank\",\"title\":");
    append_json_string(out, title);
    out.append(",\"status\":");
    append_decimal(out, error.status().value());
    out.append(",\"detail\":");
    append_json_string(out, error.message());
    out.append(",\"code\":");
    append_json_string(out, error.code());
    if (!details.empty()) {
        out.append(",\"details\":");
        append_json_string(out, details);
    }
    if (!issues.empty()) {
        out.append(",\"errors\":[");
        for (std::size_t i = 0; i < issues.size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            out.append("{\"field\":");
            append_json_string(out, issues[i].field());
            out.append(",\"code\":");
            append_json_string(out, issues[i].code());
            out.append(",\"message\":");
            append_json_string(out, issues[i].message());
            out.push_back('}');
        }
        out.push_back(']');
    }
    out.push_back('}');
    return out;
}

// `error` is already normalized.
[[nodiscard]] http_response make_normalized_error_response(http_error_view error) {
    http_response response;
    response.status(error.status());
    response.header("Content-Type", "application/problem+json");
    if (!error.accepted_codings().empty()) {
        response.header("Accept-Encoding", error.accepted_codings());
    }
    if (error.status() == http_status::method_not_allowed && error.has_allowed_methods()) {
        response.allow_methods(error.allowed_methods(), error.extension_methods());
    }
    response.body(serialize_error_response(error));
    return response;
}

struct classified_error final {
    // Exception text must survive a suspended on_error.
    std::optional<http_error_value> owned_error_{};
    http_error_view static_error_{};
    bool unexpected_{false};

    [[nodiscard]] http_error_view view() const noexcept {
        return owned_error_ ? owned_error_->view() : static_error_;
    }
};

[[nodiscard]] classified_error classify_exception(const std::exception_ptr& exception) {
    if (exception == nullptr) {
        return {.static_error_ = http_error_view{.message_ = "unhandled exception"}};
    }
    try {
        std::rethrow_exception(exception);
    } catch (const detail::inbound_transport_error&) {
        throw;
    } catch (const detail::unsupported_request_content_coding& error) {
        return {.static_error_ = http_error_view{.status_ = http_unsupported_content_coding::status(), .code_ = "unsupported_content_coding", .message_ = error.what(), .accepted_codings_ = error.accepted_codings()}};
    } catch (const http_protocol_error& error) {
        return {.owned_error_ = http_error_value(error.status(), std::string(error.code()), std::string(error.what()))};
    } catch (const inbound_buffer_limit_error&) {
        return {.static_error_ = http_error_view{.status_ = http_status::service_unavailable, .code_ = "inbound_buffer_limit", .message_ = "inbound buffer capacity exhausted"}};
    } catch (const blocking_operation_rejected& error) {
        return {.owned_error_ = http_error_value(http_status::service_unavailable, "blocking_pool_unavailable", std::string(error.what()))};
    } catch (...) {
        // Unexpected exceptions may carry internal details. The caller keeps
        // the original exception for the error handler or failure reporting.
        return {.unexpected_ = true};
    }
}

void apply_error_response_metadata(http_response& response, http_error_view error) {
    if (!error.accepted_codings().empty() && !response.header("Accept-Encoding")) {
        response.header("Accept-Encoding", error.accepted_codings());
    }
    if (response.status() == http_status::method_not_allowed && error.has_allowed_methods() && !response.header("Allow")) {
        response.allow_methods(error.allowed_methods(), error.extension_methods());
    }
}

[[nodiscard]] http_response make_classified_error_response(const classified_error& error) {
    return detail::make_default_error_response(error.view());
}

}  // namespace

std::string_view default_error_code(http_status_code status) noexcept {
    switch (status.value()) {
        case http_status::bad_request.value():
            return "bad_request";
        case http_status::unauthorized.value():
            return "unauthorized";
        case http_status::forbidden.value():
            return "forbidden";
        case http_status::not_found.value():
            return "not_found";
        case http_status::method_not_allowed.value():
            return "method_not_allowed";
        case http_status::conflict.value():
            return "conflict";
        case http_status::precondition_failed.value():
            return "precondition_failed";
        case http_status::content_too_large.value():
            return "content_too_large";
        case http_status::range_not_satisfiable.value():
            return "range_not_satisfiable";
        case http_status::expectation_failed.value():
            return "expectation_failed";
        case http_status::unprocessable_content.value():
            return "unprocessable_content";
        case http_status::too_many_requests.value():
            return "too_many_requests";
        case http_status::request_header_fields_too_large.value():
            return "request_header_fields_too_large";
        case http_status::internal_server_error.value():
            return "internal_error";
        case http_status::not_implemented.value():
            return "not_implemented";
        case http_status::service_unavailable.value():
            return "service_unavailable";
        case http_status::http_version_not_supported.value():
            return "http_version_not_supported";
        default:
            return status.is_server_error() ? "internal_error" : "bad_request";
    }
}

std::string exception_text(const std::exception_ptr& exception) {
    if (exception == nullptr) {
        return {};
    }
    try {
        std::rethrow_exception(exception);
    } catch (const std::system_error& error) {
        return system_error_text(error);
    } catch (const std::exception& error) {
        return std::string(error.what());
    } catch (...) {
        return std::string("non-standard exception");
    }
}

http_response detail::make_default_error_response(http_error_view error) {
    return make_normalized_error_response(normalize_http_error_view(error));
}

http_response detail::make_handler_timeout_response() {
    return make_default_error_response({.status_ = http_status::service_unavailable, .code_ = "handler_timeout", .message_ = "handler timed out"});
}

http_response detail::make_route_not_found_response() {
    return make_default_error_response(http_error_view{.status_ = http_status::not_found, .message_ = "route not found"});
}

detail::default_exception_response detail::make_default_exception_response(const std::exception_ptr& exception) {
    const auto error = classify_exception(exception);
    return {.response_ = make_classified_error_response(error), .unexpected_ = error.unexpected_};
}

task<detail::error_handler_outcome> detail::invoke_error_handler_outcome(context& context_value, std::variant<http_error_view, std::exception_ptr> failure, http_error_handler_ref handler) {
    if (context_access::services(context_value).handler_timed_out()) {
        co_return error_handler_outcome{.response_ = make_handler_timeout_response()};
    }
    http_error_view error;
    std::optional<classified_error> initial_exception;
    if (const auto* exception = std::get_if<std::exception_ptr>(&failure)) {
        rethrow_if_inbound_request_cancellation(*exception, context_access::services(context_value));
        initial_exception.emplace(classify_exception(*exception));
        context_access::set_error(context_value, *exception);
        if (initial_exception->unexpected_ && handler == nullptr) {
            report_unhandled_failure("request handler", *exception);
        }
        error = initial_exception->view();
    } else {
        error = std::get<http_error_view>(failure);
    }
    error = normalize_http_error_view(error);

    http_response response;
    if (handler != nullptr) {
        try {
            response = co_await handler(context_value, error);
        } catch (...) {
            const auto nested = std::current_exception();
            if (context_access::services(context_value).handler_timed_out()) {
                co_return error_handler_outcome{.response_ = make_handler_timeout_response(), .handler_failed_ = true};
            }
            rethrow_if_inbound_request_cancellation(nested, context_access::services(context_value));
            if (context_access::output_committed(context_value)) {
                throw;
            }
            // Do not re-enter on_error or replace the original context
            // exception. The fallback carries only the nested error's metadata.
            const auto nested_error = classify_exception(nested);
            if (!nested_error.unexpected_) {
                co_return error_handler_outcome{.response_ = make_classified_error_response(nested_error), .handler_failed_ = true};
            }
            report_unhandled_failure("error handler", nested);
            co_return error_handler_outcome{.response_ = make_default_error_response(http_error_view{.code_ = "error_handler_failed", .message_ = "error handler failed"}), .handler_failed_ = true};
        }
    } else {
        response = make_normalized_error_response(error);
    }
    apply_error_response_metadata(response, error);
    co_return error_handler_outcome{.response_ = std::move(response), .handler_failed_ = false};
}

task<http_response> detail::invoke_error_handler(context& context_value, std::variant<http_error_view, std::exception_ptr> failure, http_error_handler_ref handler) {
    auto outcome = co_await invoke_error_handler_outcome(context_value, std::move(failure), handler);
    co_return std::move(outcome.response_);
}

}  // namespace ruvia
