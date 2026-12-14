#pragma once

#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "http_field_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

// DATA and trailerless ends need not occupy full head/SETTINGS slots. Only
// the other events and ends store their wire positions; all gaps are DATA.
// Appending a close or FIN mid-drain never renumbers earlier entries.
template <typename event_type, typename chunk_type>
class http_stream_event_queue final {
public:
    [[nodiscard]] bool empty() const noexcept {
        return batch_size() == 0;
    }

    void reserve_event() {
        reserve_geometric(events_, events_.size() + 1);
    }

    void push(event_type&& event) {
        events_.emplace_back(batch_size(), std::move(event));
    }

    void push_data(chunk_type&& chunk) {
        chunks_.push(std::move(chunk));
    }

    // A real trailer section retains its original budget even if every
    // field was filtered out. Only an absent section takes this path.
    void push_message_end(http_stream_id id, http_message_content_semantics semantics) {
        ends_.push({batch_size(), id, semantics});
    }

    template <typename make_event_type>
    [[nodiscard]] std::optional<event_type> next(const make_event_type& make_event) {
        std::optional<event_type> result;
        const auto count = batch_size();
        if (count == 0) {
            return result;
        }
        if (event_offset_ < events_.size() && events_[event_offset_].position_ == position_) {
            result.emplace(std::move(events_[event_offset_].event_));
            ++event_offset_;
        } else if (end_offset_ < ends_.size() && ends_[end_offset_].position_ == position_) {
            const auto& end = ends_[end_offset_];
            result.emplace(make_event(http_stream_event_access::make<http_stream_message_end_event>(end.stream_id_, http_field_block{}, end.semantics_)));
            ++end_offset_;
        } else {
            // Bind any outstanding credit before committing consumption.
            auto& chunk = chunks_[position_ - event_offset_ - end_offset_];
            result.emplace(make_event(std::move(chunk)));
        }
        if (++position_ == count) {
            clear_batch(events_);
            chunks_.clear();
            ends_.clear();
            event_offset_ = 0;
            end_offset_ = 0;
            position_ = 0;
        }
        return result;
    }

private:
    struct ordered_event final {
        std::size_t position_;
        event_type event_;
    };

    struct message_end final {
        std::size_t position_;
        http_stream_id stream_id_;
        http_message_content_semantics semantics_;
    };

    [[nodiscard]] std::size_t batch_size() const noexcept {
        return events_.size() + chunks_.size() + ends_.size();
    }

    template <typename entry_type>
    static void clear_batch(std::vector<entry_type>& batch) noexcept {
        // Reuse a sustained burst, then shed its storage when demand falls.
        if (batch.capacity() > http_retained_string_bytes / sizeof(entry_type) && batch.size() < batch.capacity() / 4) {
            std::vector<entry_type>().swap(batch);
        } else {
            batch.clear();
        }
    }

    // The first slot stays engaged through the last delivery: its position
    // still counts after the value moves out.
    template <typename entry_type>
    class inline_batch final {
    public:
        [[nodiscard]] std::size_t size() const noexcept {
            return static_cast<std::size_t>(first_.has_value()) + more_.size();
        }

        void push(entry_type&& entry) {
            if (!first_) {
                first_.emplace(std::move(entry));
            } else {
                more_.push_back(std::move(entry));
            }
        }

        [[nodiscard]] entry_type& operator[](std::size_t index) & noexcept {
            return index == 0 ? *first_ : more_[index - 1];
        }

        void clear() noexcept {
            first_.reset();
            clear_batch(more_);
        }

    private:
        std::optional<entry_type> first_;
        std::vector<entry_type> more_;
    };

    std::vector<ordered_event> events_;
    inline_batch<chunk_type> chunks_;
    inline_batch<message_end> ends_;
    std::size_t event_offset_{0};
    std::size_t end_offset_{0};
    std::size_t position_{0};
};

}  // namespace ruvia::detail
