#include "ruvia/http1_chunked_body.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "http_field_text.h"
#include "http_field_validation.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace ruvia {

namespace {

struct http_chunk_size_line final {
    std::size_t size_{0};
    // Line bytes beyond the shortest hex spelling of size_: leading zeros and
    // chunk-ext. A decoder charges them to a per-message framing budget.
    std::size_t overhead_bytes_{0};
};

bool is_valid_http_chunk_extension(std::string_view value) noexcept {
    if (value.empty()) {
        return true;
    }

    std::size_t cursor_value = 0;
    const auto skip_bws = [&value, &cursor_value]() noexcept {
        while (cursor_value < value.size() && is_http_ows_char(value[cursor_value])) {
            ++cursor_value;
        }
    };
    const auto parse_token = [&value, &cursor_value]() noexcept {
        const auto begin = cursor_value;
        while (cursor_value < value.size() && is_http_token_char(static_cast<unsigned char>(value[cursor_value]))) {
            ++cursor_value;
        }
        return cursor_value != begin;
    };

    while (cursor_value < value.size()) {
        skip_bws();
        if (cursor_value == value.size()) {
            // Reached end-of-line after consuming whitespace with no ";": the
            // chunk-ext grammar (RFC 9112 7.1) permits BWS only before ";"/"=",
            // never as trailing space before CRLF. Accepting "5 " is a
            // request-smuggling differential of the same class as the leading-OWS
            // case that parse_http_chunk_size_line already rejects.
            return false;
        }
        if (value[cursor_value] != ';') {
            return false;
        }
        ++cursor_value;
        skip_bws();
        if (!parse_token()) {
            return false;
        }
        const auto after_name = cursor_value;
        skip_bws();
        if (cursor_value == value.size()) {
            // Bare ext-name at end-of-line: valid only with no trailing BWS
            // between the name and the CRLF (RFC 9112 7.1).
            return cursor_value == after_name;
        }
        if (value[cursor_value] == ';') {
            continue;
        }
        if (value[cursor_value] != '=') {
            return false;
        }
        ++cursor_value;
        skip_bws();
        if (cursor_value == value.size()) {
            return false;
        }
        if (value[cursor_value] == '"') {
            const auto quoted_size = http_quoted_string_size(value.substr(cursor_value));
            if (quoted_size == 0) {
                return false;
            }
            cursor_value += quoted_size;
        } else if (!parse_token()) {
            return false;
        }
        const auto before_trailing_bws = cursor_value;
        skip_bws();
        if (cursor_value == value.size()) {
            // End-of-line after a chunk-ext value is valid only if it lands
            // exactly on the value; whitespace between the value and CRLF is
            // rejected for the same reason as trailing space after the size.
            return cursor_value == before_trailing_bws;
        }
        if (value[cursor_value] != ';') {
            return false;
        }
    }
    return true;
}

// Parses `chunk-size [ chunk-ext ]` (RFC 9112 7.1) without its CRLF; nullopt on
// any malformed or overflowing line.
std::optional<http_chunk_size_line> parse_http_chunk_size_line(std::string_view value) noexcept {
    // RFC 9112: chunk-size starts at the first byte of the line. Leading OWS
    // before the size is a known request-smuggling vector and is rejected,
    // matching picohttpparser/llhttp strict parsing.
    std::size_t cursor_value = 0;
    std::size_t leading_zero_digits = 0;
    std::size_t parsed_value = 0;
    constexpr auto max_before_shift = (std::numeric_limits<std::size_t>::max)() >> 4U;
    while (cursor_value < value.size()) {
        const int nibble = decode_hex_nibble(value[cursor_value]);
        if (nibble < 0) {
            break;
        }
        if (parsed_value > max_before_shift) {
            return std::nullopt;
        }
        if (parsed_value == 0 && nibble == 0) {
            ++leading_zero_digits;
        }
        parsed_value = (parsed_value << 4U) | static_cast<std::size_t>(nibble);
        ++cursor_value;
    }
    if (cursor_value == 0 || !is_valid_http_chunk_extension(value.substr(cursor_value))) {
        return std::nullopt;
    }

    // The shortest spelling of a size drops its leading zeros but keeps one
    // digit for a zero size.
    const auto significant_digits = (std::max<std::size_t>)(cursor_value - leading_zero_digits, 1);
    return http_chunk_size_line{.size_ = parsed_value, .overhead_bytes_ = value.size() - significant_digits};
}

// The HTTP/1 received trailer-block field parser. `block` holds the field
// lines between the last chunk and the empty line that ends the trailer
// section. Values are exposed with field-line OWS trimmed.
// `obs_fold` decides whether a line starting with OWS continues the previous
// field (RFC 9112 section 5.2). Rejected, such a line is malformed. Accepted,
// the field is validated and charged as its HTTP unfolding (each obs-fold and
// adjacent OWS is one SP), and the visitor receives the received value span
// with its folds in place. Every field is charged to the section budget;
// syntax errors and the budget fail the whole section. The visitor receives
// views borrowing `block`.
template <typename visitor_type>
[[nodiscard]] tl::expected<void, http1_chunk_decode_error> visit_http1_trailer_block(std::string_view block, http1_trailer_obs_fold obs_fold, visitor_type&& visitor) {
    auto budget = http_trailer_section_budget();
    const auto line_at = [block](std::size_t begin, std::size_t end) noexcept {
        return end == std::string_view::npos ? block.substr(begin) : block.substr(begin, end - begin);
    };
    std::size_t cursor_value = 0;
    while (cursor_value < block.size()) {
        auto line_end = block.find("\r\n", cursor_value);
        const auto line = line_at(cursor_value, line_end);
        // Finding the separator also proves that the complete name is a token.
        const auto colon = http_token_prefix_size(line);
        if (colon == 0 || colon == line.size() || line[colon] != ':') {
            return tl::unexpected(http1_chunk_decode_error::invalid_framing);
        }
        const auto name = line.substr(0, colon);
        // The unfolded value spans the first to the last non-empty piece, each
        // fold between them counting as one SP.
        auto piece = http_trim_ows(line.substr(colon + 1));
        auto value = piece;
        std::size_t value_bytes = 0;
        std::size_t pending_separators = 0;
        for (;;) {
            if (!is_valid_http_field_value_bytes(piece)) {
                return tl::unexpected(http1_chunk_decode_error::invalid_framing);
            }
            if (!piece.empty()) {
                if (value_bytes == 0) {
                    value = piece;
                } else {
                    value_bytes += pending_separators;
                    value = std::string_view(value.data(), static_cast<std::size_t>(piece.data() - value.data()) + piece.size());
                }
                value_bytes += piece.size();
                pending_separators = 0;
            }
            if (obs_fold == http1_trailer_obs_fold::reject || line_end == std::string_view::npos || line_end + 2 >= block.size() || !is_http_ows_char(block[line_end + 2])) {
                break;
            }
            ++pending_separators;
            const auto piece_begin = line_end + 2;
            line_end = block.find("\r\n", piece_begin);
            piece = http_trim_ows(line_at(piece_begin, line_end));
        }
        if (!budget.add_field(name.size(), value_bytes)) {
            return tl::unexpected(http1_chunk_decode_error::framing_limit_exceeded);
        }
        visitor(name, value, value_bytes);
        if (line_end == std::string_view::npos) {
            break;
        }
        cursor_value = line_end + 2;
    }
    return {};
}

enum class chunk_delimiter_status : std::uint8_t {
    incomplete,
    consumed,
    invalid,
};

[[nodiscard]] chunk_delimiter_status consume_chunk_delimiter(std::string_view available, std::size_t& cursor) noexcept {
    constexpr std::string_view crlf = "\r\n";
    const auto prefix = available.substr(cursor, crlf.size());
    if (!crlf.starts_with(prefix)) {
        return chunk_delimiter_status::invalid;
    }
    if (prefix.size() != crlf.size()) {
        return chunk_delimiter_status::incomplete;
    }
    cursor += crlf.size();
    return chunk_delimiter_status::consumed;
}

void clear_chunk_trailer_block(http_field_block& trailers) noexcept {
    if (trailers.heap_bytes() > http_retained_string_bytes) {
        (void)std::exchange(trailers, {});
    } else {
        trailers.clear();
    }
}

[[nodiscard]] tl::expected<void, http1_chunk_decode_error> publish_chunk_trailer_block(std::string_view trailers, http1_trailer_obs_fold obs_fold, http1_trailer_message trailer_message, http_field_block& out) {
    // Received fields that were not permitted as trailers are discarded, never
    // merged (RFC 9112 section 7.1.2), so framing validity depends only on
    // field syntax and the section budget.
    const auto discarded = [trailer_message](std::string_view name) noexcept {
        return trailer_message == http1_trailer_message::request ? is_forbidden_http_request_trailer_field_name(name) : is_forbidden_http_response_trailer_field_name(name);
    };
    std::string unfolded;
    const auto publish = [&out, &discarded, &unfolded](std::string_view name, std::string_view value, std::size_t unfolded_size) {
        if (discarded(name)) {
            return;
        }
        // RFC 9112 section 5.2: each accepted obs-fold becomes SP before the
        // value is interpreted.
        if (value.size() != unfolded_size) {
            detail::copy_unfolded_field_lines(value, value.find('\r'), detail::field_line_folding_policy::http, unfolded);
            value = unfolded;
        }
        out.append_lowercase(name, value);
    };
    try {
        return visit_http1_trailer_block(trailers, obs_fold, publish);
    } catch (...) {
        clear_chunk_trailer_block(out);
        throw;
    }
}

template <typename progress_type, typename state_variant_type>
[[nodiscard]] detail::http1_chunk_cursor::pull_step pull_chunk_framing(
    std::string_view available,
    std::size_t& cursor,
    const protocol_byte_limit& body_limit,
    http1_trailer_obs_fold obs_fold,
    http1_trailer_message trailer_message,
    state_variant_type& state,
    std::size_t& size_line_search_offset,
    std::size_t& trailer_search_offset,
    std::size_t& remaining,
    std::size_t& decoded_bytes,
    std::size_t& framing_overhead_bytes,
    http_field_block& trailers) {
    if (const auto* error = std::get_if<http1_chunk_decode_error>(&state)) {
        return *error;
    }
    const auto fail = [&](http1_chunk_decode_error error) noexcept -> detail::http1_chunk_cursor::pull_step {
        state = error;
        clear_chunk_trailer_block(trailers);
        return error;
    };
    // Keep framing progress local across delimiter -> zero-chunk -> trailers
    // until we can commit a non-throwing outcome; an exception while owning
    // trailers leaves state ready to retry from the entry cursor.
    auto phase = std::get<progress_type>(state);
    for (;;) {
        switch (phase) {
            case progress_type::size_line: {
                // Every LF must end a CRLF (RFC 9112 section 7.1), so a bare LF is
                // rejected as soon as it arrives instead of waiting for a CRLF.
                const auto line = available.substr(cursor, max_http_header_bytes);
                const auto line_feed = line.find('\n', size_line_search_offset);
                if (line_feed == std::string_view::npos) {
                    const auto line_bytes = line.size();
                    if (line_bytes >= max_http_header_bytes) {
                        return fail(http1_chunk_decode_error::framing_limit_exceeded);
                    }
                    size_line_search_offset = line_bytes;
                    state = progress_type::size_line;
                    return decode_need_input{};
                }
                if (line_feed == 0 || line[line_feed - 1] != '\r') {
                    return fail(http1_chunk_decode_error::invalid_framing);
                }
                const auto line_end = line_feed - 1;
                const auto size_line = parse_http_chunk_size_line(line.substr(0, line_end));
                if (!size_line) {
                    return fail(http1_chunk_decode_error::invalid_framing);
                }
                // RFC 9112 section 7.1.1: a recipient ought to limit the total
                // chunk-ext length of a message; leading zeros cost the same scan.
                if (max_http_header_bytes - framing_overhead_bytes < size_line->overhead_bytes_) {
                    return fail(http1_chunk_decode_error::framing_limit_exceeded);
                }
                cursor += line_end + 2;
                if (size_line->size_ == 0) {
                    phase = progress_type::trailers;
                    break;
                }
                if (body_limit.addition_exceeds(decoded_bytes, size_line->size_)) {
                    return fail(http1_chunk_decode_error::body_limit_exceeded);
                }
                size_line_search_offset = 0;
                framing_overhead_bytes += size_line->overhead_bytes_;
                decoded_bytes += size_line->size_;
                remaining = size_line->size_;
                phase = progress_type::body;
                state = phase;
                [[fallthrough]];
            }
            case progress_type::body: {
                const auto bytes_value = (std::min)(remaining, available.size() - cursor);
                if (bytes_value == 0) {
                    return decode_need_input{};
                }
                return decode_output(available.substr(cursor, bytes_value));
            }
            case progress_type::delimiter:
                switch (consume_chunk_delimiter(available, cursor)) {
                    case chunk_delimiter_status::incomplete:
                        return decode_need_input{};
                    case chunk_delimiter_status::invalid:
                        return fail(http1_chunk_decode_error::invalid_framing);
                    case chunk_delimiter_status::consumed:
                        phase = progress_type::size_line;
                        break;
                }
                break;
            case progress_type::trailers: {
                const auto trailer_window = available.substr(cursor, max_http_header_bytes);
                if (trailer_window.starts_with("\r\n")) {
                    cursor += 2;
                    state = progress_type::complete;
                    return &trailers;
                }
                // Scan only bytes not examined by an earlier call. Each LF must be
                // preceded by CR; an LF directly after a CRLF ends the section.
                auto trailer_end = std::string_view::npos;
                for (auto line_feed = trailer_window.find('\n', trailer_search_offset); line_feed != std::string_view::npos; line_feed = trailer_window.find('\n', line_feed + 1)) {
                    if (line_feed == 0 || trailer_window[line_feed - 1] != '\r') {
                        return fail(http1_chunk_decode_error::invalid_framing);
                    }
                    if (line_feed >= 3 && trailer_window[line_feed - 2] == '\n') {
                        trailer_end = line_feed - 3;
                        break;
                    }
                }
                if (trailer_end == std::string_view::npos) {
                    if (trailer_window.size() >= max_http_header_bytes) {
                        return fail(http1_chunk_decode_error::framing_limit_exceeded);
                    }
                    trailer_search_offset = trailer_window.size();
                    state = progress_type::trailers;
                    return decode_need_input{};
                }
                if (const auto published = publish_chunk_trailer_block(trailer_window.substr(0, trailer_end), obs_fold, trailer_message, trailers); !published) {
                    return fail(published.error());
                }
                cursor += trailer_end + 4;
                state = progress_type::complete;
                return &trailers;
            }
            case progress_type::complete:
                clear_chunk_trailer_block(trailers);
                return &trailers;
        }
    }
}

template <typename progress_type, typename state_variant_type>
[[nodiscard]] std::optional<http1_chunk_decode_error> commit_chunk_payload_bytes(
    std::string_view available,
    std::size_t& cursor,
    std::size_t consumed_payload_bytes,
    state_variant_type& state,
    std::size_t& remaining,
    http_field_block& trailers) noexcept {
    remaining -= consumed_payload_bytes;
    cursor += consumed_payload_bytes;
    if (remaining == 0) {
        state = progress_type::delimiter;
        // Consume a complete trailing delimiter alongside the final chunk bytes.
        const auto delimiter = consume_chunk_delimiter(available, cursor);
        if (delimiter == chunk_delimiter_status::invalid) {
            state = http1_chunk_decode_error::invalid_framing;
            clear_chunk_trailer_block(trailers);
            return http1_chunk_decode_error::invalid_framing;
        }
        if (delimiter == chunk_delimiter_status::consumed) {
            state = progress_type::size_line;
        }
    }
    return std::nullopt;
}

}  // namespace

