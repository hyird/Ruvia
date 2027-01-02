#include "ruvia/db_result.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/function_ref.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "postgresql/postgresql_codec.h"
#endif

namespace ruvia {

namespace {

[[nodiscard]] std::int64_t checked_scale_micros(std::int64_t count, std::int64_t factor) {
    constexpr auto min_v = (std::numeric_limits<std::int64_t>::min)();
    constexpr auto max_v = (std::numeric_limits<std::int64_t>::max)();
    if (count > max_v / factor || count < min_v / factor) {
        throw std::out_of_range("database timestamp value is out of range");
    }
    return count * factor;
}

[[nodiscard]] constexpr civil_date unpack_date(const detail::db_cell_slot& slot) noexcept {
    const int year = static_cast<std::int32_t>(static_cast<std::uint32_t>(slot.primary_));
    const unsigned month = (slot.secondary_ >> 8) & 0xFFU;
    const unsigned day = slot.secondary_ & 0xFFU;
    return civil_date{std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}};
}

}  // namespace

db_value::db_value(std::nullptr_t) noexcept :
    storage_(std::monostate{}) {}

db_value::db_value(const char* value) noexcept :
    storage_(value == nullptr ? storage_type(std::monostate{}) : storage_type(std::in_place_type<borrowed_text>, value)) {}

db_value::db_value(std::string_view value) noexcept :
    storage_(std::in_place_type<borrowed_text>, value) {}

db_value::db_value(byte_view value) noexcept :
    storage_(std::in_place_type<borrowed_bytes>, value) {}

db_value::db_value(std::in_place_type_t<std::string>, std::string value) noexcept :
    storage_(std::in_place_type<std::string>, std::move(value)) {}

db_value::db_value(std::in_place_type_t<std::vector<std::byte>>, std::vector<std::byte> value) noexcept :
    storage_(std::in_place_type<std::vector<std::byte>>, std::move(value)) {}

db_value::db_value(const uuid& value) noexcept :
    storage_(std::in_place_type<uuid>, value) {}

db_value::db_value(const decimal& value) noexcept :
    storage_(std::in_place_type<decimal>, value) {}

db_value::db_value(civil_date value) noexcept :
    storage_(std::in_place_type<civil_date>, value) {}

db_value::db_value(utc_seconds value) :
    storage_(std::in_place_type<utc_microseconds>, std::chrono::microseconds(checked_scale_micros(value.time_since_epoch().count(), 1'000'000LL))) {}

