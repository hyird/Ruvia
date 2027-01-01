#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_content_length.h"

namespace ruvia {
namespace detail {
class http_multipart_response_body;
}  // namespace detail

// A byte range already resolved against the selected representation.
struct http_byte_range final {
    std::uint64_t offset_{};
    std::uint64_t length_{};

    [[nodiscard]] constexpr std::uint64_t offset() const noexcept {
        return offset_;
    }

    [[nodiscard]] constexpr std::uint64_t length() const noexcept {
        return length_;
    }
};
// coalesce merges overlapping or adjacent ranges into the earliest of them;
// strict_ascending_disjoint keeps every requested range and ignores the whole
// Range field when the ranges are not ascending and disjoint.
enum class http_byte_range_order_policy : std::uint8_t {
    coalesce,
    strict_ascending_disjoint,
};

struct http_byte_range_options final {
    std::size_t max_ranges_{16};
    http_byte_range_order_policy order_policy_{http_byte_range_order_policy::coalesce};
};

// Bounded result for a byte-range set. Inline storage covers up to 16 ranges
// without allocation; larger configured max_ranges_ spill into heap storage.
class http_byte_range_set final {
public:
    static constexpr std::size_t capacity = 16;

    using range = http_byte_range;

    http_byte_range_set() noexcept = default;
    http_byte_range_set(const http_byte_range_set&) = default;
    http_byte_range_set& operator=(const http_byte_range_set&) = default;
    // Moving leaves the source ignored and empty. Self-move is a no-op.
    http_byte_range_set(http_byte_range_set&& other) noexcept;
    http_byte_range_set& operator=(http_byte_range_set&& other) noexcept;

    [[nodiscard]] constexpr bool ignored() const noexcept {
        return ignored_;
    }
    [[nodiscard]] constexpr bool unsatisfiable() const noexcept {
        return !ignored_ && count_ == 0;
    }
    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return count_;
    }
    [[nodiscard]] std::span<const range> ranges() const& noexcept RUVIA_LIFETIMEBOUND {
        return overflow_.empty() ? std::span<const range>(ranges_.data(), count_) : std::span<const range>(overflow_.data(), count_);
    }
    std::span<const range> ranges() const&& = delete;

    [[nodiscard]] const range* begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return ranges().data();
    }
    const range* begin() const&& = delete;

    [[nodiscard]] const range* end() const& noexcept RUVIA_LIFETIMEBOUND {
        return ranges().data() + count_;
    }
    const range* end() const&& = delete;

    // Throws std::out_of_range for index >= size().
    [[nodiscard]] const range& operator[](std::size_t index) const& RUVIA_LIFETIMEBOUND {
        if (index >= count_) {
            throw std::out_of_range("HTTP byte range index out of range");
        }
        return overflow_.empty() ? ranges_[index] : overflow_[index];
    }
    const range& operator[](std::size_t) const&& = delete;

private:
    friend http_byte_range_set resolve_http_byte_range_set(std::string_view, http_content_length, http_byte_range_options);

    range& mutable_at(std::size_t index) noexcept {
        return overflow_.empty() ? ranges_[index] : overflow_[index];
    }

    void append_slot(range value) {
        if (overflow_.empty() && count_ < capacity) {
            ranges_[count_++] = value;
            return;
        }
        if (overflow_.empty()) {
            overflow_.reserve(capacity * 2);
            overflow_.insert(overflow_.end(), ranges_.begin(), ranges_.begin() + count_);
        }
        overflow_.push_back(value);
        count_ = overflow_.size();
    }

    void resize_slots(std::size_t new_count) noexcept {
        count_ = new_count;
        if (!overflow_.empty()) {
            overflow_.resize(new_count);
        }
    }

    std::array<range, capacity> ranges_{};
    std::vector<range> overflow_;
    std::size_t count_{};
    bool ignored_{true};
};

[[nodiscard]] http_byte_range_set resolve_http_byte_range_set(std::string_view field_value, http_content_length representation_length_value, http_byte_range_options options = {});

