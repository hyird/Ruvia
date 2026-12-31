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

std::optional<validation_target> request_body_media_type(context_request request, validation_target target) {
    if (const auto content_type = request.header("Content-Type")) {
        if (target != validation_target::form && is_json_media_type(*content_type)) {
            return validation_target::json;
        }
        if (target != validation_target::json && is_form_urlencoded_media_type(*content_type)) {
            return validation_target::form;
        }
    }
    return std::nullopt;
}

request_bind_error invalid_content_type_bind_error(validation_target target) {
    const char* message = "request body must be application/json or application/x-www-form-urlencoded";
    if (target == validation_target::json) {
        message = "request body must be application/json";
    } else if (target == validation_target::form) {
        message = "request body must be application/x-www-form-urlencoded";
    }
    return request_bind_error(http_status::unsupported_media_type, request_bind_error_code::unsupported_media_type, "unsupported_media_type", message);
}

request_bind_error make_request_bind_error(model_parse_error&& error, http_status_code validation_status, validation_target source) {
    // Schema mismatches are invalid_format with issues; syntax and budget
    // failures carry no issues and must never inherit the validation status.
    if (error.code() == model_parse_error::code_type::validation_failed || !error.issues().empty()) {
        return request_bind_error(validation_status, request_bind_error_code::validation_failed, "validation_failed", "request validation failed", {}, std::move(error).take_issues());
    }
    return request_bind_error(http_status::bad_request, request_bind_error_code::invalid_format, "invalid_request", source == validation_target::json ? "invalid json body" : std::move(error).take_message());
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

namespace {

[[nodiscard]] std::optional<std::size_t> parse_bracket_index(std::string_view segment) noexcept {
    if (segment.empty()) {
        return std::nullopt;
    }
    if (segment.size() > 1 && segment.front() == '0') {
        return std::nullopt;
    }
    for (char ch : segment) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
    }
    return parse_integer<std::size_t>(segment);
}

[[nodiscard]] form_bracket_node* find_or_insert_object_member(form_bracket_node& node, std::string_view key, form_parse_budget& budget, bool case_insensitive = false) {
    if (node.is_empty()) {
        node.storage_.emplace<form_bracket_node::object_entries>();
    }
    auto* entries = std::get_if<form_bracket_node::object_entries>(&node.storage_);
    if (!entries) {
        return nullptr;
    }
    for (auto& entry : *entries) {
        if (case_insensitive ? http_ascii_equals_ignore_case(entry.key_, key) : entry.key_ == key) {
            return entry.value_.get();
        }
    }
    if (!budget.consume_bytes(sizeof(form_bracket_node::member) + sizeof(form_bracket_node) + key.size())) {
        return nullptr;
    }
    auto child = std::make_unique<form_bracket_node>();
    auto* raw = child.get();
    entries->push_back(form_bracket_node::member{std::string(key), std::move(child)});
    return raw;
}

[[nodiscard]] form_bracket_node* find_or_insert_array_slot(form_bracket_node& node, std::optional<std::size_t> explicit_index, form_parse_budget& budget) {
    if (node.is_empty()) {
        node.storage_.emplace<form_bracket_node::array_entries>();
    }
    auto* entries = std::get_if<form_bracket_node::array_entries>(&node.storage_);
    if (!entries) {
        return nullptr;
    }
    const std::size_t index = explicit_index.value_or(entries->size());
    if (index >= entries->size()) {
        if (index >= entries->max_size()) {
            return nullptr;
        }
        const std::size_t added = index + 1 - entries->size();
        if (!budget.consume_elements(added) || !budget.consume_bytes(added * sizeof(std::unique_ptr<form_bracket_node>))) {
            return nullptr;
        }
        entries->resize(index + 1);
    }
    if (!(*entries)[index]) {
        if (!budget.consume_bytes(sizeof(form_bracket_node))) {
            return nullptr;
        }
        (*entries)[index] = std::make_unique<form_bracket_node>();
    }
    return (*entries)[index].get();
}

}  // namespace

bool insert_form_bracket_entry(form_bracket_node& root, std::string_view key, std::string_view value, form_value_encoding encoding, form_parse_budget& budget, bool case_insensitive_root) {
    if (key.empty()) {
        return false;
    }
    const auto first_bracket = key.find('[');
    const auto root_key = first_bracket == std::string_view::npos ? key : key.substr(0, first_bracket);
    if (root_key.empty()) {
        return false;
    }

    auto* current = find_or_insert_object_member(root, root_key, budget, case_insensitive_root);
    if (!current) {
        return false;
    }

    std::size_t pos = first_bracket;
    std::size_t depth = 1;
    while (pos != std::string_view::npos && pos < key.size()) {
        if (key[pos] != '[' || ++depth > max_json_depth) {
            return false;
        }
        const auto close = key.find(']', pos + 1);
        if (close == std::string_view::npos) {
            return false;
        }
        const auto segment = key.substr(pos + 1, close - pos - 1);
        if (segment.find('[') != std::string_view::npos) {
            return false;
        }
        if (segment.empty()) {
            current = find_or_insert_array_slot(*current, std::nullopt, budget);
        } else if (const auto index = parse_bracket_index(segment)) {
            if (std::holds_alternative<form_bracket_node::object_entries>(current->storage_)) {
                current = find_or_insert_object_member(*current, segment, budget);
            } else {
                current = find_or_insert_array_slot(*current, *index, budget);
            }
        } else {
            current = find_or_insert_object_member(*current, segment, budget);
        }
        if (!current) {
            return false;
        }
        pos = close + 1;
    }

    if (current->is_empty()) {
        current->storage_.emplace<form_bracket_node::scalar_list>();
    }
    auto* scalars = std::get_if<form_bracket_node::scalar_list>(&current->storage_);
    if (!scalars) {
        return false;
    }

    form_decode_buffer value_buffer;
    std::string_view decoded_value = value;
    if (encoding == form_value_encoding::url_encoded) {
        const auto decoded = budget.decode(value, value_buffer);
        if (!decoded) {
            return false;
        }
        decoded_value = *decoded;
    }
    if (!budget.consume_bytes(sizeof(std::string) + decoded_value.size())) {
        return false;
    }
    if (!value_buffer.overflow_.empty()) {
        scalars->push_back(std::move(value_buffer.overflow_));
    } else {
        scalars->emplace_back(decoded_value);
    }
    return true;
}

}  // namespace detail
}  // namespace ruvia
