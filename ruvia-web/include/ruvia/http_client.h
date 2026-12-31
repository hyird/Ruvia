#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/capability_scope.h"
#include "ruvia/function_ref.h"
#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_push.h"
#endif
#include "ruvia/http_authority.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_status.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/validation_issue.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"
namespace ruvia {

class body_reader;
class context;
class stream_context;
class request_stream;
class response_stream_writer;
class http_client_request;
class http_client_tunnel_request;
class http_client_websocket_request;
class operation_deadline;

namespace detail {
class http_client_pool;
#ifdef RUVIA_ENABLE_HTTP2
class http2_push_inbox;
#endif
class http_client_registry;
struct http_executor_access;
class http_client_response_handoff;
class http_client_response_state;
class http_client_advertisement_queue;
struct http_client_advertisement_state;
class http_capsule_stream_state;
class http_client_result_budget_domain;
// Transferable reservation, independent of client and worker lifetime.
class http_client_result_budget_lease final {
public:
    http_client_result_budget_lease() noexcept = default;
    http_client_result_budget_lease(const http_client_result_budget_lease&) = delete;
    http_client_result_budget_lease& operator=(const http_client_result_budget_lease&) = delete;
    http_client_result_budget_lease(http_client_result_budget_lease&& other) noexcept;
    http_client_result_budget_lease& operator=(http_client_result_budget_lease&& other) noexcept;
    ~http_client_result_budget_lease();
    [[nodiscard]] static std::optional<http_client_result_budget_lease> try_acquire(const std::shared_ptr<http_client_result_budget_domain>& domain, std::size_t bytes) noexcept;
    [[nodiscard]] std::size_t size() const noexcept {
        return bytes_;
    }

private:
    http_client_result_budget_lease(const std::shared_ptr<http_client_result_budget_domain>& domain, std::size_t bytes) noexcept;
    std::shared_ptr<http_client_result_budget_domain> domain_;
    std::size_t bytes_{0};
};
using http_client_json_parser = function_ref<void(std::string_view, http_client_result_budget_lease&&)>;
class http_client_state;
class http_client_websocket_transport;
void set_client_request_header(std::vector<http_header>& headers, std::string_view name, std::string_view value);
void set_client_basic_auth_header(std::vector<http_header>& headers, std::string_view username, std::string_view password);
void set_client_bearer_auth_header(std::vector<http_header>& headers, std::string_view token);
void append_client_request_cookie(std::vector<http_header>& headers, std::string_view name, std::string_view value);
void append_client_request_headers(std::vector<http_header>& headers, std::span<const http_header_view> fields);
void configure_client_request_options(http_client_request_options& target, std::shared_ptr<http_client_informational_callback>* informational_callback, http_client_request_options&& options);
}  // namespace detail

class worker_client_registry_view;

// Immutable metadata retained by its http_client_response. Field views borrow
// that response and remain valid through subsequent body reads.
// Every protocol transfers its already-owned parsed fields without another copy.
class http_client_informational_response final {
public:
    http_client_informational_response(const http_client_informational_response&) = delete;
    http_client_informational_response& operator=(const http_client_informational_response&) = delete;
    http_client_informational_response(http_client_informational_response&&) noexcept = default;
    http_client_informational_response& operator=(http_client_informational_response&&) = delete;
    [[nodiscard]] http_status_code status() const noexcept {
        return status_;
    }
    [[nodiscard]] const http_header_block& headers() const& noexcept RUVIA_LIFETIMEBOUND {
        return headers_;
    }
    const http_header_block& headers() const&& = delete;

private:
    friend class detail::http_client_response_state;
    explicit http_client_informational_response(http_status_code status) noexcept :
        status_(status) {}
    http_status_code status_;
    http_header_block headers_;
};

// Independently owned bytes collected from an outbound HTTP response body.
// The address-stable backing storage is detached from the client and worker
// lifecycle. Move the result to transfer its bytes and reservation together,
// without copying or invalidating views of the transferred bytes.
// Empty results retain neither backing storage nor a retained-byte reservation.
class http_client_response_bytes final {
public:
    http_client_response_bytes(const http_client_response_bytes&) = delete;
    http_client_response_bytes& operator=(const http_client_response_bytes&) = delete;
    http_client_response_bytes(http_client_response_bytes&&) noexcept;
    http_client_response_bytes& operator=(http_client_response_bytes&&) noexcept;
    ~http_client_response_bytes();

    [[nodiscard]] std::size_t size() const noexcept {
        return lease_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return size() == 0;
    }
    [[nodiscard]] std::span<const std::byte> bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return {data_.data(), size()};
    }
    std::span<const std::byte> bytes() const&& = delete;
    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND {
        return as_chars(bytes());
    }
    std::string_view text() const&& = delete;
    [[nodiscard]] std::vector<std::byte> take_bytes() &&;
    std::vector<std::byte> take_bytes() & = delete;
    std::vector<std::byte> take_bytes() const& = delete;
    std::vector<std::byte> take_bytes() const&& = delete;
    [[nodiscard]] std::string take_text() &&;
    std::string take_text() & = delete;
    std::string take_text() const& = delete;
    std::string take_text() const&& = delete;

private:
    friend class detail::http_client_response_state;

    http_client_response_bytes(std::vector<std::byte>&& bytes_value, detail::http_client_result_budget_lease&& lease_value) noexcept :
        lease_(std::move(lease_value)),
        data_(std::move(bytes_value)) {}
    http_client_response_bytes() noexcept = default;

    detail::http_client_result_budget_lease lease_;
    std::vector<std::byte> data_;
};

// The decoded model and its reservation for the collected JSON body travel
// together. The charge is the input size, not a model-specific heap estimate.
template <typename value_type>
class http_client_response_json final {
public:
    http_client_response_json(http_client_response_json&& other) noexcept(std::is_nothrow_move_constructible_v<value_type>) :
        http_client_response_json(std::move(other.value_), std::move(other.lease_)) {}
    [[nodiscard]] const value_type& value() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    const value_type& value() const&& = delete;

