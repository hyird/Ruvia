#pragma once

#include <charconv>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/connection_transport.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/ip_address.h"
#include "ruvia/middleware.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"
namespace ruvia {

class context;
class upgraded_context;
class request_state;
template <typename host_type>
class request_exchange;
class env;
class static_root_snapshot;
// Capabilities handlers reach through the orthogonal request contexts; include
// the defining header where they are used: http_client.h, websocket.h
// (upgraded_context, websocket), http_tunnel.h (upgraded_context, http_tunnel),
// streaming.h (multipart_reader) and session.h (ruvia::session).
class http_executor;
class http_client_response;
class websocket;
class http_tunnel;
class test_app;
class body_reader;
class response_stream_writer;
class tls_client_hello_record;
class server_connection;
class sse_writer;
class multipart_reader;
class multipart_part;

template <typename t_type>
concept request_integer = std::integral<t_type> && !std::same_as<std::remove_cv_t<t_type>, bool> && !std::same_as<std::remove_cv_t<t_type>, char> && !std::same_as<std::remove_cv_t<t_type>, wchar_t> && !std::same_as<std::remove_cv_t<t_type>, char8_t> && !std::same_as<std::remove_cv_t<t_type>, char16_t> && !std::same_as<std::remove_cv_t<t_type>, char32_t>;

namespace detail {
template <typename... model_types>
struct route_model_arguments;
class context_request_storage;
class context_response_output;
class context_response_state;
class http_field_snapshot;
template <typename t_type>
[[nodiscard]] request_state_binding<t_type> bind_validated_model(context& context_value, const t_type& model);
template <typename t_type>
    requires(!std::is_lvalue_reference_v<t_type>)
request_state_binding<std::remove_cvref_t<t_type>> bind_validated_model(context&, t_type&&) = delete;
template <typename t_type>
[[nodiscard]] const t_type& validated_model(const context& context_value);

[[nodiscard]] std::optional<bool> parse_request_bool(std::string_view decoded) noexcept;
[[nodiscard]] tl::expected<std::optional<std::string_view>, request_param_error> try_request_param(const context& context_value, std::string_view name);
[[nodiscard]] upgraded_context& require_route_websocket_context(context& context_value);
[[nodiscard]] websocket& require_route_websocket(context& context_value);
[[nodiscard]] upgraded_context& require_route_tunnel_context(context& context_value);
[[nodiscard]] http_tunnel& require_route_tunnel(context& context_value);

struct context_access;
struct request_name_value_list_access;
class context_services;
}  // namespace detail

// Runtime connection metadata associated with a Web request. This information
// comes from the server adapter rather than from the HTTP message bytes, so it
// intentionally lives outside http_request and context_request.
class connection_info final {
public:
    [[nodiscard]] constexpr std::uint64_t connection_id() const noexcept {
        return endpoints_.connection_id();
    }
    [[nodiscard]] constexpr ip_endpoint local() const noexcept {
        return endpoints_.local();
    }
    [[nodiscard]] constexpr ip_endpoint remote() const noexcept {
        return endpoints_.remote();
    }
    [[nodiscard]] constexpr connection_endpoints endpoint_snapshot() const noexcept {
        return endpoints_;
    }

    // Who the request is from. Equal to remote() unless the peer is a configured
    // trusted proxy AND it sent a forwarding header, in which case it is what
    // that header names. Never derived from an untrusted peer's headers: those
    // are attacker-controlled, so with no trusted proxy configured this is
    // always the direct peer.
    //
    // This, not remote(), is what rate limiting keys on and what an access log
    // should record.
    [[nodiscard]] constexpr ip_endpoint client() const noexcept {
        return client_;
    }

    // Whether client()/scheme() came from a forwarding header rather than from
    // the transport. False for every request whose peer is not trusted.
    [[nodiscard]] constexpr bool via_trusted_proxy() const noexcept {
        return via_trusted_proxy_;
    }

    // https when the request reached the client over TLS -- including TLS the
    // proxy terminated and reported with X-Forwarded-Proto -- and http
    // otherwise. tls() describes only THIS hop, so a Secure cookie or an HSTS
    // header must be decided from this instead: behind a TLS-terminating proxy
    // the server's own transport is plaintext while the client's is not.
    [[nodiscard]] constexpr http_scheme scheme() const noexcept {
        return scheme_;
    }

    [[nodiscard]] constexpr const plain_connection_transport* plain() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<plain_connection_transport>(&transport_);
    }
    const plain_connection_transport* plain() const&& = delete;

    [[nodiscard]] constexpr const tls_connection_transport* tls() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<tls_connection_transport>(&transport_);
    }
    const tls_connection_transport* tls() const&& = delete;

private:
    friend class detail::context_services;

    using transport_type = std::variant<plain_connection_transport, tls_connection_transport>;

    connection_info(const connection_endpoints& endpoints, std::string_view remote_text, transport_type transport, http_scheme scheme) noexcept :
        endpoints_(endpoints),
        remote_text_(remote_text),
        client_(endpoints.remote()),
        transport_(transport),
        scheme_(scheme) {}

    [[nodiscard]] static connection_info plain(const connection_endpoints& endpoints, std::string_view remote_text) noexcept {
        return connection_info(endpoints, remote_text, plain_connection_transport{}, http_scheme::http);
    }

    [[nodiscard]] static connection_info tls(const connection_endpoints& endpoints, std::string_view remote_text, const tls_connection_transport& transport) noexcept {
        return connection_info(endpoints, remote_text, transport, http_scheme::https);
    }

    // Applied only after the peer has been matched against the configured
    // trusted set. An empty scheme leaves the transport-derived value.
    constexpr void apply_forwarded(const ip_address& client_address, std::optional<http_scheme> forwarded_scheme) noexcept {
        client_ = ip_endpoint(client_address, 0);
        via_trusted_proxy_ = true;
        if (forwarded_scheme.has_value()) {
            scheme_ = *forwarded_scheme;
        }
    }

    // The transport's own facts replace the provisional ones; a forwarded
    // client stays.
    constexpr void assign_endpoints(const connection_endpoints& endpoints) noexcept {
        endpoints_ = endpoints;
        if (!via_trusted_proxy_) {
            client_ = remote();
        }
    }

    connection_endpoints endpoints_;
    std::string_view remote_text_;
    ip_endpoint client_;
    transport_type transport_;
    http_scheme scheme_;
    bool via_trusted_proxy_{false};
};

