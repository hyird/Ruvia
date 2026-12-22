#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/crypto.h"
#include "ruvia/db_result.h"
#include "ruvia/decimal_text.h"
#include "sql/cache/db_query_cache.h"
#include "sql/cache/db_query_cache_internal.h"

namespace ruvia::detail {

namespace {

constexpr std::string_view db_cache_entry_magic = "RUVIAQC\x04";
constexpr std::string_view cache_prefix = "ruvia:qc:";
constexpr char db_cache_row_marker = '\2';
constexpr std::size_t cache_decimal_wire_bytes = 2U * sizeof(std::uint64_t) + 2U;
constexpr std::size_t cache_cell_wire_bytes = 1U + sizeof(std::uint64_t) + sizeof(std::uint32_t);

static_assert(db_cache_digest_text_bytes == 2U * sha256_digest_size);

static_assert(static_cast<std::uint8_t>(db_cell_kind::null_value) == 0U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::wire_text) == 1U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::wire_bytes) == 2U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::boolean) == 3U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::signed_int) == 4U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::unsigned_int) == 5U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::float32) == 6U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::float64) == 7U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::date) == 8U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::timestamp) == 9U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::uuid) == 10U);
static_assert(static_cast<std::uint8_t>(db_cell_kind::decimal) == 11U);

using raw_decimal_limbs = decimal_parse_access::limbs_type;

[[nodiscard]] constexpr raw_decimal_limbs unpack_decimal_limbs(const decimal& value) noexcept {
    return decimal_parse_access::limbs(value);
}

consteval raw_decimal_limbs compute_max_decimal_exclusive() noexcept {
    std::uint64_t hi = 0;
    std::uint64_t lo = 1;
    for (std::uint8_t index = 0; index < decimal::max_digits; ++index) {
        decimal_parse_access::multiply_add_10(hi, lo, 0);
    }
    return {hi, lo};
}

inline constexpr raw_decimal_limbs max_decimal_limbs_exclusive = compute_max_decimal_exclusive();

[[nodiscard]] constexpr bool valid_decimal_parts(std::uint64_t hi, std::uint64_t lo, std::uint8_t scale, std::uint8_t negative) noexcept {
    if (scale > decimal::max_digits || negative > 1U) {
        return false;
    }
    if (negative == 1U && hi == 0 && lo == 0) {
        return false;
    }
    if (hi > max_decimal_limbs_exclusive.hi_ ||
        (hi == max_decimal_limbs_exclusive.hi_ && lo >= max_decimal_limbs_exclusive.lo_)) {
        return false;
    }
    return true;
}

struct cache_entry_size final {
    void add(std::size_t bytes) {
        if (bytes > (std::numeric_limits<std::size_t>::max)() - size_) {
            throw std::length_error("database query cache entry is too large");
        }
        size_ += bytes;
    }

    std::size_t size_{0};
};

template <std::unsigned_integral integer_type>
void write_le(char*& cursor, integer_type value) noexcept {
    for (std::size_t index = 0; index < sizeof(integer_type); ++index) {
        cursor[index] = static_cast<char>((value >> (index * 8U)) & 0xFFU);
    }
    cursor += sizeof(integer_type);
}

template <std::unsigned_integral integer_type>
[[nodiscard]] integer_type read_le_unchecked(const char* src) noexcept {
    integer_type value = 0;
    for (std::size_t index = 0; index < sizeof(integer_type); ++index) {
        value |= static_cast<integer_type>(static_cast<unsigned char>(src[index])) << (index * 8U);
    }
    return value;
}

void write_bytes_slice(char*& cursor, std::string_view bytes) noexcept {
    if (!bytes.empty()) {
        std::memcpy(cursor, bytes.data(), bytes.size());
        cursor += bytes.size();
    }
}

void write_u32_text(char*& cursor, std::string_view value) noexcept {
    write_le(cursor, static_cast<std::uint32_t>(value.size()));
    write_bytes_slice(cursor, value);
}

struct reader final {
    std::string_view bytes_;