    [[nodiscard]] value_type take_value() && noexcept(std::is_nothrow_move_constructible_v<value_type>) {
        auto extracted = std::move(value_);
        lease_ = {};
        return extracted;
    }
    value_type take_value() & = delete;
    value_type take_value() const& = delete;
    value_type take_value() const&& = delete;

private:
    friend class http_client_response;
    http_client_response_json(value_type&& value, detail::http_client_result_budget_lease&& lease) :
        value_(std::move(value)) {
        // If moving a user-defined model throws, its source must retain its reservation.
        lease_ = std::move(lease);
    }
    detail::http_client_result_budget_lease lease_;
    value_type value_;
};

// A borrow-only facade embedded in http_client_response. It cannot be detached,
// independently destroyed, or moved away from the response. Body operations
// bind directly to the response's address-stable transport state, so moving
// their public response owner does not invalidate a cold or running operation.
// HTTP/1 body-suppressed and known-zero-length responses do not allocate a
// framing-decoder scratch block; other response storage and budgets still apply.
// A body whose Content-Encoding stack is fully supported (gzip, deflate, br,
// zstd) is decoded incrementally as the consumer reads it, and its
// Content-Encoding and encoded Content-Length fields are removed on head
// delivery (RFC 9110 §8.4). Decompression inflation ratio and maximum
// decoded byte limits are enforced incrementally to prevent decompression bombs.
// EOF requires the whole framed body and every coding stage to finish.
// Truncation and unexpected trailing coded bytes fail with protocol_error.
// A 206 body, or a stack containing an unknown coding, is exposed as received
// with its Content-Encoding field kept; a malformed or over-deep
// Content-Encoding field fails the response with protocol_error.
// decode_content(false) 保留编码字节与原 Content-Encoding/Content-Length，
// 收到响应头后即可按读取节奏流式消费；framing()/content_length() 始终表示线面计划。
// For HTTP/1, bytes received beyond a complete framed response retire the
// connection and are discarded; they do not turn that response into a failure.
//
// Every body operation takes its own operation_options, timed from when it
// starts; a non-positive timeout throws std::invalid_argument at the call. Its
// expiry or stop request ends only that wait with http_client_failure
// (std::errc::timed_out / operation_canceled): buffered bytes and the read lane
// remain, so reading may resume.
// The request's own deadlines and host cancellation keep bounding the exchange.
class http_client_response_body final {
public:
    http_client_response_body(const http_client_response_body&) = delete;
    http_client_response_body& operator=(const http_client_response_body&) = delete;
    http_client_response_body(http_client_response_body&&) = delete;
    http_client_response_body& operator=(http_client_response_body&&) = delete;

    // The returned view remains valid until the next body operation starts. A null
    // optional is the only end-of-body signal; an empty data chunk is never
    // returned. Reads are linear and concurrent operations are rejected.
    [[nodiscard]] task<tl::expected<std::optional<std::span<const std::byte>>, http_client_failure>> read(operation_options operation = {}) &;

    // Reads one chunk as characters, without decoding or charset validation.
    // Encoded characters may straddle chunks. Uses the same linear read lane.
    [[nodiscard]] task<tl::expected<std::optional<std::string_view>, http_client_failure>> read_text(operation_options operation = {}) &;

    // 以自然背压转发当前上游正文；仅向 commit() 返回的正文写入器转发，
    // 不提交或结束下游，调用者仍可继续写入或附 Trailer。
    // operation 约束整个转发；仅上游读取等待被本次 operation 中断时可续传。
    // 上游正文失败或下游写入中断会中止已提交的目标，上游游标只随成功写出推进。
    [[nodiscard]] task<tl::expected<void, http_client_failure>> pipe_to(response_stream_writer& output, operation_options operation = {}) &;
    // 尚有未读正文或接收尚未终止时返回 false；耗尽后仅正常完成返回 true。
    // 传输、解码或客户端提前关闭失败返回 unexpected(http_client_failure)；
    // 独立上传失败不影响已完整接收的响应。移后空态或跨 Worker 调用同步抛 std::logic_error。
    [[nodiscard]] tl::expected<bool, http_client_failure> verify_complete() const;

private:
    friend class http_client_response;

    ~http_client_response_body() = default;

    explicit http_client_response_body(detail::http_client_response_state* state_value) noexcept :
        state_(state_value) {}

    detail::http_client_response_state* state_{nullptr};
};

// Owns worker-affine response storage independently of its client transport.
// May survive client shutdown/destruction on that worker, but must be destroyed
// before the bound worker_ref retires. Metadata views borrow this response;
// body chunks remain valid until the next body operation starts.
class http_client_response final {
public:
    http_client_response(const http_client_response&) = delete;
    http_client_response& operator=(const http_client_response&) = delete;
    // Body operations bind to the address-stable response state, so the public
    // owner remains movable while an operation is cold or running.
    http_client_response(http_client_response&& other) noexcept;
    http_client_response& operator=(http_client_response&& other) noexcept;
    ~http_client_response();