static_assert(std::is_nothrow_copy_constructible_v<connection_info>);
static_assert(std::is_nothrow_move_constructible_v<connection_info>);
static_assert(std::is_nothrow_copy_assignable_v<connection_info>);
static_assert(std::is_nothrow_move_assignable_v<connection_info>);

// Inputs are copied before dispatch() returns its lazy scoped operation.
// Only origin-form targets and buffered request/response bodies are accepted.
// Cancellation combines `stop_token_` with the calling context's stop token;
// subrequest handlers have no total execution timeout.
struct dispatch_options final {
    std::string_view method_{};
    std::string_view target_{};
    borrowed_http_headers headers_{};
    outbound_bytes body_{};
    stop_token stop_token_{};
};

// Owns its response metadata and body independently of the child subrequest.
class dispatch_response final {
public:
    dispatch_response(dispatch_response&&) noexcept = default;

    [[nodiscard]] http_status_code status() const noexcept {
        return status_;
    }
    [[nodiscard]] std::string_view body() const& noexcept RUVIA_LIFETIMEBOUND {
        return body_;
    }
    std::string_view body() const&& = delete;
    // Transfers the owned bytes and leaves the body empty; metadata is unchanged.
    [[nodiscard]] std::string take_body() && noexcept {
        return std::exchange(body_, {});
    }
    std::string take_body() & = delete;
    [[nodiscard]] const http_response_headers& headers() const& noexcept RUVIA_LIFETIMEBOUND {
        return headers_;
    }
    const http_response_headers& headers() const&& = delete;
    [[nodiscard]] http_response_headers take_headers() && noexcept {
        return std::move(headers_);
    }
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> header(std::string_view) const&& = delete;

private:
    friend class context;
    friend class test_app;
    explicit dispatch_response(http_response&& response) noexcept;
    http_status_code status_;
    http_response_headers headers_;
    std::string body_;
};

// Scoped request-local typed binding surface returned by context::state() and
// upgraded_context::state().
class request_state final {
public:
    request_state(const request_state&) = delete;
    request_state& operator=(const request_state&) = delete;
    request_state(request_state&&) = delete;
    request_state& operator=(request_state&&) = delete;

    template <typename t_type>
    [[nodiscard]] request_state_binding<t_type> bind(const t_type& value) & {
        return bindings_.bind_state(value);
    }
    template <typename t_type>
        requires(!std::is_lvalue_reference_v<t_type>)
    request_state_binding<std::remove_cvref_t<t_type>> bind(t_type&&) & = delete;
    template <typename t_type>
    request_state_binding<std::remove_cvref_t<t_type>> bind(const t_type&) && = delete;

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>* try_get() const& noexcept RUVIA_LIFETIMEBOUND {
        return bindings_.template try_get_state<t_type>();
    }
    template <typename t_type>
    const std::remove_cvref_t<t_type>* try_get() const&& = delete;

    template <typename t_type>
    [[nodiscard]] const std::remove_cvref_t<t_type>& get() const& RUVIA_LIFETIMEBOUND {
        return bindings_.template get_state<t_type>();
    }
    template <typename t_type>
    const std::remove_cvref_t<t_type>& get() const&& = delete;

private:
    friend class detail::context_request_storage;

    explicit request_state(detail::request_bindings& bindings) noexcept :
        bindings_(bindings) {}

    detail::request_bindings& bindings_;
};

// The fields of one request source -- headers, query, cookies or path
// parameters -- in request order, duplicates preserved. Views borrow the
// context's request storage.
class request_name_value_list final {
public:
    using value_type = http_header_view;
    using const_iterator = const http_header_view*;

    request_name_value_list(const request_name_value_list&) = delete;
    request_name_value_list& operator=(const request_name_value_list&) = delete;
    request_name_value_list(request_name_value_list&& other) noexcept :
        owned_(std::move(other.owned_)),
        case_insensitive_(other.case_insensitive_) {
        items_ = owned_.empty() ? other.items_ : std::span<const http_header_view>(owned_);
        other.items_ = {};
    }
    request_name_value_list& operator=(request_name_value_list&&) = delete;

    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.data();
    }
    [[nodiscard]] const_iterator begin() const&& = delete;

    [[nodiscard]] const_iterator cbegin() const& noexcept RUVIA_LIFETIMEBOUND {
        return begin();
    }
    [[nodiscard]] const_iterator cbegin() const&& = delete;

    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.data() + items_.size();
    }
    [[nodiscard]] const_iterator end() const&& = delete;

    [[nodiscard]] const_iterator cend() const& noexcept RUVIA_LIFETIMEBOUND {
        return end();
    }
    [[nodiscard]] const_iterator cend() const&& = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return items_.size();
    }

    [[nodiscard]] bool empty() const noexcept {
        return items_.empty();
    }

    [[nodiscard]] const http_header_view* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.data();
    }
    [[nodiscard]] const http_header_view* data() const&& = delete;

    [[nodiscard]] const http_header_view& operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return items_[index];
    }
    [[nodiscard]] const http_header_view& operator[](std::size_t) const&& = delete;

    // Duplicate fields are preserved in materialization order; scalar lookup uses
    // the first occurrence. Header lists compare names case-insensitively;
    // other field sources compare exactly. Enumeration preserves name spelling.
    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND {
        for (const auto& item : items_) {
            if (names_equal(item.name(), name)) {
                return item.value();
            }
        }
        return std::nullopt;
    }
    std::optional<std::string_view> get(std::string_view) const&& = delete;

    // Security-relevant single-valued fields must not pick one of several
    // occurrences: a repeated name reports repeated instead of a value.
    [[nodiscard]] http_unique_field_lookup unique(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND {
        http_unique_field_lookup result;
        for (const auto& item : items_) {
            if (names_equal(item.name(), name)) {
                result.add_occurrence(item.value());
                if (result.status_ == unique_lookup_status::repeated) {
                    break;
                }
            }
        }
        return result;
    }
    http_unique_field_lookup unique(std::string_view) const&& = delete;

    [[nodiscard]] std::size_t count(std::string_view name) const noexcept {
        std::size_t result_value = 0;
        for (const auto& item : items_) {
            if (names_equal(item.name(), name)) {
                ++result_value;
            }
        }
        return result_value;
    }

    [[nodiscard]] std::span<const http_header_view> entries() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_;
    }
    [[nodiscard]] std::span<const http_header_view> entries() const&& = delete;