db_value::db_value(utc_milliseconds value) :
    storage_(std::in_place_type<utc_microseconds>, std::chrono::microseconds(checked_scale_micros(value.time_since_epoch().count(), 1'000LL))) {}

db_value::db_value(utc_microseconds value) noexcept :
    storage_(std::in_place_type<utc_microseconds>, value) {}

db_value::db_value(const db_value& other) :
    storage_(other.storage_),
    pg_contextual_(other.pg_contextual_) {}

db_value::db_value(bool value) noexcept :
    storage_(std::in_place_type<bool>, value) {}

db_value_type db_value::type() const noexcept {
    return std::visit(
        [](const auto& value) noexcept -> db_value_type {
        using value_type = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<value_type, std::monostate>) {
            return db_value_type::null;
        } else if constexpr (std::is_same_v<value_type, std::int64_t>) {
            return db_value_type::signed_value;
        } else if constexpr (std::is_same_v<value_type, std::uint64_t>) {
            return db_value_type::unsigned_value;
        } else if constexpr (std::is_same_v<value_type, double>) {
            return db_value_type::double_;
        } else if constexpr (std::is_same_v<value_type, bool>) {
            return db_value_type::bool_;
        } else if constexpr (std::is_same_v<value_type, borrowed_bytes> || std::is_same_v<value_type, std::vector<std::byte>>) {
            return db_value_type::bytes;
        } else if constexpr (std::is_same_v<value_type, ::ruvia::civil_date>) {
            return db_value_type::civil_date;
        } else if constexpr (std::is_same_v<value_type, ::ruvia::utc_microseconds>) {
            return db_value_type::utc_microseconds;
        } else if constexpr (std::is_same_v<value_type, ::ruvia::uuid>) {
            return db_value_type::uuid;
        } else if constexpr (std::is_same_v<value_type, ::ruvia::decimal>) {
            return db_value_type::decimal;
        } else {
            return db_value_type::string;
        }
    },
        storage_);
}

std::string_view db_value::text() const& {
    if (const auto* owned = std::get_if<std::string>(&storage_)) {
        return *owned;
    }
    return std::get<borrowed_text>(storage_).view();
}

byte_view db_value::bytes() const& {
    if (const auto* owned = std::get_if<std::vector<std::byte>>(&storage_)) {
        return byte_view(*owned);
    }
    return std::get<borrowed_bytes>(storage_).view();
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

civil_date db_value::civil_date_value() const {
    return std::get<::ruvia::civil_date>(storage_);
}

utc_microseconds db_value::utc_microseconds_value() const {
    return std::get<::ruvia::utc_microseconds>(storage_);
}

uuid db_value::uuid_value() const {
    return std::get<::ruvia::uuid>(storage_);
}

decimal db_value::decimal_value() const {
    return std::get<::ruvia::decimal>(storage_);
}

const detail::db_cell_slot* db_field::slot_ptr() const noexcept {
    if (storage_ == nullptr || row_index_ >= storage_->row_count_ || column_index_ >= storage_->column_names_.size()) {
        return nullptr;
    }
    const auto cell_index = static_cast<std::size_t>(row_index_) * storage_->column_names_.size() + column_index_;
    if (cell_index >= storage_->cells_.size()) {
        return nullptr;
    }
    return &storage_->cells_[cell_index];
}

bool db_field::is_null() const noexcept {
    const auto* slot = slot_ptr();
    return slot == nullptr || slot->kind_ == detail::db_cell_kind::null_value;
}

db_value_type db_field::type() const noexcept {
    const auto* slot = slot_ptr();
    if (slot == nullptr) {
        return db_value_type::null;
    }
    switch (slot->kind_) {
        case detail::db_cell_kind::null_value:
            return db_value_type::null;
        case detail::db_cell_kind::wire_text:
            return db_value_type::string;
        case detail::db_cell_kind::wire_bytes:
            return db_value_type::bytes;
        case detail::db_cell_kind::boolean:
            return db_value_type::bool_;
        case detail::db_cell_kind::signed_int:
            return db_value_type::signed_value;
        case detail::db_cell_kind::unsigned_int:
            return db_value_type::unsigned_value;
        case detail::db_cell_kind::float32:
        case detail::db_cell_kind::float64:
            return db_value_type::double_;
        case detail::db_cell_kind::date:
            return db_value_type::civil_date;
        case detail::db_cell_kind::timestamp:
            return db_value_type::utc_microseconds;
        case detail::db_cell_kind::uuid:
            return db_value_type::uuid;
        case detail::db_cell_kind::decimal:
            return db_value_type::decimal;
    }
    return db_value_type::null;
}

std::optional<std::string_view> db_field::raw_text() const noexcept {
    const auto* slot = slot_ptr();
    if (slot == nullptr || slot->kind_ != detail::db_cell_kind::wire_text) {
        return std::nullopt;
    }
    const auto& text = storage_->shared_frame_ ? *storage_->shared_frame_ : storage_->text_arena_;
    return std::string_view(text.data() + slot->primary_, slot->secondary_);
}

std::optional<byte_view> db_field::raw_bytes() const noexcept {
    const auto* slot = slot_ptr();
    if (slot == nullptr || (slot->kind_ != detail::db_cell_kind::wire_bytes && slot->kind_ != detail::db_cell_kind::uuid)) {
        return std::nullopt;
    }
    const auto bytes = storage_->shared_frame_ ? as_bytes(*storage_->shared_frame_) : byte_view(storage_->byte_arena_);
    return bytes.subspan(slot->primary_, slot->secondary_);
}

bool db_row::empty() const noexcept {
    return size() == 0;
}

std::size_t db_row::size() const noexcept {
    return storage_ != nullptr ? storage_->column_names_.size() : 0;
}

db_field db_row::operator[](std::size_t index) const {
    if (index >= size()) {
        throw std::out_of_range("database row column index is out of range");
    }
    return db_field(storage_, row_index_, static_cast<std::uint32_t>(index));
}

db_field_lookup db_row::find(std::string_view column) const noexcept {
    if (storage_ == nullptr || storage_->sorted_columns_.empty()) {
        return {};
    }
    const auto& names = storage_->column_names_;
    const auto& sorted = storage_->sorted_columns_;
    const auto it = std::ranges::lower_bound(sorted, column, {}, [&names](std::uint32_t idx) noexcept -> std::string_view {
        return names[idx];
    });
    if (it == sorted.end() || names[*it] != column) {
        return {};
    }
    const auto next_it = std::next(it);
    if (next_it != sorted.end() && names[*next_it] == column) {
        return {unique_lookup_status::repeated, {}};
    }
    return {unique_lookup_status::found, db_field(storage_, row_index_, *it)};
}

db_field db_row::at(std::string_view column) const {
    const auto lookup = find(column);
    if (lookup.status_ == unique_lookup_status::repeated) {
        throw std::invalid_argument("database result column name is ambiguous");
    }
    if (lookup.status_ == unique_lookup_status::absent) {
        throw std::out_of_range("database result column does not exist");
    }
    return lookup.value_;
}

std::span<const std::string> db_row::column_names() const noexcept {
    return storage_ != nullptr ? std::span<const std::string>(storage_->column_names_) : std::span<const std::string>{};
}

db_rows::db_rows() noexcept = default;
db_rows::db_rows(db_rows&& other) noexcept :
    storage_(std::move(other.storage_)) {
    other.storage_.row_count_ = 0;
}

db_rows& db_rows::operator=(db_rows&& other) noexcept {
    if (this != &other) {
        storage_ = std::move(other.storage_);
        other.storage_.row_count_ = 0;
    }
    return *this;
}
db_rows::~db_rows() = default;

bool db_rows::empty() const noexcept {
    return storage_.row_count_ == 0;
}

std::size_t db_rows::size() const noexcept {
    return storage_.row_count_;
}

db_row db_rows::operator[](std::size_t index) const& {
    if (index >= storage_.row_count_) {
        throw std::out_of_range("database row index is out of range");
    }
    return db_row(&storage_, static_cast<std::uint32_t>(index));
}

db_rows::const_iterator db_rows::begin() const& noexcept {
    return const_iterator(&storage_, 0);
}

db_rows::const_iterator db_rows::end() const& noexcept {
    return const_iterator(&storage_, static_cast<std::uint32_t>(storage_.row_count_));
}

db_row db_rows::front() const& {
    if (empty()) {
        throw std::out_of_range("database rows are empty");
    }
    return db_row(&storage_, 0);
}

db_row db_rows::back() const& {
    if (empty()) {
        throw std::out_of_range("database rows are empty");
    }
    return db_row(&storage_, static_cast<std::uint32_t>(storage_.row_count_ - 1));
}

std::span<const std::string> db_rows::column_names() const& noexcept {
    return storage_.column_names_;
}

}  // namespace ruvia

namespace ruvia::detail {

namespace {

template <typename t_type>
using decode_result = tl::expected<std::optional<t_type>, conversion_error>;

[[nodiscard]] decode_result<std::string> format_float_string(double value, bool single_precision) {
    if (!std::isfinite(value)) {
        return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "database floating-point value is not finite"));
    }
    std::array<char, 64> buf{};
    std::to_chars_result res{};
    if (single_precision) {
        res = std::to_chars(buf.data(), buf.data() + buf.size(), static_cast<float>(value));
    } else {
        res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    }
    if (res.ec != std::errc{}) {
        return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "database floating-point value cannot be formatted"));
    }
    return decode_result<std::string>(tl::in_place, std::in_place, buf.data(), res.ptr);
}

}  // namespace

