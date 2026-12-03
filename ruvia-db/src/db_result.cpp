#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_executor.h"

namespace ruvia {

db_value::db_value(std::nullptr_t) :
    storage_(std::monostate{}) {}

db_value::db_value(const char* value) :
    storage_(value == nullptr ? storage_type(std::monostate{}) : storage_type(std::in_place_type<borrowed_text>, value)) {}

db_value::db_value(std::string_view value) :
    storage_(std::in_place_type<borrowed_text>, value) {}

db_value::db_value(byte_view value) :
    storage_(std::in_place_type<borrowed_bytes>, value) {}

db_value::db_value(const ruvia::bytes& value) :
    storage_(std::in_place_type<borrowed_bytes>, value.view()) {}

db_value::db_value(std::in_place_type_t<std::string>, std::string value) :
    storage_(std::in_place_type<std::string>, std::move(value)) {}

db_value::db_value(std::in_place_type_t<ruvia::bytes>, ruvia::bytes value) :
    storage_(std::in_place_type<ruvia::bytes>, std::move(value)) {}

db_value::db_value(const uuid& value) :
    storage_(std::in_place_type<std::string>, value.to_string()) {}

db_value::db_value(const decimal& value) :
    storage_(std::in_place_type<std::string>) {
    value.append_to(std::get<std::string>(storage_));
}

db_value::db_value(civil_date value) :
    storage_(std::in_place_type<std::string>) {
    detail::append_civil_date(std::get<std::string>(storage_), value);
}

db_value::db_value(utc_seconds value) :
    storage_(std::in_place_type<std::string>) {
    detail::append_rfc3339(std::get<std::string>(storage_), value);
}

db_value::db_value(utc_milliseconds value) :
    storage_(std::in_place_type<std::string>) {
    detail::append_rfc3339(std::get<std::string>(storage_), value);
}

db_value::db_value(utc_microseconds value) :
    storage_(std::in_place_type<std::string>) {
    detail::append_rfc3339(std::get<std::string>(storage_), value);
}

db_value::db_value(const db_value& other) :
    storage_(std::visit([](const auto& value) -> storage_type {
        using value_type = std::remove_cvref_t<decltype(value)>;
        if constexpr (std::is_same_v<value_type, std::string>) {
            return storage_type(std::in_place_type<value_type>, value, value.get_allocator());
        } else if constexpr (std::is_same_v<value_type, ruvia::bytes>) {
            return storage_type(std::in_place_type<value_type>, value.clone());
        } else {
            return storage_type(std::in_place_type<value_type>, value);
        }
    }, other.storage_)) {}

db_value::db_value(bool value) :
    storage_(std::in_place_type<bool>, value) {}

db_value_type db_value::type() const noexcept {
    return std::visit([](const auto& value) noexcept {
        using value_type = std::remove_cvref_t<decltype(value)>;
        if constexpr (std::is_same_v<value_type, std::monostate>) {
            return db_value_type::null;
        } else if constexpr (std::is_same_v<value_type, borrowed_text> || std::is_same_v<value_type, std::string>) {
            return db_value_type::string;
        } else if constexpr (std::is_same_v<value_type, borrowed_bytes> || std::is_same_v<value_type, ruvia::bytes>) {
            return db_value_type::bytes;
        } else if constexpr (std::is_same_v<value_type, std::int64_t>) {
            return db_value_type::signed_value;
        } else if constexpr (std::is_same_v<value_type, std::uint64_t>) {
            return db_value_type::unsigned_value;
        } else if constexpr (std::is_same_v<value_type, double>) {
            return db_value_type::double_;
        } else {
            return db_value_type::bool_;
        }
    }, storage_);
}

std::string_view db_value::text() const& {
    if (const auto* borrowed = std::get_if<borrowed_text>(&storage_)) {
        return borrowed->view();
    }
    return std::get<std::string>(storage_);
}

byte_view db_value::bytes() const& {
    if (const auto* borrowed = std::get_if<borrowed_bytes>(&storage_)) {
        return borrowed->view();
    }
    return std::get<ruvia::bytes>(storage_).view();
}

std::int64_t db_value::signed_value() const {
    return std::get<std::int64_t>(storage_);
}

std::uint64_t db_value::unsigned_value() const {
    return std::get<std::uint64_t>(storage_);
}

double db_value::double_value() const {
    return std::get<double>(storage_);
}

bool db_value::bool_value() const {
    return std::get<bool>(storage_);
}

db_field::db_field() noexcept = default;

db_field::db_field(std::nullptr_t) noexcept {}

db_field::db_field(std::string_view value) :
    storage_(std::in_place_type<std::string>, value) {}

db_field::db_field(std::string&& value) noexcept :
    storage_(std::in_place_type<std::string>, std::move(value)) {}

db_field::db_field(borrowed_tag_type, std::string_view value) noexcept :
    storage_(std::in_place_type<borrowed_text>, value) {}

db_field db_field::borrowed(std::string_view value) noexcept {
    return db_field(borrowed_tag_type{}, value);
}

db_field::db_field(db_field&& other) noexcept :
    storage_(std::move(other.storage_)) {
    other.storage_.emplace<std::monostate>();
}

// NOLINTNEXTLINE(performance-noexcept-move-constructor)
db_field& db_field::operator=(db_field&& other) noexcept = default;

std::optional<std::string_view> db_field::value() const& noexcept {
    if (const auto* owned = std::get_if<std::string>(&storage_)) {
        return *owned;
    }
    if (const auto* borrowed = std::get_if<borrowed_text>(&storage_)) {
        return borrowed->view();
    }
    return std::nullopt;
}

std::optional<byte_view> db_field::bytes() const& noexcept {
    if (const auto raw = value()) {
        return as_bytes(*raw);
    }
    return std::nullopt;
}

db_row::db_row(const db_field* fields_value, std::size_t size, const std::string* column_names, std::size_t column_count) noexcept :
    fields_(fields_value, size),
    column_names_(column_names, column_count) {}

db_row::db_row(db_row&& other) noexcept :
    fields_(std::exchange(other.fields_, {})),
    column_names_(std::exchange(other.column_names_, {})) {}

db_row& db_row::operator=(db_row&& other) noexcept {
    if (this != &other) {
        fields_ = std::exchange(other.fields_, {});
        column_names_ = std::exchange(other.column_names_, {});
    }
    return *this;
}

bool db_row::empty() const noexcept {
    return fields_.empty();
}

std::size_t db_row::size() const noexcept {
    return fields_.size();
}

const db_field& db_row::operator[](std::size_t index) const& noexcept {
    return fields_[index];
}

db_field_lookup db_row::find(std::string_view column) const& noexcept {
    db_field_lookup result;
    const auto count = (std::min)(fields_.size(), column_names_.size());
    for (std::size_t index = 0; index < count; ++index) {
        if (column_names_[index] != column) {
            continue;
        }
        result.add_occurrence(&fields_[index]);
        if (result.status_ == unique_lookup_status::repeated) {
            break;
        }
    }
    return result;
}

const db_field& db_row::operator[](std::string_view column) const& {
    const auto lookup = find(column);
    if (lookup.status_ == unique_lookup_status::repeated) {
        throw conversion_error(conversion_error::code_type::invalid_format, "database result has ambiguous column names");
    }
    if (lookup.status_ == unique_lookup_status::absent) {
        throw conversion_error(conversion_error::code_type::missing_column, "database result has no such column");
    }
    return *lookup.value_;
}

const db_field* db_row::begin() const& noexcept {
    return fields_.data();
}

const db_field* db_row::end() const& noexcept {
    const auto* first = begin();
    return fields_.empty() ? first : first + fields_.size();
}

std::span<const std::string> db_row::column_names() const& noexcept {
    return column_names_;
}

db_rows::db_rows() noexcept = default;

db_rows::db_rows(db_rows&& other) noexcept :
    rows_(std::move(other.rows_)),
    fields_(std::move(other.fields_)),
    column_names_(std::move(other.column_names_)),
    raw_result_(other.raw_result_) {
    other.raw_result_.template emplace<no_raw_result_type>();
}

db_rows::~db_rows() {
    if (const auto* owned = std::get_if<owned_raw_result_type>(&raw_result_)) {
        owned->release_(owned->value_);
    }
}

db_rows& db_rows::operator=(db_rows&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    if (const auto* owned = std::get_if<owned_raw_result_type>(&raw_result_)) {
        owned->release_(owned->value_);
    }
    rows_ = std::move(other.rows_);
    fields_ = std::move(other.fields_);
    column_names_ = std::move(other.column_names_);
    raw_result_ = other.raw_result_;
    other.raw_result_.template emplace<no_raw_result_type>();
    return *this;
}

bool db_rows::empty() const noexcept {
    return rows_.empty();
}

std::size_t db_rows::size() const noexcept {
    return rows_.size();
}

const db_row& db_rows::operator[](std::size_t index) const& noexcept {
    return rows_[index];
}

const db_row* db_rows::begin() const& noexcept {
    return rows_.data();
}

const db_row* db_rows::end() const& noexcept {
    const auto* first = begin();
    return rows_.empty() ? first : first + rows_.size();
}

const db_row& db_rows::front() const& noexcept {
    return rows_.front();
}

const db_row& db_rows::back() const& noexcept {
    return rows_.back();
}

std::span<const std::string> db_rows::column_names() const& noexcept {
    return column_names_;
}

}  // namespace ruvia