private:
    friend struct detail::request_name_value_list_access;

    explicit request_name_value_list(std::vector<http_header_view> fields) noexcept :
        owned_(std::move(fields)),
        items_(owned_) {}
    explicit request_name_value_list(std::span<const http_header_view> headers) noexcept :
        items_(headers),
        case_insensitive_(true) {}

    [[nodiscard]] bool names_equal(std::string_view left, std::string_view right) const noexcept {
        return case_insensitive_ ? http_ascii_equals_ignore_case(left, right) : left == right;
    }

    void reserve(std::size_t count) {
        owned_.reserve(count);
        items_ = owned_;
    }

    void push_back(http_header_view value) {
        owned_.push_back(value);
        items_ = owned_;
    }

    std::vector<http_header_view> owned_{};
    std::span<const http_header_view> items_{};
    bool case_insensitive_{false};
};

namespace detail {
struct request_name_value_list_access final {
    [[nodiscard]] static request_name_value_list make(std::vector<http_header_view> fields = {}) noexcept {
        return request_name_value_list(std::move(fields));
    }
    [[nodiscard]] static request_name_value_list borrow_headers(std::span<const http_header_view> headers) noexcept {
        return request_name_value_list(headers);
    }

    static void reserve(request_name_value_list& list, std::size_t count) {
        list.reserve(count);
    }

    static void push_back(request_name_value_list& list, http_header_view value) {
        list.push_back(value);
    }
};
}  // namespace detail

struct signed_cookie_lookup_options final {
    borrowed_text name_{};
    borrowed_text secret_{};
};

struct request_model_parse_options final {
    model_parse_options parse_{};
    http_status_code validation_error_status_{http_status::bad_request};
};

// Pure read-only request metadata and header/query/cookie/param lookup view.
// Returned field views belong to context, not this by-value facade. Request
// body consumption lives on mutable context& (read_body_*, read_json, etc.).
class context_request final {
public:
    [[nodiscard]] std::string_view method() const noexcept;
    [[nodiscard]] http_known_method known_method() const noexcept;
    [[nodiscard]] std::string_view path() const noexcept;
    [[nodiscard]] std::string_view scheme() const noexcept;
    [[nodiscard]] std::string_view authority() const noexcept;
    [[nodiscard]] std::string_view target() const noexcept;
    [[nodiscard]] http_protocol_version protocol_version() const noexcept;
    [[nodiscard]] http_request_target_form target_form() const noexcept;
    [[nodiscard]] std::string_view route_path() const noexcept;
    // Initial RFC 9218 Priority fields.
    [[nodiscard]] http_priority priority() const noexcept;

    // Accept uses media ranges; language uses RFC 4647 basic filtering;
    // charset matches tokens or '*'; encoding also handles coding aliases and
    // the default acceptability of identity.
    enum class negotiable_field : std::uint8_t { media_type,
        language,
        encoding,
        charset };
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const;
    // The result borrows the selected offer's characters; keep them alive and
    // unchanged while using it. Server order breaks ties, a missing field selects
    // the first offer, and no acceptable offer yields nullopt.
    [[nodiscard]] std::optional<std::string_view> negotiate(negotiable_field field, argument_list<std::string_view> offers) const noexcept;
    [[nodiscard]] std::optional<std::string_view> query(std::string_view name) const;
    [[nodiscard]] std::span<const std::string_view> queries(std::string_view name) const;
    [[nodiscard]] std::optional<std::string_view> cookie(std::string_view name) const;
    // Absent / found / repeated, for fields that must not resolve one of
    // several occurrences (session ids, CSRF tokens).
    [[nodiscard]] http_unique_field_lookup unique_query(std::string_view name) const;
    [[nodiscard]] http_unique_field_lookup unique_cookie(std::string_view name) const;
    [[nodiscard]] http_unique_field_lookup unique_header(std::string_view name) const;
    [[nodiscard]] std::optional<std::string_view> param(std::string_view name) const;

