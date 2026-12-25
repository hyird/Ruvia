#include "ruvia/model_binding.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/detail/form_url_encoding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_error.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_status.h"
#include "ruvia/model_form.h"
#include "ruvia/url_encoding.h"
#include "ruvia/validation_issue.h"

namespace ruvia {
namespace {

[[nodiscard]] bool content_type_parameters_allow_utf8(std::string_view content_type) noexcept {
    const auto first_semi = content_type.find(';');
    if (first_semi == std::string_view::npos) {
        return true;
    }
    auto rest = content_type.substr(first_semi + 1);
    while (!rest.empty()) {
        std::size_t idx = 0;
        bool in_quotes = false;
        while (idx < rest.size()) {
            const char ch = rest[idx];
            if (in_quotes) {
                if (ch == '\\' && idx + 1 < rest.size()) {
                    idx += 2;
                    continue;
                }
                if (ch == '"') {
                    in_quotes = false;
                }
            } else if (ch == '"') {
                in_quotes = true;
            } else if (ch == ';') {
                break;
            }
            ++idx;
        }
        const auto param = http_trim_ows(rest.substr(0, idx));
        rest = idx < rest.size() ? rest.substr(idx + 1) : std::string_view{};
        if (param.empty()) {
            continue;
        }
        const auto eq = param.find('=');
        if (eq == std::string_view::npos) {
            return false;
        }
        const auto name = param.substr(0, eq);
        auto value = param.substr(eq + 1);
        if (!http_ascii_equals_ignore_case(name, "charset")) {
            continue;
        }
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
            constexpr std::string_view expected = "utf-8";
            std::size_t matched = 0;
            for (std::size_t pos = 0; pos < value.size(); ++pos) {
                char ch = value[pos];
                if (ch == '\\') {
                    if (pos + 1 >= value.size()) {
                        return false;
                    }
                    ch = value[++pos];
                }
                if (matched == expected.size() || http_ascii_to_lower(static_cast<unsigned char>(ch)) != static_cast<unsigned char>(expected[matched])) {
                    return false;
                }
                ++matched;
            }
            if (matched != expected.size()) {
                return false;
            }
        } else if (!http_ascii_equals_ignore_case(value, "utf-8")) {
            return false;
        }
    }
    return true;
}

}  // namespace

bool is_json_media_type(std::string_view content_type) noexcept {
    if (!is_valid_http_content_type_field_value(content_type) || !content_type_parameters_allow_utf8(content_type)) {
        return false;
    }
    const auto media = http_media_type_only(content_type);
    if (http_ascii_equals_ignore_case(media, "application/json")) {
        return true;
    }
    constexpr std::string_view prefix = "application/";
    constexpr std::string_view suffix = "+json";
    return media.size() > prefix.size() + suffix.size() && http_ascii_equals_ignore_case(media.substr(0, prefix.size()), prefix) && http_ascii_equals_ignore_case(media.substr(media.size() - suffix.size()), suffix);
}

bool is_form_urlencoded_media_type(std::string_view content_type) noexcept {
    if (!is_valid_http_content_type_field_value(content_type) || !content_type_parameters_allow_utf8(content_type)) {
        return false;
    }
    return http_ascii_equals_ignore_case(http_media_type_only(content_type), "application/x-www-form-urlencoded");
}

namespace detail {

request_bind_error make_request_bind_error(model_parse_error&& error, http_status_code validation_status, std::string_view invalid_format_message) {
    if (error.code() == model_parse_error::code_type::validation_failed || !error.issues().empty()) {
        return request_bind_error(validation_status, request_bind_error_code::validation_failed, "validation_failed", "request validation failed", {}, std::move(error).take_issues());
    }
    return request_bind_error(http_status::bad_request, request_bind_error_code::invalid_format, "invalid_request", invalid_format_message.empty() ? std::move(error).take_message() : std::string(invalid_format_message));
}

void validate_request_model_parse_options(const request_model_parse_options& options) {
    validate_model_parse_options(options.parse_);
    if (!options.validation_error_status_.is_error()) {
        throw std::invalid_argument("request model validation error status must be a 4xx or 5xx HTTP status code");
    }
}

std::optional<bool> parse_request_bool(std::string_view decoded) noexcept {
    if (decoded == "true" || decoded == "1") {
        return true;
    }
    if (decoded == "false" || decoded == "0") {
        return false;
    }
    return std::nullopt;
}

std::optional<std::string_view> form_parse_budget::decode(std::string_view input, form_decode_buffer& buffer) {
    constexpr auto mode = url_decode_mode::form;
    const auto first = form_literal_prefix(input, mode);
    if (first == input.size()) {
        return input;
    }

    auto prefix = input.substr(0, first);
    input.remove_prefix(first);
    auto& bytes = buffer.bytes_;
    if (first < bytes.size()) {
        // Form mode never rejects a malformed escape. Size scratch by the
        // decoded bytes even when the wire representation is much larger.
        const auto size = *decode_url_chunk(input, std::span(bytes).subspan(first), mode);
        prefix.copy(bytes.data(), first);
        prefix = std::string_view(bytes.data(), first + size);
        if (input.empty()) {
            if (!can_afford_bytes(prefix.size())) {
                return std::nullopt;
            }
            return prefix;
        }
    }

    // Count markers for sizing only. Malformed escapes stay literal, so
    // enforce the actual quota on each append as well.
    const auto percents = static_cast<std::size_t>(std::ranges::count(input, '%'));
    const auto minimum = prefix.size() + input.size() - 2 * (std::min)(percents, input.size() / 3);
    if (!can_afford_bytes(minimum)) {
        return std::nullopt;
    }
    auto& text = buffer.overflow_;
    text.clear();
    text.reserve(minimum);
    text.append(prefix);
    while (!input.empty()) {
        const auto size = *decode_url_chunk(input, bytes, mode);
        if (size > bytes_ - text.size()) {
            exhausted_ = true;
            return std::nullopt;
        }
        text.append(bytes.data(), size);
    }
    return text;
}

}  // namespace detail
}  // namespace ruvia