    template <std::unsigned_integral integer_type>
    [[nodiscard]] std::optional<integer_type> number() noexcept {
        if (bytes_.size() < sizeof(integer_type)) {
            return std::nullopt;
        }
        const auto value = read_le_unchecked<integer_type>(bytes_.data());
        bytes_.remove_prefix(sizeof(integer_type));
        return value;
    }

    [[nodiscard]] std::optional<std::string_view> text_u32() noexcept {
        const auto size = number<std::uint32_t>();
        if (!size.has_value() || *size > bytes_.size()) {
            return std::nullopt;
        }
        if (*size == 0) {
            return std::string_view("");
        }
        auto result_value = bytes_.substr(0, static_cast<std::size_t>(*size));
        bytes_.remove_prefix(static_cast<std::size_t>(*size));
        return result_value;
    }
};

[[nodiscard]] std::string make_id_key_from_hex(std::string_view prefix, db_cache_shape shape, std::string_view digest_hex) {
    const auto shape_tag = db_cache_shape_tag(shape);
    std::string result;
    result.reserve(prefix.size() + db_cache_id_entry_prefix.size() + shape_tag.size() + 1 + digest_hex.size());
    result.append(prefix).append(db_cache_id_entry_prefix).append(shape_tag).push_back(':');
    result.append(digest_hex);
    return result;
}

[[nodiscard]] std::string make_id_key(std::string_view prefix, db_cache_shape shape, const sha256_digest& hash) {
    std::array<char, db_cache_digest_text_bytes> hex{};
    (void)encode_lower_hex(hex, hash);
    return make_id_key_from_hex(prefix, shape, std::string_view(hex.data(), hex.size()));
}

[[nodiscard]] std::string make_id_generation_key_from_hex(std::string_view prefix, std::string_view digest_hex) {
    std::string result;
    result.reserve(prefix.size() + 4U + db_cache_id_generation_tag_prefix.size() + digest_hex.size());
    result.append(prefix).append("gen:").append(db_cache_id_generation_tag_prefix).append(digest_hex);
    return result;
}

void digest_text(sha256& digest, std::string_view value) {
    digest.update_u64_le(value.size());
    digest.update(value);
}

void digest_bytes(sha256& digest, byte_view value) {
    digest.update_u64_le(value.size());
    digest.update(value);
}

[[nodiscard]] bool valid_cached_cell_slot(
    std::uint8_t kind_byte,
    std::uint64_t primary,
    std::uint32_t secondary,
    std::size_t text_arena_size,
    std::size_t byte_arena_size,
    std::size_t decimal_count) noexcept {
    if (kind_byte > static_cast<std::uint8_t>(db_cell_kind::decimal)) {
        return false;
    }
    switch (static_cast<db_cell_kind>(kind_byte)) {
        case db_cell_kind::null_value:
            return primary == 0 && secondary == 0;
        case db_cell_kind::wire_text:
            return primary <= text_arena_size && secondary <= text_arena_size - static_cast<std::size_t>(primary);
        case db_cell_kind::wire_bytes:
            return primary <= byte_arena_size && secondary <= byte_arena_size - static_cast<std::size_t>(primary);
        case db_cell_kind::boolean:
            return primary <= 1U && secondary == 0;
        case db_cell_kind::signed_int:
        case db_cell_kind::unsigned_int:
        case db_cell_kind::float64:
            return secondary == 0;
        case db_cell_kind::float32:
            return (primary >> 32U) == 0 && secondary == 0;
        case db_cell_kind::date: {
            if ((primary >> 32U) != 0 || (secondary >> 16U) != 0) {
                return false;
            }
            const auto year = static_cast<int>(static_cast<std::int32_t>(static_cast<std::uint32_t>(primary)));
            const auto month = static_cast<unsigned>((secondary >> 8U) & 0xFFU);
            const auto day = static_cast<unsigned>(secondary & 0xFFU);
            return civil_date{std::chrono::year{year}, std::chrono::month{month}, std::chrono::day{day}}.ok();
        }
        case db_cell_kind::timestamp:
            return secondary <= 6U;
        case db_cell_kind::uuid:
            return secondary == 16U && primary <= byte_arena_size && 16U <= byte_arena_size - static_cast<std::size_t>(primary);
        case db_cell_kind::decimal:
            return primary < decimal_count && secondary == 0;
    }
    return false;
}

}  // namespace