// Parsed Content-Range: "bytes first-last/total" (RFC 9110 section 14.4).
// Always satisfies first() <= last() && last() < total().
class http_content_range final {
public:
    [[nodiscard]] static constexpr std::optional<http_content_range> try_make(std::uint64_t first, std::uint64_t last, std::uint64_t total) noexcept {
        if (first > last || last >= total) {
            return std::nullopt;
        }
        return http_content_range(first, last, total);
    }

    [[nodiscard]] constexpr std::uint64_t first() const noexcept {
        return first_;
    }
    [[nodiscard]] constexpr std::uint64_t last() const noexcept {
        return last_;
    }
    [[nodiscard]] constexpr std::uint64_t total() const noexcept {
        return total_;
    }
    [[nodiscard]] constexpr std::uint64_t offset() const noexcept {
        return first_;
    }
    [[nodiscard]] constexpr std::uint64_t length() const noexcept {
        return last_ - first_ + 1;
    }
    [[nodiscard]] constexpr http_byte_range range() const noexcept {
        return {first_, last_ - first_ + 1};
    }

    friend constexpr bool operator==(const http_content_range&, const http_content_range&) noexcept = default;

private:
    constexpr http_content_range(std::uint64_t first, std::uint64_t last, std::uint64_t total) noexcept :
        first_(first),
        last_(last),
        total_(total) {}

    std::uint64_t first_;
    std::uint64_t last_;
    std::uint64_t total_;
};

[[nodiscard]] std::optional<http_content_range> parse_http_content_range(std::string_view field_value) noexcept;

[[nodiscard]] std::optional<std::uint64_t> compute_http_byte_range_content_length(std::span<const http_byte_range> ranges, http_content_length representation_length, std::string_view media_type = {}, std::string_view boundary = {}) noexcept;
[[nodiscard]] std::optional<std::uint64_t> compute_http_byte_range_content_length(const http_byte_range_set& ranges, http_content_length representation_length, std::string_view media_type = {}, std::string_view boundary = {}) noexcept;

// Streaming byte-range slicer for single-range 206 bodies and multi-range
// multipart/byteranges streams. Accepts sequential representation chunks (or
// partial chunks starting at a specified representation offset) and appends the
// framed output bytes to the caller's buffer.
class http_byte_range_slicer final {
public:
    http_byte_range_slicer(const http_byte_range_set& ranges, http_content_length representation_length, std::string_view media_type = {}, std::string_view boundary = {});
    http_byte_range_slicer(std::span<const http_byte_range> ranges, http_content_length representation_length, std::string_view media_type = {}, std::string_view boundary = {});
    http_byte_range_slicer(const http_byte_range_slicer&) = default;
    http_byte_range_slicer& operator=(const http_byte_range_slicer& other);
    http_byte_range_slicer(http_byte_range_slicer&& other) noexcept;
    http_byte_range_slicer& operator=(http_byte_range_slicer&& other) noexcept;

    [[nodiscard]] bool multipart() const noexcept {
        return !single_mode_ && ranges_.size() > 1;
    }
    [[nodiscard]] std::uint64_t content_length() const noexcept {
        return content_length_;
    }
    [[nodiscard]] std::string_view content_type() const& noexcept RUVIA_LIFETIMEBOUND {
        return content_type_;
    }
    std::string_view content_type() const&& = delete;
    [[nodiscard]] std::string_view content_range() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::string_view(content_range_.data(), content_range_size_);
    }
    std::string_view content_range() const&& = delete;
    [[nodiscard]] std::uint64_t current_offset() const noexcept {
        return current_offset_;
    }
    [[nodiscard]] bool complete() const noexcept {
        return range_count() != 0 && range_index_ == range_count();
    }

    void write(std::string_view chunk, std::string& output);
    void write(std::uint64_t chunk_offset, std::string_view chunk, std::string& output);
    // Verifies completion; write() already emitted any closing boundary.
    void finish() const;
    void reset(std::uint64_t start_offset = 0) noexcept;

