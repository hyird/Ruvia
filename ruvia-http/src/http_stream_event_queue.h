#pragma once

#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "http_field_text.h"
#include "ruvia/http_io_buffer.h"

namespace ruvia::detail {

// DATA chunks need not pay for the largest head or SETTINGS event. Each
// other event records how many chunks precede it in this input batch. The
// two cursors keep wire order even when a close or FIN is appended mid-drain.
template <typename event_type, typename chunk_type>
class http_stream_event_queue final {
public:
    [[nodiscard]] bool empty() const noexcept {
        return events_.empty() && !first_chunk_;
    }

    void reserve_event() {
        reserve_geometric(events_, events_.size() + 1);
    }

    void push(event_type&& event) {
        events_.emplace_back(chunk_count(), std::move(event));
    }

    void push_data(chunk_type&& chunk) {
        if (!first_chunk_) {
            first_chunk_.emplace(std::move(chunk));
        } else {
            more_chunks_.push_back(std::move(chunk));
        }
    }

    template <typename make_data_event_type>
    [[nodiscard]] std::optional<event_type> next(const make_data_event_type& make_data_event) {
        std::optional<event_type> result;
        const auto count = chunk_count();
        if (event_offset_ < events_.size() && events_[event_offset_].preceding_chunks_ == chunk_offset_) {
            result.emplace(std::move(events_[event_offset_].event_));
            ++event_offset_;
        } else if (chunk_offset_ < count) {
            // Bind any outstanding credit before committing consumption.
            auto& chunk = chunk_offset_ == 0 ? *first_chunk_ : more_chunks_[chunk_offset_ - 1];
            result.emplace(make_data_event(chunk));
            ++chunk_offset_;
        } else {
            return result;
        }
        if (event_offset_ == events_.size() && chunk_offset_ == count) {
            clear_batch(events_);
            first_chunk_.reset();
            clear_batch(more_chunks_);
            event_offset_ = 0;
            chunk_offset_ = 0;
        }
        return result;
    }

private:
    struct ordered_event final {
        std::size_t preceding_chunks_;
        event_type event_;
    };

    [[nodiscard]] std::size_t chunk_count() const noexcept {
        return static_cast<std::size_t>(first_chunk_.has_value()) + more_chunks_.size();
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

    std::vector<ordered_event> events_;
    // Keep the first slot engaged until the entire batch drains: its index
    // still counts towards following events, even after the chunk moved out.
    std::optional<chunk_type> first_chunk_;
    std::vector<chunk_type> more_chunks_;
    std::size_t event_offset_{0};
    std::size_t chunk_offset_{0};
};

}  // namespace ruvia::detail
