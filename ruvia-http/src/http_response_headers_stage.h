#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_message_access.h"
#include "response_header_batch.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_response_headers.h"

namespace ruvia::detail {

[[nodiscard]] const http_field_classification& classify_response_header(std::string_view key, std::string_view value);
void validate_response_header_syntax(const http_field_classification& field, std::string_view key, std::string_view value);
void validate_response_header_value(http_field_kind kind, std::string_view value);

}  // namespace ruvia::detail

namespace ruvia {

struct http_response_headers::set_cookie_storage_key final {
    std::string_view wire_prefix_{};
    std::string_view name_;
    std::string_view path_;  // Empty selects the default path.
    std::string_view domain_;
    bool partitioned_;

    [[nodiscard]] static std::optional<set_cookie_storage_key> parse(std::string_view value) noexcept {
        const auto parsed = parse_set_cookie(value);
        if (!parsed || !is_valid_http_header_name(parsed->name())) {
            return std::nullopt;
        }
        return set_cookie_storage_key{
            .name_ = parsed->name(),
            .path_ = parsed->path(),
            .domain_ = parsed->domain(),
            .partitioned_ = parsed->has(http_set_cookie_attribute::partitioned),
        };
    }

    [[nodiscard]] bool matches(std::string_view value) const noexcept {
        // Stored field values have no leading OWS. Reject unrelated names
        // before parsing attributes; the parser handles OWS before '='.
        if (!value.starts_with(wire_prefix_) || !value.substr(wire_prefix_.size()).starts_with(name_)) {
            return false;
        }
        const auto parsed = parse_set_cookie(value);
        return parsed && parsed->name().size() == wire_prefix_.size() + name_.size() && parsed->has(http_set_cookie_attribute::partitioned) == partitioned_ && parsed->path() == path_ && http_ascii_equals_ignore_case(parsed->domain(), domain_);
    }
};

// A transfer borrows the independent source until commit. A replacement
// edits one slot; consecutive additions share a single source range.
class http_response_headers::descriptor_stage final {
    using source_range = std::span<const http_response_header>;
    using known_field = detail::http_response_header_batch_access::known_field;

    struct overwrite final {
        const char* name_;
        const char* value_;
    };

    struct staged_edit final {
        std::size_t index_;
        std::variant<overwrite, source_range, http_response_header, const known_field*> field_;
    };

    // Validated names are nonempty and contiguous with their values.
    [[nodiscard]] static std::size_t text_size(const http_response_header& field) noexcept {
        return static_cast<std::size_t>(field.name_size_) + field.value_size_;
    }

    static void copy_text(http_response_header& field, char*& cursor) noexcept {
        const auto size = text_size(field);
        std::memcpy(cursor, field.bytes_, size);
        field.bytes_ = cursor;
        cursor += size;
    }

public:
    // Clones and transfers share the same layout. A single owned line can
    // free its own allocation, leaving the block slot for a later batch.
    class text_plan final {
    public:
        void add(std::size_t size) {
            if (size > (std::numeric_limits<std::size_t>::max)() - bytes_) {
                throw std::length_error("HTTP response header table is too large");
            }
            bytes_ += size;
            ++count_;
        }

        void add(source_range fields) {
            for (const auto& field : fields) {
                if (field.owned_) {
                    add(text_size(field));
                }
            }
        }

        void copy(http_response_header& field, const http_header_view& input, char*& cursor) const noexcept {
            std::memcpy(cursor, input.name().data(), input.name().size());
            if (!input.value().empty()) {
                std::memcpy(cursor + input.name().size(), input.value().data(), input.value().size());
            }
            field.bytes_ = cursor;
            field.value_size_ = static_cast<std::uint32_t>(input.value().size());
            field.owned_ = true;
            field.block_owned_ = count_ > 1;
            cursor += text_size(field);
        }

        [[nodiscard]] std::unique_ptr<char[]> allocate() const {
            return bytes_ == 0 ? nullptr : std::make_unique_for_overwrite<char[]>(bytes_);
        }

        void copy(http_response_header& field, char*& cursor) const noexcept {
            if (field.owned_) {
                copy_text(field, cursor);
                field.block_owned_ = count_ > 1;
            }
        }

        void commit(http_response_headers& owner, std::unique_ptr<char[]> block) const noexcept {
            if (count_ > 1) {
                owner.bulk_ = std::move(block);
                owner.bulk_live_count_ = count_;
            } else {
                (void)block.release();
            }
        }

