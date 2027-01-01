#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request_content_plan.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_uri.h"

namespace ruvia {

namespace detail {

enum class http1_client_initial_content_state : std::uint8_t {
    complete,
    pending,
    awaiting_continue,
};

struct http1_client_request_prepare_result_access;
struct http1_client_exchange_state_access;

}  // namespace detail

// Owning response-side facts for one HTTP/1 exchange (transferred to response parser).
class http1_client_exchange_state final {
public:
    http1_client_exchange_state(const http1_client_exchange_state&) = delete;
    http1_client_exchange_state& operator=(const http1_client_exchange_state&) = delete;
    http1_client_exchange_state(http1_client_exchange_state&&) noexcept = default;
    http1_client_exchange_state& operator=(http1_client_exchange_state&&) = delete;

private:
    friend struct detail::http1_client_request_prepare_result_access;
    friend struct detail::http1_client_exchange_state_access;

    http1_client_exchange_state(http_known_method method, http1_close_policy close_policy, detail::http1_client_initial_content_state content_state, std::string offered_upgrade_protocols, bool connect_udp, detail::http1_upgrade_request_fields upgrade_fields) noexcept :
        offered_upgrade_protocols_(std::move(offered_upgrade_protocols)),
        method_(method),
        close_policy_(close_policy),
        content_state_(content_state),
        connect_udp_(connect_udp),
        upgrade_fields_(upgrade_fields) {}

    std::string offered_upgrade_protocols_;
    http_known_method method_{http_known_method::unknown};
    http1_close_policy close_policy_{http1_close_policy::allow_reuse};
    detail::http1_client_initial_content_state content_state_{detail::http1_client_initial_content_state::complete};
    // A typed UDP proxy request has stricter switch and rejection rules
    // than a regular GET that happens to advertise Upgrade protocols.
    bool connect_udp_;
    detail::http1_upgrade_request_fields upgrade_fields_;
};

// Request-target form for non-CONNECT requests (RFC 9112 §3.2).
enum class http1_request_target_form : std::uint8_t {
    origin,
    absolute,
};

struct http1_client_request_wire_policy final {
    // CONNECT-UDP requires allow_reuse so the exchange can accept a 101.
    http1_close_policy close_policy_{http1_close_policy::allow_reuse};
    http1_request_target_form target_form_{http1_request_target_form::origin};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
};

enum class http1_client_request_prepare_error : std::uint8_t {
    invalid_method,
    invalid_target,
    invalid_connect_authority,
    unsupported_protocol,
    invalid_header,
    host_header_managed_by_writer,
    content_length_managed_by_writer,
    transfer_encoding_unsupported,
    trailer_requires_chunked_content,
    expect_header_managed_by_writer,
    invalid_connection,
    invalid_upgrade,
    upgrade_connection_option_required,
    te_connection_option_required,
    expectation_without_content,
    content_forbidden_for_method,
    options_content_type_required,
    header_too_large,
    invalid_close_policy,
    invalid_expectation,
    invalid_target_form,
};

[[nodiscard]] std::string_view http1_client_request_prepare_error_message(http1_client_request_prepare_error error) noexcept;

class http1_client_request_buffer_too_small final {
public:
    [[nodiscard]] constexpr std::size_t required_head_bytes() const noexcept {
        return required_head_bytes_;
    }

private:
    friend struct detail::http1_client_request_prepare_result_access;

    explicit constexpr http1_client_request_buffer_too_small(std::size_t required_head_bytes) noexcept :
        required_head_bytes_(required_head_bytes) {}

    std::size_t required_head_bytes_;
};

// Prepared HTTP/1.1 request: head() borrows head_buffer; content() borrows caller payload.
class prepared_http1_client_request final {
public:
    [[nodiscard]] constexpr std::string_view head() const& noexcept {
        return head_;
    }
    [[nodiscard]] constexpr std::string_view head() const&& = delete;

    [[nodiscard]] constexpr const http_request_content_plan& content() const& noexcept RUVIA_LIFETIMEBOUND {
        return content_;
    }
    [[nodiscard]] constexpr const http_request_content_plan& content() const&& = delete;

    [[nodiscard]] constexpr bool continue_gated() const noexcept {
        return continue_gated_;
    }

