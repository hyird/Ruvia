#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/http_multipart.h"

namespace ruvia::detail {

inline constexpr std::size_t max_multipart_preamble_bytes = std::size_t{64} * 1024;
inline constexpr std::size_t max_multipart_delimiter_line_bytes = std::size_t{64} * 1024;

struct mime_parameter_value final {
    std::string_view text_;
    std::size_t decoded_size_{0};
};

[[nodiscard]] std::optional<multipart_boundary> multipart_boundary_from_parameters(std::string_view suffix) noexcept;

enum class mime_transfer_encoding : std::uint8_t {
    seven_bit,
    eight_bit,
    binary,
    encoded,
    unknown,
};

[[nodiscard]] std::optional<mime_transfer_encoding> parse_mime_transfer_encoding(std::string_view value) noexcept;
[[nodiscard]] bool valid_mime_media_type(std::string_view value, const multipart_boundary& enclosing_boundary, std::optional<mime_transfer_encoding> encoding) noexcept;

enum class http_multipart_delimiter_kind : std::uint8_t {
    no_match,
    invalid,
    need_input,
    too_large,
    part,
    close,
};

// payload_bytes_ excludes any pending delimiter, including its leading CRLF
// (RFC 2046 §5.1.1). end_ is the first byte after a complete delimiter line.
struct http_multipart_delimiter_result final {
    http_multipart_delimiter_kind kind_{http_multipart_delimiter_kind::no_match};
    std::size_t payload_bytes_{0};
    std::size_t end_{0};
};

enum class http_multipart_delimiter_search : std::uint8_t {
    preamble,
    body_start,
    body_continuation,
};

struct http_multipart_scan_state final {
    http_multipart_delimiter_search search_;
    bool input_finished_;
    std::size_t& search_offset_;
    std::size_t& padding_offset_;

    [[nodiscard]] http_multipart_delimiter_result find(std::string_view input, const multipart_boundary& boundary) const noexcept;

private:
    struct delimiter_line final {
        http_multipart_delimiter_kind kind_;
        std::size_t bytes_{0};
    };

    // The padding cursor is relative to "--" and survives consumption of the
    // preceding payload. Once nonzero, the complete marker is already known.
    [[nodiscard]] delimiter_line match_line(std::string_view line, std::string_view boundary) const noexcept;
};

struct mime_field final {
    std::string_view name_;
    std::string_view value_;
    std::size_t first_line_size_;

    [[nodiscard]] bool folded() const noexcept {
        return first_line_size_ != value_.size();
    }

    [[nodiscard]] std::string_view text(std::string& scratch) const;
};

// Validate physical lines as they are consumed. Unknown fields participate in
// the wire limits and folding rules but never need a contiguous unfolded copy.
[[nodiscard]] std::optional<mime_field> read_mime_field(std::string_view& headers) noexcept;

struct multipart_disposition final {
    mime_parameter_value name_;
    std::optional<mime_parameter_value> filename_;
};

[[nodiscard]] tl::expected<multipart_disposition, multipart_parse_error> parse_multipart_disposition(std::string_view disposition) noexcept;

}  // namespace ruvia::detail