    private:
        std::size_t bytes_{0};
        std::size_t count_{0};
    };

    // Indices refer to the first occurrence. A replacement may change the
    // spelling of the key, but not its ASCII-folded identity.
    class extension_index final {
    public:
        explicit extension_index(std::size_t limit) :
            capacity_(std::bit_ceil(limit * 2)) {
            static_assert(max_http_header_fields <= (std::numeric_limits<std::uint16_t>::max)());
            if (capacity_ <= local_.size()) {
                std::fill_n(local_.begin(), capacity_, std::uint16_t{0});
            } else {
                overflow_ = std::make_unique<std::size_t[]>(capacity_);
            }
        }

        template <typename name_at_type>
        [[nodiscard]] std::optional<std::size_t> find_or_record(std::string_view name, name_at_type name_at, std::optional<std::size_t> insert_at = std::nullopt) noexcept {
            const auto hash = detail::http_ascii_case_insensitive_hash(name);
            const auto probe = [&]<typename index_type>(index_type* names) -> std::optional<std::size_t> {
                auto slot = static_cast<std::size_t>(hash) & (capacity_ - 1);
                while (names[slot] != 0) {
                    const auto index = static_cast<std::size_t>(names[slot]) - 1;
                    if (http_ascii_equals_ignore_case(name_at(index), name)) {
                        return index;
                    }
                    slot = (slot + 1) & (capacity_ - 1);
                }
                if (insert_at) {
                    names[slot] = static_cast<index_type>(*insert_at + 1);
                }
                return std::nullopt;
            };
            return overflow_ ? probe(overflow_.get()) : probe(local_.data());
        }

    private:
        std::size_t capacity_;
        std::array<std::uint16_t, 2 * max_http_header_fields> local_;
        std::unique_ptr<std::size_t[]> overflow_;
    };

    struct batch_slot;
    class batch_index;

    enum class batch_mode : std::uint8_t { apply,
        forward,
        freshen };

    static void build_fields(http_response_headers& result, source_range original, const detail::http_response_header_batch_access::field_update& update, batch_mode mode, std::size_t additional_fields = 0);
    static void pack_fields(http_response_headers& result, source_range original, std::span<const batch_slot> plan);
    static void require_appendable(std::uint32_t bit);
    static void write_field(http_response_headers& owner, std::string_view key, std::string_view value, std::uint32_t known_bit, bool append);

    explicit descriptor_stage(http_response_headers& owner) noexcept :
        owner_(owner),
        original_(owner.data(), owner.size()) {}
    descriptor_stage(const descriptor_stage&) = delete;
    descriptor_stage& operator=(const descriptor_stage&) = delete;
    ~descriptor_stage() noexcept;

    void mark_remove_known_headers(std::uint32_t bits);
    // Distinct known fields and their text stay alive through commit.
    void stage_known(const known_field& input);
    void stage_known(const known_field&&) = delete;
    void stage_weak_etag(std::string_view strong_etag);
    // The caller owns this disposable source by value. Only one packed
    // allocation can belong to a block, so two live packs require copying.
    void apply_owned(http_response_headers& source);
    void stage_transfer(const http_response_headers& source, http_response_header_transfer mode);
    void commit();

private:
    struct slot_mark final {
        bool consumed_;
        bool plural_;
        bool remove_;
    };

    // nullopt skips a line; the original end denotes an addition.
    [[nodiscard]] std::optional<std::size_t> transfer_index(const http_response_header& field, http_response_header_transfer mode, std::optional<std::size_t> first);
    void stage_range(std::size_t index, source_range fields);
    [[nodiscard]] http_response_header transfer_field(http_response_header field, char*& cursor) const noexcept;
    void append(http_response_header field) noexcept;
    void publish(std::unique_ptr<char[]> block) noexcept;
    [[nodiscard]] std::span<slot_mark> ensure_slots();
    void collapse_replaced_slot(std::size_t first, std::uint32_t known_bit, std::string_view key = {});
    void stage_prepared_known(http_response_header prepared, std::optional<std::size_t> first);

    http_response_headers& owner_;
    std::span<const http_response_header> original_;
    http_response_headers* donor_{nullptr};
    detail::http_header_descriptor_storage<slot_mark> slots_;
    detail::http_header_descriptor_storage<staged_edit, inline_capacity> edits_;
    text_plan packed_;
    std::size_t additions_{0};
    std::size_t removed_{0};
};

}  // namespace ruvia