namespace detail {

http1_chunk_cursor::http1_chunk_cursor(http1_chunked_body_decoder_options config) noexcept :
    body_limit_(config.body_limit_),
    obs_fold_(config.obs_fold_),
    trailer_message_(config.trailer_message_) {}

http1_chunk_cursor::~http1_chunk_cursor() = default;

std::size_t http1_chunk_cursor::begin_step(std::string_view available) {
    if (available.size() < unreported_bytes_) {
        throw std::invalid_argument("HTTP/1 body decoder retry requires the original input");
    }
    return std::exchange(unreported_bytes_, 0);
}

http1_chunk_cursor::pull_step http1_chunk_cursor::pull(std::string_view available, std::size_t& cursor) & {
    const auto entry_cursor = cursor;
    try {
        return pull_chunk_framing<progress>(available, cursor, body_limit_, obs_fold_, trailer_message_, state_, size_line_search_offset_, trailer_search_offset_, remaining_, decoded_bytes_, framing_overhead_bytes_, trailers_);
    } catch (...) {
        unreported_bytes_ = entry_cursor;
        throw;
    }
}

std::optional<http1_chunk_decode_error> http1_chunk_cursor::commit_payload(std::string_view available, std::size_t& cursor, std::size_t consumed_payload_bytes) noexcept {
    return commit_chunk_payload_bytes<progress>(available, cursor, consumed_payload_bytes, state_, remaining_, trailers_);
}

http_field_block http1_chunk_cursor::extract_trailers() & noexcept {
    return std::exchange(trailers_, {});
}

void http1_chunk_cursor::retire_trailers() noexcept {
    clear_chunk_trailer_block(trailers_);
}

void http1_chunk_cursor::reset() noexcept {
    state_ = progress::size_line;
    size_line_search_offset_ = 0;
    trailer_search_offset_ = 0;
    remaining_ = 0;
    decoded_bytes_ = 0;
    framing_overhead_bytes_ = 0;
    unreported_bytes_ = 0;
    clear_chunk_trailer_block(trailers_);
}

}  // namespace detail