tl::expected<std::optional<bool>, conversion_error> db_field_decoder::to_bool(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<bool>(tl::in_place, std::nullopt);
    }
    switch (slot->kind_) {
        case db_cell_kind::boolean:
            return decode_result<bool>(tl::in_place, std::in_place, slot->primary_ != 0);
        case db_cell_kind::signed_int:
        case db_cell_kind::unsigned_int:
            if (slot->primary_ <= 1) {
                return decode_result<bool>(tl::in_place, std::in_place, slot->primary_ != 0);
            }
            return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a boolean"));
        case db_cell_kind::wire_text:
            return from_text<bool>(*field.raw_text());
        default:
            return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "database field is not a boolean"));
    }
}

tl::expected<std::optional<std::int64_t>, conversion_error> db_field_decoder::to_signed(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<std::int64_t>(tl::in_place, std::nullopt);
    }
    switch (slot->kind_) {
        case db_cell_kind::signed_int:
            return decode_result<std::int64_t>(tl::in_place, std::in_place, static_cast<std::int64_t>(slot->primary_));
        case db_cell_kind::unsigned_int:
            if (!std::in_range<std::int64_t>(slot->primary_)) {
                return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "text is not a valid number"));
            }
            return decode_result<std::int64_t>(tl::in_place, std::in_place, static_cast<std::int64_t>(slot->primary_));
        case db_cell_kind::boolean:
            return decode_result<std::int64_t>(tl::in_place, std::in_place, slot->primary_ != 0 ? 1 : 0);
        case db_cell_kind::decimal: {
            std::array<char, decimal::max_text_size> buf{};
            return from_text<std::int64_t>(field.storage_->decimals_[static_cast<std::size_t>(slot->primary_)].format_to(buf));
        }
        case db_cell_kind::wire_text:
            return from_text<std::int64_t>(*field.raw_text());
        default:
            return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid number"));
    }
}

tl::expected<std::optional<std::uint64_t>, conversion_error> db_field_decoder::to_unsigned(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<std::uint64_t>(tl::in_place, std::nullopt);
    }
    switch (slot->kind_) {
        case db_cell_kind::unsigned_int:
            return decode_result<std::uint64_t>(tl::in_place, std::in_place, slot->primary_);
        case db_cell_kind::signed_int: {
            const auto v = static_cast<std::int64_t>(slot->primary_);
            if (v < 0) {
                return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "text is not a valid number"));
            }
            return decode_result<std::uint64_t>(tl::in_place, std::in_place, static_cast<std::uint64_t>(v));
        }
        case db_cell_kind::boolean:
            return decode_result<std::uint64_t>(tl::in_place, std::in_place, slot->primary_ != 0 ? 1ULL : 0ULL);
        case db_cell_kind::decimal: {
            std::array<char, decimal::max_text_size> buf{};
            return from_text<std::uint64_t>(field.storage_->decimals_[static_cast<std::size_t>(slot->primary_)].format_to(buf));
        }
        case db_cell_kind::wire_text:
            return from_text<std::uint64_t>(*field.raw_text());
        default:
            return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid number"));
    }
}

tl::expected<std::optional<float>, conversion_error> db_field_decoder::to_float(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<float>(tl::in_place, std::nullopt);
    }
    switch (slot->kind_) {
        case db_cell_kind::float32: {
            const float value = std::bit_cast<float>(static_cast<std::uint32_t>(slot->primary_));
            if (!std::isfinite(value)) {
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid number"));
            }
            return decode_result<float>(tl::in_place, std::in_place, value);
        }
        case db_cell_kind::float64: {
            const double value = std::bit_cast<double>(slot->primary_);
            if (!std::isfinite(value)) {
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid number"));
            }
            if (value < std::numeric_limits<float>::lowest() || value > (std::numeric_limits<float>::max)()) {
                return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "text is not a valid number"));
            }
            const float narrowed = static_cast<float>(value);
            if (narrowed == 0.0f && value != 0.0) {
                return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "text is not a valid number"));
            }
            return decode_result<float>(tl::in_place, std::in_place, narrowed);
        }
        case db_cell_kind::signed_int:
            return decode_result<float>(tl::in_place, std::in_place, static_cast<float>(static_cast<std::int64_t>(slot->primary_)));
        case db_cell_kind::unsigned_int:
            return decode_result<float>(tl::in_place, std::in_place, static_cast<float>(slot->primary_));
        case db_cell_kind::decimal: {
            std::array<char, decimal::max_text_size> buf{};
            return from_text<float>(field.storage_->decimals_[static_cast<std::size_t>(slot->primary_)].format_to(buf));
        }
        case db_cell_kind::wire_text:
            return from_text<float>(*field.raw_text());
        default:
            return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid number"));
    }
}

tl::expected<std::optional<double>, conversion_error> db_field_decoder::to_double(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<double>(tl::in_place, std::nullopt);
    }
    switch (slot->kind_) {
        case db_cell_kind::float32: {
            const double value = static_cast<double>(std::bit_cast<float>(static_cast<std::uint32_t>(slot->primary_)));
            if (!std::isfinite(value)) {
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid number"));
            }
            return decode_result<double>(tl::in_place, std::in_place, value);
        }
        case db_cell_kind::float64: {
            const double value = std::bit_cast<double>(slot->primary_);
            if (!std::isfinite(value)) {
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid number"));
            }
            return decode_result<double>(tl::in_place, std::in_place, value);
        }
        case db_cell_kind::signed_int:
            return decode_result<double>(tl::in_place, std::in_place, static_cast<double>(static_cast<std::int64_t>(slot->primary_)));
        case db_cell_kind::unsigned_int:
            return decode_result<double>(tl::in_place, std::in_place, static_cast<double>(slot->primary_));
        case db_cell_kind::decimal: {
            std::array<char, decimal::max_text_size> buf{};
            return from_text<double>(field.storage_->decimals_[static_cast<std::size_t>(slot->primary_)].format_to(buf));
        }
        case db_cell_kind::wire_text:
            return from_text<double>(*field.raw_text());
        default:
            return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid number"));
    }
}

