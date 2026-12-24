#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"

namespace ruvia {

class context;
template <typename host_type>
class request_exchange;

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

// secret_ 非空时写入 HMAC 签名值，由 context_request::signed_cookie() 读回。
// 删除 cookie：attributes_.max_age_ = 0s（写为 Expires=cookie_deletion_expires）。
struct set_cookie_options final {
    borrowed_text name_{};
    borrowed_text value_{};
    borrowed_text secret_{};
    cookie_options attributes_{};
};

// 只由接收它的调用读取，不保存。status_ 未设置时用 builder 默认值。
// headers_ 中某名称首次出现替换已有同名字段，之后的同名行追加（ASCII 不分大小写）。
// builder 自己决定的字段由调用方提供时抛 std::invalid_argument，不静默丢弃。
struct response_options final {
    std::optional<http_status_code> status_{};
    borrowed_http_headers headers_{};
    borrowed_span<set_cookie_options> cookies_{};
    std::optional<http_priority_fields> priority_{};
};

// 成功写入本地传输的最终响应。正文计数含编码、分段边界，不含协议帧和首部。
struct response_send_result final {
    http_status_code status_;
    std::uint64_t body_bytes_;
};

// 显式选择已选响应或跨替换 policy 的元数据编辑能力；不暴露可绕过提交检查的引用。
// 每次修改都检查尚未提交，保存 editor 也不能在提交后修改头。
class context_response_editor final {
public:
    void status(http_status_code status_code);
    void header(std::string_view name, std::string_view value, http_response_header_mode mode = http_response_header_mode::replace);
    void priority(http_priority_fields fields);
    void remove_header(std::string_view name);
    void set_cookie(set_cookie_options options);

private:
    friend class context;
    friend struct detail::context_access;
    template <typename host_type>
    friend class request_exchange;
    enum class target_type : std::uint8_t { selected,
        policy };
    context_response_editor(context& owner, target_type target) noexcept :
        owner_(&owner),
        target_(target) {}
    [[nodiscard]] http_response& target() const;
    context* owner_;
    target_type target_;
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

// The file context::file() serves, read only by that call: UTF-8 text, or a
// std::filesystem::path lvalue whose native string is used as is. Neither form
// builds a std::filesystem::path per request; file() copies the native form
// once before returning its task, NUL-terminating text (and widening it to
// UTF-16 on Windows). Like borrowed_text, it refuses owning temporaries, so a
// path assembled per request has to be named by the caller -- hoist it out of
// the handler when it is fixed.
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

// The status is the probe's own (200, or 503 when unavailable); extra.status_
// throws std::invalid_argument.
[[nodiscard]] http_response make_health_response(response_options extra = {});

[[nodiscard]] http_response make_readiness_response(readiness_response_options options = {}, response_options extra = {});

}  // namespace ruvia
