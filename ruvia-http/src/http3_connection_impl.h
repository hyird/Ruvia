#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nghttp3/nghttp3.h>

#include "http3_control_extension.h"
#include "http3_output_queue.h"
#include "http_binary_message.h"
#include "http_c_library_memory.h"
#include "http_received_data_target.h"
#include "http_response_framing.h"
#include "indexed_stream_table.h"
#include "ruvia/byte_view.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/outbound_bytes.h"

namespace ruvia::detail {

inline constexpr std::uint64_t max_http3_stream_id = (std::uint64_t{1} << 62) - 1;

[[nodiscard]] constexpr std::optional<std::int64_t> try_http3_stream_id(http_stream_id stream_id) noexcept {
    if (stream_id > max_http3_stream_id || !std::in_range<std::int64_t>(stream_id)) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(stream_id);
}

// Where escaped DATA credits return. Intrusively reference-counted so a credit
// can outlive the codec: the codec detaches the sink before it is destroyed,
// after which returned credit is dropped.
class http3_received_data_ledger final : public http_received_data_target {
public:
    http3_received_data_ledger(http3_received_data_credit_sink sink, void* context) noexcept :
        http_received_data_target(ops_for<http3_received_data_ledger>()),
        sink_(sink),
        context_(context) {}

    void return_credit(http_stream_id stream_id, std::size_t bytes) noexcept {
        if (sink_ != nullptr && bytes != 0) {
            sink_(context_, stream_id, bytes);
        }
    }

    void detach() noexcept {
        sink_ = nullptr;
        context_ = nullptr;
    }

private:
    http3_received_data_credit_sink sink_;
    void* context_;
};

struct http3_engine_options final {
    std::uint64_t max_field_section_size_{64 * 1024};
    std::size_t max_concurrent_streams_{100};
    std::uint64_t qpack_max_dtable_capacity_{4096};
    std::uint64_t qpack_blocked_streams_{16};
    std::size_t max_stream_output_bytes_{256 * 1024};
    bool enable_connect_protocol_{false};
    bool enable_h3_datagram_{false};
    bool own_data_events_{false};
    std::span<const std::string_view> origins_{};
    http3_received_data_credit_sink received_data_credit_sink_{nullptr};
    void* received_data_credit_context_{nullptr};
    http3_frame_observer frame_observer_{nullptr};
    http3_field_observer field_observer_{nullptr};
    void* observer_context_{nullptr};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    http_codec_memory* memory_{nullptr};
    std::size_t max_native_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
};

}  // namespace ruvia::detail

namespace ruvia {

class http3_connection::impl final {
public:
    enum class send_phase : std::uint8_t {
        head_pending,
        head_ended,
        body_open,
        body_ended,
        trailers_ended,
    };

    struct send_progress final {
        std::uint64_t committed_unacked_{0};
        bool fin_committed_{false};
    };

    // Each connection lends one slot per section kind. A stream owns its
    // section separately only when another stream is still using that slot.
    template <typename section_type>
    class field_section final {
    public:
        field_section() noexcept = default;
        field_section(const field_section&) = delete;
        field_section& operator=(const field_section&) = delete;
        field_section(field_section&&) = delete;
        field_section& operator=(field_section&&) = delete;
        ~field_section() {
            reset();
        }

        [[nodiscard]] section_type& acquire(std::optional<section_type>& slot) {
            if (!slot) {
                auto& section = slot.emplace();
                slot_ = &slot;
                return section;
            }
            owned_ = std::make_unique<section_type>();
            return *owned_;
        }

        [[nodiscard]] section_type* get() noexcept {
            return slot_ ? &**slot_ : owned_.get();
        }

        void reset() noexcept {
            if (slot_) {
                std::exchange(slot_, nullptr)->reset();
            } else {
                owned_.reset();
            }
        }

    private:
        std::optional<section_type>* slot_{nullptr};
        std::unique_ptr<section_type> owned_;
    };

    // The reader pins whole chunks, but ACKs return the stream budget by byte.
    class body_output final {
    public:
        void append(byte_view bytes, outbound_bytes* owner);
        void discard_unprovided(outbound_bytes* restore = nullptr) noexcept;
        void acknowledge(std::uint64_t bytes);