db_rows clone_db_rows(const db_rows& source) {
    auto copy = db_result_access::make_result();
    db_result_access::storage(copy) = db_result_access::storage(source);
    return copy;
}

std::size_t compute_db_cache_entry_size(
    std::span<const std::string> entry_tags,
    const db_rows& rows) {
    if (!std::in_range<std::uint32_t>(entry_tags.size())) {
        throw std::length_error("database query cache entry is too large");
    }
    const auto& storage = db_result_access::storage(rows);
    const std::size_t col_count = storage.column_names_.size();
    const std::size_t row_count = storage.row_count_;
    if (!std::in_range<std::uint32_t>(row_count) || !std::in_range<std::uint32_t>(col_count)) {
        throw std::length_error("database query cache entry is too large");
    }
    if (col_count == 0) {
        if (!storage.cells_.empty() || !storage.text_arena_.empty() || !storage.byte_arena_.empty() || !storage.decimals_.empty()) {
            throw conversion_error(conversion_error::code_type::invalid_format, "invalid database query cache entry");
        }
    } else if (row_count > (std::numeric_limits<std::size_t>::max)() / col_count ||
        storage.cells_.size() != row_count * col_count) {
        throw conversion_error(conversion_error::code_type::invalid_format, "invalid database query cache entry");
    }

    cache_entry_size total;
    total.add(db_cache_entry_magic.size());
    total.add(sizeof(std::uint32_t));
    for (const auto& tag : entry_tags) {
        if (!std::in_range<std::uint32_t>(tag.size())) {
            throw std::length_error("database query cache entry is too large");
        }
        total.add(sizeof(std::uint32_t));
        total.add(tag.size());
        total.add(sizeof(std::uint64_t));
    }
    total.add(5U * sizeof(std::uint64_t));
    for (const auto& name : storage.column_names_) {
        if (!std::in_range<std::uint32_t>(name.size())) {
            throw std::length_error("database query cache entry is too large");
        }
        total.add(sizeof(std::uint32_t));
        total.add(name.size());
    }
    if (col_count == 0) {
        total.add(row_count);
    } else {
        total.add(storage.text_arena_.size());
        total.add(storage.byte_arena_.size());
        if (storage.decimals_.size() > (std::numeric_limits<std::size_t>::max)() / cache_decimal_wire_bytes) {
            throw std::length_error("database query cache entry is too large");
        }
        total.add(storage.decimals_.size() * cache_decimal_wire_bytes);
        if (storage.cells_.size() > (std::numeric_limits<std::size_t>::max)() / cache_cell_wire_bytes) {
            throw std::length_error("database query cache entry is too large");
        }
        total.add(storage.cells_.size() * cache_cell_wire_bytes);
    }
    return total.size_;
}

std::string encode_db_cache_entry(
    std::span<const std::string> entry_tags,
    std::span<const std::uint64_t> generations,
    const db_rows& rows,
    std::size_t exact_size) {
    const auto& storage = db_result_access::storage(rows);
    std::string encoded;
    encoded.resize(exact_size);
    char* cursor = encoded.data();

    write_bytes_slice(cursor, db_cache_entry_magic);
    write_le(cursor, static_cast<std::uint32_t>(entry_tags.size()));
    for (std::size_t index = 0; index < entry_tags.size(); ++index) {
        write_u32_text(cursor, entry_tags[index]);
        write_le(cursor, generations[index]);
    }
    write_le(cursor, static_cast<std::uint64_t>(storage.row_count_));
    write_le(cursor, static_cast<std::uint64_t>(storage.column_names_.size()));
    write_le(cursor, static_cast<std::uint64_t>(storage.text_arena_.size()));
    write_le(cursor, static_cast<std::uint64_t>(storage.byte_arena_.size()));
    write_le(cursor, static_cast<std::uint64_t>(storage.decimals_.size()));
    for (const auto& name : storage.column_names_) {
        write_u32_text(cursor, name);
    }
    if (storage.column_names_.empty()) {
        if (storage.row_count_ != 0) {
            std::memset(cursor, static_cast<unsigned char>(db_cache_row_marker), storage.row_count_);
            cursor += storage.row_count_;
        }
    } else {
        write_bytes_slice(cursor, storage.text_arena_);
        if (!storage.byte_arena_.empty()) {
            std::memcpy(cursor, storage.byte_arena_.data(), storage.byte_arena_.size());
            cursor += storage.byte_arena_.size();
        }
        for (const auto& dec : storage.decimals_) {
            const auto limbs = unpack_decimal_limbs(dec);
            write_le(cursor, limbs.hi_);
            write_le(cursor, limbs.lo_);
            *cursor++ = static_cast<char>(dec.scale());
            *cursor++ = static_cast<char>(dec.is_negative() ? 1U : 0U);
        }
        for (const auto& slot : storage.cells_) {
            *cursor++ = static_cast<char>(static_cast<std::uint8_t>(slot.kind_));
            write_le(cursor, slot.primary_);
            write_le(cursor, slot.secondary_);
        }
    }
    if (static_cast<std::size_t>(cursor - encoded.data()) != exact_size) {
        std::terminate();
    }
    return encoded;
}

