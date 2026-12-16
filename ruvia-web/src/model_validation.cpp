#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/decimal_text.h"
#include "ruvia/model_rules.h"
#include "ruvia/model_schema.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

model_parse_error::model_parse_error(code_type code, std::string_view message, std::vector<validation_issue> issues) :
    code_(code),
    message_(message),
    issues_(std::move(issues)) {}

std::string model_parse_error::take_message() && noexcept {
    return std::exchange(message_, {});
}

std::vector<validation_issue> model_parse_error::take_issues() && noexcept {
    auto issues = std::move(issues_);
    issues_.clear();
    return issues;
}

namespace detail {

void validate_model_parse_options(const model_parse_options& options) {
    if (options.max_array_elements_ == 0 || options.max_representation_bytes_ == 0 || options.max_scanned_tokens_ == 0) {
        throw std::invalid_argument("model_parse_options quotas must be positive");
    }
}

model_parse_error make_model_validation_error(bool structure_valid, std::vector<validation_issue>&& issues) {
    const auto code = structure_valid ? model_parse_error::code_type::validation_failed : model_parse_error::code_type::invalid_format;
    const std::string_view message = code == model_parse_error::code_type::validation_failed ? "model validation failed" : "invalid model structure";
    return model_parse_error(code, message, std::move(issues));
}

}  // namespace detail

namespace detail::model {

namespace {

[[nodiscard]] bool match_pattern_atoms_from(std::span<const pattern_atom> atoms, std::string_view value, std::size_t atom_index, std::size_t value_index, std::size_t& budget) noexcept {
    if (budget == 0) {
        return false;
    }
    --budget;
    if (atom_index == atoms.size()) {
        return value_index == value.size();
    }

    const auto& atom = atoms[atom_index];
    const std::size_t min_count = atom.quantifier_ == pattern_quantifier::one || atom.quantifier_ == pattern_quantifier::one_or_more ? 1 : 0;
    const std::size_t scan_limit = atom.quantifier_ == pattern_quantifier::one || atom.quantifier_ == pattern_quantifier::zero_or_one ? std::size_t{1} : value.size();
    std::size_t max_count = 0;
    while (max_count < scan_limit && value_index + max_count < value.size()) {
        if (budget == 0) {
            return false;
        }
        --budget;
        if (!atom.bytes_.contains(value[value_index + max_count])) {
            break;
        }
        ++max_count;
    }

    if (max_count < min_count) {
        return false;
    }

    for (std::size_t count = max_count + 1; count-- > min_count;) {
        if (match_pattern_atoms_from(atoms, value, atom_index + 1, value_index + count, budget)) {
            return true;
        }
        if (count == 0) {
            break;
        }
    }
    return false;
}

}  // namespace

bool match_pattern_atoms(std::span<const pattern_atom> atoms, std::string_view value) noexcept {
    std::size_t budget = max_pattern_match_steps;
    return match_pattern_atoms_from(atoms, value, 0, 0, budget);
}

std::string_view model_path::render_to(std::span<char> buffer) const noexcept {
    std::size_t length = 0;
    append_to_buffer(buffer, length);
    return std::string_view(buffer.data(), length);
}

void model_path::render(std::string& output) const {
    output.resize(size_hint());
    output.resize(render_to(output).size());
}

validation_issue model_path::make_issue(std::string_view code, std::string_view message) const {
    if (const auto field = single_field()) {
        return validation_issue({.field_ = *field, .code_ = code, .message_ = message});
    }
    // validation_issue stores only a UTF-8 prefix, so do not materialize bytes
    // beyond its limit. The constructor discards a partial final code point.
    std::array<char, max_validation_text_bytes> buffer;
    return validation_issue({.field_ = render_to(buffer), .code_ = code, .message_ = message});
}

void model_path::append_to_buffer(std::span<char> buffer, std::size_t& length) const noexcept {
    if (parent_ == nullptr) {
        return;
    }
    parent_->append_to_buffer(buffer, length);
    if (length == buffer.size()) {
        return;
    }
    const auto append = [&](std::string_view text) noexcept {
        const auto count = (std::min)(text.size(), buffer.size() - length);
        if (count != 0) {
            std::memcpy(buffer.data() + length, text.data(), count);
            length += count;
        }
    };
    if (indexed_) {
        append("[");
        std::array<char, max_decimal_size> digits;
        append(format_decimal(digits, index_));
        append("]");
    } else if (!field_.empty()) {
        if (length != 0) {
            append(".");
        }
        append(field_);
    }
}

}  // namespace detail::model

bool is_email_like(std::string_view value) noexcept {
    const auto at = value.find('@');
    if (at == std::string_view::npos || at == 0 || at + 1 >= value.size() || value.find('@', at + 1) != std::string_view::npos) {
        return false;
    }
    const auto domain = value.substr(at + 1);
    if (domain.front() == '.' || domain.back() == '.' || domain.find('.') == std::string_view::npos || domain.find("..") != std::string_view::npos) {
        return false;
    }
    for (const char c : value) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte <= 0x20 || byte == 0x7F) {
            return false;
        }
    }
    return true;
}

model_issue_sink& model_issue_sink::add(std::string_view field, std::string_view code, std::string_view message) & {
    const detail::model::model_path target(prefix_, field);
    add_at_path(target, code, message);
    return *this;
}

void model_issue_sink::add_at_path(const detail::model::model_path& path, std::string_view code, std::string_view message) {
    if (valid_flag_ != nullptr) {
        *valid_flag_ = false;
    }
    if (validator_ == nullptr) {
        return;
    }
    if (const auto single = path.single_field()) {
        validator_->add(*single, code, message);
        return;
    }
    static constexpr std::size_t inline_capacity = 128;
    if (path.size_hint() <= inline_capacity) {
        std::array<char, inline_capacity> buffer;
        validator_->add(path.render_to(buffer), code, message);
        return;
    }
    if (!path_) {
        path_.emplace();
    }
    path.render(*path_);
    validator_->add(*path_, code, message);
}

validator& validator::operator=(const validator& other) {
    if (this != &other) {
        auto copied = other.issues_;
        issues_.swap(copied);
    }
    return *this;
}

validator::validator(validator&& other) noexcept :
    issues_(std::move(other.issues_)) {
    other.issues_.clear();
}

validator& validator::operator=(validator&& other) noexcept {
    if (this != &other) {
        issues_ = std::move(other.issues_);
        other.issues_.clear();
    }
    return *this;
}

validator& validator::add(std::string_view field, std::string_view code, std::string_view message) & {
    issues_.push_back(validation_issue({.field_ = field, .code_ = code, .message_ = message}));
    return *this;
}

validator::issue_list_type validator::take_issues() && noexcept {
    auto issues = std::move(issues_);
    issues_.clear();
    return issues;
}

void validator::prepend_issues(std::vector<validation_issue>&& earlier) {
    if (earlier.empty()) {
        return;
    }
    earlier.insert(earlier.end(), std::make_move_iterator(issues_.begin()), std::make_move_iterator(issues_.end()));
    issues_ = std::move(earlier);
}

}  // namespace ruvia