    // Informational heads are retained in wire order without a count cap.
    // Aggregate field-byte and in-flight allocation budgets still apply.
    [[nodiscard]] std::span<const http_client_informational_response> informational_responses() const& RUVIA_LIFETIMEBOUND;
    std::span<const http_client_informational_response> informational_responses() const&& = delete;
    // The status the response is processed as; a received 600..999 is
    // processed as 500 (RFC 9110 section 15).
    [[nodiscard]] http_status_code status() const;
    [[nodiscard]] bool ok() const {
        return status().value() >= 200 && status().value() < 300;
    }
    // The status code as received, including an invalid 600..999.
    [[nodiscard]] http_received_status received_status() const;
    [[nodiscard]] http_protocol_version protocol_version() const;
    [[nodiscard]] http_client_response_framing framing() const;
    [[nodiscard]] std::optional<std::uint64_t> content_length() const;
    [[nodiscard]] const http_client_connection_info& connection_info() const& RUVIA_LIFETIMEBOUND;
    const http_client_connection_info& connection_info() const&& = delete;
    // Queues RFC 9218 PRIORITY_UPDATE on a live HTTP/2 or HTTP/3 response; a
    // response the peer has already completed is left unchanged. Returns
    // http_client_failure(closing / protocol_unavailable / protocol_error) when
    // the transport is retired or does not support priority updates.
    // Worker-affine; the connection driver owns writing the queued frame.
    [[nodiscard]] tl::expected<void, http_client_failure> reprioritize(http_priority priority) &;
    [[nodiscard]] const http_header_block& headers() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const http_header_block& headers() const&& = delete;
    // Transfers the existing field storage; metadata borrows are invalidated.
    [[nodiscard]] http_header_block take_headers() &&;
    [[nodiscard]] const http_header_block& trailers() const& RUVIA_LIFETIMEBOUND;
    const http_header_block& trailers() const&& = delete;
    [[nodiscard]] http_header_block take_trailers() &&;
    // Case-insensitive; the first field line wins. unique_header() reports a
    // repeated field instead of choosing one of its lines.
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::optional<std::string_view> header(std::string_view) const&& = delete;
    [[nodiscard]] http_unique_field_lookup unique_header(std::string_view name) const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] http_unique_field_lookup unique_header(std::string_view) const&& = delete;
    [[nodiscard]] std::optional<std::string_view> trailer(std::string_view name) const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::optional<std::string_view> trailer(std::string_view) const&& = delete;
    [[nodiscard]] http_client_response_body& body() & noexcept RUVIA_LIFETIMEBOUND {
        return body_;
    }
    // Collects the unread remainder of the body on body()'s read lane.
    // max_bytes is a caller bound in addition to the origin's transport bound.
    // Caller-limit failure and interruption keep the unread bytes for the next
    // operation. A crossed caller limit does not wait for the end of the body.
    [[nodiscard]] task<tl::expected<http_client_response_bytes, http_client_failure>> bytes(std::size_t max_bytes = default_max_buffered_body_bytes, operation_options operation = {}) &;
    // Transport, budget, and payload errors return http_client_failure.
    // Include model_json.h or json_value.h where json<T>() is called.
    template <json_parsable value_type>
    [[nodiscard]] task<tl::expected<http_client_response_json<value_type>, http_client_failure>> json(std::size_t max_bytes = default_max_buffered_body_bytes, operation_options operation = {}, json_parse_options parse_options = {}) & {
        detail::validate_model_parse_limits(parse_options.limits_);
        auto& scope = body_scope();
        return scope.attach(decode_json<value_type>(*state_, max_bytes, std::move(operation), parse_options));
    }
    // Forwards status, end-to-end fields, unread body and trailers. The cold
    // operation expires with either this response or the destination. Hop-by-hop
    // and Connection-nominated fields are removed (RFC 9110 §7.6.1). A valid
    // untransformed Content-Length is reduced by bytes already consumed.
    // Cache-Control: no-transform requires the original bytes. Forwarding decoded
    // or partially consumed content throws std::logic_error before commit.
    // HTTP/1.1 uses chunked when the length is unknown or trailers may follow.
    // operation bounds commit, body and end. Both destinations use one chain.
    [[nodiscard]] task<tl::expected<void, http_client_failure>> pipe_to(stream_context& output, operation_options operation = {}) &;
    [[nodiscard]] task<tl::expected<void, http_client_failure>> pipe_to(request_stream& output, operation_options operation = {}) &;

private:
    // Keep the callback's lifetime distinct from the context it wraps.
    struct pipe_destination final {
        explicit pipe_destination(stream_context& stream) noexcept;
        explicit pipe_destination(request_stream& stream) noexcept;
        stream_context& stream_;
        ::ruvia::capability_scope& scope_;
    };
    [[nodiscard]] task<tl::expected<void, http_client_failure>> pipe_to_destination(pipe_destination destination, operation_options operation);
    [[nodiscard]] ::ruvia::capability_scope& body_scope() &;
    // Invokes parse synchronously on the read lane; it must not retain its input.
    [[nodiscard]] static tl::expected<bool, http_client_failure> try_parse_ready_response_body(detail::http_client_response_state& state, std::size_t max_bytes, const operation_options& operation, detail::http_client_json_parser parse);
    [[nodiscard]] static task<tl::expected<void, http_client_failure>> parse_response_body(detail::http_client_response_state& state, std::size_t max_bytes, operation_options operation, detail::http_client_json_parser parse);
    [[nodiscard]] static http_client_failure make_invalid_json_failure(std::string_view message, std::vector<validation_issue> issues);
    template <json_parsable value_type>
    static task<tl::expected<http_client_response_json<value_type>, http_client_failure>> decode_json(detail::http_client_response_state& state, std::size_t max_bytes, operation_options operation, json_parse_options parse_options) {
        using result_type = tl::expected<http_client_response_json<value_type>, http_client_failure>;
        std::optional<result_type> result;
        auto parse = [&result, &parse_options](std::string_view text, detail::http_client_result_budget_lease&& lease) {
            auto parsed = detail::parse_json_value_with_options<value_type>(text, parse_options);
            if (parsed) {
                result.emplace(http_client_response_json<value_type>(std::move(*parsed), std::move(lease)));
            } else {
                auto err = std::move(parsed.error());
                result.emplace(tl::unexpected(make_invalid_json_failure(err.message(), std::move(err).take_issues())));
            }
        };
        const detail::http_client_json_parser callback(parse);
        const auto ready = try_parse_ready_response_body(state, max_bytes, operation, callback);
        if (!ready) {
            co_return tl::unexpected(ready.error());
        }
        if (!*ready) {
            auto collected = co_await parse_response_body(state, max_bytes, std::move(operation), callback);
            if (!collected) {
                co_return tl::unexpected(collected.error());
            }
        }
        co_return std::move(*result);
    }
    friend class body_reader;
    friend class http_client_response_body;
    friend class detail::http_client_pool;
    friend class detail::http_client_websocket_transport;
    friend class http_client_exchange;
    friend class http_client_tunnel;
    friend class detail::http_client_tunnel_state;
    friend class detail::http_capsule_stream_state;
    friend class detail::http_client_response_handoff;
#ifdef RUVIA_ENABLE_HTTP2
    friend class http_client_push;
    friend class detail::http2_push_inbox;
#endif
    friend class http_client_request_body_writer;
    friend class http_client_request;

    explicit http_client_response(detail::http_client_pool& pool);
    explicit http_client_response(detail::http_client_response_state* state_value) noexcept;
    void release() noexcept;

    detail::http_client_response_state* state_{nullptr};
    http_client_response_body body_{state_};
    bool consumer_{true};
};

