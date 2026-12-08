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

#include "context_access.h"
#include "context_services.h"
#include "rate_limit.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/decimal_text.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/json_codec.h"
#include "ruvia/task.h"
#include "ruvia/utf8.h"
#include "transport_stream_end.h"

namespace ruvia {

namespace {

[[nodiscard]] http_error_info normalize_http_error_info(http_error_info error) noexcept {
    auto status = error.status();
    if (!status.is_error()) {
        status = http_status::internal_server_error;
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
    return http_error_info({.status_ = status, .code_ = code, .message_ = message, .status_text_ = status_text, .validation_issues_ = error.validation_issues()});
}

[[nodiscard]] std::string serialize_error_response(http_error_info error) {
    const auto phrase = http_reason_phrase(error.status());
    const auto title = phrase.empty() ? std::string_view("HTTP Error") : phrase;
    const auto issues = error.validation_issues();
    std::size_t reserve_size = 66U + json_string_size_hint(title) + json_string_size_hint(error.message()) + json_string_size_hint(error.code());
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
[[nodiscard]] http_response make_normalized_error_response(http_error_info error) {
    http_response response;
    response.status(error.status());
    response.header("Content-Type", "application/problem+json");
    response.body(serialize_error_response(error));
    return response;
}

struct classified_error final {
    // Exception text and validation issues must survive a suspended on_error.
    std::optional<http_error> owned_error_{};
    http_error_info static_error_{};
    std::string_view accepted_codings_{};
    std::optional<rate_limit_decision> rate_limit_rejection_{};
    bool unexpected_{false};

    [[nodiscard]] http_error_info info() const noexcept {
        return owned_error_ ? owned_error_->info() : static_error_;
    }
};

[[nodiscard]] classified_error classify_exception(const std::exception_ptr& exception) {
    if (exception == nullptr) {
        return {.static_error_ = http_error_info({.message_ = "unhandled exception"})};
    }
    try {
        std::rethrow_exception(exception);
    } catch (const detail::inbound_transport_error&) {
        throw;
    } catch (const detail::unsupported_request_content_coding& error) {
        return {.static_error_ = http_error_info({.status_ = http_unsupported_content_coding::status(), .code_ = "unsupported_content_coding", .message_ = error.what()}), .accepted_codings_ = error.accepted_codings()};
    } catch (const detail::rate_limit_rejected& error) {
        return {.static_error_ = detail::rate_limit_rejection_error(), .rate_limit_rejection_ = error.rejection()};
    } catch (const http_error& error) {
        return {.owned_error_ = error};
    } catch (const http_protocol_error& error) {
        return {.owned_error_ = http_error({.status_ = error.status(), .code_ = error.code(), .message_ = error.what()})};
    } catch (const inbound_buffer_limit_error&) {
        return {.static_error_ = http_error_info({.status_ = http_status::service_unavailable, .code_ = "inbound_buffer_limit", .message_ = "inbound buffer capacity exhausted"})};
    } catch (const blocking_operation_rejected& error) {
        return {.owned_error_ = http_error({.status_ = http_status::service_unavailable, .code_ = "blocking_pool_unavailable", .message_ = error.what()})};
    } catch (...) {
        // Unexpected exceptions may carry internal details. The caller keeps
        // the original exception for the error handler or failure reporting.
        return {.unexpected_ = true};
    }
}

void apply_exception_response_metadata(http_response& response, const classified_error& error) {
    if (!error.accepted_codings_.empty()) {
        response.header("Accept-Encoding", error.accepted_codings_);
    } else if (error.rate_limit_rejection_) {
        apply_rate_limit_headers(response, *error.rate_limit_rejection_);
    }
}

[[nodiscard]] http_response make_classified_error_response(const classified_error& error) {
    auto response = detail::make_default_error_response(error.info());
    apply_exception_response_metadata(response, error);
    return response;
}

}  // namespace

http_error::http_error(http_error_info_options options) :
    status_(options.status_),
    payload_(std::make_shared<const payload_type>(payload_type{
        .status_text_ = std::string(options.status_text_.view()),
        .code_ = std::string(options.code_.view()),
        .message_ = std::string(options.message_.view()),
        .validation_issues_ = std::vector<validation_issue>(options.validation_issues_.begin(), options.validation_issues_.end()),
    })) {}

http_error::http_error(http_status_code status, std::string_view code, std::string_view message, std::string_view status_text, std::vector<validation_issue>&& issues) :
    status_(status),
    payload_(std::make_shared<const payload_type>(payload_type{
        .status_text_ = std::string(status_text),
        .code_ = std::string(code),
        .message_ = std::string(message),
        .validation_issues_ = std::move(issues),
    })) {}

const char* http_error::what() const noexcept {
    if (payload_ != nullptr && !payload_->message_.empty()) {
        return payload_->message_.c_str();
    }
    return "HTTP error";
}

http_error_info http_error::info() const& noexcept {
    if (payload_ == nullptr) {
        return http_error_info({.status_ = status_});
    }
    return http_error_info({.status_ = status_, .code_ = payload_->code_, .message_ = payload_->message_, .status_text_ = payload_->status_text_, .validation_issues_ = payload_->validation_issues_});
}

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

http_response detail::make_default_error_response(http_error_info error) {
    return make_normalized_error_response(normalize_http_error_info(error));
}

http_response detail::make_route_not_found_response() {
    return make_default_error_response(http_error_info({.status_ = http_status::not_found, .message_ = "route not found"}));
}

detail::default_exception_response detail::make_default_exception_response(const std::exception_ptr& exception) {
    const auto error = classify_exception(exception);
    return {.response_ = make_classified_error_response(error), .unexpected_ = error.unexpected_};
}

task<http_response> detail::invoke_error_handler(context& context_value, std::variant<http_error_info, std::exception_ptr> failure, http_error_handler_ref handler) {
    http_error_info error;
    std::optional<classified_error> initial_exception;
    if (const auto* exception = std::get_if<std::exception_ptr>(&failure)) {
        rethrow_if_inbound_request_cancellation(*exception, context_access::services(context_value));
        initial_exception.emplace(classify_exception(*exception));
        context_access::set_error(context_value, *exception);
        if (initial_exception->unexpected_ && handler == nullptr) {
            report_unhandled_failure("request handler", *exception);
        }
        error = initial_exception->info();
    } else {
        error = std::get<http_error_info>(failure);
    }
    error = normalize_http_error_info(error);

    http_response response;
    if (handler != nullptr) {
        try {
            response = co_await handler(context_value, error);
        } catch (...) {
            const auto nested = std::current_exception();
            rethrow_if_inbound_request_cancellation(nested, context_access::services(context_value));
            if (context_access::output_committed(context_value)) {
                throw;
            }
            // Do not re-enter on_error or replace the original context
            // exception. The fallback carries only the nested error's metadata.
            const auto nested_error = classify_exception(nested);
            if (!nested_error.unexpected_) {
                co_return make_classified_error_response(nested_error);
            }
            report_unhandled_failure("error handler", nested);
            co_return make_default_error_response(http_error_info({.code_ = "error_handler_failed", .message_ = "error handler failed"}));
        }
    } else {
        response = make_normalized_error_response(error);
    }
    if (initial_exception) {
        apply_exception_response_metadata(response, *initial_exception);
    }
    co_return response;
}

}  // namespace ruvia
