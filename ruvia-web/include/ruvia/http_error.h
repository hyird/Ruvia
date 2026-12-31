#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

class context;
class http_error_value;

// Non-owning Web application error view used by context and custom error
// handlers. Designated-initialized at call sites; basic_string rvalues and
// temporary owning validation-issue ranges are rejected by borrowed_text /
// borrowed_validation_issues.
struct http_error_view final {
    http_status_code status_{http_status::internal_server_error};
    borrowed_text code_{};
    borrowed_text message_{};
    borrowed_text details_{};
    borrowed_text status_text_{};
    borrowed_validation_issues validation_issues_{};
    borrowed_text accepted_codings_{};
    // Known-method bitmask (http_known_method_bit) and registered extension
    // method tokens allowed on the target resource for 405 Method Not Allowed.
    std::uint32_t allowed_methods_{0};
    borrowed_span<std::string_view> extension_methods_{};

    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }

    [[nodiscard]] constexpr std::string_view status_text() const noexcept {
        return status_text_.view();
    }

    [[nodiscard]] constexpr std::string_view code() const noexcept {
        return code_.view();
    }

    [[nodiscard]] constexpr std::string_view message() const noexcept {
        return message_.view();
    }

    [[nodiscard]] constexpr std::string_view details() const noexcept {
        return details_.view();
    }

    [[nodiscard]] constexpr std::span<const validation_issue> validation_issues() const noexcept {
        return validation_issues_.view();
    }

    [[nodiscard]] constexpr std::string_view accepted_codings() const noexcept {
        return accepted_codings_.view();
    }

    [[nodiscard]] constexpr std::uint32_t allowed_methods() const noexcept {
        return allowed_methods_;
    }

    [[nodiscard]] constexpr std::span<const std::string_view> extension_methods() const noexcept {
        return extension_methods_.view();
    }

    [[nodiscard]] constexpr bool has_allowed_methods() const noexcept {
        return allowed_methods_ != 0 || !extension_methods_.empty();
    }

    [[nodiscard]] http_error_value to_owned() const;
};

// Owning Web application error value (pure value type; never thrown). Carries
// HTTP status, stable code, message, optional diagnostic details, status text,
// field validation issues, accepted codings and allowed methods safely
// across asynchronous boundaries.
class http_error_value final {
public:
    http_error_value() noexcept = default;
    ~http_error_value() = default;

    explicit http_error_value(http_status_code status) noexcept :
        status_(status) {}

    explicit http_error_value(http_error_view view_value) :
        status_(view_value.status()),
        status_text_(view_value.status_text()),
        code_(view_value.code()),
        message_(view_value.message()),
        details_(view_value.details()),
        validation_issues_(view_value.validation_issues().begin(), view_value.validation_issues().end()),
        accepted_codings_(view_value.accepted_codings()),
        allowed_methods_(view_value.allowed_methods()) {
        const auto extensions = view_value.extension_methods();
        if (!extensions.empty()) {
            extension_methods_.reserve(extensions.size());
            for (const auto token : extensions) {
                extension_methods_.emplace_back(token);
            }
            rebuild_extension_method_views();
        }
    }

    explicit http_error_value(http_status_code status, std::string code, std::string message = {}, std::string details = {}, std::string status_text = {}, std::vector<validation_issue> validation_issues = {}, std::string accepted_codings = {}, std::uint32_t allowed_methods = 0, std::vector<std::string> extension_methods = {}) :
        status_(status),
        status_text_(std::move(status_text)),
        code_(std::move(code)),
        message_(std::move(message)),
        details_(std::move(details)),
        validation_issues_(std::move(validation_issues)),
        accepted_codings_(std::move(accepted_codings)),
        allowed_methods_(allowed_methods),
        extension_methods_(std::move(extension_methods)) {
        rebuild_extension_method_views();
    }

    http_error_value(const http_error_value& other) :
        status_(other.status_),
        status_text_(other.status_text_),
        code_(other.code_),
        message_(other.message_),
        details_(other.details_),
        validation_issues_(other.validation_issues_),
        accepted_codings_(other.accepted_codings_),
        allowed_methods_(other.allowed_methods_),
        extension_methods_(other.extension_methods_) {
        rebuild_extension_method_views();
    }

    http_error_value& operator=(const http_error_value& other) {
        if (this != &other) {
            http_error_value copy(other);
            *this = std::move(copy);
        }
        return *this;
    }

    http_error_value(http_error_value&& other) noexcept :
        status_(other.status_),
        status_text_(std::move(other.status_text_)),
        code_(std::move(other.code_)),
        message_(std::move(other.message_)),
        details_(std::move(other.details_)),
        validation_issues_(std::move(other.validation_issues_)),
        accepted_codings_(std::move(other.accepted_codings_)),
        allowed_methods_(std::exchange(other.allowed_methods_, 0)),
        extension_methods_(std::move(other.extension_methods_)),
        extension_method_views_(std::move(other.extension_method_views_)) {
        other.extension_methods_.clear();
        other.extension_method_views_.clear();
    }