    template <request_integer t_type>
    [[nodiscard]] tl::expected<std::optional<t_type>, request_param_error> query(std::string_view name) const;
    template <std::same_as<bool> t_type>
    [[nodiscard]] tl::expected<std::optional<bool>, request_param_error> query(std::string_view name) const;
    template <std::floating_point t_type>
        requires std::same_as<t_type, std::remove_cv_t<t_type>>
    [[nodiscard]] tl::expected<std::optional<t_type>, request_param_error> query(std::string_view name) const;
    template <request_integer t_type>
    [[nodiscard]] tl::expected<std::optional<t_type>, request_param_error> param(std::string_view name) const;
    template <std::same_as<bool> t_type>
    [[nodiscard]] tl::expected<std::optional<bool>, request_param_error> param(std::string_view name) const;
    template <std::floating_point t_type>
        requires std::same_as<t_type, std::remove_cv_t<t_type>>
    [[nodiscard]] tl::expected<std::optional<t_type>, request_param_error> param(std::string_view name) const;
    // Materialized once in request order, preserving duplicates. Header names
    // retain their semantic spelling; header get/count
    // and header_model binding compare names ASCII case-insensitively.
    [[nodiscard]] const request_name_value_list& header_fields() const;
    [[nodiscard]] const request_name_value_list& query_fields() const;
    [[nodiscard]] const request_name_value_list& cookie_fields() const;
    [[nodiscard]] const request_name_value_list& param_fields() const;
    [[nodiscard]] std::optional<std::string_view> signed_cookie(signed_cookie_lookup_options options) const;

private:
    friend class context;
    friend class upgraded_context;
    explicit constexpr context_request(const context& context_value RUVIA_LIFETIMEBOUND) noexcept :
        context_(&context_value) {}

    template <typename t_type>
    [[nodiscard]] static tl::expected<std::optional<t_type>, request_param_error> parse_typed(std::string_view parameter_name, std::optional<std::string_view> raw, std::string_view error_code, std::string_view invalid_message);

    const context* context_{nullptr};
};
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

    borrowed_file_path(const std::filesystem::path& path) noexcept :
        native_(path.native()) {}

    borrowed_file_path(std::filesystem::path&&) = delete;
    borrowed_file_path(const std::filesystem::path&&) = delete;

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

// The request exchange context and request_stream share, declared once: the
// connection and worker handles, interim and connection-scoped output, the
// request trailers and streamed multipart content, the cross-replacement
// policy, the streamed response, and the response builders. Each host adds
// respond() and request_body(), whose preconditions differ. Members are
// defined in the library and instantiated there for both hosts.
template <typename host_type>
class request_exchange {
public:
    // Sends a bodyless 1xx head before the final response. Fields are copied
    // before return; the operation and its storage retire on the owning worker.
    // Output is linear when started. Unstarted operations may coexist and do not
    // block the final response; starting one after the final head commits throws.
    // A failed write throws std::system_error, which is not routed through
    // on_error: the connection ends. A timeout or stop in `operation` resets
    // the request (HTTP/2, HTTP/3: the stream; HTTP/1: the connection) and
    // throws std::system_error (timed_out or operation_canceled); a stop
    // requested before the operation starts sends nothing.
    [[nodiscard]] task<void> inform(const http_interim_response_head& response, operation_options operation = {}) &;
    task<void> inform(const http_interim_response_head&, operation_options = {}) && = delete;

    // Queues a promised request on this HTTP/2 connection. False means the
    // peer disabled push or its stream capacity cannot admit the promise.
    [[nodiscard]] bool push(http_request_head_view request);
    // Connection-scoped ORIGIN (HTTP/2 and HTTP/3, requires TLS) and ALTSVC
    // (HTTP/2) advertisements. False means the connection/peer cannot admit the
    // advertisement; malformed inputs still throw.
    [[nodiscard]] bool advertise_origins(argument_list<std::string_view> origins);
    [[nodiscard]] bool advertise_alternative_service(std::string_view value);
    [[nodiscard]] bool early_data() const noexcept;

    // Connection metadata borrows this request's transport state.
    // connection_info::connection_id() names the connection.
    [[nodiscard]] const connection_info& connection() const& noexcept RUVIA_LIFETIMEBOUND;
    const connection_info& connection() const&& = delete;
    // Copies shared ownership of the state returned by connection_open_.
    [[nodiscard]] std::shared_ptr<void> connection_state() const noexcept;
    // Closes the entire transport immediately, including every HTTP/2 or
    // HTTP/3 stream; other in-flight requests on it are cancelled too. In a
    // request_stream callback this is a terminal choice: no response is
    // required afterwards, and a later callback exception is still reported.
    // A virtual test connection has no transport to close.
    void abort_connection() noexcept;

    // Borrowed for this request. Copy the returned handle when it must outlive
    // the handler; the copy owns a terminal-safe dispatcher endpoint.
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

    // Observes worker shutdown (application::request_stop() closes every connection
    // at once, with no drain phase) and, for a subrequest, explicit
    // cancellation. db(), redis() and run_blocking() bind this
    // token automatically. Explicit operation tokens are combined with it.
    //
    // Cancellation is cooperative: framework waits, including streaming sleep(),
    // observe this token; CPU work and raw Asio waits without it are not preempted.
    // Connection phase timeouts close the socket independently.
    //
    // 流式响应（stream()/stream_sse()）的 token 还观察客户端离开：HTTP/1 请求体
    // 完整消费后对端 FIN/RST 或写失败，HTTP/2 本流 RST_STREAM 或连接终止。
    // 缓冲响应路由不监测读侧终止。request_stream 回调中，非隧道请求被客户端
    // 放弃（HTTP/2、HTTP/3 流被重置）同样触发。
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept;
    // Observes only worker shutdown (never single-request client disconnect or
    // subrequest cancellation), for shared background work such as single-flight
    // cache refresh.
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept;