        [[nodiscard]] byte_view provide() & noexcept RUVIA_LIFETIMEBOUND;
        [[nodiscard]] bool has_unprovided() const noexcept {
            return chunks_.has_unprovided();
        }
        [[nodiscard]] std::size_t pending_bytes() const noexcept {
            return pending_bytes_;
        }

    private:
        // Use the space already needed by an adopted buffer for short copies.
        static constexpr std::size_t inline_capacity = sizeof(outbound_bytes) - sizeof(std::size_t);
        struct inline_run final {
            std::array<std::byte, inline_capacity> bytes_;
            std::size_t size_{0};
        };
        using chunk = std::variant<outbound_bytes, inline_run, std::vector<std::byte>>;
        [[nodiscard]] static byte_view view(const chunk& value RUVIA_LIFETIMEBOUND) noexcept;
        void append_copy(byte_view bytes);

        detail::http3_output_queue<chunk> chunks_;
        std::size_t ack_offset_{0};
        std::size_t pending_bytes_{0};
    };

    struct stream_state final {
        stream_state() noexcept :
            building_header_size_(0) {}

        body_output body_;
        field_section<detail::binary_header_decoder> header_;
        // Trailer fields and the charged budget stay together until FIN.
        field_section<detail::binary_trailer_decoder> trailers_;
        std::size_t building_field_count_{0};
        detail::binary_field_section_size building_header_size_;
        send_progress progress_;
        detail::http_local_content_state local_content_;
        detail::http_remote_content_state remote_content_;
        std::optional<http3_error_code> local_abort_error_;
        std::optional<http_stream_close_source> abort_source_;
        // QPACK observation can outlive a rejected decoder, but ends before
        // the decoded trailers are handed off at FIN.
        std::optional<http3_field_section_kind> decoding_section_;
        http_known_method request_method_{http_known_method::unknown};
        send_phase send_phase_{send_phase::head_pending};
        detail::http_request_continue_gate request_continue_gate_;
        bool bare_fin_offered_{false};
        bool received_head_{false};
        bool received_informational_head_{false};
        bool read_finished_{false};
        bool tunnel_active_{false};
        // Server: the decoded WebSocket request head did not carry FIN.
        bool websocket_bootstrap_{false};
        bool early_data_{false};
        bool read_aborted_{false};
        bool write_aborted_{false};
        bool transport_write_blocked_{false};
        bool body_reader_blocked_{false};
        // Client: reported as http_stream_request_unprocessed_event; no later
        // event names the stream.
        bool unprocessed_{false};

        [[nodiscard]] bool is_connect_request() const noexcept {
            return request_method_ == http_known_method::connect;
        }
        [[nodiscard]] bool head_submitted() const noexcept {
            return send_phase_ != send_phase::head_pending;
        }
        [[nodiscard]] bool body_open() const noexcept {
            return !write_aborted_ && send_phase_ == send_phase::body_open;
        }
        // A pending client CONNECT may send FIN, but not DATA before the 2xx.
        [[nodiscard]] bool data_allowed(http_connection_role role) const noexcept {
            return role != http_connection_role::client || !is_connect_request() || tunnel_active_;
        }
        [[nodiscard]] bool body_finished() const noexcept {
            return send_phase_ == send_phase::body_ended || send_phase_ == send_phase::trailers_ended;
        }
        [[nodiscard]] bool write_open_on_transport() const noexcept {
            return !write_aborted_ && !progress_.fin_committed_;
        }
        [[nodiscard]] bool read_open_on_transport() const noexcept {
            return !read_aborted_ && !read_finished_;
        }
        [[nodiscard]] bool websocket_bootstrap_pending() const noexcept {
            return websocket_bootstrap_ && !head_submitted() && read_open_on_transport() && write_open_on_transport();
        }
        [[nodiscard]] bool received_any_response_head() const noexcept {
            return received_head_ || received_informational_head_;
        }
    };

    using stream_table = detail::indexed_stream_table<std::int64_t, stream_state>;

    class bare_fin_tracker final {
    public:
        static constexpr std::size_t inline_capacity = 8;

        [[nodiscard]] bool has_unblocked() const noexcept {
            return unblocked_count_ != 0;
        }

