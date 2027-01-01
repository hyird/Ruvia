#include "ruvia/http_transfer_coding.h"

#include <algorithm>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>

#include "coding/http_compression_codec.h"
#include "fields/http_field_text.h"
#include "message/http_message_framing_fields.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_field_syntax.h"

namespace ruvia {

bool is_valid_http_transfer_parameter(std::string_view part) noexcept {
    const auto equals = part.find('=');
    return equals != std::string_view::npos && is_valid_http_header_name(http_trim_ows(part.substr(0, equals))) && is_http_token_or_quoted_string(http_trim_ows(part.substr(equals + 1)));
}

bool http_parse_transfer_coding_syntax(borrowed_text item, std::string_view& coding, bool& has_parameters) noexcept {
    const auto text = item.view();
    // No quoted string can occur in the leading coding token.
    const auto first_semicolon = text.find(';');
    coding = http_trim_ows(text.substr(0, first_semicolon));
    if (!is_valid_http_header_name(coding)) {
        return false;
    }

    has_parameters = first_semicolon != std::string_view::npos;
    return !has_parameters || http_all_parameters(text.substr(first_semicolon), is_valid_http_transfer_parameter);
}

http_transfer_encoding_parse_status http_transfer_encoding_state::parse_field(std::string_view field_value) {
    http_content_codings next_codings;
    bool final_chunked = false;
    if (value_) {
        if (const auto* chunked = value_->final_chunked()) {
            next_codings = chunked->transfer_codings();
            final_chunked = true;
        } else {
            next_codings = value_->non_chunked()->transfer_codings();
        }
    }
    bool saw_chunked = saw_chunked_;
    bool unsupported = unsupported_;
    bool malformed = false;
    http_visit_comma_separated_quoted_field_items(field_value, [&next_codings, &final_chunked, &saw_chunked, &unsupported, &malformed](std::string_view item) {
        if (item.empty()) {
            return true;
        }
        std::string_view coding;
        bool has_parameters = false;
        if (!http_parse_transfer_coding_syntax(item, coding, has_parameters)) {
            malformed = true;
            return false;
        }
        if (http_ascii_equals_ignore_case(coding, "chunked")) {
            if (saw_chunked || has_parameters) {
                malformed = true;
                return false;
            }
            saw_chunked = true;
            final_chunked = true;
            return true;
        }
        if (final_chunked) {
            // The decoder only supports chunked as the outermost framing.
            final_chunked = false;
            unsupported = true;
        }
        const auto transfer_coding = parse_http_content_coding_token(coding);
        const bool supported = transfer_coding.has_value() && is_http_transfer_coding(*transfer_coding);
        // RFC 9112 §7.2 also rules out parameters on compress and x-compress,
        // even though we cannot decode them.
        if (has_parameters && (supported || detail::is_http_compress_coding_token(coding))) {
            malformed = true;
            return false;
        }
        if (!supported || next_codings.size() == max_content_codings) {
            unsupported = true;
            return true;
        }
        next_codings.push_back(*transfer_coding);
        return true;
    });
    if (malformed) {
        return http_transfer_encoding_parse_status::malformed;
    }
    auto next_value = final_chunked ? http_transfer_encoding_value::make_final_chunked(std::move(next_codings)) : http_transfer_encoding_value::make_non_chunked(std::move(next_codings));
    value_.emplace(std::move(next_value));
    saw_chunked_ = saw_chunked;
    unsupported_ = unsupported;
    return unsupported_ ? http_transfer_encoding_parse_status::unsupported : http_transfer_encoding_parse_status::ok;
}

struct http_transfer_coding_stack_decoder::impl_type final {
    impl_type(std::span<const http_content_coding> codings, protocol_byte_limit decoded_limit, http_codec_memory* memory) :
        chain_(codings, {.max_decoded_bytes_ = decoded_limit.read_ceiling(), .memory_ = memory}) {}

    [[nodiscard]] http_transfer_coding_decode_result publish(http_transfer_coding_decode_result step) noexcept {
        if (const auto* failure = step.get_if<http_transfer_coding_decode_failure>()) {
            state_ = codec_state::failed;
            failure_ = failure->error();
        } else if (step.holds<decode_complete>()) {
            state_ = codec_state::finished;
        }
        return step;
    }

    [[nodiscard]] http_transfer_coding_decode_result terminal() const noexcept {
        if (state_ == codec_state::failed) {
            return {0, http_transfer_coding_decode_failure(failure_)};
        }
        return {0, decode_complete{}};
    }

    detail::http_decode_chain<detail::decode_input::transfer> chain_;
    codec_state state_{codec_state::active};
    http_content_decode_error failure_{http_content_decode_error::invalid_content};
};

http_transfer_coding_stack_decoder::http_transfer_coding_stack_decoder(argument_list<http_content_coding> codings, protocol_byte_limit decoded_limit, http_codec_memory* memory) {
    if (codings.empty() || codings.size() > max_content_codings) {
        throw std::invalid_argument("invalid transfer-coding stack length");
    }
    if (!std::ranges::all_of(codings, is_http_transfer_coding)) {
        throw std::invalid_argument("unsupported HTTP transfer coding");
    }
    impl_ = std::make_unique<impl_type>(codings.span(), decoded_limit, memory);
}

http_transfer_coding_stack_decoder::~http_transfer_coding_stack_decoder() = default;

http_transfer_coding_decode_result http_transfer_coding_stack_decoder::decode(std::string_view input, std::span<char> output_buffer) & {
    if (impl_->state_ != codec_state::active) {
        return impl_->terminal();
    }
    if (output_buffer.empty()) {
        throw std::invalid_argument("transfer-coding decode needs output space");
    }
    if (detail::http_text_overlaps(input, std::string_view(output_buffer.data(), output_buffer.size()))) {
        throw std::invalid_argument("transfer coding input overlaps output");
    }

    try {
        return impl_->publish(impl_->chain_.decode(input, output_buffer));
    } catch (...) {
        // A stage may have advanced without reporting wire progress.
        impl_->state_ = codec_state::failed;
        throw;
    }
}

codec_state http_transfer_coding_stack_decoder::state() const noexcept {
    return impl_->state_;
}

void http_transfer_coding_stack_decoder::reset() {
    impl_->state_ = codec_state::failed;
    impl_->failure_ = http_content_decode_error::invalid_content;
    impl_->chain_.reset();
    impl_->state_ = codec_state::active;
}

http_transfer_coding_decode_result http_transfer_coding_stack_decoder::finish_input() & noexcept {
    if (impl_->state_ != codec_state::active) {
        return impl_->terminal();
    }
    return impl_->publish(impl_->chain_.finish_input());
}

}  // namespace ruvia
