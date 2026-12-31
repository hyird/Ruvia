#include "ruvia/model_binding.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/form_url_encoding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_error.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_status.h"
#include "ruvia/model_form.h"
#include "ruvia/url_encoding.h"
#include "ruvia/utf8.h"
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

void append_url_encoded_form_pair(std::string& out, std::string_view key, std::string_view value, std::string& scratch) {
    if (!out.empty()) {
        out.push_back('&');
    }
    out.append(percent_encode_url_component(key, scratch, {.space_as_plus_ = true}));
    out.push_back('=');
    out.append(percent_encode_url_component(value, scratch, {.space_as_plus_ = true}));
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

std::span<const std::string_view> form_bracket_path::split(std::string_view key) noexcept {
    const auto head = key.substr(0, key.find('['));
    if (head.empty() || head.find(']') != std::string_view::npos) {
        return {};
    }
    segments_[0] = head;
    std::size_t size = 1;
    key.remove_prefix(head.size());
    while (!key.empty()) {
        if (key.front() != '[' || size == segments_.size()) {
            return {};
        }
        const auto close = key.find_first_of("[]", 1);
        if (close == std::string_view::npos || key[close] != ']') {
            return {};
        }
        segments_[size++] = key.substr(1, close - 1);
        key.remove_prefix(close + 1);
    }
    return {segments_.data(), size};
}

bool form_bracket_node::append(std::string_view raw, form_parse_budget& budget) {
    if (is_empty()) {
        storage_.emplace<scalar_list>();
    }
    auto* values = std::get_if<scalar_list>(&storage_);
    if (!values || !budget.consume_bytes(sizeof(std::string_view))) {
        return false;
    }
    // Values borrow the original body or request fields, never decoded key scratch.
    values->push_back(raw);
    return true;
}

form_bracket_node* form_bracket_node::member_for(std::string_view key, form_parse_budget& budget, bool charge_element) {
    if (is_empty()) {
        storage_.emplace<object_entries>();
    }
    auto* entries = std::get_if<object_entries>(&storage_);
    if (!entries || key.empty() || key.find('\0') != std::string_view::npos || !is_valid_utf8(key)) {
        return nullptr;
    }
    const auto position = model_value_factory::prepare_map_key(*entries, key);
    if (position.index_ != entries->size()) {
        return &entries->begin()[static_cast<std::ptrdiff_t>(position.index_)].value_;
    }
    if ((charge_element && !budget.consume_element()) || !budget.consume_bytes(model_collection_item_bytes<object_entries>) || !budget.consume_bytes(key.size())) {
        return nullptr;
    }
    return &model_value_factory::emplace_parsed_map_new(*entries, key, {}, position);
}

bool form_bracket_node::stage_unknown(std::size_t field_count, std::span<const std::string_view> parts, form_parse_budget& budget) {
    // Unbound paths still participate in shape and sparse-index limits. Store
    // only their shape in the slot after the last declared model field.
    auto* extra = indexed_child(field_count, budget, false);
    auto* node = extra ? extra->member_for(parts.front(), budget, false) : nullptr;
    for (const auto part : parts.subspan(1)) {
        if (!node) {
            return false;
        }
        if (part.empty() || part.find_first_not_of("0123456789") == std::string_view::npos) {
            node = node->element_for(part, budget).first;
        } else {
            node = node->member_for(part, budget);
        }
    }
    if (!node) {
        return false;
    }
    if (node->is_empty()) {
        node->storage_.emplace<scalar_list>();
    }
    return node->as_scalars() != nullptr;
}

std::pair<form_bracket_node*, std::size_t> form_bracket_node::element_for(std::string_view key, form_parse_budget& budget) {
    std::size_t index = 0;
    if (key.empty()) {
        if (const auto* items = as_array()) {
            index = items->size();
        }
    } else {
        if (key.front() < '0' || key.front() > '9' || (key.size() > 1 && key.front() == '0')) {
            return {};
        }
        const auto parsed = parse_integer<std::size_t>(key);
        if (!parsed) {
            return {};
        }
        index = *parsed;
    }
    return {indexed_child(index, budget, true), index};
}

form_bracket_node* form_bracket_node::indexed_child(std::size_t index, form_parse_budget& budget, bool charge_elements) {
    if (is_empty()) {
        storage_.emplace<array_entries>();
    }
    auto* entries = std::get_if<array_entries>(&storage_);
    if (!entries || index >= entries->max_size()) {
        return nullptr;
    }
    if (index >= entries->size()) {
        const auto added = index + 1 - entries->size();
        if ((charge_elements && !budget.consume_elements(added)) || !budget.consume_bytes(added * sizeof(array_entries::value_type))) {
            return nullptr;
        }
        entries->resize(index + 1);
    }
    auto& child = (*entries)[index];
    if (!child) {
        if (!budget.consume_bytes(sizeof(form_bracket_node))) {
            return nullptr;
        }
        child = std::make_unique<form_bracket_node>();
    }
    return child.get();
}

}  // namespace detail
}  // namespace ruvia