        void add(std::int64_t stream_id, bool blocked) {
            if (!overflow_.empty()) {
                detail::reserve_geometric(overflow_, overflow_.size() + 1);
                overflow_.push_back(stream_id);
            } else if (inline_size_ < inline_capacity) {
                inline_[inline_size_++] = stream_id;
            } else {
                overflow_.reserve(inline_capacity * 2);
                overflow_.assign(inline_.begin(), inline_.end());
                overflow_.push_back(stream_id);
                inline_size_ = 0;
            }
            if (!blocked) {
                ++unblocked_count_;
            }
        }

        void remove(std::int64_t stream_id, bool was_blocked) noexcept {
            if (!was_blocked) {
                --unblocked_count_;
            }
            if (!overflow_.empty()) {
                for (std::size_t i = 0; i < overflow_.size(); ++i) {
                    if (overflow_[i] == stream_id) {
                        overflow_.erase(overflow_.begin() + static_cast<std::ptrdiff_t>(i));
                        return;
                    }
                }
                return;
            }
            for (std::size_t i = 0; i < inline_size_; ++i) {
                if (inline_[i] == stream_id) {
                    for (std::size_t j = i + 1; j < inline_size_; ++j) {
                        inline_[j - 1] = inline_[j];
                    }
                    --inline_size_;
                    return;
                }
            }
        }

        void on_blocked() noexcept {
            --unblocked_count_;
        }

        void on_unblocked() noexcept {
            ++unblocked_count_;
        }

        [[nodiscard]] std::span<const std::int64_t> stream_ids() const noexcept {
            return !overflow_.empty()
                ? std::span<const std::int64_t>(overflow_.data(), overflow_.size())
                : std::span<const std::int64_t>(inline_.data(), inline_size_);
        }

    private:
        std::array<std::int64_t, inline_capacity> inline_{};
        std::vector<std::int64_t> overflow_;
        std::size_t inline_size_{0};
        std::size_t unblocked_count_{0};
    };

    // Zero-allocation wire scanner extracting Prioritized Element IDs from
    // RFC 9218 PRIORITY_UPDATE (0xf0700) frames on the peer's control stream.
    class peer_control_priority_scanner final {
    public:
        void scan(std::int64_t stream_id, std::span<const std::byte> bytes, detail::http_multiplex_progress_tracker& progress) noexcept {
            if (bytes.empty() || (stream_id & 3) != 2) {
                return;
            }
            if (control_stream_id_.has_value()) {
                if (stream_id == *control_stream_id_) {
                    scan_control_frames(bytes, progress);
                }
                return;
            }
            for (std::size_t i = 0; i < ignored_count_; ++i) {
                if (ignored_streams_[i] == stream_id) {
                    return;
                }
            }
            uni_type_reader* reader = nullptr;
            std::size_t reader_index = 0;
            for (; reader_index < pending_count_; ++reader_index) {
                if (pending_types_[reader_index].stream_id_ == stream_id) {
                    reader = &pending_types_[reader_index];
                    break;
                }
            }
            if (reader == nullptr) {
                if (pending_count_ >= pending_types_.size()) {
                    return;
                }
                reader_index = pending_count_++;
                pending_types_[reader_index] = {.stream_id_ = stream_id};
                reader = &pending_types_[reader_index];
            }
            std::size_t offset = 0;
            while (offset < bytes.size()) {
                const auto byte = static_cast<std::uint8_t>(bytes[offset++]);
                if (reader->size_ == 0) {
                    reader->size_ = static_cast<std::uint8_t>(1U << (byte >> 6));
                    reader->value_ = byte & 0x3fU;
                    reader->read_ = 1;
                } else {
                    reader->value_ = (reader->value_ << 8) | byte;
                    ++reader->read_;
                }
                if (reader->read_ != reader->size_) {
                    continue;
                }
                const std::uint64_t stream_type = reader->value_;
                pending_types_[reader_index] = pending_types_[--pending_count_];
                if (stream_type == 0) {
                    control_stream_id_ = stream_id;
                    pending_count_ = 0;
                    ignored_count_ = 0;
                    scan_control_frames(bytes.subspan(offset), progress);
                } else if (ignored_count_ < ignored_streams_.size()) {
                    ignored_streams_[ignored_count_++] = stream_id;
                }
                return;
            }
        }