// Owns an established CONNECT tunnel on its client worker: the 2xx response
// metadata, which borrows this owner, and the tunnel's connection lease.
// stream() is the tunnel's byte stream. Its operations, and the capsule and
// datagram adapters created from it, bind to address-stable transport state,
// so moving this owner preserves them; they expire with this owner. Join
// started operations first. An adapter that outlives this owner is closed:
// its operations throw std::logic_error, and the capsules and datagrams it
// already returned stay valid.
// Destruction aborts both directions; shutdown joins transport drivers.
// Stream operations report failures as tl::unexpected(std::error_code). Each
// takes its own operation_options, timed from when it starts. A read's expiry
// or stop request ends only that read (errc::timed_out / operation_canceled)
// and keeps received bytes; a write's or finish's aborts the tunnel, since
// partly sent bytes cannot be withdrawn, and an already-stopped token fails
// before anything is queued. A write on a closed tunnel or closed sending
// direction fails with tl::unexpected(operation_canceled). A successful finish
// stays idempotent after transport retirement.
class http_client_tunnel final {
public:
    http_client_tunnel(const http_client_tunnel&) = delete;
    http_client_tunnel& operator=(const http_client_tunnel&) = delete;
    http_client_tunnel(http_client_tunnel&& other) noexcept;
    http_client_tunnel& operator=(http_client_tunnel&& other) noexcept;
    ~http_client_tunnel();
    [[nodiscard]] http_status_code status() const {
        return response_.status();
    }
    [[nodiscard]] bool ok() const {
        return response_.ok();
    }
    [[nodiscard]] http_received_status received_status() const {
        return response_.received_status();
    }
    [[nodiscard]] http_protocol_version protocol_version() const {
        return response_.protocol_version();
    }
    [[nodiscard]] http_client_response_framing framing() const {
        return response_.framing();
    }
    [[nodiscard]] std::optional<std::uint64_t> content_length() const {
        return response_.content_length();
    }
    [[nodiscard]] const http_client_connection_info& connection_info() const& RUVIA_LIFETIMEBOUND {
        return response_.connection_info();
    }
    const http_client_connection_info& connection_info() const&& = delete;
    [[nodiscard]] const http_header_block& headers() const& RUVIA_LIFETIMEBOUND {
        return response_.headers();
    }
    const http_header_block& headers() const&& = delete;
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const& RUVIA_LIFETIMEBOUND {
        return response_.header(name);
    }
    std::optional<std::string_view> header(std::string_view) const&& = delete;
    [[nodiscard]] http_unique_field_lookup unique_header(std::string_view name) const& RUVIA_LIFETIMEBOUND {
        return response_.unique_header(name);
    }
    http_unique_field_lookup unique_header(std::string_view) const&& = delete;
    [[nodiscard]] std::span<const http_client_informational_response> informational_responses() const& RUVIA_LIFETIMEBOUND {
        return response_.informational_responses();
    }
    std::span<const http_client_informational_response> informational_responses() const&& = delete;
    // Throws std::logic_error once this owner has been moved from.
    [[nodiscard]] http_tunnel& stream() & RUVIA_LIFETIMEBOUND;

private:
    friend class detail::http_client_pool;
    friend class detail::http_client_websocket_transport;
    explicit http_client_tunnel(http_client_response response) noexcept;
    void release() noexcept;
    http_client_response response_;
};

// A rejected CONNECT keeps its ordinary HTTP status, headers and response body.
// Only a successful handshake exposes a tunnel.
class http_client_tunnel_result final {
public:
    http_client_tunnel_result(const http_client_tunnel_result&) = delete;
    http_client_tunnel_result& operator=(const http_client_tunnel_result&) = delete;
    http_client_tunnel_result(http_client_tunnel_result&&) noexcept = default;
    http_client_tunnel_result& operator=(http_client_tunnel_result&&) = delete;
    [[nodiscard]] http_client_tunnel* tunnel() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_client_tunnel>(&value_);
    }
    [[nodiscard]] const http_client_tunnel* tunnel() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_client_tunnel>(&value_);
    }
    http_client_tunnel* tunnel() && = delete;
    const http_client_tunnel* tunnel() const&& = delete;
    [[nodiscard]] http_client_response* response() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_client_response>(&value_);
    }
    [[nodiscard]] const http_client_response* response() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_client_response>(&value_);
    }
    http_client_response* response() && = delete;
    const http_client_response* response() const&& = delete;
    [[nodiscard]] std::optional<http_client_tunnel> take_tunnel() && noexcept {
        if (auto* value = std::get_if<http_client_tunnel>(&value_)) {
            return std::move(*value);
        }
        return std::nullopt;
    }
    [[nodiscard]] std::optional<http_client_response> take_response() && noexcept {
        if (auto* value = std::get_if<http_client_response>(&value_)) {
            return std::move(*value);
        }
        return std::nullopt;
    }

private:
    friend class detail::http_client_pool;
    explicit http_client_tunnel_result(http_client_tunnel tunnel) noexcept :
        value_(std::move(tunnel)) {}
    explicit http_client_tunnel_result(http_client_response response) noexcept :
        value_(std::move(response)) {}
    std::variant<http_client_tunnel, http_client_response> value_;
};

// A worker-affine, independently owned observation. Its metadata survives
// client shutdown and later observations, and expires when this owner dies.
// Destroy before the worker_ref retires. A slot identifies the pool position
// of the observing connection owner, not a persistent connection: positions
// are reused once their owner is reclaimed.
class http_client_advertisement final {
public:
    http_client_advertisement(http_client_advertisement&& other) noexcept;
    http_client_advertisement& operator=(http_client_advertisement&& other) noexcept;
    http_client_advertisement(const http_client_advertisement&) = delete;
    http_client_advertisement& operator=(const http_client_advertisement&) = delete;
    ~http_client_advertisement();