    http_error_value& operator=(http_error_value&& other) noexcept {
        if (this != &other) {
            status_ = other.status_;
            status_text_ = std::move(other.status_text_);
            code_ = std::move(other.code_);
            message_ = std::move(other.message_);
            details_ = std::move(other.details_);
            validation_issues_ = std::move(other.validation_issues_);
            accepted_codings_ = std::move(other.accepted_codings_);
            allowed_methods_ = std::exchange(other.allowed_methods_, 0);
            extension_methods_ = std::move(other.extension_methods_);
            extension_method_views_ = std::move(other.extension_method_views_);
            other.extension_methods_.clear();
            other.extension_method_views_.clear();
        }
        return *this;
    }

    [[nodiscard]] http_error_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return {
            .status_ = status_,
            .code_ = code_,
            .message_ = message_,
            .details_ = details_,
            .status_text_ = status_text_,
            .validation_issues_ = validation_issues_,
            .accepted_codings_ = accepted_codings_,
            .allowed_methods_ = allowed_methods_,
            .extension_methods_ = extension_method_views_,
        };
    }
    http_error_view view() const&& = delete;

    [[nodiscard]] operator http_error_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return view();
    }
    operator http_error_view() const&& = delete;

    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }

    [[nodiscard]] std::string_view status_text() const& noexcept RUVIA_LIFETIMEBOUND {
        return status_text_;
    }
    std::string_view status_text() const&& = delete;

    [[nodiscard]] std::string_view code() const& noexcept RUVIA_LIFETIMEBOUND {
        return code_;
    }
    std::string_view code() const&& = delete;

    [[nodiscard]] std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::string_view message() const&& = delete;

    [[nodiscard]] std::string_view details() const& noexcept RUVIA_LIFETIMEBOUND {
        return details_;
    }
    std::string_view details() const&& = delete;

    [[nodiscard]] std::span<const validation_issue> validation_issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return validation_issues_;
    }
    std::span<const validation_issue> validation_issues() const&& = delete;

    [[nodiscard]] std::string_view accepted_codings() const& noexcept RUVIA_LIFETIMEBOUND {
        return accepted_codings_;
    }
    std::string_view accepted_codings() const&& = delete;

    [[nodiscard]] constexpr std::uint32_t allowed_methods() const noexcept {
        return allowed_methods_;
    }

    [[nodiscard]] std::span<const std::string_view> extension_methods() const& noexcept RUVIA_LIFETIMEBOUND {
        return extension_method_views_;
    }
    std::span<const std::string_view> extension_methods() const&& = delete;

    [[nodiscard]] constexpr bool has_allowed_methods() const noexcept {
        return allowed_methods_ != 0 || !extension_method_views_.empty();
    }

private:
    void rebuild_extension_method_views() {
        extension_method_views_.clear();
        if (!extension_methods_.empty()) {
            extension_method_views_.reserve(extension_methods_.size());
            for (const auto& token : extension_methods_) {
                extension_method_views_.emplace_back(token);
            }
        }
    }

    http_status_code status_{http_status::internal_server_error};
    std::string status_text_{};
    std::string code_{};
    std::string message_{};
    std::string details_{};
    std::vector<validation_issue> validation_issues_{};
    std::string accepted_codings_{};
    std::uint32_t allowed_methods_{0};
    std::vector<std::string> extension_methods_{};
    std::vector<std::string_view> extension_method_views_{};
};

inline http_error_value http_error_view::to_owned() const {
    return http_error_value(*this);
}

enum class request_param_error_code : std::uint8_t {
    invalid_value,
    out_of_range,
};

// Non-throwing parameter parse/conversion failure returned by
// request.query<T>() and request.param<T>().
class request_param_error final {
public:
    request_param_error() noexcept = default;

    explicit request_param_error(request_param_error_code error_code_value, std::string parameter_value, std::string code_value, std::string message_value, std::string details_value = {}) noexcept :
        error_code_(error_code_value),
        parameter_(std::move(parameter_value)),
        code_(std::move(code_value)),
        message_(std::move(message_value)),
        details_(std::move(details_value)) {}

    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }

    [[nodiscard]] constexpr request_param_error_code error_code() const noexcept {
        return error_code_;
    }

    [[nodiscard]] std::string_view parameter() const& noexcept RUVIA_LIFETIMEBOUND {
        return parameter_;
    }
    std::string_view parameter() const&& = delete;

    [[nodiscard]] std::string_view code() const& noexcept RUVIA_LIFETIMEBOUND {
        return code_;
    }
    std::string_view code() const&& = delete;

    [[nodiscard]] std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::string_view message() const&& = delete;

    [[nodiscard]] std::string_view details() const& noexcept RUVIA_LIFETIMEBOUND {
        return details_;
    }
    std::string_view details() const&& = delete;

    [[nodiscard]] http_error_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return {
            .status_ = status_,
            .code_ = code_,
            .message_ = message_,
            .details_ = details_,
        };
    }
    http_error_view view() const&& = delete;

    [[nodiscard]] operator http_error_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return view();
    }
    operator http_error_view() const&& = delete;

    [[nodiscard]] http_error_value to_owned() const {
        return http_error_value(status_, code_, message_, details_);
    }