        void forget_stream(std::int64_t stream_id) noexcept {
            if (control_stream_id_.has_value()) {
                return;
            }
            for (std::size_t i = 0; i < pending_count_; ++i) {
                if (pending_types_[i].stream_id_ == stream_id) {
                    pending_types_[i] = pending_types_[--pending_count_];
                    break;
                }
            }
            for (std::size_t i = 0; i < ignored_count_; ++i) {
                if (ignored_streams_[i] == stream_id) {
                    ignored_streams_[i] = ignored_streams_[--ignored_count_];
                    break;
                }
            }
        }

    private:
        enum class frame_phase : std::uint8_t {
            frame_type,
            frame_length,
            element_id,
            skip_payload,
        };

        struct uni_type_reader final {
            std::int64_t stream_id_{-1};
            std::uint8_t size_{0};
            std::uint8_t read_{0};
            std::uint64_t value_{0};
        };

        void scan_control_frames(std::span<const std::byte> bytes, detail::http_multiplex_progress_tracker& progress) noexcept {
            std::size_t offset = 0;
            while (offset < bytes.size()) {
                if (phase_ == frame_phase::skip_payload) {
                    const auto skipped = static_cast<std::size_t>((std::min)(remaining_, static_cast<std::uint64_t>(bytes.size() - offset)));
                    offset += skipped;
                    remaining_ -= skipped;
                    if (remaining_ == 0) {
                        phase_ = frame_phase::frame_type;
                    }
                    continue;
                }
                const auto byte = static_cast<std::uint8_t>(bytes[offset++]);
                if (phase_ == frame_phase::element_id) {
                    --remaining_;
                }
                if (varint_size_ == 0) {
                    varint_size_ = static_cast<std::uint8_t>(1U << (byte >> 6));
                    value_ = byte & 0x3fU;
                    varint_read_ = 1;
                } else {
                    value_ = (value_ << 8) | byte;
                    ++varint_read_;
                }
                if (varint_read_ != varint_size_) {
                    if (phase_ == frame_phase::element_id && remaining_ == 0) {
                        varint_size_ = 0;
                        phase_ = frame_phase::frame_type;
                    }
                    continue;
                }
                varint_size_ = 0;
                if (phase_ == frame_phase::frame_type) {
                    type_ = value_;
                    phase_ = frame_phase::frame_length;
                } else if (phase_ == frame_phase::frame_length) {
                    remaining_ = value_;
                    if (remaining_ == 0) {
                        phase_ = frame_phase::frame_type;
                    } else if (type_ == static_cast<std::uint64_t>(http3_frame_type::priority_update_request)) {
                        phase_ = frame_phase::element_id;
                    } else {
                        phase_ = frame_phase::skip_payload;
                    }
                } else {
                    if ((value_ & 3U) == 0 && value_ <= detail::max_http3_stream_id) {
                        progress.mark_stream(value_);
                    }
                    phase_ = remaining_ == 0 ? frame_phase::frame_type : frame_phase::skip_payload;
                }
            }
        }

        std::optional<std::int64_t> control_stream_id_;
        std::array<uni_type_reader, 16> pending_types_{};
        std::array<std::int64_t, 16> ignored_streams_{};
        std::size_t pending_count_{0};
        std::size_t ignored_count_{0};
        frame_phase phase_{frame_phase::frame_type};
        std::uint8_t varint_size_{0};
        std::uint8_t varint_read_{0};
        std::uint64_t value_{0};
        std::uint64_t type_{0};
        std::uint64_t remaining_{0};
    };

    struct conn_deleter final {
        void operator()(nghttp3_conn* conn) const noexcept {
            nghttp3_conn_del(conn);
        }
    };

    // The codec's reference to its credit ledger, released even when the
    // constructor fails after acquiring it.
    struct credit_ledger_reference final {
        explicit credit_ledger_reference(detail::http3_received_data_ledger& ledger) noexcept :
            ledger_(ledger) {}
        credit_ledger_reference(const credit_ledger_reference&) = delete;
        credit_ledger_reference& operator=(const credit_ledger_reference&) = delete;
        ~credit_ledger_reference() {
            ledger_.detach();
            ledger_.release();
        }
        detail::http3_received_data_ledger& ledger_;
    };