    // Read after request_body() reaches EOF to observe the complete terminal
    // section. The results borrow this exchange. Trailers never replace
    // initial headers or change route selection.
    [[nodiscard]] const http_header_block& trailers() const& noexcept RUVIA_LIFETIMEBOUND;
    const http_header_block& trailers() const&& = delete;
    [[nodiscard]] std::optional<std::string_view> trailer(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> trailer(std::string_view) const&& = delete;
    [[nodiscard]] http_unique_field_lookup unique_trailer(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    http_unique_field_lookup unique_trailer(std::string_view) const&& = delete;

    // Parses body_stream() as multipart while it arrives. Decodes no content
    // coding: a coded body is refused with 415 and an invalid
    // Content-Encoding field with 400.
    [[nodiscard]] multipart_reader multipart_stream() &;
    multipart_reader multipart_stream() && = delete;

    // 显式跨替换策略，只在最终交付/stream commit/升级握手时应用一次，也覆盖
    // error() 与抛出的错误；builder 不继承它。在 next() 前写入的 header 覆盖
    // handler 的同名字段。header/cookie 覆盖同名或同 cookie 身份的响应字段；
    // append 保留重复语义。
    // 警告：显式 response_overrides().status() 也覆盖错误响应；默认不强制任何状态。
    // context::response() 观察的是尚未应用 response_overrides 的选定响应，不是最终 wire head。
    // 提交后任何修改均抛 logic_error。
    [[nodiscard]] context_response_editor response_overrides() & noexcept;
    context_response_editor response_overrides() && = delete;

    // 流式响应的 writer。流头选项应用到待提交的流响应头；默认选项不做任何事。
    // 提交后传入非默认选项抛 logic_error。先构造候选头再整体应用，失败不改动
    // 已暂存的头。缓冲路由没有流式输出，抛 logic_error。request_stream 回调中，
    // 被拒绝的隧道请求用同一个 writer 作答；成功的 CONNECT 或 101 必须改用
    // accept 操作。
    [[nodiscard]] response_stream_writer& stream(response_options head = {}) & RUVIA_LIFETIMEBOUND;
    response_stream_writer& stream(response_options = {}) && = delete;

    // Sends text/plain; charset=UTF-8 and X-Content-Type-Options: nosniff,
    // like text(): a Content-Type or X-Content-Type-Options in `head` is kept.
    [[nodiscard]] response_stream_writer& stream_text(response_options head = {}) & RUVIA_LIFETIMEBOUND;
    response_stream_writer& stream_text(response_options = {}) && = delete;

    // Content-Type is text/event-stream; one in `head` throws
    // std::invalid_argument. Cache-Control defaults to no-cache.
    [[nodiscard]] sse_writer stream_sse(response_options head = {}) &;
    sse_writer stream_sse(response_options = {}) && = delete;

    // Body builders copy their input into response-owned storage, except
    // static_text, which explicitly borrows static bytes without copying, and
    // std::string&&, which transfers existing string allocations. The trailing
    // response_options set status, header lines, cookies and priority of the
    // built response. A builder only builds: hand the result to respond(), or
    // return it from a buffered route handler.
    [[nodiscard]] http_response response_body(response_options options = {}) const;
    [[nodiscard]] http_response response_body(outbound_bytes body, response_options options = {}) const;
    [[nodiscard]] http_response response_body(static_text body, response_options options = {}) const;

    // text/plain; charset=UTF-8 with X-Content-Type-Options: nosniff, like
    // stream_text(); a Content-Type or X-Content-Type-Options in options is kept.
    [[nodiscard]] http_response text(outbound_bytes body, response_options options = {}) const;
    [[nodiscard]] http_response text(static_text body, response_options options = {}) const;

    template <json_serializable t_type>
    [[nodiscard]] http_response json(const t_type& value, response_options options = {}) const {
        if constexpr (requires(const t_type& v) {
                          { json_model_codec<t_type>::serialize(v) } -> std::same_as<std::string>;
                      }) {
            return json_serialized(json_model_codec<t_type>::serialize(value), options);
        } else {
            return json_serialized(to_json(value), options);
        }
    }
    [[nodiscard]] http_response json_raw(outbound_bytes body, response_options options = {}) const;
    [[nodiscard]] http_response json_raw(static_text body, response_options options = {}) const;

    [[nodiscard]] http_response html(outbound_bytes body, response_options options = {}) const;
    [[nodiscard]] http_response html(static_text body, response_options options = {}) const;
    // The status comes from `options`; extra.status_ or a Location in
    // extra.headers_ throws std::invalid_argument.
    [[nodiscard]] http_response redirect(redirect_response_options options, response_options extra = {}) const;

    // The status and Content-Type come from `info`; extra.status_ or a
    // Content-Type in extra.headers_ throws std::invalid_argument.
    [[nodiscard]] http_response error_response(http_status_code status, response_options extra = {}) const;
    [[nodiscard]] http_response error_response(http_error_view info, response_options extra = {}) const;

    // Formats `info` through the active scoped/global on_error handler (or
    // default JSON/text fallback) and stores the resulting response on the
    // context, ready for the caller to return / co_return directly.
    [[nodiscard]] task<void> respond_error(http_status_code status, response_options extra = {}) &;
    [[nodiscard]] task<void> respond_error(http_error_view info, response_options extra = {}) &;
    task<void> respond_error(http_status_code, response_options = {}) && = delete;
    task<void> respond_error(http_error_view, response_options = {}) && = delete;

    // File helpers honor If-Range only for matching strong ETags. Last-Modified
    // dates are weak and do not authorize a partial response. Conditional
    // requests, HEAD and single or multipart ranges keep their settled status.
    //
    // file() opens the file on the worker's blocking pool, not on the worker.
    // static_file() can serve resident bytes from its index; otherwise it
    // opens the indexed file on the same pool. A file-backed response owns the
    // opened handle. The wait observes the file I/O timeout and request stop
    // token. A wait that cannot complete returns 503 file_read_unavailable;
    // missing pool and timed-out opens are also reported to connection_failure_.
    //
    // Both copy their options before returning and static_file() pins the
    // root's immutable index. A cold task remains bound to the host's request
    // scope, but never uses the caller's options or static_root_snapshot object again.
    // An empty static_root_snapshot throws std::logic_error and invalid response_options
    // throw std::invalid_argument at the call. Path, lookup, representation,
    // precondition and file-open failures return the corresponding error
    // response through on_error (or the default renderer).
    //
    // file() opens the file once and the response owns that handle; plain-TCP
    // transfers send from it without resolving the path again. The handle is
    // checked again right before sending: a file changed in place since file()
    // fails a single plain-TCP body before its head leaves and aborts any
    // other transfer before its bytes.
    //
    // head.status_ applies to the full file response (200 when absent).
    // Conditional and range responses keep their settled status. File
    // metadata in head does not apply to an error response.
    [[nodiscard]] task<http_response> file(file_response_options options, response_options head = {}) &;
    task<http_response> file(file_response_options, response_options = {}) && = delete;

    // relative_path_ is a decoded file path below the root, such as
    // request().param("*") of a wildcard route; it is never percent-decoded again.
    // '/' and '\\' separate segments. An invalid path (e.g. a dot segment,
    // interior empty segment, absolute path or embedded NUL), or a request
    // for the root without a directory index, returns 403. An unindexed name
    // returns 404; a file no longer matching the index returns 500.
    [[nodiscard]] task<http_response> static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}) &;
    task<http_response> static_file(const static_root_snapshot&, static_file_response_options, response_options = {}) && = delete;
    // The public overload requires an lvalue even though the task pins the index.
    task<http_response> static_file(const static_root_snapshot&&, static_file_response_options, response_options = {}) = delete;

private:
    friend host_type;