    [[nodiscard]] http_protocol_version protocol_version() const noexcept;
    [[nodiscard]] std::size_t connection_slot() const noexcept;
    [[nodiscard]] const http_origin_advertisement* origins() const& noexcept RUVIA_LIFETIMEBOUND;
    const http_origin_advertisement* origins() const&& = delete;
    [[nodiscard]] const http_alternative_service_advertisement* alternative_service() const& noexcept RUVIA_LIFETIMEBOUND;
    const http_alternative_service_advertisement* alternative_service() const&& = delete;

private:
    friend class detail::http_client_advertisement_queue;
    explicit http_client_advertisement(detail::http_client_advertisement_state* state_value) noexcept :
        state_(state_value) {}
    detail::http_client_advertisement_state* state_{};
};

#ifdef RUVIA_ENABLE_HTTP2
// An accepted promise owns its copied request and response storage on the
// client worker. Destruction cancels unfinished push. Like an ordinary response,
// it can survive client shutdown but must retire before the worker_ref.
class http_client_push final {
public:
    http_client_push(const http_client_push&) = delete;
    http_client_push& operator=(const http_client_push&) = delete;
    http_client_push(http_client_push&&) noexcept;
    http_client_push& operator=(http_client_push&&) noexcept;
    ~http_client_push();
    [[nodiscard]] const http2_push_request& request() const& RUVIA_LIFETIMEBOUND;
    const http2_push_request& request() const&& = delete;
    // Transfers the response once, when the operation is started. Promise
    // metadata remains available through this push until it is destroyed.
    // An operation timeout or stop request ends only this wait for the head
    // with http_client_failure (errc::timed_out / operation_canceled); a later response() retries.
    [[nodiscard]] task<tl::expected<http_client_response, http_client_failure>> response(operation_options operation = {}) &;

private:
    friend class detail::http_client_pool;
    friend class detail::http2_push_inbox;
    explicit http_client_push(http_client_response response) noexcept;
    void release() noexcept;
    http_client_response response_;
};
#endif

// One upload lane embedded in its exchange. Each chunk/trailer input is owned
// before return; completing write() means transport accepted the entire chunk.
// Only one write/end operation may run at a time. Cold operations can coexist
// and claim the output lane when awaited. Chunk size is bounded by
// max_chunk_bytes_; split larger sources into sequential writes. An HTTP/1
// transport write failure does not discard a complete final response arriving
// from the peer: response() remains consumable, while the failed upload is
// reported independently and its connection is not reused.
// A write()/finish() timeout or stop request in its operation_options aborts the
// exchange and fails with http_client_failure (errc::timed_out / operation_canceled), since a partly sent
// chunk cannot be withdrawn; an already-stopped token fails before queuing.
class http_client_request_body_writer final {
public:
    http_client_request_body_writer(const http_client_request_body_writer&) = delete;
    http_client_request_body_writer& operator=(const http_client_request_body_writer&) = delete;
    // Owns `bytes` before returning; exact std::string rvalues move without copying.
    [[nodiscard]] task<tl::expected<void, http_client_failure>> write(outbound_bytes bytes, operation_options operation = {}) &;
    [[nodiscard]] task<tl::expected<void, http_client_failure>> finish(argument_list<http_header_view> trailers = {}, operation_options operation = {}) &;
    [[nodiscard]] bool complete() const noexcept;
    // Whether write() and finish() may still start: false once the content ended
    // or finish() started, after abandon(), and once the exchange stopped the
    // upload itself (an early final response that completes the exchange, or a
    // failure). A false result never turns a later response into a failure.
    [[nodiscard]] bool writable() const noexcept;
    // Stops sending without failing the exchange: the request content stays
    // incomplete and response() remains consumable. HTTP/1 closes the
    // connection after the response; HTTP/2 and HTTP/3 end only the sending
    // direction (RFC 9113 section 8.1, RFC 9114 section 4.1). A running write()
    // or finish() completes with errc::operation_canceled; idempotent, no-op once complete().
    void abandon() & noexcept;

private:
    friend class body_reader;
    friend class http_client_exchange;
    friend class http_client_request;
    explicit http_client_request_body_writer(detail::http_client_response_state* state_value) noexcept :
        state_(state_value) {}
    ~http_client_request_body_writer() = default;
    [[nodiscard]] static task<void> relay_body(http_client_response pin, body_reader& source, operation_options operation);
    detail::http_client_response_state* state_;
};

// Owns a streaming request and its eventual response on one worker. Moving
// preserves operations because their state is address stable. Destruction
// abandons unfinished upload; client shutdown wakes and joins its producer.
class http_client_exchange final {
public:
    http_client_exchange(const http_client_exchange&) = delete;
    http_client_exchange& operator=(const http_client_exchange&) = delete;
    http_client_exchange(http_client_exchange&& other) noexcept;
    http_client_exchange& operator=(http_client_exchange&& other) noexcept;
    ~http_client_exchange();
    [[nodiscard]] http_client_request_body_writer& body() & noexcept RUVIA_LIFETIMEBOUND {
        return body_;
    }
    // Waits for the final head. An operation timeout or stop request ends only
    // this wait with http_client_failure (errc::timed_out / operation_canceled); a later
    // response() retries, and the upload lane is unaffected.
    [[nodiscard]] task<tl::expected<http_client_response, http_client_failure>> response(operation_options operation = {}) &;

private:
    friend class detail::http_client_pool;
    explicit http_client_exchange(http_client_response response) noexcept;
    void release() noexcept;
    http_client_response response_;
    http_client_request_body_writer body_;
};

class http_executor final {
public:
    http_executor(const http_executor& other) noexcept;
    http_executor& operator=(const http_executor&) = delete;