    impl(http_connection_role role, const detail::http3_engine_options& options, std::uint64_t initial_client_stream_limit, detail::http_c_library_memory* shared_memory = nullptr);
    ~impl();
    impl(const impl&) = delete;
    impl& operator=(const impl&) = delete;

    // --- lifecycle & status mapping (http3_connection.cpp) --------------------
    [[nodiscard]] http3_transport_result fail(int library_error) noexcept;
    [[nodiscard]] http3_transport_status transport_status_from(int result) noexcept;
    // The native ID for a transport stream operation, or the status it reports
    // on a failed connection or an out-of-range ID.
    [[nodiscard]] tl::expected<std::int64_t, http3_transport_status> transport_stream_id(http_stream_id stream_id) const noexcept {
        if (connection_error_) {
            return tl::unexpected(http3_transport_status::closed);
        }
        const auto native_id = detail::try_http3_stream_id(stream_id);
        if (!native_id) {
            return tl::unexpected(http3_transport_status::invalid_state);
        }
        return *native_id;
    }
    [[nodiscard]] send_progress* find_send_progress(std::int64_t stream_id) noexcept {
        if ((stream_id & 2) != 0) {
            for (auto& stream : local_unidirectional_output_) {
                if (stream.id_ == stream_id) {
                    return &stream.progress_;
                }
            }
        } else if (auto* stream = find_stream(stream_id)) {
            return &stream->progress_;
        }
        return nullptr;
    }
    void discard_output_offer(std::int64_t stream_id) noexcept {
        if (output_offer_ && output_offer_->id_ == stream_id) {
            output_offer_.reset();
        }
    }
    void forget_bare_fin(std::int64_t stream_id, stream_state& stream) noexcept {
        if (std::exchange(stream.bare_fin_offered_, false)) {
            bare_fins_.remove(stream_id, stream.transport_write_blocked_);
        }
    }
    void abort_stream_write(std::int64_t stream_id, stream_state& stream) noexcept {
        discard_output_offer(stream_id);
        forget_bare_fin(stream_id, stream);
        stream.write_aborted_ = true;
        // QUIC can still own buffers published before the reset request.
        // Only discard DATA that has never been handed to nghttp3.
        stream.body_.discard_unprovided();
        nghttp3_conn_shutdown_stream_write(connection_.get(), stream_id);
    }
    void abort_stream_read(std::int64_t stream_id, stream_state& stream);
    [[nodiscard]] http_submit_status submit_status_from(int result) noexcept;
    void throw_if_no_memory(int result);
    void rethrow_callback_error();