std::optional<validated_cache_frame> validate_db_cache_frame(
    std::string_view raw_bytes,
    std::span<const std::string> expected_tags) {
    if (!raw_bytes.starts_with(db_cache_entry_magic)) {
        return std::nullopt;
    }
    reader reader_value{raw_bytes.substr(db_cache_entry_magic.size())};
    const auto gen_count = reader_value.number<std::uint32_t>();
    if (!gen_count.has_value() || *gen_count > reader_value.bytes_.size() / 13U) {
        return std::nullopt;
    }
    bool tags_match = std::cmp_equal(*gen_count, expected_tags.size());
    std::vector<std::uint64_t> gens;
    if (tags_match) {
        gens.reserve(*gen_count);
    }
    for (std::uint32_t index = 0; index < *gen_count; ++index) {
        const auto gk = reader_value.text_u32();
        const auto gv = reader_value.number<std::uint64_t>();
        if (!gk.has_value() || gk->empty() || !gv.has_value()) {
            return std::nullopt;
        }
        if (tags_match) {
            if (*gk == expected_tags[index]) {
                gens.push_back(*gv);
            } else {
                tags_match = false;
                gens.clear();
            }
        }
    }

    const auto row_count = reader_value.number<std::uint64_t>();
    const auto col_count = reader_value.number<std::uint64_t>();
    const auto text_arena_bytes = reader_value.number<std::uint64_t>();
    const auto byte_arena_bytes = reader_value.number<std::uint64_t>();
    const auto decimal_count = reader_value.number<std::uint64_t>();
    if (!row_count.has_value() || !col_count.has_value() || !text_arena_bytes.has_value() ||
        !byte_arena_bytes.has_value() || !decimal_count.has_value() ||
        !std::in_range<std::uint32_t>(*row_count) || !std::in_range<std::size_t>(*row_count) ||
        !std::in_range<std::uint32_t>(*col_count) || !std::in_range<std::size_t>(*col_count) ||
        *col_count > reader_value.bytes_.size() / sizeof(std::uint32_t)) {
        return std::nullopt;
    }

    const char* const cols_begin = reader_value.bytes_.data();
    for (std::uint64_t index = 0; index < *col_count; ++index) {
        if (!reader_value.text_u32().has_value()) {
            return std::nullopt;
        }
    }
    const std::string_view columns_bytes(cols_begin, static_cast<std::size_t>(reader_value.bytes_.data() - cols_begin));

    const auto rows_sz = static_cast<std::size_t>(*row_count);
    const auto cols_sz = static_cast<std::size_t>(*col_count);
    if (cols_sz == 0) {
        if (*text_arena_bytes != 0 || *byte_arena_bytes != 0 || *decimal_count != 0 ||
            reader_value.bytes_.size() != rows_sz) {
            return std::nullopt;
        }
        for (const char marker : reader_value.bytes_) {
            if (marker != db_cache_row_marker) {
                return std::nullopt;
            }
        }
        return validated_cache_frame{
            .tags_match_ = tags_match,
            .generations_ = std::move(gens),
            .row_count_ = rows_sz,
            .col_count_ = 0U,
            .columns_bytes_ = columns_bytes,
        };
    }

    if (rows_sz > (std::numeric_limits<std::size_t>::max)() / cols_sz) {
        return std::nullopt;
    }
    const std::size_t cell_count = rows_sz * cols_sz;
    std::size_t rem = reader_value.bytes_.size();
    if (*text_arena_bytes > rem) {
        return std::nullopt;
    }
    const auto text_sz = static_cast<std::size_t>(*text_arena_bytes);
    rem -= text_sz;
    if (*byte_arena_bytes > rem) {
        return std::nullopt;
    }
    const auto byte_sz = static_cast<std::size_t>(*byte_arena_bytes);
    rem -= byte_sz;
    if (*decimal_count > rem / cache_decimal_wire_bytes) {
        return std::nullopt;
    }
    const auto dec_count = static_cast<std::size_t>(*decimal_count);
    const std::size_t dec_bytes_sz = dec_count * cache_decimal_wire_bytes;
    rem -= dec_bytes_sz;
    if (cell_count > rem / cache_cell_wire_bytes || rem != cell_count * cache_cell_wire_bytes) {
        return std::nullopt;
    }
    const std::size_t cells_bytes_sz = cell_count * cache_cell_wire_bytes;

    const auto text_slice = reader_value.bytes_.substr(0, text_sz);
    const auto byte_slice = reader_value.bytes_.substr(text_sz, byte_sz);
    const auto dec_slice = reader_value.bytes_.substr(text_sz + byte_sz, dec_bytes_sz);
    const auto cells_slice = reader_value.bytes_.substr(text_sz + byte_sz + dec_bytes_sz, cells_bytes_sz);

    for (std::size_t index = 0; index < dec_count; ++index) {
        const char* const ptr = dec_slice.data() + index * cache_decimal_wire_bytes;
        const auto hi = read_le_unchecked<std::uint64_t>(ptr);
        const auto lo = read_le_unchecked<std::uint64_t>(ptr + sizeof(std::uint64_t));
        const auto scale = static_cast<std::uint8_t>(static_cast<unsigned char>(ptr[2U * sizeof(std::uint64_t)]));
        const auto neg = static_cast<std::uint8_t>(static_cast<unsigned char>(ptr[2U * sizeof(std::uint64_t) + 1U]));
        if (!valid_decimal_parts(hi, lo, scale, neg)) {
            return std::nullopt;
        }
    }

    for (std::size_t index = 0; index < cell_count; ++index) {
        const char* const ptr = cells_slice.data() + index * cache_cell_wire_bytes;
        const auto kind_byte = static_cast<std::uint8_t>(static_cast<unsigned char>(ptr[0]));
        const auto primary = read_le_unchecked<std::uint64_t>(ptr + 1U);
        const auto secondary = read_le_unchecked<std::uint32_t>(ptr + 1U + sizeof(std::uint64_t));
        if (!valid_cached_cell_slot(kind_byte, primary, secondary, text_sz, byte_sz, dec_count)) {
            return std::nullopt;
        }
    }

    return validated_cache_frame{
        .tags_match_ = tags_match,
        .generations_ = std::move(gens),
        .row_count_ = rows_sz,
        .col_count_ = cols_sz,
        .columns_bytes_ = columns_bytes,
        .text_arena_ = text_slice,
        .byte_arena_ = byte_slice,
        .decimals_bytes_ = dec_slice,
        .cells_bytes_ = cells_slice,
    };
}

