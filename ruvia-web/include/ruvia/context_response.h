#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/response_send.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

// Platform-native path text (wchar_t on Windows, char elsewhere), as carried
// by file responses and borrowed_file_path.
#if defined(_WIN32)
using http_native_path_char = wchar_t;
#else
using http_native_path_char = char;
#endif
using http_native_path_string = std::basic_string<http_native_path_char>;
using http_native_path_view = std::basic_string_view<http_native_path_char>;

class buffered_context_response;
class context;
class context_response;
class request_stream_response;
class stream_context_response;

namespace detail {

struct context_access;

template <typename path_type>
concept filesystem_path_like =
    std::same_as<path_type, std::remove_cvref_t<path_type>> &&
    !std::constructible_from<borrowed_text, const path_type&> &&
    requires(const path_type& path) {
        typename path_type::value_type;
        typename path_type::string_type;
        { path.native() } noexcept -> std::same_as<const typename path_type::string_type&>;
        { path.root_name() };
        { path.has_filename() } -> std::convertible_to<bool>;
        requires std::constructible_from<http_native_path_view, const typename path_type::string_type&>;
    };

}  // namespace detail

struct redirect_response_options final {
    // URI reference: preserves existing %HH escapes and the first '#' separator;
    // subsequent '#' bytes are encoded as %23. CR and LF are rejected, as is a
    // '\' inside the authority of an absolute or "//" reference (browsers read
    // it as a path separator, so encoding it would change the target host).
    borrowed_text location_{};
    http_status_code status_{http_status::found};
};

// secret_ 设置时写入 HMAC-SHA256 签名值（要求 >= min_cookie_secret_bytes），由 context_request::signed_cookie() 读回。
// 删除 cookie：attributes_.max_age_ = 0s（写为 Expires=cookie_deletion_expires）。
struct set_cookie_options final {
    borrowed_text name_{};
    borrowed_text value_{};
    std::optional<borrowed_text> secret_{};
    cookie_options attributes_{};
};

// 只由接收它的调用读取，不保存。status_ 未设置时用 builder 默认值。
// 先导入 forwarded_headers_，再应用 headers_ 中按发送方规则校验的新字段；
// 某名称首次出现替换已有同名字段，之后的同名行追加（ASCII 不分大小写）。
// builder 自己决定的字段由调用方提供时抛 std::invalid_argument，不静默丢弃。
struct response_options final {
    std::optional<http_status_code> status_{};
    borrowed_http_headers headers_{};
    borrowed_span<set_cookie_options> cookies_{};
    std::optional<http_priority_fields> priority_{};
    // 原样转发的上游端到端字段，按接收方规则导入（RFC 9110 §2.2）。
    // 调用方须先过滤 Connection 指名的字段；此处拒绝逐跳字段。
    borrowed_http_headers forwarded_headers_{};
};

// 显式编辑已选缓冲响应的元数据（状态码、头、优先级、Cookie）；不暴露可绕过提交检查的引用。
// 每次修改都检查尚未提交，保存 editor 也不能在提交后修改头。
class context_response_editor final {
public:
    void status(http_status_code status_code);
    void header(std::string_view name, std::string_view value, http_response_header_mode mode = http_response_header_mode::replace);
    void priority(http_priority_fields fields);
    void remove_header(std::string_view name);
    void set_cookie(set_cookie_options options);

private:
    friend class context_response;
    friend struct detail::context_access;
    explicit context_response_editor(context& owner) noexcept :
        owner_(&owner) {}
    [[nodiscard]] http_response& target() const;
    context* owner_;
};

// 显式跨替换响应头/优先级/Cookie 覆盖策略，仅在最终交付/流提交/升级握手时应用一次，也覆盖错误响应。
// 状态码修改只能通过 context_response::edit() 作用于已选响应，禁止覆盖下游 4xx/5xx 状态码。
class context_response_overrides final {
public:
    void header(std::string_view name, std::string_view value, http_response_header_mode mode = http_response_header_mode::replace);
    void priority(http_priority_fields fields);
    void remove_header(std::string_view name);
    void set_cookie(set_cookie_options options);

private:
    friend class buffered_context_response;
    friend class context;
    friend class context_response;
    friend class request_stream_response;
    friend class stream_context_response;
    friend struct detail::context_access;
    explicit context_response_overrides(context& owner) noexcept :
        owner_(&owner) {}
    [[nodiscard]] http_response& target() const;
    context* owner_;
};