    template <typename function_type>
    static int callback_guard(impl& self, function_type&& function) noexcept {
        try {
            function();
            return 0;
        } catch (...) {
            self.callback_error_ = std::current_exception();
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
    }

    template <typename event_type>
    void publish(event_type event) {
        events_.push_back(http3_event(std::move(event)));
    }

    void publish_action(std::int64_t stream_id, http3_transport_action action, http3_error_code error, http3_transport_action_origin origin) {
        publish(http3_transport_action_event(static_cast<http_stream_id>(stream_id), action, error, origin));
    }

    [[nodiscard]] stream_state& ensure_stream(std::int64_t stream_id) {
        return *streams_.try_emplace(stream_id).first;
    }

    [[nodiscard]] stream_state* find_stream(std::int64_t stream_id) noexcept {
        return streams_.find(stream_id);
    }

    [[nodiscard]] const stream_state* find_stream(std::int64_t stream_id) const noexcept {
        return streams_.find(stream_id);
    }

    void abandon_header_block(stream_state& stream) noexcept;
    [[nodiscard]] stream_state* stream_for_shutdown(std::int64_t stream_id);
    void reset_drained_events(bool preserve_packet_events = false) noexcept;

    // --- inbound decoding & callbacks (http3_inbound.cpp) ---------------------
    struct open_stream_halves final {
        bool read_{false};
        bool write_{false};
    };

    void observe_field(std::int64_t stream_id, stream_state& stream, http3_field_observation_phase phase, std::string_view name = {}, std::string_view value = {}) const noexcept;
    void observe_frames(std::int64_t stream_id, std::span<const std::byte> bytes);
    void reject_received_message(std::int64_t stream_id, stream_state& stream);
    void report_unprocessed(std::int64_t stream_id, stream_state& stream, open_stream_halves open_halves);
    [[nodiscard]] bool publish_received_response_head(std::int64_t stream_id, stream_state& stream, detail::binary_response_head_decoder& decoder, bool stream_ended);
    void finalize_request_head_section(std::int64_t stream_id, stream_state& stream, detail::binary_request_head_decoder& decoder, bool stream_ended);
    void report_goaway_unprocessed(std::int64_t goaway_id);
    [[nodiscard]] http3_transport_status publish_peer_termination(std::int64_t stream_id, std::optional<http3_error_code> peer_error, http3_transport_action action, open_stream_halves remaining_open);

    static int recv_settings_callback(nghttp3_conn*, const nghttp3_proto_settings* settings, void* user_data) noexcept;
    static int recv_data_callback(nghttp3_conn*, std::int64_t stream_id, const std::uint8_t* data, std::size_t size, void* user_data, void* stream_user_data) noexcept;
    static int deferred_consume_callback(nghttp3_conn*, std::int64_t stream_id, std::size_t bytes, void* user_data, void*) noexcept;
    static int begin_section(impl& self, nghttp3_conn* connection, std::int64_t stream_id, http3_field_section_kind kind) noexcept;
    static int begin_headers_callback(nghttp3_conn* connection, std::int64_t stream_id, void* user_data, void*) noexcept;
    static int begin_trailers_callback(nghttp3_conn* connection, std::int64_t stream_id, void* user_data, void*) noexcept;
    static int recv_header_callback(nghttp3_conn*, std::int64_t stream_id, std::int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, std::uint8_t, void* user_data, void* stream_user_data) noexcept;
    static int end_headers_callback(nghttp3_conn*, std::int64_t stream_id, int fin, void* user_data, void* stream_user_data) noexcept;
    static int stop_sending_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept;
    static int reset_stream_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept;
    static int end_stream_callback(nghttp3_conn*, std::int64_t stream_id, void* user_data, void* stream_user_data) noexcept;
    static int shutdown_callback(nghttp3_conn*, std::int64_t id, void* user_data) noexcept;
    static int recv_origin_callback(nghttp3_conn*, const std::uint8_t* origin, std::size_t size, void* user_data) noexcept;
    static int end_origin_callback(nghttp3_conn*, void* user_data) noexcept;
    static int stream_close_callback(nghttp3_conn*, std::uint32_t flags, std::int64_t stream_id, std::uint64_t receive_error, std::uint64_t send_error, void* user_data, void* stream_user_data) noexcept;

    // --- outbound submission & pull body (http3_submit.cpp) -------------------
    static int acked_stream_data_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t bytes, void* user_data, void* stream_user_data) noexcept;
    static nghttp3_ssize read_body_callback(nghttp3_conn*, std::int64_t, nghttp3_vec* vectors, std::size_t vector_count, std::uint32_t* flags, void*, void* stream_user_data) noexcept;

    struct head_content final {
        bool ends_with_head_;
        std::optional<std::uint64_t> content_length_{};
    };

    [[nodiscard]] http_submit_status submit_head(std::int64_t stream_id, std::span<const nghttp3_nv> fields, http_connection_role sender, head_content content);
    [[nodiscard]] http_submit_status submit_regular_request(std::int64_t stream_id, const http_request_head_view& request);
    [[nodiscard]] http_submit_status submit_connect_request(std::int64_t stream_id, std::string_view authority, std::span<const http_header_view> headers, http_request_field_source source);
    [[nodiscard]] http_submit_status submit_extended_connect_request(std::int64_t stream_id, const http_request_head_view& request, std::string_view authority);
    [[nodiscard]] std::optional<http_response_head_error> response_head_admission_error(std::int64_t stream_id, std::optional<http_status_code> final_status = std::nullopt) noexcept;
    [[nodiscard]] static http_response_head_error head_error_from(http_submit_status status) noexcept;
    [[nodiscard]] std::uint64_t outbound_field_limit() const noexcept;
    [[nodiscard]] std::optional<http_response_head_error> submit_final_response(std::int64_t stream_id, const http_response& response, const detail::http_framed_response_head_plan& plan, head_content content, std::optional<std::time_t> generated_date);
    enum class content_submission_block : std::uint8_t {
        closed,
        expectation_pending,
    };