tl::expected<std::optional<std::string>, conversion_error> db_field_decoder::to_string(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<std::string>(tl::in_place, std::nullopt);
    }
    switch (slot->kind_) {
        case db_cell_kind::wire_text:
            return decode_result<std::string>(tl::in_place, std::in_place, *field.raw_text());
        case db_cell_kind::signed_int: {
            std::string out;
            append_decimal(out, static_cast<std::int64_t>(slot->primary_));
            return decode_result<std::string>(tl::in_place, std::in_place, std::move(out));
        }
        case db_cell_kind::unsigned_int: {
            std::string out;
            append_decimal(out, slot->primary_);
            return decode_result<std::string>(tl::in_place, std::in_place, std::move(out));
        }
        case db_cell_kind::float32:
            return format_float_string(static_cast<double>(std::bit_cast<float>(static_cast<std::uint32_t>(slot->primary_))), true);
        case db_cell_kind::float64:
            return format_float_string(std::bit_cast<double>(slot->primary_), false);
        case db_cell_kind::boolean:
            return decode_result<std::string>(tl::in_place, std::in_place, slot->primary_ != 0 ? "true" : "false");
        case db_cell_kind::date: {
            const auto date = unpack_date(*slot);
            if (!date.ok() || date.year() < std::chrono::year{0} || date.year() > std::chrono::year{9999}) {
                return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "date is outside years 0000..9999"));
            }
            std::string out;
            append_civil_date(out, date);
            return decode_result<std::string>(tl::in_place, std::in_place, std::move(out));
        }
        case db_cell_kind::timestamp: {
            const auto tp = utc_microseconds(std::chrono::microseconds(static_cast<std::int64_t>(slot->primary_)));
            std::array<char, rfc3339_utc_max_size> buf{};
            const auto digits = slot->secondary_;
            const auto precision = digits == 0 ? rfc3339_subsecond_precision::seconds : rfc3339_subsecond_precision::microseconds;
            const auto formatted = format_rfc3339_utc_to(tp, buf, precision);
            if (!formatted.has_value()) {
                return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "timestamp is outside years 0000..9999"));
            }
            if (digits > 0 && digits < 6) {
                const auto length = formatted->size() - (6 - digits);
                buf[length - 1] = 'Z';
                return decode_result<std::string>(tl::in_place, std::in_place, buf.data(), length);
            }
            return decode_result<std::string>(tl::in_place, std::in_place, *formatted);
        }
        case db_cell_kind::uuid: {
            const auto parsed = uuid::try_from_value(*field.raw_bytes());
            if (!parsed) {
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid UUID"));
            }
            return decode_result<std::string>(tl::in_place, std::in_place, parsed->to_string());
        }
        case db_cell_kind::decimal:
            return decode_result<std::string>(tl::in_place, std::in_place, field.storage_->decimals_[static_cast<std::size_t>(slot->primary_)].to_string());
        default:
            return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "database binary field cannot be converted to string"));
    }
}

tl::expected<std::optional<std::string_view>, conversion_error> db_field_decoder::to_string_view(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<std::string_view>(tl::in_place, std::nullopt);
    }
    if (slot->kind_ == db_cell_kind::wire_text) {
        return decode_result<std::string_view>(tl::in_place, std::in_place, *field.raw_text());
    }
    return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "database field has no raw text view"));
}

tl::expected<std::optional<std::vector<std::byte>>, conversion_error> db_field_decoder::to_bytes(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<std::vector<std::byte>>(tl::in_place, std::nullopt);
    }
    if (slot->kind_ == db_cell_kind::wire_bytes || slot->kind_ == db_cell_kind::uuid) {
        const auto raw = *field.raw_bytes();
        return decode_result<std::vector<std::byte>>(tl::in_place, std::in_place, raw.begin(), raw.end());
    }
    if (slot->kind_ == db_cell_kind::wire_text) {
        const auto raw = as_bytes(*field.raw_text());
        return decode_result<std::vector<std::byte>>(tl::in_place, std::in_place, raw.begin(), raw.end());
    }
    return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "database field cannot be converted to bytes"));
}

tl::expected<std::optional<byte_view>, conversion_error> db_field_decoder::to_byte_view(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<byte_view>(tl::in_place, std::nullopt);
    }
    if (slot->kind_ == db_cell_kind::wire_bytes || slot->kind_ == db_cell_kind::uuid) {
        return decode_result<byte_view>(tl::in_place, std::in_place, *field.raw_bytes());
    }
    return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "database field has no raw byte view"));
}

tl::expected<std::optional<civil_date>, conversion_error> db_field_decoder::to_civil_date(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<civil_date>(tl::in_place, std::nullopt);
    }
    if (slot->kind_ == db_cell_kind::date) {
        return decode_result<civil_date>(tl::in_place, std::in_place, unpack_date(*slot));
    }
    if (slot->kind_ == db_cell_kind::wire_text) {
        return from_text<civil_date>(*field.raw_text());
    }
    return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid date or timestamp"));
}