    request_exchange() = default;

    // The host's context: context itself, or the one a request_stream wraps.
    [[nodiscard]] context& exchange() noexcept;
    [[nodiscard]] const context& exchange() const noexcept;

    [[nodiscard]] static http_response json_serialized(std::string&& body, const response_options& options);
};

// Worker resources (worker_state<T>(), run_blocking(), env(), worker_services_access::http_client(),
// db(), redis()) resolve through worker_services_access (including standalone
// utilities like db_from_services(services) / redis_from_services(services)). Inside a
// router dispatch they see that router's worker states and clients; executors and
// clients bind this request's operation lifetime and stop_token(). The connection,
// streaming and response-builder members come from request_exchange.
class context final : public worker_services_access<context>, public request_exchange<context> {
private:
    friend class worker_services_access<context>;
    template <typename host_type>
    friend class request_exchange;
    friend class request_stream;
    friend class upgraded_context;
    friend class context_request;
    template <typename... model_types>
    friend struct detail::route_model_arguments;
    friend class context_response_editor;
    friend class http_client_response;
    friend struct detail::context_access;
    template <typename t_type>
    friend request_state_binding<t_type> detail::bind_validated_model(context& context_value, const t_type& model);
    template <typename t_type>
    friend const t_type& detail::validated_model(const context& context_value);
    friend tl::expected<std::optional<std::string_view>, request_param_error> detail::try_request_param(const context& context_value, std::string_view name);

    context(const http_request& request, std::string_view route_path, const std::string_view* param_names, const std::string_view* param_values, std::size_t param_count, std::uintptr_t route_rate_limit_scope, detail::context_request_storage& borrowed_storage);

public:
    ~context();

    context(const context&) = delete;
    context& operator=(const context&) = delete;
    context(context&&) = delete;
    context& operator=(context&&) = delete;

