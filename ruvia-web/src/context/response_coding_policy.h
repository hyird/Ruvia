#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <variant>

#include "realtime/websocket_deflate_codecs.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_error.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_server.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

class http_content_codecs;

// RAII lease for a pooled encoder from http_content_codecs. Destruction (or
// explicit recycle()) returns the encoder only when it is cleanly in fresh or
// finished state; half-used streaming encoders (such as from coroutine
// cancellation or unwinding) and failed encoders are destroyed. discard()
// explicitly destroys an encoder without returning it to the pool.
class http_content_encoder_lease final {
public:
    http_content_encoder_lease(const http_content_encoder_lease&) = delete;
    http_content_encoder_lease& operator=(const http_content_encoder_lease&) = delete;
    http_content_encoder_lease(http_content_encoder_lease&& other) noexcept :
        codecs_(std::exchange(other.codecs_, nullptr)),
        encoder_(std::move(other.encoder_)) {}
    http_content_encoder_lease& operator=(http_content_encoder_lease&&) = delete;
    ~http_content_encoder_lease() {
        recycle();
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return encoder_ != nullptr;
    }

    [[nodiscard]] http_content_encoder& encoder() & noexcept RUVIA_LIFETIMEBOUND {
        return *encoder_;
    }
    http_content_encoder& encoder() && = delete;

    void recycle() noexcept;
    void discard() noexcept;

private:
    friend class http_content_codecs;

    http_content_encoder_lease(http_content_codecs& codecs, std::unique_ptr<http_content_encoder> encoder) noexcept :
        codecs_(&codecs),
        encoder_(std::move(encoder)) {}

    http_content_codecs* codecs_{nullptr};
    std::unique_ptr<http_content_encoder> encoder_;
};

// Reusable single-threaded content encoder pool, for buffered and streaming
// responses alike. Native streams with in-place state reset (gzip, deflate,
// zstd) are pooled; Brotli (no native reset) and identity (stateless) leases
// are created on demand and released on destruction. Not thread-safe.
class http_content_codecs final {
public:
    explicit http_content_codecs(http_content_encoder_options options = {});
    ~http_content_codecs();
    http_content_codecs(const http_content_codecs&) = delete;
    http_content_codecs& operator=(const http_content_codecs&) = delete;
    http_content_codecs(http_content_codecs&&) = delete;
    http_content_codecs& operator=(http_content_codecs&&) = delete;

    [[nodiscard]] http_content_encoder_lease acquire_encoder(http_content_coding coding) & RUVIA_LIFETIMEBOUND;
    http_content_encoder_lease acquire_encoder(http_content_coding) && = delete;

private:
    friend class http_content_encoder_lease;

    static constexpr std::size_t max_pooled_encoders = 8;

    struct encoder_pool_type final {
        std::array<std::unique_ptr<http_content_encoder>, max_pooled_encoders> free_{};
        std::size_t count_{0};
    };

    [[nodiscard]] encoder_pool_type* pool(http_content_coding coding);
    void release_encoder(std::unique_ptr<http_content_encoder> encoder) noexcept;

    http_content_encoder_options options_{};
    encoder_pool_type gzip_;
    encoder_pool_type deflate_;
    encoder_pool_type zstd_;
};

inline void http_content_encoder_lease::recycle() noexcept {
    if (encoder_ != nullptr) {
        auto* const codecs = std::exchange(codecs_, nullptr);
        codecs->release_encoder(std::move(encoder_));
    }
}

inline void http_content_encoder_lease::discard() noexcept {
    codecs_ = nullptr;
    encoder_.reset();
}

class worker_codecs final {
public:
    worker_codecs() noexcept = default;
    worker_codecs(const worker_codecs&) = delete;
    worker_codecs& operator=(const worker_codecs&) = delete;

    [[nodiscard]] http_content_encoder_lease acquire_encoder(http_content_coding coding) & RUVIA_LIFETIMEBOUND {
        return content_codecs_.acquire_encoder(coding);
    }
    http_content_encoder_lease acquire_encoder(http_content_coding) && = delete;

