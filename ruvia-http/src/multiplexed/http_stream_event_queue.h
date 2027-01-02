#pragma once

#include <concepts>
#include <cstddef>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "fields/http_field_text.h"
#include "multiplexed/http_binary_message.h"
#include "multiplexed/http_binary_stream.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_response_body.h"

namespace ruvia::detail {

// Only payloads and signals store their wire positions; all gaps are DATA.
// The first signal stays inline, without reserving a full head/SETTINGS slot.
// Appending a close or FIN mid-drain never renumbers earlier entries.
template <typename event_type, typename chunk_type, typename... protocol_signals>
class http_stream_event_queue final {
    struct message_end final {
        http_stream_id stream_id_;
        http_message_content_semantics semantics_;
    };

    using signal_type = std::variant<message_end, http_stream_tunnel_end_event, typename event_type::stream_closed_type, http_stream_request_unprocessed_event, protocol_signals...>;

public:
    [[nodiscard]] bool empty() const noexcept {
        return batch_size() == 0;
    }

    void reserve_signals(std::size_t additional) {
        signals_.reserve(signals_.size() + additional);
    }

    void push(signal_type signal) {
        signals_.push({batch_size(), std::move(signal)});
    }

    void push(event_type&& event) {
        events_.emplace_back(batch_size(), std::move(event));
    }

    void push_data(chunk_type&& chunk) {
        chunks_.push(std::move(chunk));
    }

    [[nodiscard]] binary_response_result receive_response_head(http_stream_id id, binary_stream_state& stream, binary_response_head_decoder& decoder, bool ended, http_multiplex_progress_tracker& progress, bool final_response_has_length = false) {
        if (stream.received_head()) {
            return binary_response_result::invalid_message;
        }
        if (decoder.is_informational()) {
            auto head = decoder.finalize_informational(ended);
            if (!head) {
                return binary_response_result::invalid_message;
            }
            const auto signal = stream.content_signal(head->status());
            push_payload(http_stream_event_access::make<http_stream_informational_head_event>(id, std::move(*head), signal));
            stream.receive_informational(signal);
            if (signal) {
                progress.mark_stream(id);
            }
            return binary_response_result::accepted;
        }
        auto response = decoder.finalize_final(ended);
        if (!response) {
            return binary_response_result::invalid_message;
        }
        const auto signal = stream.content_signal(response->head_.status());
        const auto protocol = decoder.content_semantics() == http_response_content_semantics::connect_tunnel ? stream.connect_response_protocol(response->head_.status(), response->head_.headers(), final_response_has_length) : binary_connect_protocol::none;
        if (protocol == binary_connect_protocol::invalid) {
            return binary_response_result::invalid_message;
        }
        if (stream.datagram_check_pending() && protocol != binary_connect_protocol::datagrams) {
            return binary_response_result::invalid_datagram;
        }
        push_payload(http_stream_event_access::make<http_stream_response_head_event>(id, std::move(response->head_), signal, ended));
        progress.mark_stream(id);
        return stream.receive_final_response(response->content_, protocol);
    }

    // Reserve before submitting an irreversible native header block. The
    // corresponding commit can only append one signal, after all earlier DATA.
    void reserve_connect_acceptance(const binary_stream_state& stream) {
        if (stream.read_ended()) {
            reserve_signals(1);
        }
    }

    void accept_connect(http_stream_id id, binary_stream_state& stream, binary_connect_protocol protocol) {
        stream.accept_connect(protocol);
        if (stream.read_ended()) {
            push(http_stream_event_access::make<http_stream_tunnel_end_event>(id));
        }
    }