// Read only by the static_file() call: the relative path is resolved and the
// content type copied into request storage before the task is returned.
struct static_file_response_options final {
    borrowed_text relative_path_{};
    borrowed_text content_type_{};
    // Overrides whether sidecar/precompressed representations (.br/.zst/.gz)
    // are negotiated by Accept-Encoding. Defaults to server compression policy.
    std::optional<bool> negotiate_precompressed_{};
};

// The file context_response::file() serves, read only by that call: UTF-8 text,
// or a std::filesystem::path lvalue whose native string is used as is. Neither
// form builds a std::filesystem::path per request; file() copies the native
// form once before returning its task, NUL-terminating text (and widening it
// to UTF-16 on Windows). Like borrowed_text, it refuses owning temporaries, so
// a path assembled per request has to be named by the caller -- hoist it out
// of the handler when it is fixed.
class borrowed_file_path final {
public:
    constexpr borrowed_file_path() noexcept = default;

    template <typename text_type>
        requires std::constructible_from<borrowed_text, text_type&&>
    constexpr borrowed_file_path(text_type&& utf8) noexcept(std::is_nothrow_constructible_v<borrowed_text, text_type&&>) :
        text_(std::forward<text_type>(utf8)) {}

    template <detail::filesystem_path_like path_type>
    borrowed_file_path(const path_type& path) noexcept :
        native_(path.native()) {}

    template <detail::filesystem_path_like path_type>
    borrowed_file_path(path_type&&) = delete;
    template <detail::filesystem_path_like path_type>
    borrowed_file_path(const path_type&&) = delete;

    // The UTF-8 text form; empty when a std::filesystem::path is borrowed.
    [[nodiscard]] constexpr std::string_view text() const noexcept {
        return text_.view();
    }

    // A borrowed std::filesystem::path's NUL-terminated native string; empty
    // for the text form.
    [[nodiscard]] constexpr http_native_path_view native() const noexcept {
        return native_;
    }

private:
    borrowed_text text_{};
    http_native_path_view native_{};
};

// Read only by the file() call: the path and content type are copied before
// the task is returned.
struct file_response_options final {
    borrowed_file_path path_{};
    borrowed_text content_type_{};
};

enum class readiness_state : std::uint8_t {
    ready,
    unavailable,
};

struct readiness_response_options final {
    readiness_state state_{readiness_state::ready};
    borrowed_text unavailable_reason_{"service is not ready"};
};

// Stateless HTTP response factories. Independent of any request context so
// handlers, services, middlewares, and unit tests construct responses directly.
struct response final {
    response() = delete;

    // Body builders copy views, keep shared_bytes alive, take owned buffers
    // and borrow static_text without copying.
    [[nodiscard]] static http_response body(response_options options = {});
    [[nodiscard]] static http_response body(outbound_bytes content, response_options options = {});
    [[nodiscard]] static http_response body(static_text content, response_options options = {});
    template <std::same_as<response_body_sequence> sequence_type>
    [[nodiscard]] static http_response body(sequence_type&& content, response_options options = {}) {
        auto result = body(options);
        result.body(std::move(content));
        return result;
    }

    // text/plain; charset=UTF-8 with X-Content-Type-Options: nosniff; a
    // Content-Type or X-Content-Type-Options in options is kept.
    [[nodiscard]] static http_response text(outbound_bytes content, response_options options = {});
    [[nodiscard]] static http_response text(static_text content, response_options options = {});

    template <json_serializable t_type>
    [[nodiscard]] static http_response json(const t_type& value, response_options options = {}) {
        return json_serialized(detail::serialize_json_value(value), options);
    }
    [[nodiscard]] static http_response json_raw(outbound_bytes content, response_options options = {});
    [[nodiscard]] static http_response json_raw(static_text content, response_options options = {});

    [[nodiscard]] static http_response html(outbound_bytes content, response_options options = {});
    [[nodiscard]] static http_response html(static_text content, response_options options = {});

    // The status comes from `options`; extra.status_ or a Location in
    // either header section throws std::invalid_argument.
    [[nodiscard]] static http_response redirect(redirect_response_options options, response_options extra = {});

    // The status and Content-Type come from `info`; extra.status_ or a
    // Content-Type in either header section throws std::invalid_argument.
    [[nodiscard]] static http_response error(http_status_code status, response_options extra = {});
    [[nodiscard]] static http_response error(http_error_view info, response_options extra = {});

    // The status is the probe's own (200, or 503 when unavailable); extra.status_
    // throws std::invalid_argument.
    [[nodiscard]] static http_response health(response_options extra = {});
    [[nodiscard]] static http_response readiness(readiness_response_options options = {}, response_options extra = {});

private:
    [[nodiscard]] static http_response json_serialized(std::string&& body_text, const response_options& options);
};

}  // namespace ruvia