db_rows materialize_cached_rows(const validated_cache_frame& frame) {
    auto result_value = db_result_access::make_result();
    auto& storage = db_result_access::storage(result_value);
    storage.column_names_.reserve(frame.col_count_);
    reader col_reader{frame.columns_bytes_};
    for (std::size_t index = 0; index < frame.col_count_; ++index) {
        storage.column_names_.emplace_back(*col_reader.text_u32());
    }
    if (frame.col_count_ > 0) {
        storage.text_arena_.assign(frame.text_arena_.data(), frame.text_arena_.size());
        if (!frame.byte_arena_.empty()) {
            const auto* const bytes_begin = reinterpret_cast<const std::byte*>(frame.byte_arena_.data());
            storage.byte_arena_.assign(bytes_begin, bytes_begin + frame.byte_arena_.size());
        }
        const std::size_t dec_count = frame.decimals_bytes_.size() / cache_decimal_wire_bytes;
        storage.decimals_.reserve(dec_count);
        for (std::size_t index = 0; index < dec_count; ++index) {
            const char* const ptr = frame.decimals_bytes_.data() + index * cache_decimal_wire_bytes;
            const auto hi = read_le_unchecked<std::uint64_t>(ptr);
            const auto lo = read_le_unchecked<std::uint64_t>(ptr + sizeof(std::uint64_t));
            const auto scale = static_cast<std::uint8_t>(static_cast<unsigned char>(ptr[2U * sizeof(std::uint64_t)]));
            const auto neg = static_cast<std::uint8_t>(static_cast<unsigned char>(ptr[2U * sizeof(std::uint64_t) + 1U]));
            storage.decimals_.push_back(decimal_parse_access::from_parts(hi, lo, scale, neg == 1U));
        }
        const std::size_t cell_count = frame.row_count_ * frame.col_count_;
        storage.cells_.resize(cell_count);
        for (std::size_t index = 0; index < cell_count; ++index) {
            const char* const ptr = frame.cells_bytes_.data() + index * cache_cell_wire_bytes;
            storage.cells_[index] = db_cell_slot{
                .primary_ = read_le_unchecked<std::uint64_t>(ptr + 1U),
                .secondary_ = read_le_unchecked<std::uint32_t>(ptr + 1U + sizeof(std::uint64_t)),
                .kind_ = static_cast<db_cell_kind>(static_cast<std::uint8_t>(static_cast<unsigned char>(ptr[0]))),
            };
        }
    }
    db_result_access::set_row_count(storage, frame.row_count_);
    db_result_access::finalize_columns(storage);
    return result_value;
}