    [[nodiscard]] bool finish_read(http_stream_id id, binary_stream_state& stream, binary_trailer_decoder* trailers = nullptr) {
        switch (stream.finish_read()) {
            case binary_read_end::invalid_message:
                return false;
            case binary_read_end::silent:
                return true;
            case binary_read_end::tunnel:
                push(http_stream_event_access::make<http_stream_tunnel_end_event>(id));
                return true;
            case binary_read_end::message:
                break;
        }
        const auto semantics = stream.content_semantics();
        if (trailers != nullptr) {
            // Preserve the original budget even when all fields were filtered.
            push_payload(http_stream_event_access::make<http_stream_message_end_event>(id, std::move(trailers->fields_), semantics, trailers->budget_));
        } else if (!events_.empty() && events_.back().position_ + 1 == batch_size() && !events_.back().end_semantics_) {
            // A head immediately followed by FIN needs only one wire position.
            // Adjacent events can belong to different streams.
            auto& last = events_.back();
            last.end_stream_id_ = id;
            last.end_semantics_ = semantics;
        } else {
            push(message_end{id, semantics});
        }
        return true;
    }

    template <typename lookup_type, typename make_event_type>
    [[nodiscard]] std::optional<event_type> next(const lookup_type& lookup, const make_event_type& make_event) {
        std::optional<event_type> result;
        const auto count = batch_size();
        if (count == 0) {
            return result;
        }
        const auto deliver_end = [&](http_stream_id id, http_message_content_semantics semantics) {
            result.emplace(make_event(http_stream_event_access::make<http_stream_message_end_event>(id, http_header_block{}, semantics)));
        };
        if (event_offset_ < events_.size() && events_[event_offset_].position_ == position_) {
            auto& entry = events_[event_offset_];
            if (entry.payload_delivered_) {
                deliver_end(entry.end_stream_id_, *entry.end_semantics_);
            } else {
                result.emplace(std::move(entry.event_));
                // Only the Expect decision follows batched input. The initial
                // HEADERS flags and already queued DATA/trailers are immutable.
                if (auto* head = result->request_head(); head && head->content() == http_request_content_indication::will_follow) {
                    const auto* stream = lookup(head->stream_id());
                    if (!stream || !stream->message_.request_content_pending()) {
                        http_stream_request_head_access::mark_content_complete(*head);
                    }
                }
                if (entry.end_semantics_) {
                    // Keep this slot current until both deliveries are complete.
                    entry.payload_delivered_ = true;
                    return result;
                }
            }
            ++event_offset_;
        } else if (signal_offset_ < signals_.size() && signals_[signal_offset_].position_ == position_) {
            std::visit([&]<typename value_type>(value_type& signal) {
                if constexpr (std::same_as<value_type, message_end>) {
                    deliver_end(signal.stream_id_, signal.semantics_);
                } else {
                    result.emplace(make_event(std::move(signal)));
                }
            }, signals_[signal_offset_].value_);
            ++signal_offset_;
        } else {
            // Bind any outstanding credit before committing consumption.
            auto& chunk = chunks_[position_ - event_offset_ - signal_offset_];
            result.emplace(make_event(std::move(chunk)));
        }
        if (++position_ == count) {
            clear_batch(events_);
            chunks_.clear();
            signals_.clear();
            event_offset_ = 0;
            signal_offset_ = 0;
            position_ = 0;
        }
        return result;
    }

private:
    template <typename payload_type>
    void push_payload(payload_type&& payload) {
        push(http_stream_event_access::make<event_type>(std::forward<payload_type>(payload)));
    }

    struct ordered_event final {
        std::size_t position_;
        event_type event_;
        http_stream_id end_stream_id_{};
        std::optional<http_message_content_semantics> end_semantics_{};
        bool payload_delivered_{false};
    };

    struct ordered_signal final {
        std::size_t position_;
        signal_type value_;
    };

    [[nodiscard]] std::size_t batch_size() const noexcept {
        return events_.size() + chunks_.size() + signals_.size();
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

        void reserve(std::size_t count) {
            if (count > 1) {
                reserve_geometric(more_, count - 1);
            }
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
    inline_batch<ordered_signal> signals_;
    std::size_t event_offset_{0};
    std::size_t signal_offset_{0};
    std::size_t position_{0};
};

}  // namespace ruvia::detail