http1_chunked_body_decoder::http1_chunked_body_decoder(http1_chunked_body_decoder_options config) noexcept :
    body_limit_(config.body_limit_),
    obs_fold_(config.obs_fold_),
    trailer_message_(config.trailer_message_) {}

http1_chunked_body_decoder::~http1_chunked_body_decoder() = default;
http1_chunked_body_decoder::http1_chunked_body_decoder(http1_chunked_body_decoder&&) noexcept = default;
http1_chunked_body_decoder& http1_chunked_body_decoder::operator=(http1_chunked_body_decoder&&) noexcept = default;

codec_state http1_chunked_body_decoder::state() const noexcept {
    if (const auto* phase = std::get_if<progress>(&state_)) {
        return *phase == progress::complete ? codec_state::finished : codec_state::active;
    }
    return codec_state::failed;
}

http_field_block http1_chunked_body_decoder::extract_trailers() & noexcept {
    return std::exchange(trailers_, {});
}

void http1_chunked_body_decoder::reset() noexcept {
    state_ = progress::size_line;
    size_line_search_offset_ = 0;
    trailer_search_offset_ = 0;
    remaining_ = 0;
    decoded_bytes_ = 0;
    framing_overhead_bytes_ = 0;
    clear_trailers();
}

http1_chunk_decode_result http1_chunked_body_decoder::decode(std::string_view available, std::size_t max_body_bytes) & {
    if (max_body_bytes == 0) {
        throw std::invalid_argument("HTTP/1 chunk decode body quota must be greater than zero");
    }
    std::size_t cursor = 0;
    const auto pulled = pull_chunk_framing<progress>(available, cursor, body_limit_, obs_fold_, trailer_message_, state_, size_line_search_offset_, trailer_search_offset_, remaining_, decoded_bytes_, framing_overhead_bytes_, trailers_);
    if (const auto* error = std::get_if<http1_chunk_decode_error>(&pulled)) {
        return http1_chunk_decode_result(cursor, http1_chunk_decode_failure(*error));
    }
    if (std::holds_alternative<decode_need_input>(pulled)) {
        return http1_chunk_decode_result(cursor, decode_need_input{});
    }
    if (const auto* const* completed_trailers = std::get_if<const http_field_block*>(&pulled)) {
        return http1_chunk_decode_result(cursor, http1_chunk_decode_complete(**completed_trailers));
    }
    const auto payload = std::get<decode_output>(pulled).text();
    const auto body = payload.substr(0, (std::min)(payload.size(), max_body_bytes));
    if (const auto delimiter_error = commit_chunk_payload_bytes<progress>(available, cursor, body.size(), state_, remaining_, trailers_)) {
        return http1_chunk_decode_result(cursor, http1_chunk_decode_failure(*delimiter_error));
    }
    return http1_chunk_decode_result(cursor, decode_output(body));
}

http1_chunked_body_decoder::delimiter_status http1_chunked_body_decoder::consume_delimiter(std::string_view available, std::size_t& cursor) noexcept {
    switch (consume_chunk_delimiter(available, cursor)) {
        case chunk_delimiter_status::incomplete:
            return delimiter_status::incomplete;
        case chunk_delimiter_status::consumed:
            return delimiter_status::consumed;
        case chunk_delimiter_status::invalid:
            return delimiter_status::invalid;
    }
    return delimiter_status::invalid;
}

tl::expected<void, http1_chunk_decode_error> http1_chunked_body_decoder::publish_trailers(std::string_view trailers) {
    return publish_chunk_trailer_block(trailers, obs_fold_, trailer_message_, trailers_);
}

void http1_chunked_body_decoder::clear_trailers() noexcept {
    clear_chunk_trailer_block(trailers_);
}

http1_chunk_decode_result http1_chunked_body_decoder::fail(std::size_t consumed_bytes, http1_chunk_decode_error error) noexcept {
    state_ = error;
    clear_trailers();
    return http1_chunk_decode_result(consumed_bytes, http1_chunk_decode_failure(error));
}

}  // namespace ruvia