std::optional<std::string> try_extract_id_generation_tag(std::string_view prefix, std::string_view cache_key) {
    if (!cache_key.starts_with(prefix)) {
        return std::nullopt;
    }
    const auto suffix = cache_key.substr(prefix.size());
    if (!suffix.starts_with(db_cache_id_entry_prefix)) {
        return std::nullopt;
    }
    const auto colon = suffix.rfind(':');
    if (colon == std::string_view::npos || colon + 1U + db_cache_digest_text_bytes != suffix.size()) {
        return std::nullopt;
    }
    std::string tag;
    tag.reserve(db_cache_id_generation_tag_prefix.size() + db_cache_digest_text_bytes);
    tag.append(db_cache_id_generation_tag_prefix).append(suffix.substr(colon + 1U));
    return tag;
}

db_cache_id_invalidation_keys build_db_cache_id_invalidation_keys(
    std::string_view prefix,
    std::span<const std::string_view> ids) {
    for (const auto id : ids) {
        if (id.empty()) {
            throw std::invalid_argument("cache identifier must not be empty");
        }
    }
    std::vector<std::array<char, db_cache_digest_text_bytes>> unique_hashes;
    unique_hashes.reserve(ids.size());
    for (const auto id : ids) {
        std::array<char, db_cache_digest_text_bytes> hex{};
        (void)encode_lower_hex(hex, sha256_of(id));
        unique_hashes.push_back(hex);
    }
    std::ranges::sort(unique_hashes);
    const auto [dup_first, dup_last] = std::ranges::unique(unique_hashes);
    unique_hashes.erase(dup_first, dup_last);

    db_cache_id_invalidation_keys result;
    result.shape_keys_.reserve(unique_hashes.size() * db_cache_shapes.size());
    result.id_gen_keys_.reserve(unique_hashes.size());
    for (const auto& hex : unique_hashes) {
        const std::string_view hex_view(hex.data(), hex.size());
        for (const auto shape : db_cache_shapes) {
            result.shape_keys_.push_back(make_id_key_from_hex(prefix, shape, hex_view));
        }
        result.id_gen_keys_.push_back(make_id_generation_key_from_hex(prefix, hex_view));
    }
    return result;
}

std::string db_cache_generation_key(std::string_view prefix, std::string_view normalized_tag) {
    std::string key;
    key.reserve(prefix.size() + 4U + normalized_tag.size());
    key.append(prefix).append("gen:").append(normalized_tag);
    return key;
}

