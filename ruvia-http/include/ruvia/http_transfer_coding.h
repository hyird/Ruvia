#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/borrowed_text.h"
#include "ruvia/decode_step.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_protocol.h"

namespace ruvia {

// RFC 9112 section 7 transfer-parameter: `token BWS "=" BWS ( token / quoted-string )`.
// `part` is one OWS-trimmed segment as produced by http_all_parameters.
[[nodiscard]] bool is_valid_http_transfer_parameter(std::string_view part) noexcept;

// On success, coding borrows item. Outputs are unspecified on failure.
[[nodiscard]] bool http_parse_transfer_coding_syntax(borrowed_text item, std::string_view& coding, bool& has_parameters) noexcept;

enum class http_transfer_encoding_parse_status : std::uint8_t { ok,
    malformed,
    unsupported };

class http_non_chunked_transfer_encoding final {
public:
    [[nodiscard]] const http_content_codings& transfer_codings() const& noexcept RUVIA_LIFETIMEBOUND {
        return transfer_codings_;
    }
    const http_content_codings& transfer_codings() const&& = delete;

private:
    friend class http_transfer_encoding_value;

    explicit http_non_chunked_transfer_encoding(http_content_codings transfer_codings) :
        transfer_codings_(std::move(transfer_codings)) {}

    http_content_codings transfer_codings_;
};

class http_final_chunked_transfer_encoding final {
public:
    [[nodiscard]] const http_content_codings& transfer_codings() const& noexcept RUVIA_LIFETIMEBOUND {
        return transfer_codings_;
    }
    const http_content_codings& transfer_codings() const&& = delete;

private:
    friend class http_transfer_encoding_value;

    explicit http_final_chunked_transfer_encoding(http_content_codings transfer_codings) :
        transfer_codings_(std::move(transfer_codings)) {}

    http_content_codings transfer_codings_;
};

class http_transfer_encoding_value final {
public:
    http_transfer_encoding_value(const http_transfer_encoding_value&) = default;
    http_transfer_encoding_value(http_transfer_encoding_value&&) noexcept = default;
    http_transfer_encoding_value& operator=(const http_transfer_encoding_value&) = delete;
    http_transfer_encoding_value& operator=(http_transfer_encoding_value&&) = delete;

    [[nodiscard]] const http_non_chunked_transfer_encoding* non_chunked() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_non_chunked_transfer_encoding>(&value_);
    }
    const http_non_chunked_transfer_encoding* non_chunked() const&& = delete;

    [[nodiscard]] const http_final_chunked_transfer_encoding* final_chunked() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_final_chunked_transfer_encoding>(&value_);
    }
    const http_final_chunked_transfer_encoding* final_chunked() const&& = delete;

private:
    friend class http_transfer_encoding_state;

    using value_type = std::variant<http_non_chunked_transfer_encoding, http_final_chunked_transfer_encoding>;

    [[nodiscard]] static http_transfer_encoding_value make_non_chunked(http_content_codings transfer_codings) {
        return http_transfer_encoding_value(http_non_chunked_transfer_encoding(std::move(transfer_codings)));
    }

    [[nodiscard]] static http_transfer_encoding_value make_final_chunked(http_content_codings transfer_codings) {
        return http_transfer_encoding_value(http_final_chunked_transfer_encoding(std::move(transfer_codings)));
    }

    explicit http_transfer_encoding_value(http_non_chunked_transfer_encoding value) :
        value_(std::move(value)) {}

    explicit http_transfer_encoding_value(http_final_chunked_transfer_encoding value) :
        value_(std::move(value)) {}

    value_type value_;
};

static_assert(std::is_nothrow_move_constructible_v<http_transfer_encoding_value>);

// Field lines form one ordered recipient-side list. RFC 9110 section 5.6.1.2
// requires ignoring empty members, including on repeated field lines. Unknown
// codings are remembered while later items are still checked for malformed syntax.
// A non-final chunked layer is unsupported, not malformed: only requests
// require chunked to be final (RFC 9112 sections 6.1 and 6.3).
class http_transfer_encoding_state final {
public:
    [[nodiscard]] http_transfer_encoding_parse_status parse_field(std::string_view field_value);

    [[nodiscard]] const std::optional<http_transfer_encoding_value>& value() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    const std::optional<http_transfer_encoding_value>& value() const&& = delete;
    [[nodiscard]] bool unsupported() const noexcept {
        return unsupported_;
    }

private:
    std::optional<http_transfer_encoding_value> value_;
    bool saw_chunked_{false};
    bool unsupported_{false};
};

class http_codec_memory;

using http_transfer_coding_decode_failure = decode_failure<http_content_decode_error>;

// One decode() or finish_input() outcome: more input needed, decoded bytes in
// the caller's output storage, the end of every coding, or a data failure.
using http_transfer_coding_decode_result = decode_step<decode_need_input, decode_output, decode_complete, http_transfer_coding_decode_failure>;

// The sole transfer-decoding entry point for one or more codings. Copies the
// protocol-order sequence during construction and decodes it in reverse; every
// coding must satisfy is_http_transfer_coding(), else std::invalid_argument.
// Input is never retained and must not overlap the caller's scratch storage.
// Output views borrow that storage.
// Consume each view before reusing it. Keep the decoder at a stable address
// until destruction. Drain output with decode({}, scratch)
// before requesting more input; finish_input() commits framing EOF only after
// all input/output is drained. Each layer enforces decoded_limit independently.
// A body with no coded bytes on the wire completes as empty; otherwise each
// layer must receive coded bytes before framing EOF.
// Data errors are typed failures because incremental drivers must retain the
// exact wire consumption even when a layer fails. A finished or failed
// decoder repeats its terminal result without consuming input (the caller
// decides what bytes after a finished coding mean); only reset() starts
// another coded body. A codec fault throws and leaves the stack failed; any
// subsequent decode() or finish_input() reports invalid_content until reset().
class http_transfer_coding_stack_decoder final {
public:
    http_transfer_coding_stack_decoder(argument_list<http_content_coding> codings, protocol_byte_limit decoded_limit, http_codec_memory* memory = nullptr);
    ~http_transfer_coding_stack_decoder();
    http_transfer_coding_stack_decoder(const http_transfer_coding_stack_decoder&) = delete;
    http_transfer_coding_stack_decoder& operator=(const http_transfer_coding_stack_decoder&) = delete;
    http_transfer_coding_stack_decoder(http_transfer_coding_stack_decoder&&) = delete;
    http_transfer_coding_stack_decoder& operator=(http_transfer_coding_stack_decoder&&) = delete;
    [[nodiscard]] http_transfer_coding_decode_result decode(std::string_view input, std::span<char> output RUVIA_LIFETIMEBOUND) &;
    http_transfer_coding_decode_result decode(std::string_view, std::span<char>) && = delete;
    [[nodiscard]] http_transfer_coding_decode_result finish_input() & noexcept;
    http_transfer_coding_decode_result finish_input() && = delete;

    [[nodiscard]] codec_state state() const noexcept;
    // Starts a new coded body with the constructed codings and limit, keeping
    // the codec storage. Throws http_content_codec_error when a codec cannot
    // restart; the decoder is then unusable.
    void reset();

private:
    struct impl_type;
    std::unique_ptr<impl_type> impl_;
};

}  // namespace ruvia
