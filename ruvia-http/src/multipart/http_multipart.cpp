#include "ruvia/http_multipart.h"

#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "multipart/http_multipart_syntax.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_io_buffer.h"

namespace ruvia::detail {

struct multipart_part_access final {
    using text_storage_type = multipart_part::text_storage_type;

    [[nodiscard]] static multipart_part take(text_storage_type& name, text_storage_type& filename, text_storage_type& content_type, const multipart_stream_part& part) noexcept {
        return multipart_part(std::exchange(name, std::string_view{}), std::exchange(filename, std::string_view{}), std::exchange(content_type, std::string_view{}), part.body(), part.has_filename());
    }
};

struct multipart_stream_part_access final {
    [[nodiscard]] static constexpr multipart_stream_part make(std::string_view name, std::string_view filename, std::string_view content_type_value, std::string_view body, multipart_chunk_phase phase, bool filename_present) noexcept {
        return multipart_stream_part(name, filename, content_type_value, body, phase, filename_present);
    }

    template <http_temporary_owning_char_string name_type>
    static multipart_stream_part make(name_type&&, std::string_view, std::string_view, std::string_view, multipart_chunk_phase, bool) = delete;

    template <http_temporary_owning_char_string filename_type>
    static multipart_stream_part make(std::string_view, filename_type&&, std::string_view, std::string_view, multipart_chunk_phase, bool) = delete;

    template <http_temporary_owning_char_string content_type>
    static multipart_stream_part make(std::string_view, std::string_view, content_type&&, std::string_view, multipart_chunk_phase, bool) = delete;

    template <http_temporary_owning_char_string body_type>
    static multipart_stream_part make(std::string_view, std::string_view, std::string_view, body_type&&, multipart_chunk_phase, bool) = delete;
};

}  // namespace ruvia::detail