    [[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_request(*this);
    }
    context_request request() const&& = delete;

    // Pull-based request body stream with on-demand flow control, lazy
    // 100-continue emission, and incremental Content-Encoding decoding.
    [[nodiscard]] body_reader& body_stream() & RUVIA_LIFETIMEBOUND;
    body_reader& body_stream() && = delete;

    // Pulls remaining request body bytes through body_stream(), decoding
    // Content-Encoding incrementally and caching the decoded body on the
    // context. read_body() returns an owning copy while retaining the cache.
    [[nodiscard]] task<std::string_view> read_body_text_view(operation_options operation = {}) &;
    task<std::string_view> read_body_text_view(operation_options = {}) && = delete;
    [[nodiscard]] task<std::span<const std::byte>> read_body_bytes_view(operation_options operation = {}) &;
    task<std::span<const std::byte>> read_body_bytes_view(operation_options = {}) && = delete;
    [[nodiscard]] task<std::string> read_body(operation_options operation = {}) &;
    task<std::string> read_body(operation_options = {}) && = delete;
    [[nodiscard]] task<void> discard_body(operation_options operation = {}) &;
    task<void> discard_body(operation_options = {}) && = delete;

    // Non-throwing typed payload parsing with schema and field-rule validation,
    // pulling incrementally from body_stream(). read_json()/read_form() fail
    // with request_bind_error_code::unsupported_media_type on a different
    // Content-Type; read_json_if()/read_form_if() return nullopt on media-type
    // mismatch. Include model_binding.h where these templates are called.
    template <typename t_type>
    [[nodiscard]] task<tl::expected<t_type, request_bind_error>> read_json(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <typename t_type>
    task<tl::expected<t_type, request_bind_error>> read_json(operation_options = {}, request_model_parse_options = {}) && = delete;
    template <typename t_type>
    [[nodiscard]] task<tl::expected<t_type, request_bind_error>> read_form(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <typename t_type>
    task<tl::expected<t_type, request_bind_error>> read_form(operation_options = {}, request_model_parse_options = {}) && = delete;
    template <typename t_type>
    [[nodiscard]] task<tl::expected<std::optional<t_type>, request_bind_error>> read_json_if(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <typename t_type>
    task<tl::expected<std::optional<t_type>, request_bind_error>> read_json_if(operation_options = {}, request_model_parse_options = {}) && = delete;
    template <typename t_type>
    [[nodiscard]] task<tl::expected<std::optional<t_type>, request_bind_error>> read_form_if(operation_options operation = {}, request_model_parse_options parse_options = {}) &;
    template <typename t_type>
    task<tl::expected<std::optional<t_type>, request_bind_error>> read_form_if(operation_options = {}, request_model_parse_options = {}) && = delete;

    // Buffered multipart body reader; decodes supported Content-Encoding.
    // Streamed alternatives are body_stream() and multipart_stream().
    [[nodiscard]] task<std::vector<multipart_part>> read_multipart(operation_options operation = {}) &;
    task<std::vector<multipart_part>> read_multipart(operation_options = {}) && = delete;

    // The exception that failed the current middleware/handler dispatch, or
    // null. Distinct from error(status) / error(http_error_view) which
    // constructs an error response.
    [[nodiscard]] std::exception_ptr exception() const noexcept {
        return error_;
    }

    // Typed request-scoped state bindings shared across middleware -> handler.
    //
    //   task<void> invoke(context& c, next& next_value) {
    //       const auto binding = c.state().bind(user);
    //       co_await next_value();                      // handler sees it
    //   }                                               // unbound here
    //
    // Hand-bound state never satisfies a validated route handler argument.
    [[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND;
    ruvia::request_state& state() && = delete;
    const ruvia::request_state& state() const&& = delete;

    // Re-enter the immutable route table on this worker. Authentication,
    // validation and middleware run in a fresh request context.
    [[nodiscard]] task<dispatch_response> dispatch(dispatch_options options) &;
    task<dispatch_response> dispatch(dispatch_options) && = delete;
    [[nodiscard]] bool is_subrequest() const noexcept;

    // Builds a request path from a registered route pattern; the pattern is
    // the route's identity: c.url_for("/users/:id", {"42"}) -> "/users/42".
    // ":name" values are percent-encoded path segments and must be non-empty;
    // the value for a trailing "*" keeps its slashes and may be empty. The
    // result never starts with "//" and never carries a "." or ".." segment.
    // Throws std::invalid_argument for an unregistered pattern, a value-count
    // mismatch, a "."/".." segment, a pattern starting with an empty segment,
    // or a "*" value the route cannot capture back (one holding '\', or
    // starting with '/' at the root), and std::logic_error when the context
    // carries no route table (for example a hand-built test context).
    [[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const;

    // 明确后处理已 respond 的缓冲响应；尚无响应或已提交时修改抛 logic_error。
    // 字段只属于当前响应，下一次替换不继承；跨替换字段显式写入 policy()。
    [[nodiscard]] context_response_editor edit_response() & noexcept {
        return context_response_editor(*this, context_response_editor::target_type::selected);
    }
    context_response_editor edit_response() && = delete;

    // 只读观察已选择的缓冲响应（不包含尚待应用的 policy）；没有响应则为 nullptr。
    [[nodiscard]] const http_response* response() const& noexcept RUVIA_LIFETIMEBOUND;
    const http_response* response() const&& = delete;

    [[nodiscard]] bool committed() const noexcept;
    // 将独立响应移入 context；替换丢弃旧响应全部字段。
    // next() 在 respond() 后启动是控制流错误；已提交后不得替换。
    void respond(http_response&& response) &;
    void respond(http_response&&) && = delete;

    [[nodiscard]] task<http_response> invoke_not_found() &;
    task<http_response> invoke_not_found() && = delete;

private:
    [[nodiscard]] ruvia::worker_services services() const noexcept;
    [[nodiscard]] context& exchange_context() noexcept {
        return *this;
    }
    [[nodiscard]] const context& exchange_context() const noexcept {
        return *this;
    }

    [[nodiscard]] http_response streaming_head();
    // The head a stream commit or upgrade sends; throws once committed.
    [[nodiscard]] http_response& stream_head();
    void stage_stream_head(const response_stream_writer& writer, const response_options& head);

    [[nodiscard]] task<http_response> not_found_task();
    [[nodiscard]] task<dispatch_response> dispatch_task(std::string method, std::string target, outbound_bytes body, detail::http_field_snapshot headers, ::ruvia::stop_token stop);

    [[nodiscard]] detail::context_request_storage& request_storage() const noexcept;
    [[nodiscard]] detail::context_services& runtime_services() noexcept;
    [[nodiscard]] const detail::context_services& runtime_services() const noexcept;
    void store_response(http_response&& response);
    void store_error(std::exception_ptr exception) noexcept {
        error_ = std::move(exception);
    }
    [[nodiscard]] bool has_response() const noexcept;

    const http_request& request_;
    std::string_view route_path_;
    const std::string_view* param_names_{nullptr};
    const std::string_view* param_values_{nullptr};
    std::size_t param_count_{0};
    std::uintptr_t route_rate_limit_scope_{0};
    // Borrows request-local caches, response state, and bindings owned by the
    // enclosing scoped_route_context (destroyed after operation_scope_).
    detail::context_request_storage& request_storage_;
    std::exception_ptr error_;

    [[nodiscard]] detail::context_response_output& response_output() noexcept;
    [[nodiscard]] const detail::context_response_output& response_output() const noexcept;
    [[nodiscard]] detail::context_response_state& response_state() noexcept;
    [[nodiscard]] const detail::context_response_state& response_state() const noexcept;
    [[nodiscard]] detail::request_bindings& request_bindings() noexcept;
    [[nodiscard]] const detail::request_bindings& request_bindings() const noexcept;

    // Declared last so it closes first, while every request-owned object and its
    // memory resource are still alive.
    mutable ::ruvia::capability_scope operation_scope_;
};

// Orthogonal request context for negotiated WebSocket and CONNECT / Extended
// CONNECT tunnel route handlers:
//   `(upgraded_context&, websocket&, const Models&...) -> task<void>`
//   `(upgraded_context&, http_tunnel&, const Models&...) -> task<void>`
class upgraded_context final : public worker_services_access<upgraded_context> {
public:
    upgraded_context(const upgraded_context&) = delete;
    upgraded_context& operator=(const upgraded_context&) = delete;
    upgraded_context(upgraded_context&&) = delete;
    upgraded_context& operator=(upgraded_context&&) = delete;
    ~upgraded_context() = default;

    [[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_request(*context_);
    }
    context_request request() const&& = delete;

    [[nodiscard]] ruvia::request_state& state() & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const ruvia::request_state& state() const& noexcept RUVIA_LIFETIMEBOUND;
    ruvia::request_state& state() && = delete;
    const ruvia::request_state& state() const&& = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept;
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept;

    [[nodiscard]] const connection_info& connection() const& noexcept RUVIA_LIFETIMEBOUND;
    const connection_info& connection() const&& = delete;
    [[nodiscard]] std::shared_ptr<void> connection_state() const noexcept;
    void abort_connection() noexcept;
    [[nodiscard]] bool early_data() const noexcept;
    [[nodiscard]] std::string url_for(std::string_view pattern, argument_list<std::string_view> values = {}) const;

private:
    friend class worker_services_access<upgraded_context>;
    friend struct detail::context_access;

    explicit upgraded_context(context& context_value) noexcept :
        context_(&context_value) {}

    [[nodiscard]] ruvia::worker_services services() const noexcept;

    context* context_;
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

template <typename t_type>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::parse_typed(std::string_view parameter_name, std::optional<std::string_view> raw, std::string_view error_code, std::string_view invalid_message) {
    if (!raw) {
        return std::optional<t_type>{};
    }
    if constexpr (std::same_as<t_type, bool>) {
        const auto parsed_value = detail::parse_request_bool(*raw);
        if (!parsed_value) {
            return tl::unexpected(request_param_error(request_param_error_code::invalid_value, std::string(parameter_name), std::string(error_code), std::string(invalid_message)));
        }
        return std::optional<t_type>{*parsed_value};
    } else if constexpr (std::floating_point<t_type>) {
        const auto parsed_value = parse_finite_float<t_type>(*raw);
        if (!parsed_value) {
            t_type dummy{};
            const auto* last = raw->data() + raw->size();
            const auto [end, error] = std::from_chars(raw->data(), last, dummy, std::chars_format::general);
            const auto failure_code = (error == std::errc::result_out_of_range && end == last) ? request_param_error_code::out_of_range : request_param_error_code::invalid_value;
            return tl::unexpected(request_param_error(failure_code, std::string(parameter_name), std::string(error_code), std::string(invalid_message)));
        }
        return std::optional<t_type>{*parsed_value};
    } else {
        const auto parsed_value = parse_integer<t_type>(*raw);
        if (!parsed_value) {
            t_type dummy{};
            const auto* last = raw->data() + raw->size();
            const auto [end, error] = std::from_chars(raw->data(), last, dummy, 10);
            const auto failure_code = (error == std::errc::result_out_of_range && end == last) ? request_param_error_code::out_of_range : request_param_error_code::invalid_value;
            return tl::unexpected(request_param_error(failure_code, std::string(parameter_name), std::string(error_code), std::string(invalid_message)));
        }
        return std::optional<t_type>{*parsed_value};
    }
}

template <request_integer t_type>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::query(std::string_view name) const {
    return parse_typed<t_type>(name, query(name), "invalid_query", "invalid query");
}

template <std::same_as<bool> t_type>
inline tl::expected<std::optional<bool>, request_param_error> context_request::query(std::string_view name) const {
    return parse_typed<bool>(name, query(name), "invalid_query", "invalid query");
}

template <std::floating_point t_type>
    requires std::same_as<t_type, std::remove_cv_t<t_type>>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::query(std::string_view name) const {
    return parse_typed<t_type>(name, query(name), "invalid_query", "invalid query");
}

template <request_integer t_type>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::param(std::string_view name) const {
    auto raw = detail::try_request_param(*context_, name);
    if (!raw) {
        return tl::unexpected(std::move(raw).error());
    }
    return parse_typed<t_type>(name, *raw, "invalid_param", "invalid route parameter");
}

template <std::same_as<bool> t_type>
inline tl::expected<std::optional<bool>, request_param_error> context_request::param(std::string_view name) const {
    auto raw = detail::try_request_param(*context_, name);
    if (!raw) {
        return tl::unexpected(std::move(raw).error());
    }
    return parse_typed<bool>(name, *raw, "invalid_param", "invalid route parameter");
}

template <std::floating_point t_type>
    requires std::same_as<t_type, std::remove_cv_t<t_type>>
inline tl::expected<std::optional<t_type>, request_param_error> context_request::param(std::string_view name) const {
    auto raw = detail::try_request_param(*context_, name);
    if (!raw) {
        return tl::unexpected(std::move(raw).error());
    }
    return parse_typed<t_type>(name, *raw, "invalid_param", "invalid route parameter");
}

namespace detail {

[[nodiscard]] task<tl::expected<std::string_view, request_bind_error>> try_read_unscoped_request_body_text(context& context_value, operation_options operation);
[[nodiscard]] task<std::string_view> read_unscoped_request_body_text(context& context_value, operation_options operation);

template <typename t_type>
inline request_state_binding<t_type> bind_validated_model(context& context_value, const t_type& model) {
    return context_value.request_bindings().bind_validated(model);
}

template <typename t_type>
[[nodiscard]] inline const t_type& validated_model(const context& context_value) {
    return context_value.request_bindings().template get_validated<t_type>();
}

}  // namespace detail

}  // namespace ruvia