    [[nodiscard]] websocket_deflate_codecs& websocket_deflate() & noexcept RUVIA_LIFETIMEBOUND {
        return websocket_deflate_;
    }
    websocket_deflate_codecs& websocket_deflate() && = delete;

private:
    http_content_codecs content_codecs_;
    websocket_deflate_codecs websocket_deflate_;
};

// Runtime capability is deliberately separate from Accept-Encoding
// negotiation. A precompressed file sidecar can satisfy a selected coding
// without this process owning an incremental encoder.
enum class http_response_coding_availability : std::uint8_t {
    identity_only,
    identity_and_compression,
};

// Static-file representations remain owned by the static response path.
enum class http_response_compression_source : std::uint8_t {
    buffered,
    stream,
};

enum class http_response_compression_decision : std::uint8_t {
    fixed_representation,
    negotiated_identity,
    encode,
};

// Compression policy and encoder execution are separate outcomes. A response
// may intentionally remain identity (body too small while identity is
// acceptable, no-transform, integrity digest fields, an incompressible media
// type, or an unsupported runtime capability), or the encoder may actually
// fail. Those cases have different meanings when the client has forbidden
// identity and must not collapse back to a bool.
enum class http_response_compression_status : std::uint8_t {
    compressed,
    not_applicable,
    unavailable,
    failed,
};

// The 406 every coding-policy path answers when the client accepts none of the
// codings a response can be sent with.
[[nodiscard]] constexpr http_error_view http_not_acceptable_coding_error() noexcept {
    return {.status_ = http_status::not_acceptable, .code_ = "not_acceptable", .message_ = "no acceptable response content coding"};
}

// Return true when the response cannot satisfy the client's coding policy:
// the negotiation failed, a framework-selected coding fell back to forbidden
// identity, or a handler supplied a pre-encoded representation the client
// excluded. Bodyless statuses are representation-free and therefore never
// need a content-coding fallback.
[[nodiscard]] bool http_response_coding_fallback_forbidden(const http_response_coding_selection& selection, http_known_method request_method, const http_response& response, const http_request* request = nullptr);

// Outcome of the synchronous compression phase for an in-memory body. An
// eligible body above sync_bytes_ on a worker with a blocking pool is left as
// identity and flagged for offload; every other outcome is final here.
struct http_buffered_compression_step final {
    http_response_compression_status status_;
    bool offload_;
};

// Applies the buffered compression policy without suspending: eligibility,
// size bounds, and encoding up to sync_bytes_. sync_bytes_ is the inline
// ceiling: a larger body is flagged for offload when `offload_available`, and
// otherwise stays identity (not_applicable). Only an offload result requires
// compress_response_offloaded(), so identity and ineligible responses never
// create a coroutine frame. The inline encoder is the worker's reusable one:
// its state stays in worker and only the encoded body comes from the
// response's resource.
[[nodiscard]] http_buffered_compression_step apply_response_compression(const http_response_coding_selection& selection, http_known_method request_method, http_response& response, const compression_config& options, worker_codecs& codecs, bool offload_available);

// Encodes the body flagged by apply_response_compression() on the worker's
// bounded blocking pool with a codec of its own, since worker codecs never leave the
// worker. Rejection by the pool is an intentional identity fallback;
// encoder/commit failures remain typed failures so a client that forbids
// identity receives a terminal error.
[[nodiscard]] task<http_response_compression_status> compress_response_offloaded(http_response_coding_selection selection, http_response& response, const worker_ref& worker_value, stop_token stop_token_value = {});

// The single decimal Content-Length a handler declared, or nullopt.
[[nodiscard]] std::optional<std::uint64_t> declared_content_length(const http_response& response) noexcept;

// The size rule for a body of `declared` bytes, shared by buffered bodies,
// HEAD metadata and streams whose head declares a length: below min_bytes_
// (or empty) stays identity unless identity is refused, and above max_bytes_
// always stays identity.
[[nodiscard]] bool declared_length_permits_encoding(const http_response_coding_selection& selection, const compression_config& options, std::uint64_t declared) noexcept;