tl::expected<std::optional<utc_microseconds>, conversion_error> db_field_decoder::to_utc_microseconds(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<utc_microseconds>(tl::in_place, std::nullopt);
    }
    if (slot->kind_ == db_cell_kind::timestamp) {
        const auto tp = utc_microseconds(std::chrono::microseconds(static_cast<std::int64_t>(slot->primary_)));
        if (!try_rfc3339_microseconds(tp).has_value()) {
            return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "timestamp is outside years 0000..9999"));
        }
        return decode_result<utc_microseconds>(tl::in_place, std::in_place, tp);
    }
    if (slot->kind_ == db_cell_kind::wire_text) {
        return from_text<utc_microseconds>(*field.raw_text());
    }
    return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid date or timestamp"));
}

tl::expected<std::optional<uuid>, conversion_error> db_field_decoder::to_uuid(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<uuid>(tl::in_place, std::nullopt);
    }
    if (slot->kind_ == db_cell_kind::uuid || slot->kind_ == db_cell_kind::wire_bytes) {
        const auto raw = *field.raw_bytes();
        if (const auto parsed = uuid::try_from_value(raw)) {
            return decode_result<uuid>(tl::in_place, std::in_place, *parsed);
        }
        return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid UUID"));
    }
    if (slot->kind_ == db_cell_kind::wire_text) {
        return from_text<uuid>(*field.raw_text());
    }
    return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid UUID"));
}

tl::expected<std::optional<decimal>, conversion_error> db_field_decoder::to_decimal(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<decimal>(tl::in_place, std::nullopt);
    }
    switch (slot->kind_) {
        case db_cell_kind::decimal:
            return decode_result<decimal>(tl::in_place, std::in_place, field.storage_->decimals_[static_cast<std::size_t>(slot->primary_)]);
        case db_cell_kind::signed_int: {
            const auto signed_val = static_cast<std::int64_t>(slot->primary_);
            const bool negative = signed_val < 0;
            const std::uint64_t mag = negative ? (std::uint64_t{0} - static_cast<std::uint64_t>(signed_val)) : static_cast<std::uint64_t>(signed_val);
            return decode_result<decimal>(tl::in_place, std::in_place, decimal_parse_access::from_parts(0, mag, 0, negative));
        }
        case db_cell_kind::unsigned_int:
            return decode_result<decimal>(tl::in_place, std::in_place, decimal_parse_access::from_parts(0, slot->primary_, 0, false));
        case db_cell_kind::wire_text:
            return from_text<decimal>(*field.raw_text());
        default:
            return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid decimal"));
    }
}

tl::expected<std::optional<db_value>, conversion_error> db_field_decoder::to_db_value(const db_field& field) {
    const auto* slot = field.slot_ptr();
    if (slot == nullptr || slot->kind_ == db_cell_kind::null_value) {
        return decode_result<db_value>(tl::in_place, std::nullopt);
    }
    switch (slot->kind_) {
        case db_cell_kind::null_value:
            return decode_result<db_value>(tl::in_place, std::nullopt);
        case db_cell_kind::wire_text:
            return decode_result<db_value>(tl::in_place, std::in_place, db_value_access::owned_string(std::string(*field.raw_text())));
        case db_cell_kind::wire_bytes: {
            const auto raw = *field.raw_bytes();
            return decode_result<db_value>(tl::in_place, std::in_place, db_value_access::owned_bytes(std::vector<std::byte>(raw.begin(), raw.end())));
        }
        case db_cell_kind::boolean:
            return decode_result<db_value>(tl::in_place, std::in_place, db_value(slot->primary_ != 0));
        case db_cell_kind::signed_int:
            return decode_result<db_value>(tl::in_place, std::in_place, db_value(static_cast<std::int64_t>(slot->primary_)));
        case db_cell_kind::unsigned_int:
            return decode_result<db_value>(tl::in_place, std::in_place, db_value(slot->primary_));
        case db_cell_kind::float32:
            return decode_result<db_value>(tl::in_place, std::in_place, db_value(static_cast<double>(std::bit_cast<float>(static_cast<std::uint32_t>(slot->primary_)))));
        case db_cell_kind::float64:
            return decode_result<db_value>(tl::in_place, std::in_place, db_value(std::bit_cast<double>(slot->primary_)));
        case db_cell_kind::date:
            return decode_result<db_value>(tl::in_place, std::in_place, db_value(unpack_date(*slot)));
        case db_cell_kind::timestamp:
            return decode_result<db_value>(tl::in_place, std::in_place, db_value(utc_microseconds(std::chrono::microseconds(static_cast<std::int64_t>(slot->primary_)))));
        case db_cell_kind::uuid: {
            const auto parsed = uuid::try_from_value(*field.raw_bytes());
            if (!parsed) {
                return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid UUID"));
            }
            return decode_result<db_value>(tl::in_place, std::in_place, db_value(*parsed));
        }
        case db_cell_kind::decimal:
            return decode_result<db_value>(tl::in_place, std::in_place, db_value(field.storage_->decimals_[static_cast<std::size_t>(slot->primary_)]));
    }
    return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "unsupported database field"));
}

void db_result_access::clear_stream_row(db_rows_storage& storage) noexcept {
    constexpr std::size_t max_retained_capacity = 64U * 1024U;
    storage.cells_.clear();
    if (storage.text_arena_.capacity() > max_retained_capacity) {
        std::string{}.swap(storage.text_arena_);
    } else {
        storage.text_arena_.clear();
    }
    if (storage.byte_arena_.capacity() > max_retained_capacity) {
        std::vector<std::byte>{}.swap(storage.byte_arena_);
    } else {
        storage.byte_arena_.clear();
    }
    storage.decimals_.clear();
    storage.row_count_ = 0;
}

void db_result_access::finalize_columns(db_rows_storage& storage) {
    const auto count = storage.column_names_.size();
    storage.sorted_columns_.resize(count);
    for (std::size_t i = 0; i < count; ++i) {
        storage.sorted_columns_[i] = static_cast<std::uint32_t>(i);
    }
    std::ranges::sort(storage.sorted_columns_, [&names = storage.column_names_](std::uint32_t a, std::uint32_t b) noexcept {
        if (names[a] != names[b]) {
            return names[a] < names[b];
        }
        return a < b;
    });
}