    [[nodiscard]] http1_client_exchange_state take_exchange_state() && noexcept {
        return std::move(exchange_state_);
    }

private:
    friend struct detail::http1_client_request_prepare_result_access;
    friend class http1_request_content_writer;

    prepared_http1_client_request(std::string_view head, http_request_content_plan content, bool continue_gated, bool has_etag, http1_client_exchange_state exchange_state) noexcept :
        head_(head),
        content_(content),
        exchange_state_(std::move(exchange_state)),
        continue_gated_(continue_gated),
        has_etag_(has_etag) {}

    std::string_view head_;
    http_request_content_plan content_;
    http1_client_exchange_state exchange_state_;
    bool continue_gated_;
    bool has_etag_;
};

using http1_client_request_prepare_result = std::variant<prepared_http1_client_request, http1_client_request_buffer_too_small, http1_client_request_prepare_error>;

// Validates and serializes one HTTP/1.1 request head into head_buffer before mutating it.
// Metadata may overlap head_buffer; borrowed content must not overlap written head bytes.
[[nodiscard]] http1_client_request_prepare_result prepare_http1_client_request(const http_origin_view& origin, const http_request_head_view& request, std::span<char> head_buffer RUVIA_LIFETIMEBOUND, http1_client_request_wire_policy policy = {});

enum class http1_request_content_write_error : std::uint8_t {
    awaiting_continue,
    stopped,
    write_pending,
    length_overflow,
    length_mismatch,
    invalid_trailer,
    trailers_require_chunked,
    output_too_small,
    header_too_large,
};

// Streaming HTTP/1.1 request body writer (precondition: prepared.content().streaming_content() != nullptr).
// Borrowed chunk payloads remain live until commit_chunk(); abort() on transport
// failure or an exchange_complete signal, not on every early final response.
class http1_request_content_writer final {
public:
    class chunk final {
    public:
        [[nodiscard]] constexpr std::string_view prefix() const& noexcept RUVIA_LIFETIMEBOUND {
            return std::string_view(prefix_.data(), prefix_size_);
        }
        std::string_view prefix() const&& = delete;

        [[nodiscard]] constexpr std::span<const char> payload() const noexcept {
            return payload_;
        }
        [[nodiscard]] constexpr std::string_view suffix() const noexcept {
            return suffix_;
        }

    private:
        friend class http1_request_content_writer;
        chunk() noexcept = default;

        std::array<char, 2 * sizeof(std::size_t) + 2> prefix_{};
        std::size_t prefix_size_{0};
        std::span<const char> payload_{};
        std::string_view suffix_{};
    };
    explicit http1_request_content_writer(const prepared_http1_client_request& prepared) noexcept;
    void release_content() noexcept;
    void abort() noexcept;
    [[nodiscard]] tl::expected<chunk, http1_request_content_write_error> plan_chunk(std::span<const char> payload RUVIA_LIFETIMEBOUND) noexcept;
    template <detail::temporary_owning_contiguous_range<char> payload_type>
    tl::expected<chunk, http1_request_content_write_error> plan_chunk(payload_type&&) noexcept = delete;
    tl::expected<chunk, http1_request_content_write_error> plan_chunk(std::initializer_list<char>) noexcept = delete;
    void commit_chunk();
    // Plans final chunk/trailers into buffer (trailers may borrow buffer); call commit_finish() after send.
    [[nodiscard]] tl::expected<std::string_view, http1_request_content_write_error> plan_finish(std::span<char> buffer RUVIA_LIFETIMEBOUND, argument_list<http_header_view> trailers = {}) noexcept;
    void commit_finish();
    [[nodiscard]] bool finished() const noexcept {
        return phase_ == phase::finished;
    }
    [[nodiscard]] std::uint64_t committed_payload_bytes() const noexcept {
        return committed_;
    }

private:
    enum class phase : std::uint8_t {
        awaiting_continue,
        ready,
        writing_chunk,
        finishing,
        finished,
        stopped,
    };

    std::optional<std::uint64_t> length_;
    std::uint64_t committed_{0};
    std::size_t pending_{0};
    phase phase_{phase::stopped};
    bool sent_etag_;
};

}  // namespace ruvia