private:
    [[nodiscard]] std::size_t range_count() const noexcept {
        return single_mode_ ? 1U : ranges_.size();
    }
    [[nodiscard]] http_byte_range range_at(std::size_t index) const noexcept {
        return single_mode_ ? single_range_ : ranges_[index];
    }

    http_byte_range single_range_{};
    std::vector<http_byte_range> ranges_;
    std::string media_type_;
    std::string boundary_;
    std::string content_type_;
    std::array<char, 68> content_range_{};
    std::uint8_t content_range_size_{0};
    std::uint8_t delimiter_progress_{0};
    bool single_mode_{false};
    std::uint64_t representation_length_{0};
    std::uint64_t content_length_{0};
    std::uint64_t current_offset_{0};
    std::uint64_t range_progress_{0};
    std::size_t range_index_{0};
};

// Owns copied framing metadata and ordered file-slice descriptors. Observed
// views borrow the plan. Construction and clone propagate allocation failures.
class http_multipart_byte_range_plan final {
public:
    enum class segment_kind : std::uint8_t {
        metadata,
        file,
    };

    struct segment final {
        segment_kind kind_{};
        std::size_t metadata_offset_{};
        std::size_t metadata_length_{};
        std::uint64_t file_offset_{};
        std::uint64_t file_length_{};
    };

    http_multipart_byte_range_plan(const http_multipart_byte_range_plan&) = delete;
    http_multipart_byte_range_plan& operator=(const http_multipart_byte_range_plan&) = delete;
    http_multipart_byte_range_plan(http_multipart_byte_range_plan&&) noexcept = default;
    http_multipart_byte_range_plan& operator=(http_multipart_byte_range_plan&&) = delete;

    [[nodiscard]] std::string_view content_type() const& noexcept RUVIA_LIFETIMEBOUND {
        return state_ == nullptr ? std::string_view{} : std::string_view(state_->framing_.get(), state_->type_size_);
    }
    [[nodiscard]] std::string_view content_type() const&& = delete;
    [[nodiscard]] std::string_view metadata() const& noexcept RUVIA_LIFETIMEBOUND {
        return state_ == nullptr ? std::string_view{} : std::string_view(state_->framing_.get() + state_->type_size_, state_->metadata_size_);
    }
    [[nodiscard]] std::string_view metadata() const&& = delete;
    /// Ordered wire fragments, not multipart parts. Adjacent metadata may share a
    /// descriptor; consumers must not assume a fixed segment count per range.
    [[nodiscard]] std::span<const segment> segments() const& noexcept RUVIA_LIFETIMEBOUND {
        return state_ == nullptr ? std::span<const segment>{} : std::span<const segment>(state_->segments_);
    }
    [[nodiscard]] std::span<const segment> segments() const&& = delete;
    [[nodiscard]] std::uint64_t content_length() const noexcept {
        return state_ == nullptr ? 0 : state_->content_length_;
    }
    [[nodiscard]] http_multipart_byte_range_plan clone() const;

private:
    friend http_multipart_byte_range_plan make_http_multipart_byte_range_plan(const http_byte_range_set&, http_content_length, std::string_view, std::string_view);
    friend class detail::http_multipart_response_body;

    struct storage final {
        // The outer Content-Type precedes the wire metadata. Segment offsets
        // are relative to metadata(), not to the start of this allocation.
        std::unique_ptr<char[]> framing_;
        std::vector<segment> segments_;
        std::size_t type_size_{};
        std::size_t metadata_size_{};
        std::uint64_t content_length_{};
        std::uint64_t file_end_{};
    };

    explicit http_multipart_byte_range_plan(std::unique_ptr<const storage> state) noexcept :
        state_(std::move(state)) {}

    std::unique_ptr<const storage> state_;
};

// Each body part carries Content-Range and, if the selected representation
// has it, Content-Type (RFC 9110 §15.3.7.2). Parts never carry
// Content-Encoding: a slice of a content-coded representation is not itself
// a coded body, so plan_http_representation_response() answers multiple
// ranges of a coded representation with the full representation instead.
[[nodiscard]] http_multipart_byte_range_plan make_http_multipart_byte_range_plan(const http_byte_range_set& ranges, http_content_length representation_length, std::string_view media_type, std::string_view boundary);

}  // namespace ruvia