void db_result_access::reserve_result(db_rows_storage& storage, std::size_t row_count, std::size_t field_count) {
    if (field_count != 0 && row_count > (std::numeric_limits<std::size_t>::max)() / field_count) {
        throw std::length_error("database result dimensions overflow");
    }
    storage.column_names_.reserve(field_count);
    storage.cells_.reserve(row_count * field_count);
}

void db_result_access::finish_row(db_rows_storage& storage) {
    // db_row and the end iterator both store a 32-bit row index.
    if (storage.row_count_ == (std::numeric_limits<std::uint32_t>::max)()) {
        throw std::length_error("database result exceeds the supported row count");
    }
    ++storage.row_count_;
}

void db_result_access::append_null(db_rows_storage& storage) {
    storage.cells_.push_back({0, 0, db_cell_kind::null_value});
}

void db_result_access::append_text(db_rows_storage& storage, std::string_view value) {
    if (!std::in_range<std::uint32_t>(value.size())) {
        throw std::length_error("database text field exceeds supported slice size");
    }
    const auto prior_size = storage.text_arena_.size();
    const auto offset = static_cast<std::uint64_t>(prior_size);
    storage.text_arena_.append(value);
    try {
        storage.cells_.push_back({offset, static_cast<std::uint32_t>(value.size()), db_cell_kind::wire_text});
    } catch (...) {
        storage.text_arena_.resize(prior_size);
        throw;
    }
}

void db_result_access::append_bytes(db_rows_storage& storage, byte_view value) {
    if (!std::in_range<std::uint32_t>(value.size())) {
        throw std::length_error("database binary field exceeds supported slice size");
    }
    const auto prior_size = storage.byte_arena_.size();
    const auto offset = static_cast<std::uint64_t>(prior_size);
    storage.byte_arena_.insert(storage.byte_arena_.end(), value.begin(), value.end());
    try {
        storage.cells_.push_back({offset, static_cast<std::uint32_t>(value.size()), db_cell_kind::wire_bytes});
    } catch (...) {
        storage.byte_arena_.resize(prior_size);
        throw;
    }
}

void db_result_access::append_signed(db_rows_storage& storage, std::int64_t value) {
    storage.cells_.push_back({static_cast<std::uint64_t>(value), 0, db_cell_kind::signed_int});
}

void db_result_access::append_unsigned(db_rows_storage& storage, std::uint64_t value) {
    storage.cells_.push_back({value, 0, db_cell_kind::unsigned_int});
}

void db_result_access::append_double(db_rows_storage& storage, double value) {
    storage.cells_.push_back({std::bit_cast<std::uint64_t>(value), 0, db_cell_kind::float64});
}

void db_result_access::append_float(db_rows_storage& storage, float value) {
    storage.cells_.push_back({static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(value)), 0, db_cell_kind::float32});
}

void db_result_access::append_bool(db_rows_storage& storage, bool value) {
    storage.cells_.push_back({value ? 1ULL : 0ULL, 0, db_cell_kind::boolean});
}

void db_result_access::append_date(db_rows_storage& storage, civil_date value) {
    const auto year = static_cast<std::uint32_t>(static_cast<std::int32_t>(static_cast<int>(value.year())));
    const auto md = (static_cast<std::uint32_t>(static_cast<unsigned>(value.month())) << 8) | static_cast<std::uint32_t>(static_cast<unsigned>(value.day()));
    storage.cells_.push_back({static_cast<std::uint64_t>(year), md, db_cell_kind::date});
}

void db_result_access::append_timestamp(db_rows_storage& storage, utc_microseconds value, unsigned fractional_digits) {
    storage.cells_.push_back({static_cast<std::uint64_t>(value.time_since_epoch().count()), fractional_digits, db_cell_kind::timestamp});
}

void db_result_access::append_uuid(db_rows_storage& storage, byte_view sixteen_bytes) {
    if (sixteen_bytes.size() != 16) {
        throw std::invalid_argument("database UUID field requires 16 bytes");
    }
    const auto prior_size = storage.byte_arena_.size();
    const auto offset = static_cast<std::uint64_t>(prior_size);
    storage.byte_arena_.insert(storage.byte_arena_.end(), sixteen_bytes.begin(), sixteen_bytes.end());
    try {
        storage.cells_.push_back({offset, 16U, db_cell_kind::uuid});
    } catch (...) {
        storage.byte_arena_.resize(prior_size);
        throw;
    }
}

void db_result_access::append_decimal(db_rows_storage& storage, const decimal& value) {
    const auto idx = static_cast<std::uint64_t>(storage.decimals_.size());
    storage.decimals_.push_back(value);
    try {
        storage.cells_.push_back({idx, 0, db_cell_kind::decimal});
    } catch (...) {
        storage.decimals_.pop_back();
        throw;
    }
}