namespace ruvia {

namespace {

constexpr std::size_t max_multipart_header_bytes = std::size_t{64} * 1024;

using multipart_text = detail::multipart_part_access::text_storage_type;

// Construct the active alternative directly. On a throwing string copy,
// libstdc++ 16 can otherwise visit variant_npos during constructor unwinding.
[[nodiscard]] multipart_text copy_multipart_text(const multipart_text& storage) {
    if (const auto* owned = std::get_if<std::string>(&storage)) {
        return *owned;
    }
    return std::get<std::string_view>(storage);
}

std::string& emplace_owned_multipart_text(multipart_text& storage, std::size_t size) {
    if (auto* owned = std::get_if<std::string>(&storage)) {
        if (size <= http_retained_string_bytes) {
            http_clear_string_retaining_small(*owned);
        } else {
            owned->clear();
        }
        return *owned;
    }
    return storage.emplace<std::string>();
}

void store_multipart_parameter(multipart_text& storage, const detail::mime_parameter_value& value, bool may_borrow) {
    const auto text = value.text_;
    if (text.empty()) {
        storage = std::string_view{};
        return;
    }
    const bool escaped = value.decoded_size_ != text.size();
    if (!escaped && may_borrow) {
        storage = text;
        return;
    }
    auto& owned = emplace_owned_multipart_text(storage, value.decoded_size_);
    if (!escaped) {
        owned.assign(text);
        return;
    }
    // The quoted-string cursor validated each pair. Copy runs without
    // revalidating them or growing the string one byte at a time.
    owned.reserve(value.decoded_size_);
    auto remaining = text;
    for (auto escape = remaining.find('\\'); escape != std::string_view::npos; escape = remaining.find('\\')) {
        owned.append(remaining.substr(0, escape));
        owned.push_back(remaining[escape + 1]);
        remaining.remove_prefix(escape + 2);
    }
    owned.append(remaining);
}

}  // namespace

http_protocol_error make_http_protocol_error(multipart_parse_error error) noexcept {
    switch (error) {
        case multipart_parse_error::incomplete_body:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_incomplete_body"}, "incomplete multipart body");
        case multipart_parse_error::invalid_delimiter:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_delimiter"}, "invalid multipart delimiter");
        case multipart_parse_error::preamble_too_large:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_preamble_too_large"}, "multipart preamble exceeds limit");
        case multipart_parse_error::part_headers_too_large:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_part_headers_too_large"}, "multipart part headers exceed limit");
        case multipart_parse_error::invalid_part_headers:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_part_headers"}, "invalid multipart part headers");
        case multipart_parse_error::invalid_content_disposition:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_content_disposition"}, "invalid multipart content disposition");
        case multipart_parse_error::missing_field_name:
            return http_protocol_error(http_status::bad_request, static_text{"multipart_missing_field_name"}, "invalid multipart field name");
        case multipart_parse_error::delimiter_line_too_large:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_delimiter_line_too_large"}, "multipart delimiter line exceeds limit");
        case multipart_parse_error::too_many_parts:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_too_many_parts"}, "multipart part count exceeds limit");
        case multipart_parse_error::metadata_too_large:
            return http_protocol_error(http_status::content_too_large, static_text{"multipart_metadata_too_large"}, "multipart metadata exceeds limit");
    }
    return http_protocol_error(http_status::bad_request, static_text{"multipart_invalid_body"}, "invalid multipart body");
}

multipart_part::multipart_part(const multipart_part& other) :
    name_(copy_multipart_text(other.name_)),
    filename_(copy_multipart_text(other.filename_)),
    content_type_(copy_multipart_text(other.content_type_)),
    body_(other.body_),
    filename_present_(other.filename_present_) {}

multipart_part& multipart_part::operator=(const multipart_part& other) {
    if (this != &other) {
        *this = multipart_part(other);
    }
    return *this;
}

multipart_parser::multipart_parser(multipart_parse_options options) :
    multipart_parser(options, std::nullopt) {}

multipart_parser::multipart_parser(const multipart_parse_options& options, std::optional<std::string_view> complete_body) :
    boundary_(options.boundary_),
    max_parts_(options.max_parts_),
    max_metadata_bytes_(options.max_metadata_bytes_),
    remaining_parts_(options.max_parts_),
    remaining_metadata_bytes_(options.max_metadata_bytes_),
    input_eof_(complete_body.has_value()) {
    if (max_parts_ == 0 || max_metadata_bytes_ == 0) {
        throw std::invalid_argument("multipart parser budgets must be positive");
    }
    if (complete_body) {
        input_ = *complete_body;
    } else {
        input_.emplace<http_io_buffer>();
    }
}

multipart_body_parse_result parse_multipart_body(std::string_view body, multipart_parse_options options) {
    multipart_parser parser(options, body);
    std::vector<multipart_part> parts;
    for (;;) {
        auto result_value = parser.poll();
        if (const auto* part = result_value.get_if<multipart_stream_part>()) {
            parts.push_back(detail::multipart_part_access::take(parser.current_name_, parser.current_filename_, parser.current_content_type_, *part));
            continue;
        }
        if (result_value.holds<decode_complete>()) {
            return multipart_body_parse_result(std::move(parts));
        }
        if (const auto* failure = result_value.get_if<multipart_parse_failure>()) {
            return tl::unexpected(failure->error());
        }
        return tl::unexpected(multipart_parse_error::incomplete_body);
    }
}

std::string_view multipart_parser::buffer_view() const noexcept {
    if (const auto* borrowed = std::get_if<std::string_view>(&input_)) {
        return *borrowed;
    }
    return std::get<http_io_buffer>(input_).view();
}

void multipart_parser::consume(std::size_t bytes_value) noexcept {
    if (auto* borrowed = std::get_if<std::string_view>(&input_)) {
        borrowed->remove_prefix(bytes_value);
    } else {
        std::get<http_io_buffer>(input_).consume(bytes_value);
    }
    header_scan_offset_ = header_scan_offset_ >= bytes_value ? header_scan_offset_ - bytes_value : 0;
    delimiter_scan_offset_ = delimiter_scan_offset_ >= bytes_value ? delimiter_scan_offset_ - bytes_value : 0;
}

void multipart_parser::reset_scan_cursors() noexcept {
    header_scan_offset_ = 0;
    delimiter_scan_offset_ = 0;
    delimiter_padding_offset_ = 0;
}

void multipart_parser::compact_pending() {
    if (pending_erase_bytes_ == 0) {
        return;
    }
    consume(pending_erase_bytes_);
    pending_erase_bytes_ = 0;
}

void multipart_parser::feed(std::string_view chunk) {
    auto* owned = std::get_if<http_io_buffer>(&input_);
    if (owned == nullptr || input_eof_ || state() != codec_state::active) {
        throw std::logic_error("multipart parser cannot accept input in a terminal state");
    }
    // consume() only advances the window. append() still accepts a view of
    // the retired part and preserves its bytes if allocation fails.
    compact_pending();
    owned->append(chunk);
}

void multipart_parser::finish_input() noexcept {
    input_eof_ = true;
}

codec_state multipart_parser::state() const noexcept {
    if (const auto* progress = std::get_if<progress_state_type>(&state_)) {
        return *progress == progress_state_type::done ? codec_state::finished : codec_state::active;
    }
    return codec_state::failed;
}

void multipart_parser::release_body_buffers() noexcept {
    if (auto* owned = std::get_if<http_io_buffer>(&input_)) {
        owned->clear_retaining_small();
    }
    current_name_ = std::string_view{};
    current_filename_ = std::string_view{};
    current_content_type_ = std::string_view{};
    http_clear_string_retaining_small(current_headers_);
    pending_erase_bytes_ = 0;
}

void multipart_parser::reset() noexcept {
    release_body_buffers();
    state_ = progress_state_type::boundary;
    remaining_parts_ = max_parts_;
    remaining_metadata_bytes_ = max_metadata_bytes_;
    reset_scan_cursors();
    input_eof_ = false;
    next_chunk_is_first_ = false;
    has_current_filename_ = false;
}

multipart_poll_result multipart_parser::fail(multipart_parse_error error) noexcept {
    state_ = error;
    release_body_buffers();
    return multipart_poll_result(0, multipart_parse_failure(error));
}

multipart_poll_result multipart_parser::poll() & {
    if (const auto* error = std::get_if<multipart_parse_error>(&state_)) {
        return multipart_poll_result(0, multipart_parse_failure(*error));
    }
    compact_pending();
    for (;;) {
        switch (const auto progress = std::get<0>(state_); progress) {
            case progress_state_type::boundary:
            case progress_state_type::headers: {
                const auto step = progress == progress_state_type::boundary ? consume_boundary() : consume_headers();
                if (const auto* error = std::get_if<multipart_parse_error>(&step)) {
                    return fail(*error);
                }
                if (std::get<step_progress_type>(step) == step_progress_type::need_input) {
                    if (input_eof_) {
                        return fail(multipart_parse_error::incomplete_body);
                    }
                    return multipart_poll_result(0, decode_need_input{});
                }
                break;
            }
            case progress_state_type::body: {
                auto result_value = read_body_chunk();
                if (result_value.holds<decode_need_input>() && input_eof_) {
                    return fail(multipart_parse_error::incomplete_body);
                }
                return result_value;
            }
            case progress_state_type::done:
                release_body_buffers();
                return multipart_poll_result(0, decode_complete{});
        }
    }
}

multipart_parser::step_result_type multipart_parser::consume_boundary() {
    using delimiter_kind = detail::http_multipart_delimiter_kind;
    const auto buffer = buffer_view();
    // Only the opening delimiter has a preamble. read_body_chunk consumes
    // every subsequent delimiter together with the preceding part.
    const detail::http_multipart_scan_state scan{
        .search_ = detail::http_multipart_delimiter_search::preamble,
        .input_finished_ = input_eof_,
        .search_offset_ = delimiter_scan_offset_,
        .padding_offset_ = delimiter_padding_offset_,
    };
    const auto delimiter = scan.find(buffer, boundary_);
    if (delimiter.kind_ == delimiter_kind::need_input) {
        if (delimiter.payload_bytes_ > detail::max_multipart_preamble_bytes) {
            return multipart_parse_error::preamble_too_large;
        }
        return step_progress_type::need_input;
    }
    if (delimiter.kind_ == delimiter_kind::too_large) {
        return multipart_parse_error::delimiter_line_too_large;
    }
    // RFC 2046 §5.1 requires at least one part before the closing delimiter.
    if (delimiter.kind_ == delimiter_kind::close) {
        return multipart_parse_error::invalid_delimiter;
    }
    consume(delimiter.end_);
    reset_scan_cursors();
    state_ = progress_state_type::headers;
    return step_progress_type::continue_;
}

multipart_parser::step_result_type multipart_parser::consume_headers() {
    const auto buffer = buffer_view();
    // RFC 2046 §5.1.1 reserves the dash-boundary at every line start.
    // Detect it before looking for a blank line in a later part or epilogue.
    const auto block = buffer.substr(0, max_multipart_header_bytes);
    auto headers_end = std::string_view::npos;
    while (header_scan_offset_ < block.size()) {
        if (header_scan_offset_ == 0 || block.substr(0, header_scan_offset_).ends_with("\r\n")) {
            const auto line = block.substr(header_scan_offset_);
            if (line.size() < 2) {
                break;
            }
            if (line.starts_with("\r\n")) {
                if (header_scan_offset_ == 0) {
                    // An empty header block lacks Content-Disposition (RFC 7578 §4.2).
                    return multipart_parse_error::invalid_content_disposition;
                }
                headers_end = header_scan_offset_ - 2;
                break;
            }
            if (line.starts_with("--")) {
                if (line.substr(2).starts_with(boundary_.value())) {
                    return multipart_parse_error::invalid_delimiter;
                }
                if (boundary_.value().starts_with(line.substr(2))) {
                    break;
                }
            }
        }
        const auto crlf = block.find("\r\n", header_scan_offset_);
        if (crlf == std::string_view::npos) {
            header_scan_offset_ = block.size() - (block.ends_with('\r') ? 1U : 0U);
            break;
        }
        header_scan_offset_ = crlf + 2;
    }
    if (headers_end == std::string_view::npos) {
        if (buffer.size() > max_multipart_header_bytes) {
            return multipart_parse_error::part_headers_too_large;
        }
        return step_progress_type::need_input;
    }

    if (remaining_parts_ == 0) {
        return multipart_parse_error::too_many_parts;
    }
    if (headers_end + 4 > remaining_metadata_bytes_) {
        return multipart_parse_error::metadata_too_large;
    }
    auto headers = buffer.substr(0, headers_end);
    std::optional<detail::mime_field> disposition;
    std::optional<detail::mime_field> type_field;
    std::optional<detail::mime_transfer_encoding> transfer_encoding;
    bool unfolded = false;
    while (!headers.empty()) {
        const auto field = detail::read_mime_field(headers);
        if (!field) {
            return multipart_parse_error::invalid_part_headers;
        }
        unfolded |= field->folded();
        if (http_ascii_equals_ignore_case(field->name_, "Content-Disposition")) {
            if (disposition) {
                return multipart_parse_error::invalid_content_disposition;
            }
            disposition = *field;
        } else if (http_ascii_equals_ignore_case(field->name_, "Content-Transfer-Encoding")) {
            // RFC 2045 §3 permits at most one encoding per entity.
            if (transfer_encoding) {
                return multipart_parse_error::invalid_part_headers;
            }
            transfer_encoding = detail::parse_mime_transfer_encoding(field->text(current_headers_));
            if (!transfer_encoding) {
                return multipart_parse_error::invalid_part_headers;
            }
        } else if (http_ascii_equals_ignore_case(field->name_, "Content-Type")) {
            if (type_field) {
                return multipart_parse_error::invalid_part_headers;
            }
            type_field = *field;
        }
    }
    if (!disposition) {
        return multipart_parse_error::invalid_content_disposition;
    }

    // Retire the Content-Type view before unfolding Content-Disposition
    // into the same scratch. A folded block never lends metadata to the result.
    const auto content_type = type_field ? type_field->text(current_headers_) : std::string_view{};
    if (type_field && !detail::valid_mime_media_type(content_type, boundary_, transfer_encoding)) {
        return multipart_parse_error::invalid_part_headers;
    }
    const bool borrowed_headers = std::holds_alternative<std::string_view>(input_) && !unfolded;
    if (transfer_encoding == detail::mime_transfer_encoding::unknown) {
        // RFC 2045 §6.4: opaque bytes, regardless of the declared type.
        current_content_type_ = std::string_view("application/octet-stream");
    } else if (!type_field || borrowed_headers) {
        current_content_type_ = content_type;
    } else if (type_field->folded() && content_type.size() > http_retained_string_bytes) {
        // Transfer the large unfolded value instead of copying it just to
        // discard the scratch allocation. Keep small scratch reusable.
        if (content_type.size() != current_headers_.size()) {
            current_headers_.assign(content_type);
        }
        current_content_type_ = std::exchange(current_headers_, {});
    } else {
        emplace_owned_multipart_text(current_content_type_, content_type.size()).assign(content_type);
    }
    const auto fields = detail::parse_multipart_disposition(disposition->text(current_headers_));
    if (!fields) {
        return fields.error();
    }
    store_multipart_parameter(current_name_, fields->name_, borrowed_headers);
    has_current_filename_ = fields->filename_.has_value();
    if (fields->filename_) {
        store_multipart_parameter(current_filename_, *fields->filename_, borrowed_headers);
    } else {
        current_filename_ = std::string_view{};
    }
    if (unfolded) {
        http_clear_string_retaining_small(current_headers_);
    }
    --remaining_parts_;
    remaining_metadata_bytes_ -= headers_end + 4;
    consume(headers_end + 4);
    reset_scan_cursors();
    next_chunk_is_first_ = true;
    state_ = progress_state_type::body;
    return step_progress_type::continue_;
}

multipart_stream_part multipart_parser::make_part(std::string_view body, bool part_end) {
    const auto phase = next_chunk_is_first_ ? (part_end ? multipart_chunk_phase::complete : multipart_chunk_phase::first) : (part_end ? multipart_chunk_phase::last : multipart_chunk_phase::middle);
    auto part = detail::multipart_stream_part_access::make(multipart_part::view_text(current_name_), multipart_part::view_text(current_filename_), multipart_part::view_text(current_content_type_), body, phase, has_current_filename_);
    next_chunk_is_first_ = false;
    return part;
}

multipart_poll_result multipart_parser::read_body_chunk() {
    const auto buffer = buffer_view();
    const detail::http_multipart_scan_state scan{
        .search_ = next_chunk_is_first_ ? detail::http_multipart_delimiter_search::body_start : detail::http_multipart_delimiter_search::body_continuation,
        .input_finished_ = input_eof_,
        .search_offset_ = delimiter_scan_offset_,
        .padding_offset_ = delimiter_padding_offset_,
    };
    using delimiter_kind = detail::http_multipart_delimiter_kind;
    const auto delimiter = scan.find(buffer, boundary_);
    if (delimiter.kind_ == delimiter_kind::invalid) {
        return fail(multipart_parse_error::invalid_delimiter);
    }
    if (delimiter.kind_ == delimiter_kind::too_large) {
        return fail(multipart_parse_error::delimiter_line_too_large);
    }
    const bool part_end = delimiter.kind_ == delimiter_kind::part || delimiter.kind_ == delimiter_kind::close;
    if (!part_end && delimiter.payload_bytes_ == 0) {
        return multipart_poll_result(0, decode_need_input{});
    }
    auto part = make_part(buffer.substr(0, delimiter.payload_bytes_), part_end);
    pending_erase_bytes_ = part_end ? delimiter.end_ : delimiter.payload_bytes_;
    if (part_end) {
        reset_scan_cursors();
        state_ = delimiter.kind_ == delimiter_kind::part ? progress_state_type::headers : progress_state_type::done;
    }
    return multipart_poll_result(0, part);
}

}  // namespace ruvia