    // Inherits an empty token; a supplied state replaces user cancellation.
    // Timeout can only tighten. Accumulate with linked_operation_options.
    // Request-host cancellation remains independent and cannot be replaced.
    [[nodiscard]] http_executor with_options(operation_options options) const;
    [[nodiscard]] http_client_request request(std::string_view method, std::string_view path) const;
    [[nodiscard]] http_client_request get(std::string_view path) const;
    [[nodiscard]] http_client_request post(std::string_view path) const;
    [[nodiscard]] http_client_request put(std::string_view path) const;
    [[nodiscard]] http_client_request patch(std::string_view path) const;
    [[nodiscard]] http_client_request delete_(std::string_view path) const;
    [[nodiscard]] http_client_request head(std::string_view path) const;
    [[nodiscard]] http_client_request options(std::string_view path) const;
    [[nodiscard]] http_client_tunnel_request connect(std::string_view authority) const;
    [[nodiscard]] http_client_tunnel_request connect_udp(std::string_view path) const;
    [[nodiscard]] http_client_websocket_request websocket(std::string_view path) const;
    // Migrates existing authenticated HTTP/3 sessions only, without reconnect or
    // replay. Cancellation and the tighter of operation/connect timeout cover
    // handshake confirmation, CID availability and path validation together.
    [[nodiscard]] task<tl::expected<void, http_client_failure>> migrate(ip_address local_address, std::optional<port_number> port = std::nullopt) const;
    [[nodiscard]] http_client_stats stats() const;
    [[nodiscard]] std::vector<ip_endpoint> dns_snapshot() const;
    void update_dns(argument_list<ip_endpoint> addresses) const;
    [[nodiscard]] task<tl::expected<void, http_client_failure>> refresh_dns() const;
    // Non-destructive DNS resolution: resolves the client's dial host (or a
    // specified host) into a sorted, deduplicated IP address list without
    // retiring existing active connections or WebSockets.
    [[nodiscard]] task<tl::expected<std::vector<ip_address>, http_client_failure>> resolve_dns(operation_options options = {}) const;
    [[nodiscard]] task<tl::expected<std::vector<ip_address>, http_client_failure>> resolve_dns(std::string_view host, operation_options options = {}) const;
    [[nodiscard]] bool close_connection(std::uint64_t id) const;
    [[nodiscard]] std::optional<http_client_advertisement> next_advertisement() const;
#ifdef RUVIA_ENABLE_HTTP2
    [[nodiscard]] std::optional<http_client_push> next_push() const;
#endif
    [[nodiscard]] std::string_view host() const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::string_view host() const&& = delete;
    [[nodiscard]] port_number port() const;
    [[nodiscard]] http_scheme scheme() const;
    [[nodiscard]] http_origin_view origin() const& RUVIA_LIFETIMEBOUND;
    http_origin_view origin() const&& = delete;

private:
    friend class http_client_request;
    friend class http_client_tunnel_request;
    friend class http_client_websocket_request;
    friend class detail::http_client_registry;
    friend class detail::http_client_state;
    friend struct detail::http_executor_access;
    http_executor(detail::http_client_pool& pool, ::ruvia::capability_scope& scope) noexcept;
    http_executor(detail::http_client_pool& pool, ::ruvia::capability_scope& scope, operation_options options) noexcept;
    [[nodiscard]] http_executor bind_caller_scope(::ruvia::capability_scope& scope, const stop_token& host_stop) && noexcept;
    void expire_capability() noexcept;

    detail::http_client_pool* pool_{nullptr};
    std::shared_ptr<detail::http_client_pool> pool_owner_;
    operation_options options_;
    stop_token host_stop_token_;
    ::ruvia::capability_registration<&http_executor::expire_capability> registration_;
    const detail::http_client_registry* registry_{};
};