// Response compression policy. Fixed representations do not vary by coding,
// except an application-encoded body, whose 200-or-406 outcome does; eligible
// representations are annotated before deciding between identity and an
// encoder. Encoder availability never changes Accept-Encoding parsing.
[[nodiscard]] http_response_compression_decision prepare_response_compression(const http_response_coding_selection& selection, http_known_method request_method, http_response& response, http_response_compression_source source_value, http_response_coding_availability availability);

class http_response_coding_policy_disabled final {};

// The response lifecycle has a state that is different from HTTP negotiation
// failure: after a generated terminal error, coding application is deliberately
// disabled. That state stays distinct from the negotiation result, so "406
// negotiation" and "do not transform this error again" are never conflated.
class http_response_coding_policy final {
public:
    [[nodiscard]] static constexpr http_response_coding_policy disabled() noexcept {
        return http_response_coding_policy(http_response_coding_policy_disabled{});
    }

    // A failed negotiation stays alive in the selection until a buffered
    // handler has produced its response status: a 204/304 has no response
    // content, so rejecting it before dispatch would turn a representation-free
    // response into a false 406. The selection's identity coding is then only
    // a placeholder that never becomes a silent identity fallback for a
    // response that actually has a body.
    [[nodiscard]] static constexpr http_response_coding_policy selected(http_response_coding_selection selection) noexcept {
        return http_response_coding_policy(selection);
    }

    [[nodiscard]] constexpr const http_response_coding_selection* selection() const& noexcept {
        return std::get_if<http_response_coding_selection>(&value_);
    }
    const http_response_coding_selection* selection() const&& = delete;

private:
    explicit constexpr http_response_coding_policy(http_response_coding_policy_disabled disabled) noexcept :
        value_(disabled) {}

    explicit constexpr http_response_coding_policy(http_response_coding_selection selection) noexcept :
        value_(selection) {}

    using value_type = std::variant<http_response_coding_selection, http_response_coding_policy_disabled>;
    value_type value_;
};

// A selected non-identity coding is only a promise until the response policy
// actually installs Content-Encoding. In particular, no-transform,
// incompressible media, or an existing file body can leave the response as
// identity. If the client explicitly excluded identity, that policy fallback
// is a 406 outcome; an encoder failure is surfaced separately as a 500.
[[nodiscard]] bool http_response_needs_not_acceptable(const http_response_coding_policy& policy, const http_request& request, const http_response& response);

[[nodiscard]] std::optional<http_error_view> http_buffered_response_preparation_error(const http_response_coding_policy& policy, const http_request& request, const http_response& response, http_response_compression_status compression);

enum class buffered_response_recovery_action : std::uint8_t { ready,
    respond_error,
    prepare_terminal };

struct buffered_response_recovery_step final {
    buffered_response_recovery_action action_{buffered_response_recovery_action::ready};
    std::optional<http_error_view> error_;
};

// A secondary failure preserves the error handler's representation and
// disables coding instead of invoking it again. An error response (4xx/5xx)
// goes straight to that terminal path: it is not a representation of the
// target resource (RFC 9110 15.5.7), so the server may disregard
// Accept-Encoding for it (RFC 9110 12.4.1). Replacing it with a 406 would
// disguise the original failure and run the error handler a second time.
class buffered_response_recovery final {
public:
    [[nodiscard]] bool recovered() const noexcept {
        return stage_ != stage::application;
    }

    [[nodiscard]] buffered_response_recovery_step advance(http_response_coding_policy& policy, const http_request& request, const http_response& response, http_response_compression_status compression);

private:
    enum class stage : std::uint8_t { application,
        negotiated_error,
        terminal };
    stage stage_{stage::application};
};

struct prepared_application_response final {
    http_buffered_response_write_plan write_plan_;
    bool recovered_;
};

}  // namespace ruvia::detail