std::string db_cache_prefix(std::string_view name_space, std::string_view alias, const db_config_storage& config) {
    const auto server_name = config.tls_.server_name_ ? std::string_view(*config.tls_.server_name_) : std::string_view{};
    sha256 identity;
    digest_text(identity, name_space);
    digest_text(identity, alias);
    identity.update_u64_le(static_cast<std::uint64_t>(config.driver_));
    digest_text(identity, config.host_);
    identity.update_u64_le(config.port_);
    digest_text(identity, config.database_);
    digest_text(identity, config.username_);
    digest_text(identity, server_name);
    std::string result_value;
    result_value.reserve(cache_prefix.size() + db_cache_digest_text_bytes + 1U);
    result_value.append(cache_prefix);
    append_lower_hex(result_value, identity.finish());
    result_value.push_back(':');
    return result_value;
}

void append_db_cache_id_keys(std::vector<std::string>& keys, std::string_view prefix, std::string_view id) {
    const auto hash = sha256_of(id);
    std::array<char, db_cache_digest_text_bytes> hex{};
    (void)encode_lower_hex(hex, hash);
    const std::string_view hex_view(hex.data(), hex.size());
    for (const auto shape : db_cache_shapes) {
        keys.push_back(make_id_key_from_hex(prefix, shape, hex_view));
    }
}

std::string db_cache_key(std::string_view prefix, std::string_view id, db_cache_shape shape, std::string_view sql, std::span<const db_value> params, db_driver driver) {
    if (!id.empty()) {
        return make_id_key(prefix, shape, sha256_of(id));
    }
    std::string result_value;
    result_value.reserve(prefix.size() + db_cache_sql_entry_prefix.size() + db_cache_digest_text_bytes);
    result_value.append(prefix);
    sha256 input;
    input.update_u64_le(static_cast<std::uint64_t>(driver));
    digest_text(input, sql);
    input.update_u64_le(params.size());
    for (const auto& value : params) {
        const auto type = value.type();
        const auto type_byte = static_cast<char>(static_cast<unsigned>(type) | (db_value_access::pg_contextual(value) ? 0x80U : 0U));
        input.update({&type_byte, 1});
        switch (type) {
            case db_value_type::null:
                break;
            case db_value_type::string:
                digest_text(input, value.text());
                break;
            case db_value_type::signed_value:
                input.update_u64_le(static_cast<std::uint64_t>(value.signed_value()));
                break;
            case db_value_type::unsigned_value:
                input.update_u64_le(value.unsigned_value());
                break;
            case db_value_type::double_:
                input.update_u64_le(std::bit_cast<std::uint64_t>(value.double_value()));
                break;
            case db_value_type::bool_:
                input.update_u64_le(value.bool_value() ? 1ULL : 0ULL);
                break;
            case db_value_type::bytes:
                digest_bytes(input, value.bytes());
                break;
            case db_value_type::civil_date: {
                const auto d = value.civil_date_value();
                input.update_u64_le(static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<int>(d.year()))));
                input.update_u64_le(static_cast<unsigned>(d.month()));
                input.update_u64_le(static_cast<unsigned>(d.day()));
                break;
            }
            case db_value_type::utc_microseconds:
                input.update_u64_le(static_cast<std::uint64_t>(value.utc_microseconds_value().time_since_epoch().count()));
                break;
            case db_value_type::uuid: {
                const auto uuid_value = value.uuid_value();
                digest_bytes(input, uuid_value.bytes());
                break;
            }
            case db_value_type::decimal: {
                const auto dec = value.decimal_value();
                const auto limbs = unpack_decimal_limbs(dec);
                input.update_u64_le(limbs.hi_);
                input.update_u64_le(limbs.lo_);
                const std::array<char, 2> meta{
                    static_cast<char>(dec.scale()),
                    static_cast<char>(dec.is_negative() ? 1U : 0U),
                };
                input.update(std::string_view(meta.data(), meta.size()));
                break;
            }
        }
    }
    result_value.append(db_cache_sql_entry_prefix);
    append_lower_hex(result_value, input.finish());
    return result_value;
}

}  // namespace ruvia::detail