namespace detail {

template <typename derived_type>
class http_client_request_builder {
public:
    derived_type& set_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND {
        derived().before_edit();
        set_client_request_header(headers_, name, value);
        return derived();
    }
    derived_type&& set_header(std::string_view name, std::string_view value) && RUVIA_LIFETIMEBOUND {
        return std::move(set_header(name, value));
    }
    derived_type& basic_auth(std::string_view username, std::string_view password) & RUVIA_LIFETIMEBOUND {
        derived().before_edit();
        set_client_basic_auth_header(headers_, username, password);
        return derived();
    }
    derived_type&& basic_auth(std::string_view username, std::string_view password) && RUVIA_LIFETIMEBOUND {
        return std::move(basic_auth(username, password));
    }
    derived_type& bearer_auth(std::string_view token) & RUVIA_LIFETIMEBOUND {
        derived().before_edit();
        set_client_bearer_auth_header(headers_, token);
        return derived();
    }
    derived_type&& bearer_auth(std::string_view token) && RUVIA_LIFETIMEBOUND {
        return std::move(bearer_auth(token));
    }
    derived_type& cookie(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND {
        derived().before_edit();
        append_client_request_cookie(headers_, name, value);
        return derived();
    }
    derived_type&& cookie(std::string_view name, std::string_view value) && RUVIA_LIFETIMEBOUND {
        return std::move(cookie(name, value));
    }
    derived_type& append_header(std::string_view name, std::string_view value) & RUVIA_LIFETIMEBOUND {
        derived().before_edit();
        headers_.emplace_back(name, value);
        return derived();
    }
    derived_type&& append_header(std::string_view name, std::string_view value) && RUVIA_LIFETIMEBOUND {
        return std::move(append_header(name, value));
    }
    derived_type& append_headers(argument_list<http_header_view> fields) & RUVIA_LIFETIMEBOUND {
        derived().before_edit();
        append_client_request_headers(headers_, fields.span());
        return derived();
    }
    derived_type&& append_headers(argument_list<http_header_view> fields) && RUVIA_LIFETIMEBOUND {
        return std::move(append_headers(fields.span()));
    }
    // Replaces every per-request option, including the informational callback.
    derived_type& configure(http_client_request_options options) & RUVIA_LIFETIMEBOUND {
        derived().before_edit();
        configure_client_request_options(request_options_, derived().informational_slot(), std::move(options));
        return derived();
    }
    derived_type&& configure(http_client_request_options options) && RUVIA_LIFETIMEBOUND {
        return std::move(configure(std::move(options)));
    }

protected:
    explicit http_client_request_builder(const http_executor& client) noexcept :
        client_(client) {}
    http_client_request_builder(const http_client_request_builder&) = delete;
    http_client_request_builder& operator=(const http_client_request_builder&) = delete;
    http_client_request_builder(http_client_request_builder&&) noexcept = default;
    http_client_request_builder& operator=(http_client_request_builder&&) = delete;
    ~http_client_request_builder() = default;

    void before_edit() const noexcept {}
    [[nodiscard]] std::shared_ptr<http_client_informational_callback>* informational_slot() noexcept {
        return nullptr;
    }

    http_executor client_;
    std::vector<http_header> headers_;
    http_client_request_options request_options_;

private:
    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
};

}  // namespace detail

#define RUVIA_DETAIL_CLIENT_BUILDER_SETTER(owner_type, method_name, params, forward_args) \
    owner_type& method_name params& RUVIA_LIFETIMEBOUND;                                  \
    owner_type&& method_name params&& RUVIA_LIFETIMEBOUND {                               \
        return std::move(method_name forward_args);                                       \
    }

// Owns request inputs before any cold operation is returned. Setters keep the
// builder's value category, so chains on a temporary end in a terminal
// directly; a named builder is consumed with std::move(builder).send().
// Terminals: send() yields the response, upload() a streaming request body
// exchange, proxy_to() relays both directions, upgrade() an HTTP/1.1 Upgrade
// tunnel. Response bodies are one linear stream, not replayable.
class http_client_request final : public detail::http_client_request_builder<http_client_request> {
public:
    http_client_request(const http_client_request&) = delete;
    http_client_request& operator=(const http_client_request&) = delete;
    http_client_request(http_client_request&&) noexcept = default;
    http_client_request& operator=(http_client_request&&) = delete;
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_request, query, (std::string_view name, std::string_view value), (name, value))
    // Owns `bytes`; exact std::string rvalues move without copying.
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_request, body, (outbound_bytes bytes), (std::move(bytes)))
    // Per-hop redirect observation and control callback invoked on every
    // redirect hop (same-origin and cross-origin alike) before following it.
    // Returning false stops following and returns the redirect response.
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_request, on_redirect, (http_client_redirect_observer observer), (std::move(observer)))
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_request, on_redirect, (http_client_async_redirect_observer observer), (std::move(observer)))
    template <json_serializable value_type>
    http_client_request& json(const value_type& value) & RUVIA_LIFETIMEBOUND {
        std::string encoded = detail::serialize_json_value(value);
        set_header("Content-Type", "application/json");
        body_.swap(encoded);
        has_body_ = true;
        return *this;
    }
    template <json_serializable value_type>
    http_client_request&& json(const value_type& value) && RUVIA_LIFETIMEBOUND {
        return std::move(json(value));
    }
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_request, form, (outbound_bytes url_encoded), (std::move(url_encoded)))
    template <typename value_type>
        requires(!std::convertible_to<const value_type&, outbound_bytes> && form_serializable<value_type>)
    http_client_request& form(const value_type& value) & RUVIA_LIFETIMEBOUND {
        return form(outbound_bytes(detail::serialize_form_value(value)));
    }
    template <typename value_type>
        requires(!std::convertible_to<const value_type&, outbound_bytes> && form_serializable<value_type>)
    http_client_request&& form(const value_type& value) && RUVIA_LIFETIMEBOUND {
        return std::move(form(value));
    }
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_request, redirects, (std::size_t maximum), (maximum))
    [[nodiscard]] task<tl::expected<http_client_response, http_client_failure>> send() &&;
    [[nodiscard]] task<tl::expected<http_client_exchange, http_client_failure>> upload(http_client_upload_config config = {}) &&;
    // 使用本请求的方法、目标、字段和上传配置；只从 downstream 读取剩余正文，
    // 不自动复制请求头或请求 Trailer。并发转发最终响应（同 response.pipe_to）。
    // 下游 OPTIONS / TRACE 的 Max-Forwards 由网关管理；耗尽或非法时在本跳答复。
    // 共享调用方、请求宿主和下游的取消及最早时限。响应提前结束时停止剩余上传；
    // 返回前收回读取通道。提交前失败可另选响应，提交后失败中止下游。
    [[nodiscard]] task<tl::expected<void, http_client_failure>> proxy_to(stream_context& downstream, http_client_upload_config config = {}, operation_options operation = {}) &&;
    [[nodiscard]] task<tl::expected<void, http_client_failure>> proxy_to(request_stream& downstream, http_client_upload_config config = {}, operation_options operation = {}) &&;
    [[nodiscard]] task<tl::expected<http_client_tunnel_result, http_client_failure>> upgrade(http_client_tunnel_config config = {}) &&;

private:
    friend class http_executor;
    friend class detail::http_client_request_builder<http_client_request>;
    friend class detail::http_client_response_handoff;
    http_client_request(const http_executor& client, std::string_view method, std::string_view path);
    [[nodiscard]] std::shared_ptr<http_client_informational_callback>* informational_slot() noexcept {
        return &informational_callback_;
    }
    void require_upload(const http_client_upload_config& config) const;
    [[nodiscard]] task<tl::expected<void, http_client_failure>> proxy_to_destination(http_client_response::pipe_destination downstream, http_client_upload_config config, operation_options operation);
    static task<tl::expected<void, http_client_failure>> proxy_owned(http_client_request request, http_client_response::pipe_destination downstream, http_client_upload_config config, operation_options operation);
    static task<tl::expected<http_client_exchange, http_client_failure>> upload_owned(http_client_request request, http_client_upload_config config);
    static task<tl::expected<http_client_response, http_client_failure>> follow_redirects(http_client_request request, std::optional<http_client_response> initial_response, std::optional<operation_deadline> initial_deadline);
    std::string method_;
    std::string target_;
    std::string body_;
    std::size_t max_redirects_{5};
    // informational_ is moved out into informational_callback_, which every
    // redirect hop's exchange shares.
    std::shared_ptr<http_client_informational_callback> informational_callback_;
    http_client_redirect_observer redirect_observer_;
    http_client_async_redirect_observer async_redirect_observer_;
    bool has_body_{false};
};

// Built by http_executor::connect(authority) or connect_udp(path); consumed by
// open(), which yields the tunnel. Setters keep the value category like
// http_client_request.
class http_client_tunnel_request final : public detail::http_client_request_builder<http_client_tunnel_request> {
public:
    http_client_tunnel_request(const http_client_tunnel_request&) = delete;
    http_client_tunnel_request& operator=(const http_client_tunnel_request&) = delete;
    http_client_tunnel_request(http_client_tunnel_request&&) noexcept = default;
    http_client_tunnel_request& operator=(http_client_tunnel_request&&) = delete;
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_tunnel_request, protocol, (std::string_view value), (value))
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_tunnel_request, target, (std::string_view value), (value))
    [[nodiscard]] task<tl::expected<http_client_tunnel_result, http_client_failure>> open(http_client_tunnel_config config = {}) &&;