private:
    http_status_code status_{http_status::bad_request};
    request_param_error_code error_code_{request_param_error_code::invalid_value};
    std::string parameter_{};
    std::string code_{};
    std::string message_{};
    std::string details_{};
};

enum class request_bind_error_code : std::uint8_t {
    missing_body,
    unsupported_media_type,
    unsupported_content_coding,
    payload_too_large,
    buffer_limit_exceeded,
    read_failed,
    invalid_format,
    validation_failed,
};

// Non-throwing request payload / model binding failure returned by
// `ruvia::read_json<T>()`, `read_form<T>()`, `read_body_model<T>()`,
// `read_input<T>()`, `read_query<T>()`, `read_params<T>()`,
// `read_headers<T>()`, `read_cookies<T>()`, and their `_if` variants.
class request_bind_error final {
public:
    request_bind_error() noexcept = default;

    explicit request_bind_error(http_status_code status_value, request_bind_error_code error_code_value, std::string code_value, std::string message_value, std::string details_value = {}, std::vector<validation_issue> validation_issues = {}, std::string accepted_codings = {}) noexcept :
        status_(status_value),
        error_code_(error_code_value),
        code_(std::move(code_value)),
        message_(std::move(message_value)),
        details_(std::move(details_value)),
        validation_issues_(std::move(validation_issues)),
        accepted_codings_(std::move(accepted_codings)) {}

    [[nodiscard]] constexpr http_status_code status() const noexcept {
        return status_;
    }

    [[nodiscard]] constexpr request_bind_error_code error_code() const noexcept {
        return error_code_;
    }

    [[nodiscard]] std::string_view code() const& noexcept RUVIA_LIFETIMEBOUND {
        return code_;
    }
    std::string_view code() const&& = delete;

    [[nodiscard]] std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::string_view message() const&& = delete;

    [[nodiscard]] std::string_view details() const& noexcept RUVIA_LIFETIMEBOUND {
        return details_;
    }
    std::string_view details() const&& = delete;

    [[nodiscard]] std::string_view accepted_codings() const& noexcept RUVIA_LIFETIMEBOUND {
        return accepted_codings_;
    }
    std::string_view accepted_codings() const&& = delete;

    [[nodiscard]] std::span<const validation_issue> validation_issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return validation_issues_;
    }
    std::span<const validation_issue> validation_issues() const&& = delete;

    [[nodiscard]] http_error_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return {
            .status_ = status_,
            .code_ = code_,
            .message_ = message_,
            .details_ = details_,
            .validation_issues_ = validation_issues_,
            .accepted_codings_ = error_code_ == request_bind_error_code::unsupported_content_coding ? std::string_view(accepted_codings_) : std::string_view{},
        };
    }
    http_error_view view() const&& = delete;

    [[nodiscard]] operator http_error_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return view();
    }
    operator http_error_view() const&& = delete;

    [[nodiscard]] http_error_value to_owned() const {
        return http_error_value(status_, code_, message_, details_, {}, validation_issues_, error_code_ == request_bind_error_code::unsupported_content_coding ? accepted_codings_ : std::string{});
    }

private:
    http_status_code status_{http_status::bad_request};
    request_bind_error_code error_code_{request_bind_error_code::invalid_format};
    std::string code_{};
    std::string message_{};
    std::string details_{};
    std::vector<validation_issue> validation_issues_{};
    std::string accepted_codings_{};
};

[[nodiscard]] std::string_view default_error_code(http_status_code status) noexcept;

// UTF-8 text describing any exception, for logging a failure such as the one
// application::run rethrows. On Windows, what() of a std::system_error in the
// system or Asio category carries the OS message in the ANSI code page; that
// message is replaced with its UTF-8 form. Any other std::exception yields
// what(), a non-standard exception a fixed description, and null an empty
// string.
[[nodiscard]] std::string exception_text(const std::exception_ptr& exception);

// Answers a request that failed. Accepts a plain function -- on_error(&handler)
// -- and equally a lambda or any other callable, including one that captures
// the logger, config, or metrics sink the handler needs. A self-contained
// callable is owned by the handler value; references captured by that callable
// must still outlive the registered handler.
// 空函数指针构造空处理器；未配置时不得调用。所有权与退役语义同 move_only_function。
using http_error_handler = move_only_function<task<http_response>(context&, http_error_view)>;

// Answers a request that matched no route.
// 空函数指针与目标析构重入的契约同 http_error_handler。
using http_not_found_handler = move_only_function<task<http_response>(context&)>;

struct scoped_error_handler_options final {
    borrowed_text prefix_{};
    http_error_handler handler_{nullptr};
};

struct scoped_not_found_handler_options final {
    borrowed_text prefix_{};
    http_not_found_handler handler_{nullptr};
};

}  // namespace ruvia