    [[nodiscard]] tl::expected<stream_state*, content_submission_block> content_submission_stream(std::int64_t stream_id);
    [[nodiscard]] tl::expected<stream_state*, http_finish_status> finishable_stream(std::int64_t stream_id);
    [[nodiscard]] http_finish_status finish_status_from(int result) noexcept;
    [[nodiscard]] int resume_body_stream(std::int64_t stream_id, stream_state& stream) noexcept;
    [[nodiscard]] http_finish_status end_body_stream(std::int64_t stream_id, stream_state& stream);
    template <typename trailers_type>
    [[nodiscard]] http_finish_status submit_trailers(http_stream_id stream_id, const trailers_type& trailers);

    http_connection_role role_;
    std::optional<detail::http_c_library_memory> owned_memory_;
    detail::http_c_library_memory* memory_{nullptr};
    nghttp3_mem memory_table_{};
    std::uint64_t max_field_section_size_;
    std::size_t max_stream_output_bytes_;
    bool enable_connect_protocol_;
    bool own_data_events_;
    bool enable_h3_datagram_;
    http_request_target_policy request_target_policy_;
    http3_frame_observer frame_observer_;
    http3_field_observer field_observer_;
    void* observer_context_;
    // Declared before events_ so queued credits never outlive it.
    credit_ledger_reference credit_ledger_;
    std::optional<http3_peer_settings> peer_settings_;
    std::optional<http3_peer_settings> remembered_settings_;
    // nghttp3 copies the vector descriptor but borrows the bytes until deletion.
    std::unique_ptr<std::uint8_t[]> initial_origin_payload_;
    std::unique_ptr<nghttp3_conn, conn_deleter> connection_;
    std::vector<http3_event> events_;
    std::size_t event_offset_{0};
    // The borrowed slots outlive all streams, including on connection failure.
    std::optional<detail::binary_header_decoder> inline_header_;
    std::optional<detail::binary_trailer_decoder> inline_trailers_;
    stream_table streams_;
    // Per received stream, only with a frame observer.
    struct stream_frame_scanner final {
        std::int64_t stream_id_{0};
        detail::http3_received_frame_scanner scanner_;
    };
    std::vector<stream_frame_scanner> frame_scanners_;
    std::uint64_t frame_observation_sequence_{0};
    std::optional<std::int64_t> control_stream_id_;
    struct local_unidirectional_output final {
        std::int64_t id_{-1};
        send_progress progress_;
    };
    std::array<local_unidirectional_output, 3> local_unidirectional_output_{};
    enum class output_kind : std::uint8_t {
        native,
        native_fin,
        origin,
    };
    struct output_offer final {
        std::int64_t id_;
        std::size_t bytes_;
        output_kind kind_;
    };
    std::optional<output_offer> output_offer_;
    bare_fin_tracker bare_fins_;
    peer_control_priority_scanner priority_scanner_;
    detail::http_multiplex_progress_tracker progress_;
    std::optional<std::int64_t> input_stream_id_;
    std::vector<std::int64_t> deferred_read_shutdowns_;
    detail::http3_control_extension_output control_output_;
    std::optional<http_origin_advertisement> building_origins_;
    std::uint64_t building_origin_bytes_{0};
    std::uint64_t received_stream_progress_{0};
    std::size_t active_header_blocks_{0};
    std::optional<http3_error_code> connection_error_;
    std::exception_ptr callback_error_;
    bool control_streams_bound_{false};
    bool packet_input_{false};
    bool suppress_transport_callbacks_{false};
    bool local_draining_{false};
    bool local_drain_final_{false};
    bool final_goaway_submitted_{false};
    bool peer_draining_{false};
};

}  // namespace ruvia