private:
    friend class http_executor;
    friend class detail::http_client_request_builder<http_client_tunnel_request>;
    http_client_tunnel_request(const http_executor& client, std::string_view authority, std::string_view target, bool udp);
    [[nodiscard]] std::shared_ptr<http_client_informational_callback>* informational_slot() noexcept {
        return &informational_callback_;
    }
    std::string authority_;
    std::string protocol_;
    std::string target_;
    std::shared_ptr<http_client_informational_callback> informational_callback_;
    bool udp_;
};

// 绑定一个 Ruvia event loop 的出站 origin 集合，可在所属 worker 动态更新。
// 构造不创建线程；send() 按需建连。
class http_client final {
public:
    http_client(worker_ref worker_value, const http_client_config& config, const http_client_worker_config& worker = {});
    http_client(worker_ref worker_value, argument_list<http_client_config> configs, const http_client_worker_config& worker = {});
    ~http_client();

    http_client(const http_client&) = delete;
    http_client& operator=(const http_client&) = delete;
    http_client(http_client&&) = delete;
    http_client& operator=(http_client&&) = delete;

    // Handles and operations borrow this client's open lifecycle. Starting one
    // from a temporary would immediately run the client destructor and begin
    // shutdown, so only lvalue clients may create them. Like ruvia::http(c),
    // a handle carries no operation options; derive them with with_options().
    // executor() selects the sole configuration, or alias "default" in a set.
    // 默认重定向仅可到达已注册 origin；请求策略可显式扩充集合。
    [[nodiscard]] http_executor executor() const& RUVIA_LIFETIMEBOUND;
    http_executor executor() const&& = delete;
    [[nodiscard]] http_executor executor(std::string_view alias) const& RUVIA_LIFETIMEBOUND;
    http_executor executor(std::string_view) const&& = delete;
    // Worker-local 发布；调用时拥有配置，await 在 blocking_pool 准备 TLS 后原子替换。
    // 无 TLS 文件准备时无需 blocking_pool；取消或准备失败不改变既有 alias。
    // 旧池取消并 join，最后一个旧句柄/冷操作释放后回收；其他 alias 不变。
    [[nodiscard]] task<void> upsert(const http_client_config& config, operation_options options = {}) &;
    [[nodiscard]] bool remove(std::string_view alias) &;

    // Idempotent and callable from any thread. It only requests immediate
    // shutdown; use shutdown() when the worker teardown must be awaited.
    void request_stop() & noexcept;
    // Cancels and joins client producers/send operations, then retires their
    // transport borrows on the bound loop. Response body consumers are owned by
    // the response, not this shutdown: finish/join them and destroy responses
    // on the owning worker before the worker_ref retires.
    [[nodiscard]] task<void> shutdown() &;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

private:
    std::shared_ptr<detail::http_client_state> state_;
};

// Every input is owned before connect() returns its cold operation, which
// consumes the builder; headers remain application fields, never handshake
// fields. Setters keep the value category like http_client_request.
class http_client_websocket_request final : public detail::http_client_request_builder<http_client_websocket_request> {
public:
    http_client_websocket_request(const http_client_websocket_request&) = delete;
    http_client_websocket_request& operator=(const http_client_websocket_request&) = delete;
    http_client_websocket_request(http_client_websocket_request&&) noexcept = default;
    http_client_websocket_request& operator=(http_client_websocket_request&&) = delete;
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_websocket_request, subprotocol, (std::string_view value), (value))
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_websocket_request, deflate, (websocket_client_deflate_offer offer), (offer))
    // Pong expiry runs only while receive can observe it; blocked writes retain
    // their independent liveness bound. An absent ping interval disables probing.
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_websocket_request, lifecycle, (websocket_lifecycle_options options), (options))
    // Applies to incoming messages and submitted application frames; zero is invalid.
    RUVIA_DETAIL_CLIENT_BUILDER_SETTER(http_client_websocket_request, max_message_bytes, (std::size_t limit), (limit))
    // HTTP read, connect and request deadlines and with_options() cancellation
    // bound opening only. The session uses lifecycle() and per-operation options.
    [[nodiscard]] task<tl::expected<websocket, http_client_failure>> connect() &&;

private:
    friend class http_executor;
    friend class detail::http_client_request_builder<http_client_websocket_request>;
    http_client_websocket_request(const http_executor& client, std::string_view path);
    void before_edit() const {
        require_worker();
    }
    [[nodiscard]] static task<tl::expected<websocket, http_client_failure>> connect_owned(http_client_websocket_request request);
    // Requires an active client on its worker.
    void require_worker() const;
    std::string path_;
    std::vector<std::string> subprotocols_;
    websocket_client_deflate_offer deflate_{};
    websocket_lifecycle_options lifecycle_{};
    std::size_t max_message_bytes_{default_max_websocket_message_bytes};
};

#undef RUVIA_DETAIL_CLIENT_BUILDER_SETTER

namespace detail {
[[nodiscard]] http_executor http_from_services(ruvia::const_worker_services services);
[[nodiscard]] http_executor http_from_services(ruvia::const_worker_services services, std::string_view alias);
}  // namespace detail

// Resolves a worker-local outbound HTTP executor from context, request_stream,
// web_worker_context, or worker_capability_runtime (matching ruvia::db and
// ruvia::redis).
template <typename host_type>
[[nodiscard]] http_executor http(const worker_services_access<host_type>& host) {
    return detail::http_from_services(host.worker_services());
}
template <typename host_type>
[[nodiscard]] http_executor http(const worker_services_access<host_type>& host, std::string_view alias) {
    return detail::http_from_services(host.worker_services(), alias);
}
template <typename host_type>
http_executor http(const worker_services_access<host_type>&&) = delete;
template <typename host_type>
http_executor http(const worker_services_access<host_type>&&, std::string_view) = delete;

}  // namespace ruvia