namespace {

[[noreturn]] void throw_invalid_postgresql_array() {
    throw conversion_error(conversion_error::code_type::invalid_format, "malformed one-dimensional PostgreSQL array");
}

[[nodiscard]] constexpr bool is_postgresql_array_space(char ch) noexcept {
    return ch == ' ' || (ch >= '\t' && ch <= '\r');
}

void skip_postgresql_array_space(std::string_view& source) noexcept {
    while (!source.empty() && is_postgresql_array_space(source.front())) {
        source.remove_prefix(1);
    }
}

[[nodiscard]] std::int32_t read_postgresql_array_bound(std::string_view& source) {
    if (source.starts_with('+')) {
        source.remove_prefix(1);
        if (source.empty() || source.front() < '0' || source.front() > '9') {
            throw_invalid_postgresql_array();
        }
    }
    std::int32_t bound{};
    const auto [end, error] = std::from_chars(source.data(), source.data() + source.size(), bound);
    if (error != std::errc{}) {
        throw_invalid_postgresql_array();
    }
    source.remove_prefix(static_cast<std::size_t>(end - source.data()));
    return bound;
}

[[nodiscard]] constexpr bool is_postgresql_array_null(std::string_view token) noexcept {
    return token.size() == 4 && (token[0] == 'N' || token[0] == 'n') && (token[1] == 'U' || token[1] == 'u') && (token[2] == 'L' || token[2] == 'l') && (token[3] == 'L' || token[3] == 'l');
}

[[nodiscard]] std::optional<std::size_t> read_postgresql_array_bounds(std::string_view& source) {
    skip_postgresql_array_space(source);
    while (!source.empty() && is_postgresql_array_space(source.back())) {
        source.remove_suffix(1);
    }
    std::optional<std::size_t> elements;
    if (source.starts_with('[')) {
        source.remove_prefix(1);
        auto upper = read_postgresql_array_bound(source);
        std::int32_t lower = 1;
        if (source.starts_with(':')) {
            source.remove_prefix(1);
            lower = upper;
            upper = read_postgresql_array_bound(source);
        }
        if (!source.starts_with(']')) {
            throw_invalid_postgresql_array();
        }
        const auto length = std::int64_t{upper} - lower + 1;
        if (length <= 0 || length > (std::numeric_limits<std::int32_t>::max)() || upper == (std::numeric_limits<std::int32_t>::max)()) {
            throw_invalid_postgresql_array();
        }
        elements = static_cast<std::size_t>(length);
        source.remove_prefix(1);
        skip_postgresql_array_space(source);
        if (!source.starts_with('=')) {
            throw_invalid_postgresql_array();
        }
        source.remove_prefix(1);
        skip_postgresql_array_space(source);
    }
    if (source.size() < 2 || source.front() != '{' || source.back() != '}') {
        throw_invalid_postgresql_array();
    }
    source.remove_prefix(1);
    source.remove_suffix(1);
    skip_postgresql_array_space(source);
    // Each element needs at least one byte, plus a comma between elements.
    if (elements && *elements > (source.size() + 1) / 2) {
        throw_invalid_postgresql_array();
    }
    return elements;
}

[[nodiscard]] std::optional<std::string_view> read_postgresql_array_element(std::string_view& source, std::string& scratch) {
    const bool quoted = source.starts_with('"');
    if (quoted) {
        source.remove_prefix(1);
    }
    const char delimiter = quoted ? '"' : ',';
    std::size_t chunk_start = 0;
    std::size_t token_end = 0;
    std::size_t i = 0;
    for (; i < source.size() && source[i] != delimiter; ++i) {
        const char ch = source[i];
        if (ch == '\\') {
            if (i + 1 == source.size()) {
                throw_invalid_postgresql_array();
            }
            if (chunk_start == 0) {
                scratch.clear();
            }
            scratch.append(source.substr(chunk_start, i - chunk_start));
            chunk_start = ++i;
        } else if (!quoted) {
            if (ch == '"' || ch == '{' || ch == '}') {
                throw_invalid_postgresql_array();
            }
            if (is_postgresql_array_space(ch)) {
                continue;
            }
        }
        token_end = i + 1;
    }
    if (quoted ? i == source.size() : token_end == 0) {
        throw_invalid_postgresql_array();
    }
    const auto tail = source.substr(chunk_start, token_end - chunk_start);
    source.remove_prefix(i);
    if (quoted) {
        source.remove_prefix(1);
        skip_postgresql_array_space(source);
        if (!source.empty() && source.front() != ',') {
            throw_invalid_postgresql_array();
        }
    }
    if (chunk_start != 0) {
        scratch.append(tail);
        return scratch;
    }
    if (!quoted && is_postgresql_array_null(tail)) {
        return std::nullopt;
    }
    return tail;
}

}  // namespace

void for_each_postgresql_array_element(std::string_view source, function_ref<void(std::optional<std::string_view>)> visit, function_ref<void(std::size_t)> reserve) {
    const auto elements = read_postgresql_array_bounds(source);
    if (source.empty()) {
        return;
    }
    if (elements) {
        reserve(*elements);
    }
    std::string scratch;
    std::size_t count = 0;
    for (;;) {
        if (elements && count == *elements) {
            throw_invalid_postgresql_array();
        }
        visit(read_postgresql_array_element(source, scratch));
        ++count;
        if (source.empty()) {
            break;
        }
        source.remove_prefix(1);
        skip_postgresql_array_space(source);
    }
    if (elements && count != *elements) {
        throw_invalid_postgresql_array();
    }
}

namespace {

void decode_postgresql_bytea_into(std::vector<std::byte>& decoded, std::string_view text) {
    if (text.starts_with("\\x")) {
        constexpr std::string_view whitespace = " \t\r\n";
        auto digit = text.find_first_not_of(whitespace, 2);
        if (digit == std::string_view::npos) {
            return;
        }
        // Grow the shared result once for this field's upper bound. Unlike
        // exact reserve per cell, resize amortizes growth across prior rows.
        const auto bound = (text.size() - digit) / 2;
        if (bound > decoded.max_size() - decoded.size()) {
            throw std::length_error("database binary result exceeds its maximum size");
        }
        auto written = decoded.size();
        decoded.resize(written + bound);
        for (; digit < text.size();) {
            const auto high = decode_hex_nibble(text[digit]);
            if (high < 0 && whitespace.find(text[digit]) != std::string_view::npos) {
                ++digit;
                continue;
            }
            if (text.size() - digit < 2) {
                throw conversion_error(conversion_error::code_type::invalid_format, "malformed bytea hex literal");
            }
            const auto low = decode_hex_nibble(text[digit + 1]);
            if ((high | low) < 0) {
                throw conversion_error(conversion_error::code_type::invalid_format, "malformed bytea hex literal");
            }
            decoded[written++] = static_cast<std::byte>((high << 4) | low);
            digit += 2;
        }
        decoded.resize(written);
        return;
    }
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] != '\\') {
            const auto slash = text.find('\\', i + 1);
            const auto run = as_bytes(text.substr(i, slash - i));
            decoded.insert(decoded.end(), run.begin(), run.end());
            i += run.size();
            continue;
        }
        if (i + 1 < text.size() && text[i + 1] == '\\') {
            decoded.push_back(static_cast<std::byte>('\\'));
            i += 2;
            continue;
        }
        if (i + 3 < text.size() && text[i + 1] >= '0' && text[i + 1] <= '3' && text[i + 2] >= '0' && text[i + 2] <= '7' && text[i + 3] >= '0' && text[i + 3] <= '7') {
            const auto octet = static_cast<unsigned int>(((text[i + 1] - '0') << 6) | ((text[i + 2] - '0') << 3) | (text[i + 3] - '0'));
            decoded.push_back(static_cast<std::byte>(octet));
            i += 4;
            continue;
        }
        throw conversion_error(conversion_error::code_type::invalid_format, "malformed bytea escape literal");
    }
}

}  // namespace

std::uint64_t db_count_value(const db_rows& rows) {
    if (rows.size() != 1) {
        throw conversion_error(conversion_error::code_type::unexpected_row_count, "database count did not return exactly one row");
    }
    const auto column = rows.front().find("count");
    if (column.status_ == unique_lookup_status::absent) {
        throw conversion_error(conversion_error::code_type::missing_column, "database count result has no count column");
    }
    if (column.status_ == unique_lookup_status::repeated) {
        throw conversion_error(conversion_error::code_type::invalid_format, "database count column is ambiguous");
    }
    const auto count = column.value_.as<std::uint64_t>();
    if (!count) {
        throw conversion_error(conversion_error::code_type::unexpected_null, "database count column is NULL");
    }
    return *count;
}

std::vector<std::byte> unescape_postgresql_bytea(std::string_view text) {
    std::vector<std::byte> decoded;
    decode_postgresql_bytea_into(decoded, text);
    return decoded;
}

void append_unescaped_postgresql_bytea(db_rows_storage& storage, std::string_view text) {
    const auto prior_size = storage.byte_arena_.size();
    try {
        decode_postgresql_bytea_into(storage.byte_arena_, text);
        const auto byte_count = storage.byte_arena_.size() - prior_size;
        if (!std::in_range<std::uint32_t>(byte_count)) {
            throw std::length_error("database binary field exceeds supported slice size");
        }
        storage.cells_.push_back({static_cast<std::uint64_t>(prior_size), static_cast<std::uint32_t>(byte_count), db_cell_kind::wire_bytes});
    } catch (...) {
        storage.byte_arena_.resize(prior_size);
        throw;
    }
}

void append_postgresql_array_quoted(std::string& output, std::string_view remaining) {
    output.push_back('"');
    while (!remaining.empty()) {
        const auto next_value = std::ranges::find_if(remaining, [](char ch) noexcept {
            return ch == '"' || ch == '\\' || ch == '\0';
        });
        if (next_value == remaining.end()) {
            output.append(remaining);
            break;
        }
        const auto special = static_cast<std::size_t>(next_value - remaining.begin());
        if (special != 0) {
            output.append(remaining.data(), special);
        }
        auto escaped_end = special;
        do {
            const char ch = remaining[escaped_end];
            if (ch == '\0') {
                throw std::invalid_argument("PostgreSQL array text cannot contain NUL");
            }
            output.push_back('\\');
            output.push_back(ch);
            ++escaped_end;
        } while (escaped_end < remaining.size() && (remaining[escaped_end] == '"' || remaining[escaped_end] == '\\' || remaining[escaped_end] == '\0'));
        remaining.remove_prefix(escaped_end);
    }
    output.push_back('"');
}

std::string encode_pg_array_literal(std::span<const db_value> values) {
    std::string out;
    out.reserve(values.size() * 8U + 2U);
    out.push_back('{');
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        const auto& val = values[i];
        switch (val.type()) {
            case db_value_type::null:
                out.append("NULL");
                break;
            case db_value_type::string:
                append_postgresql_array_quoted(out, val.text());
                break;
            case db_value_type::signed_value:
                append_db_number(out, val.signed_value());
                break;
            case db_value_type::unsigned_value:
                append_db_number(out, val.unsigned_value());
                break;
            case db_value_type::double_:
                append_db_number(out, val.double_value());
                break;
            case db_value_type::bool_:
                out.push_back(val.bool_value() ? 't' : 'f');
                break;
            case db_value_type::bytes:
                out.append("\"\\\\x");
                append_lower_hex(out, val.bytes());
                out.push_back('"');
                break;
            case db_value_type::civil_date:
            case db_value_type::utc_microseconds: {
#ifdef RUVIA_ENABLE_POSTGRESQL
                std::array<char, detail::postgresql_params::value_slot_size> buf{};
                const auto text = val.type() == db_value_type::civil_date
                    ? detail::encode_pg_date(buf, val.civil_date_value())
                    : detail::encode_pg_timestamp(buf, val.utc_microseconds_value());
                out.push_back('"');
                out.append(text);
                out.push_back('"');
#else
                if (val.type() == db_value_type::civil_date) {
                    append_civil_date(out, val.civil_date_value());
                } else {
                    out.push_back('"');
                    append_rfc3339(out, val.utc_microseconds_value());
                    out.push_back('"');
                }
#endif
                break;
            }
            case db_value_type::uuid: {
                std::array<char, uuid::text_size> buf{};
                out.append(val.uuid_value().format_to(buf));
                break;
            }
            case db_value_type::decimal: {
                std::array<char, decimal::max_text_size> buf{};
                out.append(val.decimal_value().format_to(buf));
                break;
            }
        }
    }
    out.push_back('}');
    return out;
}

}  // namespace ruvia::detail
