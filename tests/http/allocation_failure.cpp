#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http1_server_response.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#include "ruvia/http2_hpack.h"
#endif
#if defined(RUVIA_ENABLE_HTTP3)
#include <ngtcp2/ngtcp2.h>

#include "ruvia/http3_connection.h"
#include "ruvia/http3_quic_connection.h"
#endif
#include "ruvia/http_authority.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_cookie_jar.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_range.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server_sent_events.h"
#include "ruvia/http_transfer_coding.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/proxy_protocol.h"
#include "ruvia/url_encoding.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_connection.h"

// Replacement operators belong only to this isolated test executable.
// The thread-local arm confines each fault to one public operation.
namespace {
std::atomic<std::size_t> live_allocations{};
thread_local bool counting = false;
thread_local std::size_t allocation_index = 0;
thread_local std::size_t default_aligned_allocation_bytes = 0;
thread_local std::size_t failure_index = (std::numeric_limits<std::size_t>::max)();
thread_local const void* last_allocation = nullptr;
thread_local const void* observed_allocation = nullptr;
thread_local const ruvia::http_response_head_buffer* observed_head = nullptr;
thread_local bool retired_after_publish = false;

void before_allocation(std::size_t default_aligned_bytes = 0) {
    if (counting) {
        if (allocation_index++ == failure_index) {
            throw std::bad_alloc();
        }
        default_aligned_allocation_bytes += default_aligned_bytes;
    }
}

void observe_retirement(const void* pointer) noexcept {
    if (pointer == observed_allocation) {
        observed_allocation = nullptr;
        retired_after_publish = observed_head->can_append_on_stack(1) && observed_head->view() == "replacement";
    }
}

void release_allocation(void* pointer) noexcept {
    if (pointer != nullptr) {
        observe_retirement(pointer);
        std::free(pointer);
        --live_allocations;
    }
}

void release_aligned_allocation(void* pointer) noexcept {
    if (pointer != nullptr) {
        observe_retirement(pointer);
        void* storage = nullptr;
        std::memcpy(&storage, static_cast<char*>(pointer) - sizeof(storage), sizeof(storage));
        std::free(storage);
        --live_allocations;
    }
}

struct allocation_scope final {
    explicit allocation_scope(std::size_t failure) {
        allocation_index = 0;
        default_aligned_allocation_bytes = 0;
        failure_index = failure;
        counting = true;
    }
    ~allocation_scope() {
        counting = false;
    }
};

// Fail successive allocations on the same prefix, including those that
// publish owned fields after the framing decision.
template <typename parser_type>
[[nodiscard]] auto retry_http1_head(parser_type& parser, std::string_view wire) {
    for (std::size_t failure = 0;; ++failure) {
        try {
            const allocation_scope scope(failure);
            return parser.parse(wire);
        } catch (const std::bad_alloc&) {
            EXPECT_EQ(parser.state(), ruvia::codec_state::active);
        }
    }
}

// MSVC debug strings allocate an iterator proxy even for an empty string.
// Measure it outside fault injection: the default constructor is noexcept.
[[nodiscard]] std::size_t empty_string_allocations() {
    const allocation_scope scope((std::numeric_limits<std::size_t>::max)());
    const std::string empty;
    return allocation_index;
}

#if defined(RUVIA_ENABLE_HTTP2)
void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct outbound_allocation_observation final {
    std::size_t allocations_{};
    bool failed_{};
    bool terminal_{};
};
#endif

[[nodiscard]] bool has_msvc_debug_container_proxies() noexcept {
#if defined(_MSC_VER) && defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    return true;
#else
    return false;
#endif
}

}  // namespace

void* operator new(std::size_t bytes) {
    before_allocation(bytes);
    void* pointer = std::malloc(bytes == 0 ? 1 : bytes);
    if (pointer == nullptr) {
        throw std::bad_alloc();
    }
    ++live_allocations;
    last_allocation = pointer;
    return pointer;
}
void* operator new(std::size_t bytes, std::align_val_t alignment) {
    before_allocation();
    const auto requested_alignment = (std::max)(static_cast<std::size_t>(alignment), sizeof(void*));
    bytes = (std::max)(bytes, std::size_t{1});
    const auto overhead = sizeof(void*) + requested_alignment - 1;
    if (bytes > (std::numeric_limits<std::size_t>::max)() - overhead) {
        throw std::bad_alloc();
    }
    void* storage = std::malloc(bytes + overhead);
    if (storage == nullptr) {
        throw std::bad_alloc();
    }
    void* pointer = static_cast<char*>(storage) + sizeof(storage);
    auto space = bytes + requested_alignment - 1;
    if (std::align(requested_alignment, bytes, pointer, space) == nullptr) {
        std::terminate();
    }
    std::memcpy(static_cast<char*>(pointer) - sizeof(storage), &storage, sizeof(storage));
    ++live_allocations;
    last_allocation = pointer;
    return pointer;
}
void* operator new[](std::size_t bytes) {
    return ::operator new(bytes);
}
void* operator new[](std::size_t bytes, std::align_val_t alignment) {
    return ::operator new(bytes, alignment);
}
void operator delete(void* pointer) noexcept {
    release_allocation(pointer);
}
void operator delete[](void* pointer) noexcept {
    release_allocation(pointer);
}
void operator delete(void* pointer, std::size_t) noexcept {
    release_allocation(pointer);
}
void operator delete[](void* pointer, std::size_t) noexcept {
    release_allocation(pointer);
}
void operator delete(void* pointer, std::align_val_t) noexcept {
    release_aligned_allocation(pointer);
}
void operator delete[](void* pointer, std::align_val_t) noexcept {
    release_aligned_allocation(pointer);
}
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept {
    release_aligned_allocation(pointer);
}
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept {
    release_aligned_allocation(pointer);
}

void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(bytes);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t bytes, const std::nothrow_t&) noexcept {
    try {
        return ::operator new[](bytes);
    } catch (...) {
        return nullptr;
    }
}
void* operator new(std::size_t bytes, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(bytes, alignment);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t bytes, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return ::operator new[](bytes, alignment);
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* pointer, const std::nothrow_t&) noexcept {
    release_allocation(pointer);
}
void operator delete[](void* pointer, const std::nothrow_t&) noexcept {
    release_allocation(pointer);
}
void operator delete(void* pointer, std::align_val_t, const std::nothrow_t&) noexcept {
    release_aligned_allocation(pointer);
}
void operator delete[](void* pointer, std::align_val_t, const std::nothrow_t&) noexcept {
    release_aligned_allocation(pointer);
}

#if defined(RUVIA_ENABLE_HTTP2)
outbound_allocation_observation exercise_warmed_outbound_compression(std::size_t failure, std::optional<std::string_view> final_transfer_encoding = std::nullopt) {
    const auto initial_live = live_allocations.load();
    outbound_allocation_observation observed;
    {
        std::deque<std::string> retained;
        auto client = ruvia::http2_connection::client({});
        auto server = ruvia::http2_connection::server({});
        const auto transfer = [&](ruvia::http2_connection& from, ruvia::http2_connection& to) {
            auto& bytes = retained.emplace_back();
            (void)from.drain_output_batch((std::numeric_limits<std::size_t>::max)(), bytes);
            require(to.feed(bytes) == ruvia::http2_feed_status::accepted, "peer rejected encoded output");
        };
        transfer(client, server);
        transfer(server, client);
        transfer(client, server);
        for (unsigned round = 0; round != 2; ++round) {
            const auto submitted = client.submit_request_head(ruvia::http_request_head_view{.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/fault"});
            require(submitted.has_value(), "request rejected");
            transfer(client, server);
            auto request = server.next_event();
            auto* head = request ? request->request_head() : nullptr;
            require(head != nullptr, "missing request head");
            auto end = server.next_event();
            require(end && end->message_end() != nullptr, "missing request end");
            const std::string value(round == 0 ? 16 : 2000, round == 0 ? 'a' : 'b');
            ruvia::http_response response;
            response.header("x-fault", value);
            response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
            if (round == 1 && final_transfer_encoding) {
                response.header("Transfer-Encoding", *final_transfer_encoding);
            }
            const auto plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
            bool committed = false;
            if (round == 1) {
                allocation_scope scope(failure);
                try {
                    const auto result = server.submit_response_head(head->stream_id(), response, plan);
                    committed = result.has_value();
                } catch (const std::bad_alloc&) {
                    observed.failed_ = true;
                }
                observed.allocations_ = allocation_index;
            } else {
                const auto result = server.submit_response_head(head->stream_id(), response, plan);
                committed = result.has_value();
            }
            observed.terminal_ = server.connection_error().has_value();
            if (observed.failed_ && observed.terminal_) {
                const auto retry = server.submit_response_head(head->stream_id(), response, plan);
                require(!retry && retry.error() == ruvia::http_response_head_error::closed, "fatal compression failure accepted another submission");
            } else {
                if (observed.failed_) {
                    const auto retry = server.submit_response_head(head->stream_id(), response, plan);
                    committed = retry.has_value();
                }
                require(committed, "recoverable preparation failure could not commit");
                transfer(server, client);
                auto received = client.next_event();
                auto* received_head = received ? received->response_head() : nullptr;
                require(received_head != nullptr, "peer lost response header after compression");
                require(!received_head->head().header("transfer-encoding"), "HTTP/1 framing hint reached the peer");
                bool matched = false;
                for (const auto& field : received_head->head().headers()) {
                    if (field.name() == "x-fault") {
                        matched = field.value() == value;
                    }
                }
                require(matched, "peer decoded a stale compressed field");
                auto received_end = client.next_event();
                require(received_end && received_end->message_end() != nullptr, "peer lost response end");
                require(!client.connection_error(), "peer compression state was corrupted");
            }
        }
    }
    require(live_allocations.load() == initial_live, "connection or encoder leaked an allocation");
    return observed;
}
#endif

TEST(Ruvia, http1_response_head_move_publishes_before_retiring_heap_storage) {
    const std::string payload(ruvia::response_head_retained_heap_bytes + 1, 'a');
    ruvia::http_response_head_buffer destination;
    last_allocation = nullptr;
    destination.append(payload);
    const void* const destination_allocation = last_allocation;
    ASSERT_NE(destination_allocation, nullptr);

    ruvia::http_response_head_buffer source;
    source.append("replacement");

    observed_allocation = destination_allocation;
    observed_head = &destination;
    retired_after_publish = false;
    destination = std::move(source);
    observed_allocation = nullptr;
    observed_head = nullptr;

    EXPECT_TRUE(retired_after_publish);
    EXPECT_EQ(destination.view(), "replacement");
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_cookie_completion_allocation_failure_reaches_feed) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate in noexcept moves";
    }
    std::optional<allocation_scope> fault;
    auto server = ruvia::http2_connection::server({
        .header_observer_ = [](void* context, const ruvia::http2_header_metadata& header) noexcept {
        if (header.phase_ == ruvia::http2_header_observation_phase::end) {
            static_cast<std::optional<allocation_scope>*>(context)->emplace(0);
        }
    },
        .observer_context_ = &fault,
    });
    auto client = ruvia::http2_connection::client({});
    const std::string second = "b=" + std::string(1024, 'c');
    // An intervening regular field defers the join to section completion.
    const std::array fields{ruvia::http_header_view{"cookie", "a=1"}, ruvia::http_header_view{"x-tag", "kept"}, ruvia::http_header_view{"cookie", second}};
    ASSERT_TRUE(client.submit_request_head({.authority_ = "example.test", .headers_ = fields}).has_value());
    std::string wire;
    (void)client.drain_output_batch((std::numeric_limits<std::size_t>::max)(), wire);
    EXPECT_THROW((void)server.feed(wire), std::bad_alloc);
    fault.reset();
    EXPECT_EQ(server.connection_error(), ruvia::http2_error_code::internal_error);
}

TEST(Ruvia, http2_full_batch_copy_failure_preserves_pending_data_and_observer) {
    auto client = ruvia::http2_connection::client();
    const auto request = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = ruvia::http_request_content_plan::streaming()});
    ASSERT_TRUE(request.has_value());
    std::string output = "prefix";
    const std::string body(output.capacity() + 1, 'b');
    ASSERT_EQ(client.submit_data(*request, body).consumed_bytes_, body.size());

    std::size_t observations = 0;
    const auto drain = [&] {
        return client.drain_output_batch((std::numeric_limits<std::size_t>::max)(), output, [](void* context, ruvia::http_stream_id, std::size_t) noexcept {
            ++*static_cast<std::size_t*>(context);
        }, &observations);
    };
    EXPECT_THROW(
        {
            const allocation_scope fault(0);
            (void)drain();
        },
        std::bad_alloc);
    EXPECT_EQ(output, "prefix");
    EXPECT_EQ(observations, 0U);
    EXPECT_EQ(client.pending_data_output_bytes(0), 0U);
    EXPECT_EQ(client.pending_data_output_bytes(*request), body.size());

    ASSERT_EQ(drain().status_, ruvia::http2_output_batch_status::drained);
    EXPECT_TRUE(std::string_view(output).substr(6).starts_with(ruvia::http2_client_preface));
    EXPECT_TRUE(output.ends_with(body));
    EXPECT_EQ(observations, 1U);
    EXPECT_FALSE(client.wants_write());
}

TEST(Ruvia, http2_connect_acceptance_allocation_failure_preserves_tunnel_end_contract) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate in noexcept moves";
    }
    const auto exercise = [](std::size_t failure) {
        ruvia::test::output_relay relay;
        auto client = ruvia::http2_connection::client();
        auto server = ruvia::http2_connection::server();
        relay.transfer(client, server);
        relay.transfer(server, client);
        relay.transfer(client, server);

        // The peer closes its sending half on the CONNECT request head.
        constexpr auto stream_id = 1U;
        constexpr auto end_headers_and_stream = 0x5;
        std::string block;
        ruvia::hpack_encoder::encode_header(block, ":method", "CONNECT");
        ruvia::hpack_encoder::encode_header(block, ":authority", "example.test:443");
        std::string wire;
        const auto append_frame = [&wire](std::uint32_t id, ruvia::http2_frame_type type, std::uint8_t flags, std::string_view payload) {
            const auto offset = wire.size();
            wire.resize(offset + ruvia::http2_frame_header_bytes);
            require(ruvia::encode_http2_frame_header(ruvia::as_mutable_bytes(std::span(wire).subspan(offset)), static_cast<std::uint32_t>(payload.size()), type, flags, id), "could not encode request frame");
            wire.append(payload);
        };
        append_frame(stream_id, ruvia::http2_frame_type::headers, end_headers_and_stream, block);
        // Acceptance appends a FIN behind another request's still-queued DATA and end.
        block.clear();
        ruvia::hpack_encoder::encode_header(block, ":method", "POST");
        ruvia::hpack_encoder::encode_header(block, ":scheme", "https");
        ruvia::hpack_encoder::encode_header(block, ":authority", "example.test");
        ruvia::hpack_encoder::encode_header(block, ":path", "/");
        append_frame(3, ruvia::http2_frame_type::headers, 0x4, block);
        append_frame(3, ruvia::http2_frame_type::data, 0x1, "x");
        require(server.feed(wire) == ruvia::http2_feed_status::accepted, "CONNECT was not received");
        const auto request = server.next_event();
        require(request && request->request_head() && request->request_head()->stream_ended(), "missing half-closed CONNECT request");
        ruvia::http_response response;
        response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");

        std::optional<ruvia::http_submit_status> submitted;
        std::size_t allocations = 0;
        {
            allocation_scope fault(failure);
            try {
                submitted = server.submit_connect_response_head(stream_id, response);
            } catch (const std::bad_alloc&) {
            }
            allocations = allocation_index;
        }
        if (!submitted) {
            if (server.connection_error()) {
                EXPECT_EQ(server.submit_connect_response_head(stream_id, response), ruvia::http_submit_status::closed);
                return allocations;
            }
            EXPECT_FALSE(server.wants_write());
            submitted = server.submit_connect_response_head(stream_id, response);
        }
        require(submitted == ruvia::http_submit_status::accepted, "live connection lost its retryable CONNECT acceptance");
        const auto post = server.next_event();
        require(post && post->request_head() && post->request_head()->stream_id() == 3, "lost queued POST head");
        const auto data = server.next_event();
        require(data && data->data() && data->data()->text() == "x", "lost queued POST data");
        const auto post_end = server.next_event();
        require(post_end && post_end->message_end() && post_end->message_end()->stream_id() == 3, "CONNECT overtook queued POST end");
        const auto end = server.next_event();
        require(end && end->tunnel_end() && end->tunnel_end()->stream_id() == stream_id, "accepted CONNECT lost its receive end");
        EXPECT_FALSE(server.next_event());
        EXPECT_EQ(server.finish_stream(stream_id), ruvia::http_finish_status::accepted);
        EXPECT_EQ(server.stream_receive_status(stream_id), ruvia::http2_stream_receive_status::closed);
        return allocations;
    };
    const auto allocations = exercise((std::numeric_limits<std::size_t>::max)());
    for (std::size_t index = 0; index < allocations; ++index) {
        SCOPED_TRACE(index);
        (void)exercise(index);
    }
}

TEST(Ruvia, http2_websocket_rejects_excess_fields_before_allocating_or_opening_a_stream) {
    auto client = ruvia::http2_connection::client();
    auto server = ruvia::http2_connection::server({.enable_connect_protocol_ = true});
    std::string settings;
    (void)server.drain_output_batch((std::numeric_limits<std::size_t>::max)(), settings);
    ASSERT_EQ(client.feed(settings), ruvia::http2_feed_status::accepted);

    // The negotiation's version and the synthesized Host both count.
    const ruvia::websocket_client_negotiation negotiation({});
    std::array<ruvia::http_header_view, ruvia::max_http_header_fields - 1> fields;
    fields.fill(ruvia::http_header_view{"X-Test", "value"});
    const auto rejected = [&] {
        const allocation_scope fault(0);
        return client.submit_websocket_request_head(negotiation, "https", "example.test", "/ws", fields);
    }();
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error(), ruvia::http_submit_status::invalid_message);
    const auto accepted = client.submit_websocket_request_head(negotiation, "https", "example.test", "/ws");
    ASSERT_TRUE(accepted);
    EXPECT_EQ(*accepted, 1U);
}

TEST(Ruvia, http2_outbound_hpack_allocation_failures_preserve_state_and_reclaim_memory) {
    const auto baseline = exercise_warmed_outbound_compression((std::numeric_limits<std::size_t>::max)());
    ASSERT_FALSE(baseline.failed_);
    ASSERT_FALSE(baseline.terminal_);
    ASSERT_NE(baseline.allocations_, 0U);
    std::size_t terminal = 0;
    for (std::size_t index = 0; index != baseline.allocations_; ++index) {
        const auto observed = exercise_warmed_outbound_compression(index);
        EXPECT_TRUE(observed.failed_) << "allocation " << index;
        terminal += observed.terminal_;
    }
    EXPECT_NE(terminal, 0U);
    ::testing::Test::RecordProperty("allocation_failure_sites", std::to_string(baseline.allocations_));
    ::testing::Test::RecordProperty("terminal_failure_sites", std::to_string(terminal));
}

TEST(Ruvia, http2_omitted_framing_hint_does_not_grow_warmed_response_fields) {
    const auto reference = exercise_warmed_outbound_compression((std::numeric_limits<std::size_t>::max)());
    ASSERT_FALSE(reference.failed_);
    const auto hinted = exercise_warmed_outbound_compression(reference.allocations_, "chunked");
    EXPECT_FALSE(hinted.failed_);
    EXPECT_FALSE(hinted.terminal_);
}

TEST(Ruvia, hpack_decoder_preserves_callback_failure_when_draining_runs_out_of_memory) {
    constexpr std::string_view block = "\x82\x40\x01x\x01y";
    struct callback_failure final {};
    for (const bool fail_callback : {false, true}) {
        ruvia::hpack_decoder decoder;
        const auto decode = [&] {
            // Only the second field needs literal storage. Arm the fault
            // after the static index has reached the application.
            std::optional<allocation_scope> fault;
            (void)decoder.decode(block, [&](auto, auto) {
                fault.emplace(0);
                if (fail_callback) {
                    throw callback_failure{};
                }
                return true;
            });
        };
        if (fail_callback) {
            EXPECT_THROW(decode(), callback_failure);
        } else {
            EXPECT_THROW(decode(), std::bad_alloc);
        }
        const auto accept = [](auto, auto) {
            return true;
        };
        EXPECT_EQ(decoder.decode("\x82", accept), ruvia::hpack_decode_status::compression_error);
        decoder.reset();
        EXPECT_EQ(decoder.decode(block, accept), ruvia::hpack_decode_status::accepted);
    }
}

TEST(Ruvia, hpack_bulk_encoding_of_one_field_needs_no_extra_allocation) {
    const std::array fields{ruvia::http_header_view{":method", "GET"}};
    ruvia::hpack_encoder single_field;
    std::string reference;
    reference.reserve(256);
    std::size_t allocation_budget = 0;
    {
        // Account for allocations inside nghttp2 without pinning their count.
        const allocation_scope scope((std::numeric_limits<std::size_t>::max)());
        single_field.encode_field(reference, fields.front().name(), fields.front().value());
        allocation_budget = allocation_index;
    }

    ruvia::hpack_encoder encoder;
    std::string output;
    output.reserve(256);
    {
        const allocation_scope scope(allocation_budget);
        encoder.encode_headers(output, fields);
    }
    ruvia::hpack_decoder decoder;
    std::size_t received = 0;
    EXPECT_EQ(decoder.decode(output, [&](std::string_view name, std::string_view value) {
        if (received == fields.size()) {
            return false;
        }
        EXPECT_EQ(name, fields[received].name());
        EXPECT_EQ(value, fields[received].value());
        ++received;
        return true;
    }),
        ruvia::hpack_decode_status::accepted);
    EXPECT_EQ(received, fields.size());
}
#endif

TEST(Ruvia, http_field_block_growth_failure_preserves_borrowed_text_and_heap_charge) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate inside noexcept container constructors";
    }
    const std::string value(512, 'v');
    for (std::size_t failure = 0;; ++failure) {
        ruvia::http_field_block block;
        block.append("X-Id", "one");
        const auto name = block.front().name();
        const auto charge = block.heap_bytes();
        try {
            const allocation_scope scope(failure);
            block.append_lowercase(name, value);
        } catch (const std::bad_alloc&) {
            ASSERT_EQ(block.size(), 1U);
            EXPECT_EQ(block.heap_bytes(), charge);
            ASSERT_EQ(block.front().name().data(), name.data());
            EXPECT_EQ(name, "X-Id");
            EXPECT_EQ(block.front().value(), "one");
            continue;
        }
        ASSERT_EQ(block.size(), 2U);
        EXPECT_EQ(block.back().name(), "x-id");
        EXPECT_EQ(block.back().value(), value);
        break;
    }
}

TEST(Ruvia, http_field_block_incremental_append_has_bounded_allocations) {
    for (const bool lowercase : {false, true}) {
        ruvia::http_field_block block;
        {
            const allocation_scope scope((std::numeric_limits<std::size_t>::max)());
            for (std::size_t i = 0; i < 1024; ++i) {
                if (lowercase) {
                    block.append_lowercase("X-Key", "value");
                } else {
                    block.append("X-Key", "value");
                }
            }
        }
        EXPECT_LT(allocation_index, 32U);
        EXPECT_EQ(block[1023].name(), lowercase ? "x-key" : "X-Key");
    }
}

TEST(Ruvia, http1_response_head_heap_self_append_reuses_reserved_storage) {
    const std::string prefix = "X:" + std::string(ruvia::response_head_stack_bytes, 'a') + "\r\n";
    for (const bool include_terminator : {false, true}) {
        SCOPED_TRACE(include_terminator);
        ruvia::http_response_head_buffer buffer;
        buffer.append(prefix);
        buffer.reserve_additional(prefix.size());
        const auto committed = buffer.view();
        const std::string_view suffix(committed.data() + 1, committed.size() - 1 + include_terminator);
        const auto expected = prefix + std::string(suffix);

        {
            allocation_scope scope(0);
            buffer.append(suffix);
        }
        EXPECT_EQ(buffer.view(), expected);
    }
}

TEST(Ruvia, http1_chunk_appends_an_aliased_suffix_including_the_old_terminator) {
    constexpr std::size_t suffix_size = 64;
    for (const bool reserved : {false, true}) {
        std::string wire(128, 'x');
        if (reserved) {
            wire.reserve(1024);
        } else {
            wire.resize(wire.capacity(), 'x');
        }
        const auto original_size = wire.size();
        auto expected = wire;
        expected.append("41\r\n").append(suffix_size, 'x').push_back('\0');
        expected.append("\r\n");
        const auto append = [&wire] {
            const std::string_view payload(wire.data() + wire.size() - suffix_size, suffix_size + 1);
            ruvia::append_http1_chunk(wire, payload);
        };
        if (reserved) {
            const allocation_scope scope(0);
            append();
        } else {
            EXPECT_THROW(
                {
                    const allocation_scope scope(0);
                    append();
                },
                std::bad_alloc);
            EXPECT_EQ(wire, std::string_view(expected).substr(0, original_size));
            append();
        }
        EXPECT_EQ(wire, expected);
    }
}

TEST(Ruvia, http1_connect_udp_rejects_excess_fields_before_allocating) {
    std::array<ruvia::http_header_view, ruvia::max_http_header_fields - 1> fields;
    fields.fill(ruvia::http_header_view{"X-Test", "value"});
    fields.front() = ruvia::http_header_view{"Capsule-Protocol", "?1"};
    const auto origin = ruvia::http_origin_view::https({.host_ = "example.test"});
    std::array<char, 4096> output;
    output.fill('z');

    const auto result = [&] {
        allocation_scope scope(0);
        return ruvia::prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp", .headers_ = fields}, output);
    }();
    const auto* error = std::get_if<ruvia::http1_client_request_prepare_error>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(*error, ruvia::http1_client_request_prepare_error::header_too_large);
    EXPECT_TRUE(std::ranges::all_of(output, [](char byte) {
        return byte == 'z';
    }));
}

TEST(Ruvia, http_origin_short_port_needs_no_extra_allocation) {
    constexpr std::string_view suffix = ":81";
    const auto inline_capacity = std::string().capacity();
    if (inline_capacity <= suffix.size()) {
        GTEST_SKIP() << "The string implementation has no room for an inline authority";
    }
    const auto host_size = inline_capacity - suffix.size();
    std::string expected(host_size, 'h');
    expected.append(suffix);
    const auto origin = ruvia::http_origin_view::http({.host_ = std::string_view(expected).substr(0, host_size), .port_ = 81});

    // Allow a local string and its non-elided return move.
    const auto allocation_budget = 2 * empty_string_allocations();
    const auto formatted = [&] {
        const allocation_scope scope((std::numeric_limits<std::size_t>::max)());
        return ruvia::format_http_origin_authority(origin);
    }();
    EXPECT_LE(allocation_index, allocation_budget);
    EXPECT_EQ(formatted, expected);
}

TEST(Ruvia, connect_udp_rejects_an_oversized_encoded_port_without_allocating) {
    std::string path = "/.well-known/masque/udp/example.test/";
    for (unsigned digit = 0; digit != 80; ++digit) {
        path.append("%30");
    }
    path.append("%36553%36/");

    const auto result = [&path] {
        const allocation_scope scope(0);
        return ruvia::parse_http_connect_udp_path(path);
    }();
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), ruvia::http_connect_udp_error::invalid_target);
}

TEST(Ruvia, cache_control_removed_max_age_does_not_allocate_output_storage) {
    constexpr std::string_view age = "max-age=18446744073709551615";
    ruvia::http_response response;
    response.header("Cache-Control", age);
    response.header("Age", "30");
    response.header("cache-control", "Max-Age=1", ruvia::http_response_header_mode::append);

    // The rewrite scratch string and the returned field need no payload allocation.
    const auto allocation_budget = 2 * empty_string_allocations();
    const auto field = [&] {
        const allocation_scope scope(allocation_budget);
        return ruvia::rewrite_http_cache_control_max_age(age, std::nullopt);
    }();
    const auto fields = [&] {
        const allocation_scope scope(allocation_budget);
        return ruvia::rewrite_http_cache_control_max_age(response.headers(), std::nullopt);
    }();
    EXPECT_TRUE(field.empty());
    EXPECT_TRUE(fields.empty());
}

TEST(Ruvia, cache_ttl_rewrite_preserves_expiry_and_all_lines_on_allocation_failure) {
    constexpr std::string_view expires = "Wed, 21 Oct 2015 07:28:00 GMT";
    ruvia::http_response response;
    response.header("Cache-Control", "public");
    response.header("Expires", expires);
    response.header("Cache-Control", "s-maxage=90", ruvia::http_response_header_mode::append);
    const auto budget = empty_string_allocations();
    EXPECT_THROW(
        {
            const allocation_scope scope(budget);
            ruvia::rewrite_http_response_cache_max_age(response, 60);
        },
        std::bad_alloc);
    EXPECT_EQ(response.header("Expires"), expires);
    ASSERT_EQ(response.headers().size(), 3U);
    EXPECT_EQ(response.headers().begin()[0].value(), "public");
    EXPECT_EQ(response.headers().begin()[2].value(), "s-maxage=90");

    ruvia::rewrite_http_response_cache_max_age(response, 60);
    EXPECT_EQ(response.header("Cache-Control"), "public, s-maxage=90, max-age=60");
    EXPECT_FALSE(response.header("Expires"));
    EXPECT_EQ(response.headers().size(), 1U);
}

TEST(Ruvia, cache_freshening_can_retry_a_borrowed_update_after_each_allocation_failure) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate inside noexcept container constructors";
    }
    std::vector<ruvia::http_header> raw;
    ruvia::http_response response;
    for (auto target : {ruvia::editable_http_headers(raw), ruvia::editable_http_headers(response)}) {
        target.set("X-Source", "old:borrowed");
        target.set("Content-Type", "text/plain");
        target.set("Age", "30");
        std::array<ruvia::http_header_view, 66> validation;
        validation.fill({"X-List", target.headers()[0].value().substr(4)});
        validation.front() = {"x-source", "updated"};
        for (std::size_t failure = 0;; ++failure) {
            const auto before = live_allocations.load();
            bool merged = false;
            try {
                const allocation_scope scope(failure);
                merged = ruvia::merge_http_304_response_headers(target, validation);
            } catch (const std::bad_alloc&) {
                EXPECT_EQ(live_allocations.load(), before);
                const auto original = target.headers();
                ASSERT_EQ(original.size(), 3U);
                EXPECT_EQ(original[0].value(), "old:borrowed");
                EXPECT_EQ(original[1].value(), "text/plain");
                EXPECT_EQ(original[2].value(), "30");
                continue;
            }
            ASSERT_TRUE(merged);
            break;
        }
        const auto updated = target.headers();
        ASSERT_EQ(updated.size(), validation.size() + 1);
        EXPECT_EQ(updated[0].value(), "text/plain");
        EXPECT_EQ(updated[1].value(), "updated");
        EXPECT_EQ(updated[validation.size()].value(), "borrowed");
    }
}

TEST(Ruvia, cors_policy_assignment_never_mixes_grants_on_allocation_failure) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug containers allocate in noexcept operations";
    }
    ruvia::http_cors_policy current(ruvia::http_cors_policy_options{
        .allowed_origins_ = {"https://old.example"},
        .allowed_methods_ = {"GET", "HEAD"},
        .allowed_headers_ = {"X-Old", "X-Trace"},
    });
    const ruvia::http_cors_policy next(ruvia::http_cors_policy_options{
        .allowed_origins_ = {"https://new.example", "https://second.example"},
        .allowed_methods_ = {"PUT", "PATCH"},
        .allowed_headers_ = {"X-New", "X-Request-Identifier"},
    });
    std::size_t allocations = 0;
    {
        auto probe = current;
        const allocation_scope scope((std::numeric_limits<std::size_t>::max)());
        probe = next;
        allocations = allocation_index;
    }
    ASSERT_GT(allocations, 0U);
    for (std::size_t failure = 0; failure < allocations; ++failure) {
        EXPECT_THROW(
            {
                const allocation_scope scope(failure);
                current = next;
            },
            std::bad_alloc);
        EXPECT_TRUE(current.allows_origin("https://old.example"));
        EXPECT_FALSE(current.allows_origin("https://new.example"));
        EXPECT_TRUE(current.allows_method("HEAD"));
        EXPECT_FALSE(current.allows_method("PATCH"));
        EXPECT_TRUE(current.allows_request_header("x-old"));
        EXPECT_FALSE(current.allows_request_header("x-new"));
    }
    current = next;
    EXPECT_TRUE(current.allows_origin("https://new.example"));
    EXPECT_TRUE(current.allows_method("PATCH"));
    EXPECT_TRUE(current.allows_request_header("x-new"));
}

TEST(Ruvia, cors_preflight_allocation_failure_leaves_no_partial_grant) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug containers allocate in noexcept operations";
    }
    const ruvia::http_cors_policy policy(ruvia::http_cors_policy_options{
        .allowed_origins_ = {"https://client.example"},
        .reflect_request_headers_ = true,
        .allow_credentials_ = true,
        .max_age_ = std::chrono::seconds{600},
    });
    const std::array fields{
        ruvia::http_header_view{"Origin", "https://client.example"},
        ruvia::http_header_view{"Access-Control-Request-Method", "POST"},
        ruvia::http_header_view{"Access-Control-Request-Headers", "X-Token, X-Region"},
    };
    const auto request = ruvia::make_http_request("OPTIONS", "/", fields, {}).value();
    for (const bool cloned : {false, true}) {
        ruvia::http_response response;
        response.header("Vary", "*");
        response.header("Allow", "GET, POST, OPTIONS");
        response.header("X-Trace", "original");
        response.header("X-Region", "west");
        if (cloned) {
            response.commit_headers(response.headers().clone());
        }
        for (std::size_t failure = 0;; ++failure) {
            const auto before = live_allocations.load();
            try {
                const allocation_scope scope(failure);
                (void)policy.apply_response_headers(request, response);
                break;
            } catch (const std::bad_alloc&) {
                EXPECT_EQ(live_allocations.load(), before);
                EXPECT_EQ(response.headers().size(), 4U);
                EXPECT_EQ(response.header("Vary"), "*");
                EXPECT_EQ(response.header("Allow"), "GET, POST, OPTIONS");
                EXPECT_FALSE(response.header("Access-Control-Allow-Origin"));
                EXPECT_FALSE(response.header("Access-Control-Allow-Credentials"));
                EXPECT_FALSE(response.header("Access-Control-Allow-Methods"));
                EXPECT_FALSE(response.header("Access-Control-Allow-Headers"));
                EXPECT_FALSE(response.header("Access-Control-Max-Age"));
            }
        }
        response.remove_header("Allow");
        EXPECT_EQ(response.header("Access-Control-Allow-Methods"), "GET, POST, OPTIONS");
        EXPECT_EQ(response.header("Access-Control-Allow-Origin"), "https://client.example");
        EXPECT_EQ(response.header("Access-Control-Allow-Credentials"), "true");
        EXPECT_EQ(response.header("Access-Control-Allow-Headers"), "X-Token, X-Region");
        EXPECT_EQ(response.header("Access-Control-Max-Age"), "600");
        EXPECT_EQ(response.header("X-Trace"), "original");
        EXPECT_EQ(response.header("X-Region"), "west");
    }
}

TEST(Ruvia, response_coding_reuses_header_room_freed_by_identity_metadata) {
    ruvia::http_response response;
    constexpr std::array<std::string_view, 4> other_fields{"X-First", "X-Second", "X-Third", "X-Fourth"};
    for (const auto name : other_fields) {
        response.header(name, "preserved");
    }
    response.header("Vary", "Origin");
    response.header("Content-Length", "1024");
    response.header("Accept-Ranges", "bytes");
    response.header("ETag", "malformed");
    {
        const allocation_scope scope(0);
        response.apply_content_encoding("gzip");
    }
    EXPECT_EQ(response.header("Content-Encoding"), "gzip");
    EXPECT_EQ(response.header("Vary"), "Origin");
    EXPECT_FALSE(response.header("Content-Length").has_value());
    EXPECT_FALSE(response.header("Accept-Ranges").has_value());
    EXPECT_FALSE(response.header("ETag").has_value());
    for (const auto name : other_fields) {
        EXPECT_EQ(response.header(name), "preserved");
    }
}

TEST(Ruvia, response_header_assignment_does_not_reserve_for_source_content_type) {
    ruvia::http_response source;
    source.content_type(ruvia::http_content_type::text_plain_utf8);
    source.header("Vary", "Origin");

    ruvia::http_response destination;
    destination.content_type(ruvia::http_content_type::application_json);
    constexpr std::array<std::string_view, 6> names{"X-One", "X-Two", "X-Three", "X-Four", "X-Five", "X-Six"};
    for (const auto name : names) {
        destination.header(name, "preserved");
    }

    {
        const allocation_scope scope(0);
        destination.transfer_headers_from(source, ruvia::http_response_header_transfer::assign);
    }
    EXPECT_EQ(destination.header("Content-Type"), "application/json");
    EXPECT_EQ(destination.header("Vary"), "Origin");
    for (const auto name : names) {
        EXPECT_EQ(destination.header(name), "preserved");
    }
}

TEST(Ruvia, response_header_transfer_failure_preserves_iterators_and_allows_retry) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate inside noexcept container constructors";
    }
    for (const std::size_t count : {8U, 16U, 40U}) {
        const auto make_destination = [count] {
            ruvia::http_response_headers headers;
            headers.header("Vary", "Origin");
            for (std::size_t i = 1; i < count; ++i) {
                headers.header("X-" + std::to_string(i), "preserved");
            }
            return headers;
        };
        const auto original = make_destination();
        ruvia::http_response_headers source;
        const bool overlap = count == 40;
        if (overlap) {
            source.header("x-1", "replaced!");
            source.header("Vary", "Accept", ruvia::http_response_header_mode::append);
            for (std::size_t i = 0; i < 8; ++i) {
                source.header("X-Extra-" + std::to_string(i), "added");
            }
        }
        source.header("X-New", "first");
        source.header("X-Other", "second");
        for (const bool cloned : {false, true}) {
            for (std::size_t failure = 0;; ++failure) {
                auto destination = cloned ? original.clone() : make_destination();
                const auto* const first = destination.begin();
                const auto before = live_allocations.load();
                bool failed = false;
                try {
                    const allocation_scope scope(failure);
                    destination.transfer_from(source, ruvia::http_response_header_transfer::apply);
                } catch (const std::bad_alloc&) {
                    failed = true;
                    EXPECT_EQ(live_allocations.load(), before);
                    ASSERT_EQ(destination.begin(), first);
                    EXPECT_EQ(first->value(), "Origin");
                    EXPECT_EQ(destination.header("X-1"), "preserved");
                    EXPECT_EQ(destination.size(), original.size());
                    EXPECT_FALSE(destination.header("X-New"));
                    EXPECT_FALSE(destination.header("X-Other"));
                    destination.transfer_from(source, ruvia::http_response_header_transfer::apply);
                }
                EXPECT_EQ(destination.header("X-New"), "first");
                EXPECT_EQ(destination.header("X-Other"), "second");
                EXPECT_EQ(destination.header("X-1"), overlap ? "replaced!" : "preserved");
                EXPECT_EQ(destination.header("Vary"), "Origin");
                if (!failed) {
                    break;
                }
            }
        }
    }
}

TEST(Ruvia, response_header_growth_failure_releases_unpublished_text_and_allows_retry) {
    ruvia::http_response response;
    response.header("Content-Type", "application/vnd.ruvia+json");
    const std::string value(320, 'x');
    std::size_t failures = 0;
    for (std::size_t index = 0; index < 40; ++index) {
        const auto name = "X-Response-Field-" + std::to_string(index);
        const auto before = live_allocations.load();
        try {
            // Let the new field own its text before injecting a growth failure.
            const allocation_scope scope(1);
            response.header(name, value);
        } catch (const std::bad_alloc&) {
            ++failures;
            EXPECT_EQ(live_allocations.load(), before);
            EXPECT_EQ(response.headers().size(), index + 1);
            EXPECT_FALSE(response.header(name).has_value());
            response.header(name, value);
        }
    }
    ASSERT_GT(failures, 0U);
    response.reserve_headers(128);
    EXPECT_EQ(response.header("Content-Type"), "application/vnd.ruvia+json");
    for (std::size_t index = 0; index < 40; ++index) {
        EXPECT_EQ(response.header("X-Response-Field-" + std::to_string(index)), value);
    }
}

TEST(Ruvia, response_coding_does_not_allocate_for_extensions_after_a_known_refusal) {
    const auto parsed = ruvia::test::parse_http1_request_message("GET / HTTP/1.1\r\nHost: x\r\nAccept-Encoding: *, br;q=0\r\n\r\n");
    ASSERT_TRUE(parsed.complete());
    const auto& request = parsed.state_.request();
    const auto selection = ruvia::http_response_coding_selection_for(request);
    ruvia::http_response response;
    response.header("Content-Encoding", "br, first, second, third, fourth, fifth, sixth, seventh, eighth, ninth, tenth");
    response.header("Content-Encoding", "eleventh", ruvia::http_response_header_mode::append);

    const auto status = [&] {
        const allocation_scope scope(0);
        return ruvia::evaluate_http_response_content_coding(selection, response, &request);
    }();
    EXPECT_EQ(status, ruvia::http_response_content_coding_status::not_acceptable);
}

TEST(Ruvia, io_buffer_compacts_without_allocating_when_a_consumed_slice_avoids_the_relocated_window) {
    ruvia::http_io_buffer buffer;
    buffer.reserve(10);
    buffer.append("abcdefghij");
    const auto consumed_slice = buffer.view().substr(4, 3);
    buffer.consume(7);
    {
        const allocation_scope scope(0);
        buffer.append(consumed_slice);
    }
    EXPECT_EQ(buffer.view(), "hijefg");
}

TEST(Ruvia, cookie_request_pair_with_one_short_aliased_input_needs_no_allocation) {
    std::string header;
    header.reserve(1024);
    const std::string value(300, 'v');
    {
        const allocation_scope scope(0);
        ruvia::append_cookie_request_pair(header, std::string_view(header.data(), 1), value);
    }
    EXPECT_EQ(header, std::string("\0=", 2) + value);
}

TEST(Ruvia, cookie_request_pair_orders_overlapping_writes_without_allocating) {
    constexpr std::size_t input_size = 300;
    constexpr std::size_t pair_size = 2 * input_size + 1;
    for (const std::size_t value_start : {std::size_t{0}, input_size}) {
        SCOPED_TRACE(value_start);
        std::string output(pair_size, 'x');
        output[0] = 'a';
        output[input_size] = 'b';
        output.back() = 'c';
        const std::string_view name(output.data() + value_start + 1, input_size);
        const std::string_view value(output.data() + value_start, input_size);
        const auto expected = std::string(name) + "=" + std::string(value);
        {
            const allocation_scope scope(0);
            (void)ruvia::write_cookie_request_pair(output, name, value);
        }
        EXPECT_EQ(output, expected);
    }
}

TEST(Ruvia, cookie_request_pair_with_crossed_inputs_can_save_either_shorter_input) {
    for (const bool short_name : {false, true}) {
        SCOPED_TRACE(short_name);
        const std::string name(short_name ? 2U : 300U, 'n');
        const std::string value(short_name ? 300U : 2U, 'v');
        const auto expected = name + "=" + value;
        std::string output = value + name;
        output.resize(expected.size());
        const std::string_view borrowed_name(output.data() + value.size(), name.size());
        const std::string_view borrowed_value(output.data(), value.size());
        {
            const allocation_scope scope(0);
            (void)ruvia::write_cookie_request_pair(output, borrowed_name, borrowed_value);
        }
        EXPECT_EQ(output, expected);
    }
}

TEST(Ruvia, cookie_request_pair_preserves_both_long_aliased_inputs_on_failure_and_retry) {
    const std::string name(300, 'n');
    const std::string value(300, 'v');
    std::string output = value + name;
    output.resize(name.size() + 1 + value.size());
    const auto before = output;
    const std::string_view borrowed_name(output.data() + value.size(), name.size());
    const std::string_view borrowed_value(output.data(), value.size());
    const auto write_with_failure = [&] {
        const allocation_scope scope(0);
        (void)ruvia::write_cookie_request_pair(output, borrowed_name, borrowed_value);
    };
    EXPECT_THROW(write_with_failure(), std::bad_alloc);
    ASSERT_EQ(output, before);

    (void)ruvia::write_cookie_request_pair(output, borrowed_name, borrowed_value);
    EXPECT_EQ(output, name + "=" + value);
}

TEST(Ruvia, coalesced_byte_ranges_return_to_inline_storage_in_request_order) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterators allocate a proxy for the copied vector";
    }
    constexpr auto count = ruvia::http_byte_range_set::capacity + 1;
    std::string field = "bytes=100-100";
    for (auto index = count; index != 0; --index) {
        const auto offset = std::to_string((index - 1) * 2);
        field.append(",").append(offset).append("-").append(offset);
    }
    constexpr auto highest = (count - 1) * 2;
    field.append(",0-").append(std::to_string(highest - 1)).append(",200-200");
    const auto ranges = ruvia::resolve_http_byte_range_set(field, 256, {.max_ranges_ = count + 1});
    const auto copy = [&ranges] {
        const allocation_scope scope(0);
        return ranges;
    }();
    ASSERT_EQ(copy.size(), 3U);
    EXPECT_EQ(copy[0].offset(), 100U);
    EXPECT_EQ(copy[1].offset(), 0U);
    EXPECT_EQ(copy[1].length(), highest + 1);
    EXPECT_EQ(copy[2].offset(), 200U);
}

TEST(Ruvia, multipart_range_slicer_can_retry_after_an_allocation_failure) {
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=0-1,4-5", 6);
    ruvia::http_byte_range_slicer slicer(ranges, 6, "text/plain", "parts");
    std::string output;
    slicer.write("a", output);
    ASSERT_EQ(output, "--parts\r\nContent-Type: text/plain\r\nContent-Range: bytes 0-1/6\r\n\r\na");
    output.reserve(output.size() + 1);
    // The first payload byte fits, but appending the following CRLF must grow.
    output.resize(output.capacity() - 1, '_');
    const auto before = output;
    bool failed = false;
    {
        allocation_scope scope(0);
        try {
            slicer.write("bcdef", output);
        } catch (const std::bad_alloc&) {
            failed = true;
        }
    }
    ASSERT_TRUE(failed);
    EXPECT_EQ(output, before);
    ASSERT_EQ(slicer.current_offset(), 1U);
    EXPECT_FALSE(slicer.complete());

    slicer.write("bcdef", output);
    EXPECT_TRUE(slicer.complete());
    EXPECT_EQ(output, before + "b\r\n--parts\r\nContent-Type: text/plain\r\nContent-Range: bytes 4-5/6\r\n\r\nef\r\n--parts--\r\n");
}

TEST(Ruvia, range_slicer_copy_assignment_preserves_in_progress_slice_on_allocation_failure) {
    ruvia::http_byte_range_slicer destination(ruvia::resolve_http_byte_range_set("bytes=1-2", 4), 4);
    const ruvia::http_byte_range_slicer source(ruvia::resolve_http_byte_range_set("bytes=0-1,4-5", 6), 6, "text/plain", "parts");
    std::string output;
    destination.write("ab", output);
    ASSERT_EQ(output, "b");

    const auto assign_with_failure = [&] {
        const allocation_scope scope(0);
        destination = source;
    };
    EXPECT_THROW(assign_with_failure(), std::bad_alloc);

    destination.write("cd", output);
    EXPECT_EQ(output, "bc");
    EXPECT_TRUE(destination.complete());
}

TEST(Ruvia, multipart_range_slicer_reads_aliased_ranges_without_copying_the_chunk) {
    std::string output(1024, 'x');
    output[1] = 'a';
    output[2] = 'b';
    const auto length = output.size() + 1;
    const auto ranges = ruvia::resolve_http_byte_range_set("bytes=1-2,1023-1024", length);
    ruvia::http_byte_range_slicer slicer(ranges, length, "", "parts");
    std::string expected = output;
    expected.append("--parts\r\nContent-Range: bytes 1-2/1025\r\n\r\nab\r\n--parts\r\nContent-Range: bytes 1023-1024/1025\r\n\r\nx");
    expected.push_back('\0');
    expected.append("\r\n--parts--\r\n");
    output.reserve(expected.size());
    const std::string_view chunk(output.data(), length);
    {
        const allocation_scope scope(0);
        slicer.write(chunk, output);
    }
    EXPECT_EQ(output, expected);
    EXPECT_TRUE(slicer.complete());
}

TEST(Ruvia, ws_fragmented_message_reuses_shared_codec_and_reserved_wire_storage) {
    ruvia::websocket_deflate_codecs shared;
    const ruvia::websocket_connection_options options{.compression_ = {.enabled_ = true}, .shared_deflate_ = &shared};
    const std::string part(2048, 'a');
    ruvia::websocket_connection warm(options);
    ASSERT_EQ(warm.submit_frame(ruvia::websocket_opcode::binary, part), ruvia::websocket_frame_submit_status::accepted);

    ruvia::websocket_connection sender(options);
    ASSERT_EQ(sender.submit_frame(ruvia::websocket_opcode::binary, part, {.compress_ = false}), ruvia::websocket_frame_submit_status::accepted);
    ASSERT_EQ(sender.consume_output(sender.output_plan().size()), ruvia::websocket_output_consume_status::drained);
    for (const bool final : {false, true}) {
        const auto status = [&] {
            const allocation_scope scope(0);
            return sender.submit_frame(ruvia::websocket_opcode::binary, part, {.final_ = final});
        }();
        ASSERT_EQ(status, ruvia::websocket_frame_submit_status::accepted);
    }
    ruvia::websocket_connection peer({.compression_ = options.compression_, .role_ = ruvia::websocket_connection_role::client, .mask_key_generator_ = [](void*, ruvia::websocket_mask_key& key) noexcept {
        key = {};
        return true;
    }});
    ASSERT_EQ(peer.feed(sender.output_plan().frame_text()), ruvia::websocket_feed_status::accepted);
    const auto event = peer.next_event();
    ASSERT_TRUE(event && event->message());
    EXPECT_EQ(event->message()->text(), part + part);
}

TEST(Ruvia, sse_append_reuses_storage_that_fits_the_normalized_data_lines) {
    constexpr std::string_view data_line = "data: \n";
    std::string output = ": prior block\n\n";
    std::string expected = output;
    output.reserve(512);
    const auto lines = (output.capacity() - output.size() - 1) / data_line.size();
    std::string data;
    for (std::size_t index = 1; index < lines; ++index) {
        data.append("\r\n");
        expected.append(data_line);
    }
    expected.append(data_line);
    expected.push_back('\n');

    {
        allocation_scope scope(0);
        ruvia::append_sse_message(output, {.data_ = data});
    }
    EXPECT_EQ(output, expected);
}

TEST(Ruvia, sse_append_with_aliased_fields_uses_available_capacity) {
    std::string output(1024, 'x');
    output.append("\r\ntail");
    std::string expected = output;
    expected.append("event: tail\nid: xxx\ndata: ").append(1024, 'x').append("\ndata: tail\n\n");
    output.reserve(expected.size());
    const std::string_view original = output;
    {
        const allocation_scope scope(0);
        ruvia::append_sse_message(output, {.data_ = original, .event_ = original.substr(1026), .id_ = original.substr(0, 3)});
    }
    EXPECT_EQ(output, expected);
}

TEST(Ruvia, url_encoding_reuses_storage_when_only_the_suffix_can_expand) {
    std::string storage("previous");
    storage.reserve(512);
    std::string input(storage.capacity() - 6, 'x');
    std::string expected(input);
    input.append(" +");
    expected.append("%20%2B");
    {
        const allocation_scope scope(empty_string_allocations());
        (void)ruvia::percent_encode_url_component(input, storage);
    }
    EXPECT_EQ(storage, expected);
}

TEST(Ruvia, uri_reference_encoding_preserves_aliased_input_on_allocation_failure) {
    std::string storage(256, ' ');
    storage.resize(storage.capacity(), ' ');
    const auto original = storage;
    const auto encode = [&] {
        const allocation_scope scope(empty_string_allocations());
        (void)ruvia::percent_encode_uri_reference(storage, storage);
    };
    EXPECT_THROW(encode(), std::bad_alloc);
    EXPECT_EQ(storage, original);
}

TEST(Ruvia, url_decode_form_compacts_borrowed_storage_without_allocating) {
    for (const std::string_view discarded_prefix : {std::string_view{}, std::string_view("discard/")}) {
        std::string storage(discarded_prefix);
        storage.append(512, 'x').append("+%00%zz%2B");
        const bool include_terminator = !discarded_prefix.empty();
        const std::string_view input(storage.data() + discarded_prefix.size(), storage.size() - discarded_prefix.size() + (include_terminator ? 1U : 0U));
        std::string expected(512, 'x');
        expected.append(" \0%zz+", 6);
        if (include_terminator) {
            expected.push_back('\0');
        }

        const auto decoded = [&] {
            const allocation_scope scope(0);
            return ruvia::decode_url_component(input, storage, ruvia::url_decode_mode::form);
        }();
        ASSERT_TRUE(decoded.has_value());
        EXPECT_EQ(*decoded, expected);
        EXPECT_EQ(storage, expected);
    }
}

TEST(Ruvia, sse_parser_releases_large_discarded_field_storage_before_the_next_event) {
    auto ignored_id = std::string("id: ") + std::string(128 * 1024, 'x');
    ignored_id.append("\0\n", 2);
    const auto replaced_type = std::string("event: ") + std::string(128 * 1024, 'x') + "\nevent: small\n";

    for (const std::string_view input : {std::string_view(ignored_id), std::string_view(replaced_type)}) {
        ruvia::sse_parser parser;
        const auto before = live_allocations.load();
        const auto result = parser.parse(input);
        const auto after = live_allocations.load();
        EXPECT_EQ(after, before);
        EXPECT_TRUE(result.holds<ruvia::decode_need_input>());
        const auto dispatched = parser.parse("data: ok\n\n");
        const auto* event = dispatched.get_if<ruvia::sse_event>();
        ASSERT_NE(event, nullptr);
        EXPECT_EQ(event->data(), "ok");
        EXPECT_TRUE(event->last_event_id().empty());
    }
}

TEST(Ruvia, sse_parser_dispatches_buffered_data_without_growing_for_the_final_lf) {
    const std::string payload(128 * 1024, 'x');
    ruvia::sse_parser parser;
    ASSERT_TRUE(parser.parse("data: " + payload).holds<ruvia::decode_need_input>());
    const auto dispatched = [&] {
        const allocation_scope scope(0);
        return parser.parse("\r\n\r\n");
    }();
    const auto* event = dispatched.get_if<ruvia::sse_event>();
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(event->data(), payload);
}

TEST(Ruvia, sse_parser_repairs_equal_width_invalid_utf8_without_allocating) {
    const std::string prefix(512, 'x');
    const auto line = "data: " + prefix + "\xF0\x9F\x92\n";
    ruvia::sse_parser parser({.event_limit_ = ruvia::protocol_byte_limit::limited(prefix.size() + 4)});
    ASSERT_TRUE(parser.parse(line).holds<ruvia::decode_need_input>());

    const auto dispatched = [&] {
        const allocation_scope scope(0);
        return parser.parse("\n");
    }();
    const auto* event = dispatched.get_if<ruvia::sse_event>();
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(event->data(), prefix + "\xEF\xBF\xBD");
}

TEST(Ruvia, sse_parser_transfers_large_ids_and_discards_unpublished_updates) {
    const std::string large_id(128 * 1024, 'x');
    const auto field = "id: " + large_id + '\n';
    const auto oversized_payload = "data: " + large_id + "x\n\n";
    ruvia::sse_parser parser({.event_limit_ = ruvia::protocol_byte_limit::limited(large_id.size())});
    const auto empty = live_allocations.load();

    ASSERT_TRUE(parser.parse(field).holds<ruvia::decode_need_input>());
    EXPECT_TRUE(parser.last_event_id().empty());
    const auto pending = live_allocations.load();
    ASSERT_GT(pending, empty);

    const auto dispatched = parser.parse("data: ok\n\n");
    const auto published = live_allocations.load();
    const auto* event = dispatched.get_if<ruvia::sse_event>();
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(event->last_event_id(), large_id);
    EXPECT_EQ(published, pending);

    ASSERT_TRUE(parser.parse("id:\n\n").holds<ruvia::decode_need_input>());
    EXPECT_TRUE(parser.last_event_id().empty());
    EXPECT_EQ(live_allocations.load(), empty);

    ASSERT_TRUE(parser.parse("id: previous\n\n").holds<ruvia::decode_need_input>());
    ASSERT_TRUE(parser.parse(field).holds<ruvia::decode_need_input>());
    parser.finish_input();
    EXPECT_EQ(parser.last_event_id(), "previous");
    EXPECT_EQ(live_allocations.load(), empty);

    parser.reset();
    ASSERT_TRUE(parser.parse("id: previous\n\n").holds<ruvia::decode_need_input>());
    ASSERT_TRUE(parser.parse(field).holds<ruvia::decode_need_input>());
    const auto failed = parser.parse(oversized_payload);
    EXPECT_TRUE(failed.holds<ruvia::sse_parse_failure>());
    EXPECT_EQ(parser.last_event_id(), "previous");
    EXPECT_EQ(live_allocations.load(), empty);
}

TEST(Ruvia, sse_parser_discards_unpublished_event_on_allocation_failure) {
    const auto pending_id = "id: " + std::string(128 * 1024, 'x') + '\n';
    const auto payload = "data: " + std::string(128 * 1024, 'y') + "\n\n";
    ruvia::sse_parser parser;
    ASSERT_TRUE(parser.parse("id: previous\n\n").holds<ruvia::decode_need_input>());
    const auto baseline = live_allocations.load();
    ASSERT_TRUE(parser.parse(pending_id).holds<ruvia::decode_need_input>());

    ASSERT_THROW({
        allocation_scope scope(0);
        (void)parser.parse(payload);
    },
        std::bad_alloc);
    const auto after_failure = live_allocations.load();
    EXPECT_EQ(parser.state(), ruvia::codec_state::failed);
    EXPECT_EQ(parser.last_event_id(), "previous");
    EXPECT_EQ(after_failure, baseline);
    EXPECT_THROW((void)parser.parse("\n"), std::logic_error);

    parser.reset();
    const auto result = parser.parse("data: ok\n\n");
    const auto* event = result.get_if<ruvia::sse_event>();
    ASSERT_NE(event, nullptr);
    EXPECT_EQ(event->data(), "ok");
    EXPECT_TRUE(event->last_event_id().empty());
}

TEST(Ruvia, multipart_part_assignment_preserves_both_parts_when_copying_owned_metadata_fails) {
    constexpr std::string_view body =
        "--b\r\nContent-Disposition: form-data; name=old\r\n\r\nfirst\r\n"
        "--b\r\nContent-Disposition: form-data; name=new; filename=\"large-escaped-\\\"filename-with-over-forty-characters.txt\"\r\n"
        "Content-Type: text/plain\r\n\r\nsecond\r\n--b--\r\n";
    auto parts = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::multipart_boundary("b")});
    ASSERT_TRUE(parts.has_value());
    ASSERT_EQ(parts->size(), 2U);
    auto& target = parts->front();
    const auto& source = parts->back();
    EXPECT_THROW({
        const allocation_scope scope(0);
        target = source;
    },
        std::bad_alloc);
    EXPECT_EQ(target.name(), "old");
    EXPECT_FALSE(target.has_filename());
    EXPECT_TRUE(target.content_type().empty());
    EXPECT_EQ(target.body(), "first");
    EXPECT_EQ(source.name(), "new");
    EXPECT_EQ(source.filename(), "large-escaped-\"filename-with-over-forty-characters.txt");
    EXPECT_EQ(source.content_type(), "text/plain");
    EXPECT_EQ(source.body(), "second");

    target = source;
    EXPECT_EQ(target.name().data(), source.name().data());
    EXPECT_EQ(target.filename(), source.filename());
    EXPECT_NE(target.filename().data(), source.filename().data());
    EXPECT_EQ(target.body(), "second");
}

TEST(Ruvia, multipart_feed_reuses_delivered_body_space_and_preserves_alias_on_failure) {
    const std::string payload = "first:" + std::string(8192, 'x') + ":last";
    const std::string larger(payload.size() * 2, 'y');
    ruvia::multipart_parser parser({.boundary_ = ruvia::multipart_boundary("b")});
    parser.feed("--b\r\nContent-Disposition: form-data; name=original\r\n\r\n" + payload + "\r\n--b\r\nContent-Disposition: form-data; name=copy\r\n\r\n");
    const auto first = parser.poll();
    const auto* part = first.get_if<ruvia::multipart_stream_part>();
    ASSERT_NE(part, nullptr);
    const auto borrowed = part->body();
    EXPECT_THROW({
        const allocation_scope scope(0);
        parser.feed(larger);
    },
        std::bad_alloc);
    EXPECT_EQ(borrowed, payload);
    {
        const allocation_scope scope(0);
        parser.feed(borrowed);
        parser.feed("\r\n--b--\r\n");
    }
    const auto second = parser.poll();
    part = second.get_if<ruvia::multipart_stream_part>();
    ASSERT_NE(part, nullptr);
    EXPECT_EQ(part->name(), "copy");
    EXPECT_EQ(part->body(), payload);
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
}

TEST(Ruvia, multipart_parser_releases_oversized_buffers_at_terminal_poll_and_reset) {
    const auto boundary = ruvia::parse_multipart_boundary("multipart/form-data; boundary=b");
    ASSERT_TRUE(boundary.has_value());
    ruvia::multipart_parser parser({.boundary_ = *boundary});
    const std::string payload(128 * 1024, 'x');
    const auto body = "--b\r\nContent-Disposition: form-data; name=field\r\n\r\n" + payload + "\r\n--b--\r\n";
    const auto empty_body = "--b--\r\n" + payload;
    const auto empty = live_allocations.load();

    parser.feed(body);
    const auto result = parser.poll();
    const auto* part = result.get_if<ruvia::multipart_stream_part>();
    ASSERT_NE(part, nullptr);
    EXPECT_EQ(part->name(), "field");
    EXPECT_EQ(part->body(), payload);
    ASSERT_TRUE(parser.poll().holds<ruvia::decode_complete>());
    const auto finished = live_allocations.load();
    EXPECT_EQ(finished, empty);
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());

    parser.reset();
    parser.feed(payload);
    const auto rejected = parser.poll();
    const auto* failure = rejected.get_if<ruvia::multipart_parse_failure>();
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->error(), ruvia::multipart_parse_error::preamble_too_large);
    const auto failed = live_allocations.load();
    EXPECT_EQ(failed, empty);
    const auto repeated = parser.poll();
    ASSERT_TRUE(repeated.holds<ruvia::multipart_parse_failure>());
    EXPECT_EQ(repeated.get_if<ruvia::multipart_parse_failure>()->error(), failure->error());

    parser.reset();
    parser.feed(body);
    parser.reset();
    const auto reset = live_allocations.load();
    EXPECT_EQ(reset, empty);
    parser.feed(empty_body);
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
    EXPECT_EQ(live_allocations.load(), empty);
}

TEST(Ruvia, multipart_parser_skips_large_ignored_fields_without_unfolding_storage) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies (_ITERATOR_DEBUG_LEVEL > 0) allocate inside noexcept container constructors";
    }
    const auto boundary = ruvia::parse_multipart_boundary("multipart/form-data; boundary=b");
    ASSERT_TRUE(boundary.has_value());
    const std::string ignored_value(16 * 1024, 'x');
    for (const std::string_view separator : {" ", "\r\n "}) {
        const auto headers = "--b\r\nContent-Disposition: form-data; name=field\r\nContent-Type: text/plain\r\nX-Ignored:" + std::string(separator) + ignored_value + "\r\n\r\n";
        ruvia::multipart_parser parser({.boundary_ = *boundary});
        parser.feed(headers);
        const auto waiting = [&parser] {
            const allocation_scope scope(0);
            return parser.poll();
        }();
        ASSERT_TRUE(waiting.holds<ruvia::decode_need_input>());

        parser.feed("payload\r\n--b--\r\n");
        const auto result = parser.poll();
        const auto* part = result.get_if<ruvia::multipart_stream_part>();
        ASSERT_NE(part, nullptr);
        EXPECT_EQ(part->name(), "field");
        EXPECT_EQ(part->content_type(), "text/plain");
        EXPECT_EQ(part->body(), "payload");
        EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
    }
}

TEST(Ruvia, multipart_parser_retries_folded_metadata_and_releases_it_before_a_small_part) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies (_ITERATOR_DEBUG_LEVEL > 0) allocate inside noexcept container constructors";
    }
    const std::string name(8192, 'a');
    const std::string type = "text/plain; x=" + std::string(8192, 'b');
    const auto headers = "Content-Type:\r\n " + type + "\r\nContent-Disposition: form-data;\r\n name=" + name + "\r\n\r\n";
    constexpr std::string_view last_headers = "Content-Disposition: form-data; name=y\r\nContent-Type: text/plain\r\n\r\n";
    ruvia::multipart_parser parser({.boundary_ = ruvia::multipart_boundary("b"), .max_parts_ = 2, .max_metadata_bytes_ = headers.size() + last_headers.size()});
    parser.feed("--b\r\n" + headers + "one\r\n--b\r\n" + std::string(last_headers) + "two\r\n--b--\r\n");
    const auto baseline = live_allocations.load();
    EXPECT_THROW({
        const allocation_scope scope(1);
        (void)parser.poll();
    },
        std::bad_alloc);

    const auto first = parser.poll();
    const auto* part = first.get_if<ruvia::multipart_stream_part>();
    ASSERT_NE(part, nullptr);
    EXPECT_EQ(part->name(), name);
    EXPECT_EQ(part->content_type(), type);
    EXPECT_EQ(part->body(), "one");
    const auto second = parser.poll();
    const auto retained = live_allocations.load();
    part = second.get_if<ruvia::multipart_stream_part>();
    ASSERT_NE(part, nullptr);
    EXPECT_EQ(part->name(), "y");
    EXPECT_EQ(part->content_type(), "text/plain");
    EXPECT_EQ(part->body(), "two");
    EXPECT_EQ(retained, baseline);
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
}

TEST(Ruvia, cookie_jar_releases_storage_when_a_large_value_is_replaced) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies (_ITERATOR_DEBUG_LEVEL > 0) allocate inside noexcept container constructors";
    }
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test", {.max_cookie_bytes_ = 4096});
    const auto now = std::chrono::system_clock::time_point{};
    const auto large_cookie = "id=" + std::string(4000, 'x');
    const auto shorter_cookie = "id=" + std::string(256, 'y');

    ASSERT_TRUE(jar.apply_set_cookie("/", "id=a", now));
    const auto small = live_allocations.load();
    ASSERT_TRUE(jar.apply_set_cookie("/", large_cookie, now));
    const auto large = live_allocations.load();
    ASSERT_GT(large, small);
    EXPECT_THROW(
        {
            allocation_scope scope(0);
            (void)jar.apply_set_cookie("/", shorter_cookie, now);
        },
        std::bad_alloc);
    EXPECT_EQ(jar.format_cookie_header("/", true, now), large_cookie);
    ASSERT_TRUE(jar.apply_set_cookie("/", "id=b", now));
    const auto replaced = live_allocations.load();

    EXPECT_EQ(jar.format_cookie_header("/", true, now), "id=b");
    EXPECT_EQ(replaced, small);
}

TEST(Ruvia, http1_request_retry_preserves_the_head_boundary_and_plans) {
    std::string wire = "\r\nPOST /upload HTTP/1.0\r\nConnection: keep-alive\r\n";
    for (std::size_t i = 0; i < 100; ++i) {
        wire.append("X-Trace: trace\r\n");
    }
    wire.append("Content-Length: 3\r\n\r\nabc");
    ruvia::http1_server_request_parser parser;
    ASSERT_TRUE(parser.parse(std::string_view(wire).substr(0, wire.size() - 4)).holds<ruvia::decode_need_input>());
    const auto result = retry_http1_head(parser, wire);
    ASSERT_TRUE(result.holds<ruvia::decode_complete>());
    EXPECT_EQ(std::string_view(wire).substr(result.consumed_bytes()), "abc");
    EXPECT_EQ(parser.request().path(), "/upload");
    EXPECT_EQ(parser.request().headers().size(), 102U);
    EXPECT_EQ(parser.connection_plan().close_policy(), ruvia::http1_close_policy::allow_reuse);
    ASSERT_EQ(parser.body_plan().framing().kind(), ruvia::http1_framing_kind::known_length);
    EXPECT_EQ(parser.body_plan().framing().content_length(), 3U);
}

TEST(Ruvia, http1_interim_response_retry_releases_the_content_gate_once) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate inside noexcept container constructors";
    }
    const ruvia::http_request_head_view request{.method_ = "POST", .content_ = ruvia::http_request_content_plan::bytes("x"), .expectation_ = ruvia::http_client_request_expectation::continue_};
    std::string wire = "HTTP/1.1 100 Continue\r\nX-First: one\r\n two\r\n";
    for (std::size_t i = 0; i < 100; ++i) {
        wire.append("X-Trace: trace\r\n");
    }
    wire.append("X-Last: a-long-value\r\n continued\r\n\r\n");
    auto parser = ruvia::test::exchange_parser(ruvia::http_origin_view::https({.host_ = "example.test"}), request);
    ASSERT_TRUE(parser.parse(std::string_view(wire).substr(0, wire.size() - 1)).holds<ruvia::decode_need_input>());
    const auto result = retry_http1_head(parser, wire);
    const auto* interim = result.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(interim, nullptr);
    EXPECT_EQ(result.consumed_bytes(), wire.size());
    EXPECT_EQ(interim->head().header("x-first"), "one two");
    EXPECT_EQ(interim->head().header("x-last"), "a-long-value continued");
    EXPECT_EQ(interim->plan().request_content_signal(), ruvia::http_client_request_content_signal::continue_);
    const auto duplicate = parser.parse("HTTP/1.1 100 Continue\r\n\r\n");
    const auto* second = duplicate.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(second, nullptr);
    EXPECT_FALSE(second->plan().request_content_signal());
}

TEST(Ruvia, chunked_decoder_validates_discarded_folds_without_storing_them) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate inside noexcept container constructors";
    }
    const std::string prefix = "0\r\nContent-Length: ignored\r\n " + std::string(4096, 'x');
    for (const bool malformed : {false, true}) {
        const auto wire = prefix + (malformed ? "\x01\r\n\r\n" : "\r\n\r\n");
        ruvia::http1_chunked_body_decoder decoder({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept, .trailer_message_ = ruvia::http1_trailer_message::response});
        const auto result = [&] {
            allocation_scope scope(0);
            return decoder.decode(wire);
        }();
        if (malformed) {
            const auto* failure = result.get_if<ruvia::http1_chunk_decode_failure>();
            ASSERT_NE(failure, nullptr);
            EXPECT_EQ(failure->error(), ruvia::http1_chunk_decode_error::invalid_framing);
        } else {
            const auto* complete = result.get_if<ruvia::http1_chunk_decode_complete>();
            ASSERT_NE(complete, nullptr);
            EXPECT_TRUE(complete->trailers().empty());
            EXPECT_EQ(result.consumed_bytes(), wire.size());
        }
    }
}

TEST(Ruvia, chunked_decoder_retries_trailers_from_the_same_input_after_allocation_failure) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies (_ITERATOR_DEBUG_LEVEL > 0) allocate inside noexcept container constructors";
    }
    constexpr std::string_view ending = "\r\n0;ext\r\nX-First: retained\r\nX-Fold: a-long-value \t\r\n \t\r\n\tcontinued \t\r\n\r\n";
    for (std::size_t failure = 0;; ++failure) {
        ruvia::http1_chunked_body_decoder decoder({.obs_fold_ = ruvia::http1_trailer_obs_fold::accept});
        const auto body = decoder.decode("1\r\nx\r");
        ASSERT_TRUE(body.holds<ruvia::decode_output>());
        ASSERT_EQ(body.consumed_bytes(), 4U);

        bool failed = false;
        try {
            allocation_scope scope(failure);
            (void)decoder.decode(ending);
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        if (failed) {
            ASSERT_EQ(decoder.state(), ruvia::codec_state::active);
            const auto retried = decoder.decode(ending);
            ASSERT_TRUE(retried.holds<ruvia::http1_chunk_decode_complete>());
            EXPECT_EQ(retried.consumed_bytes(), ending.size());
        }
        const auto fields = decoder.extract_trailers();
        decoder.reset();
        ASSERT_EQ(fields.size(), 2U);
        EXPECT_EQ(fields[0].name(), "x-first");
        EXPECT_EQ(fields[0].value(), "retained");
        EXPECT_EQ(fields[1].name(), "x-fold");
        EXPECT_EQ(fields[1].value(), "a-long-value  continued");
        if (!failed) {
            break;
        }
    }
}

TEST(Ruvia, proxy_parser_reclaims_large_scratch_after_its_views_expire) {
    using namespace std::string_view_literals;
    constexpr auto tlv = "\xE0\x00\x10ghijklmnopqrstuv"sv;
    constexpr auto tlv_count = 512U;
    constexpr auto block_size = 12U + tlv_count * tlv.size();
    auto wire = std::string("\r\n\r\n\0\r\nQUIT\n\x21\x11", 14);
    wire.push_back(static_cast<char>(block_size >> 8));
    wire.push_back(static_cast<char>(block_size & 0xffU));
    wire.append(12, '\0');
    for (std::size_t i = 0; i < tlv_count; ++i) {
        wire.append(tlv);
    }
    const auto bytes = std::as_bytes(std::span<const char>(wire.data(), wire.size()));
    auto local = wire;
    local[12] = '\x20';
    local[13] = '\0';

    ruvia::proxy_protocol_parser parser({.max_v2_header_bytes_ = wire.size()});
    const auto empty = live_allocations.load();
    ASSERT_TRUE(parser.parse(bytes).holds<ruvia::decode_complete>());
    const auto tlvs = parser.header().tlvs();
    ASSERT_EQ(tlvs.size(), tlv_count);
    EXPECT_EQ(tlvs.back().value_.size(), 16U);
    EXPECT_EQ(tlvs.back().value_.back(), std::byte{'v'});
    parser.reset();
    EXPECT_EQ(live_allocations.load(), empty);

    const auto local_bytes = std::as_bytes(std::span<const char>(local.data(), local.size()));
    constexpr std::size_t fixed_header_size = 16;
    ASSERT_TRUE(parser.parse(local_bytes.first(fixed_header_size)).holds<ruvia::decode_need_input>());
    const auto local_result = [&] {
        allocation_scope scope(0);
        return parser.parse(local_bytes.subspan(fixed_header_size));
    }();
    ASSERT_TRUE(local_result.holds<ruvia::decode_complete>());
    EXPECT_EQ(local_result.consumed_bytes(), local.size() - fixed_header_size);
    EXPECT_TRUE(parser.header().tlvs().empty());

    parser.reset();
    ASSERT_TRUE(parser.parse(bytes.first(bytes.size() - 1)).holds<ruvia::decode_need_input>());
    EXPECT_THROW(
        {
            allocation_scope scope(0);
            (void)parser.parse(bytes.last(1));
        },
        std::bad_alloc);
    EXPECT_EQ(parser.state(), ruvia::codec_state::failed);
    EXPECT_EQ(live_allocations.load(), empty);
}

TEST(Ruvia, chunked_decoder_reclaims_oversized_trailer_storage) {
    constexpr auto field_count = ruvia::max_http_header_fields;
    std::string wire = "0\r\n";
    for (std::size_t index = 0; index < field_count; ++index) {
        wire.append("X-Trace: ok\r\n");
    }
    const auto malformed = wire + "invalid-trailer\r\n\r\n";
    wire.append("\r\n");

    for (const bool reset : {false, true}) {
        ruvia::http1_chunked_body_decoder decoder;
        const auto baseline = live_allocations.load();
        const auto result = decoder.decode(wire);
        const auto* complete = result.get_if<ruvia::http1_chunk_decode_complete>();
        ASSERT_NE(complete, nullptr);
        ASSERT_EQ(complete->trailers().size(), field_count);
        EXPECT_EQ(complete->trailers().back().value(), "ok");
        if (reset) {
            decoder.reset();
            EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
        } else {
            const auto replayed = decoder.decode("NEXT");
            ASSERT_TRUE(replayed.holds<ruvia::http1_chunk_decode_complete>());
            EXPECT_EQ(replayed.consumed_bytes(), 0U);
            EXPECT_TRUE(replayed.get_if<ruvia::http1_chunk_decode_complete>()->trailers().empty());
        }
        EXPECT_EQ(live_allocations.load(), baseline);
    }

    ruvia::http1_chunked_body_decoder decoder;
    const auto baseline = live_allocations.load();
    const auto rejected = decoder.decode(malformed);
    ASSERT_TRUE(rejected.holds<ruvia::http1_chunk_decode_failure>());
    EXPECT_EQ(rejected.get_if<ruvia::http1_chunk_decode_failure>()->error(), ruvia::http1_chunk_decode_error::invalid_framing);
    EXPECT_EQ(live_allocations.load(), baseline);
}

TEST(Ruvia, http1_body_decoder_releases_trailers_before_finishing) {
    std::string wire = "0\r\n";
    for (std::size_t i = 0; i < ruvia::max_http_header_fields; ++i) {
        wire.append("X-Trace: ok\r\n");
    }
    wire.append("\r\n");
    ruvia::http1_body_decoder decoder(ruvia::http1_message_framing::chunked());
    const auto baseline = live_allocations.load();

    const auto result = decoder.decode(wire, {});
    const auto* trailers = result.get_if<ruvia::http1_body_trailers>();
    ASSERT_NE(trailers, nullptr);
    ASSERT_EQ(trailers->fields().size(), ruvia::max_http_header_fields);
    EXPECT_EQ(trailers->fields().back().value(), "ok");

    const auto closed = decoder.finish_input("NEXT", {});
    const auto remaining = live_allocations.load();
    EXPECT_TRUE(closed.holds<ruvia::decode_complete>());
    EXPECT_EQ(closed.consumed_bytes(), 0U);
    EXPECT_EQ(remaining, baseline);
}

TEST(Ruvia, http1_body_decoder_preserves_unreported_chunk_progress_on_trailer_allocation_failure) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies (_ITERATOR_DEBUG_LEVEL > 0) allocate inside noexcept container constructors";
    }
    for (const bool discard : {false, true}) {
        SCOPED_TRACE(discard);
        ruvia::http_content_codings codings;
        if (!discard) {
            codings.push_back(ruvia::http_content_coding::gzip);
        }
        const auto payload_limit = ruvia::protocol_byte_limit::limited(discard ? 2 : 20);
        ruvia::http1_body_decoder decoder(ruvia::http1_message_framing::chunked(codings), {.body_limit_ = payload_limit});
        std::string wire;
        if (discard) {
            decoder.discard_content();
            wire = "1\r\nx\r\n1\r\ny\r\n";
        } else {
            // An empty gzip member advances the codec without emitting output.
            constexpr std::string_view gzip_empty{"\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x03\x00\x00\x00\x00\x00\x00\x00\x00\x00", 20};
            wire = "14\r\n";
            wire.append(gzip_empty);
            wire.append("\r\n");
        }
        wire.append("0\r\nX-Trace: retained\r\n\r\n");
        const auto body_size = wire.size();
        wire.append("NEXT");
        std::array<char, 64> scratch{};

        for (int attempt = 0; attempt < 2; ++attempt) {
            ASSERT_THROW(
                {
                    allocation_scope scope(0);
                    (void)decoder.finish_input(wire, scratch, 1);
                },
                std::bad_alloc);
            ASSERT_EQ(decoder.state(), ruvia::codec_state::active);
        }

        const auto retried = decoder.decode(wire, scratch, 1);
        const auto* trailers = retried.get_if<ruvia::http1_body_trailers>();
        ASSERT_NE(trailers, nullptr);
        ASSERT_EQ(trailers->fields().size(), 1U);
        EXPECT_EQ(trailers->fields().front().value(), "retained");
        ASSERT_EQ(retried.consumed_bytes(), body_size);
        const auto completed = decoder.decode(std::string_view(wire).substr(retried.consumed_bytes()), scratch, 1);
        EXPECT_TRUE(completed.holds<ruvia::decode_complete>());
        EXPECT_EQ(completed.consumed_bytes(), 0U);
    }
}

TEST(Ruvia, http1_body_decoder_preserves_completed_body_if_codec_recreation_fails) {
    ruvia::http_content_codings codings;
    codings.push_back(ruvia::http_content_coding::gzip);
    ruvia::http1_body_decoder decoder(ruvia::http1_message_framing::chunked(codings));
    decoder.discard_content();
    ASSERT_TRUE(decoder.decode("0\r\n\r\n", {}).holds<ruvia::http1_body_trailers>());
    ASSERT_TRUE(decoder.decode({}, {}).holds<ruvia::decode_complete>());

    const auto baseline = live_allocations.load();
    for (const auto failure_index_value : {0U, 1U}) {
        EXPECT_THROW({
            allocation_scope scope(failure_index_value);
            decoder.reset();
        },
            std::bad_alloc);
        EXPECT_EQ(live_allocations.load(), baseline);
        ASSERT_EQ(decoder.state(), ruvia::codec_state::finished);
        const auto replayed = decoder.decode("NEXT", {});
        EXPECT_TRUE(replayed.holds<ruvia::decode_complete>());
        EXPECT_EQ(replayed.consumed_bytes(), 0U);
    }

    decoder.reset();
    std::array<char, 64> scratch{};
    const auto rejected = decoder.decode("3\r\nbad\r\n0\r\n\r\n", scratch);
    const auto* failure = rejected.get_if<ruvia::http1_body_decode_failure>();
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->error(), ruvia::http1_body_decode_error::invalid_transfer_coding);
}

TEST(Ruvia, http1_body_decoder_stays_failed_after_transfer_codec_allocation_error) {
    ruvia::http_content_codings codings;
    codings.push_back(ruvia::http_content_coding::gzip);
    ruvia::http1_body_decoder decoder(ruvia::http1_message_framing::close_delimited(codings));
    ruvia::http_content_encoder encoder(ruvia::http_content_coding::gzip);
    std::string wire;
    encoder.write("ordinary body", wire);
    encoder.finish(wire);
    ASSERT_FALSE(wire.empty());
    std::array<char, 64> scratch{};

    ASSERT_THROW({
        allocation_scope scope(0);
        (void)decoder.decode(wire, std::span(scratch).first(1));
    },
        std::bad_alloc);
    ASSERT_EQ(decoder.state(), ruvia::codec_state::failed);
    decoder.discard_content();
    const auto replayed = decoder.finish_input(wire, scratch);
    const auto* failure = replayed.get_if<ruvia::http1_body_decode_failure>();
    ASSERT_NE(failure, nullptr);
    EXPECT_EQ(failure->error(), ruvia::http1_body_decode_error::invalid_transfer_coding);
    EXPECT_EQ(replayed.consumed_bytes(), 0U);

    decoder.reset();
    const auto decoded = decoder.finish_input(wire, scratch);
    const auto* output = decoded.get_if<ruvia::decode_output>();
    ASSERT_NE(output, nullptr);
    EXPECT_EQ(output->text(), "ordinary body");
    EXPECT_TRUE(decoder.decode(std::string_view(wire).substr(decoded.consumed_bytes()), scratch).holds<ruvia::decode_complete>());
}

TEST(Ruvia, transfer_coding_scratch_storage_scales_with_stack_depth) {
    std::array<ruvia::http_content_coding, ruvia::max_content_codings> codings;
    codings.fill(ruvia::http_content_coding::gzip);
    const auto allocated = [&codings](std::size_t layers) {
        // The native codec allocator is explicitly aligned; count only
        // the default-aligned C++ storage owned by the transfer stack.
        const allocation_scope scope((std::numeric_limits<std::size_t>::max)());
        const ruvia::http_transfer_coding_stack_decoder decoder{std::span(codings).first(layers), ruvia::protocol_byte_limit::unlimited()};
        const auto bytes_value = default_aligned_allocation_bytes;
        EXPECT_EQ(decoder.state(), ruvia::codec_state::active);
        return bytes_value;
    };
    const auto single = allocated(1);
    const auto layered = allocated(2);
    EXPECT_LT(single, layered);
    EXPECT_LT(layered, allocated(codings.size()));
}

TEST(Ruvia, buffered_content_decoder_does_not_reserve_output_for_empty_gzip_members) {
    const auto empty_member = ruvia::encode_http_content(ruvia::http_content_coding::gzip, {}, {.max_encoded_bytes_ = 256});
    ASSERT_TRUE(empty_member);
    const auto wire = *empty_member + *empty_member;
    const auto allocated = [&wire](std::size_t limit) {
        std::size_t bytes_value = 0;
        const auto decoded = [&] {
            const allocation_scope scope((std::numeric_limits<std::size_t>::max)());
            auto result = ruvia::decode_http_content(ruvia::http_content_coding::gzip, wire, {.max_decoded_bytes_ = limit});
            bytes_value = default_aligned_allocation_bytes;
            return result;
        }();
        EXPECT_TRUE(decoded && decoded->empty());
        return bytes_value;
    };
    const auto with_no_output_budget = allocated(0);
    EXPECT_EQ(allocated((std::numeric_limits<std::size_t>::max)()), with_no_output_budget);
}

TEST(Ruvia, identity_content_encoder_enters_failed_state_when_copying_output_throws) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies (_ITERATOR_DEBUG_LEVEL > 0) allocate inside noexcept container constructors";
    }
    const std::string input(4096, 'x');
    const ruvia::http_content_encode_options options{.max_encoded_bytes_ = input.size()};
    ruvia::http_content_encoder encoder(ruvia::http_content_coding::identity);
    ASSERT_THROW({
        allocation_scope scope(0);
        (void)encoder.encode(input, options);
    },
        std::bad_alloc);
    EXPECT_EQ(encoder.state(), ruvia::codec_state::failed);
    std::string output;
    EXPECT_THROW(encoder.finish(output), std::logic_error);

    encoder.reset();
    const auto encoded = encoder.encode(input, options);
    ASSERT_TRUE(encoded.has_value());
    EXPECT_EQ(*encoded, input);
    EXPECT_EQ(encoder.state(), ruvia::codec_state::finished);
}

#if defined(RUVIA_ENABLE_HTTP3)
namespace {

int stub_client_initial(ngtcp2_conn*, void*) noexcept {
    return 0;
}

int stub_recv_client_initial(ngtcp2_conn*, const ngtcp2_cid*, void*) noexcept {
    return 0;
}

int stub_recv_crypto_data(ngtcp2_conn*, ngtcp2_encryption_level, std::uint64_t, const std::uint8_t*, std::size_t, void*) noexcept {
    return 0;
}

int stub_recv_retry(ngtcp2_conn*, const ngtcp2_pkt_hd*, void*) noexcept {
    return 0;
}

int stub_encrypt(std::uint8_t* dest, const ngtcp2_crypto_aead*, const ngtcp2_crypto_aead_ctx*, const std::uint8_t* plaintext, std::size_t plaintextlen, const std::uint8_t*, std::size_t, const std::uint8_t*, std::size_t) noexcept {
    if (plaintextlen != 0) {
        std::memcpy(dest, plaintext, plaintextlen);
    }
    return 0;
}

int stub_decrypt(std::uint8_t* dest, const ngtcp2_crypto_aead*, const ngtcp2_crypto_aead_ctx*, const std::uint8_t* ciphertext, std::size_t ciphertextlen, const std::uint8_t*, std::size_t, const std::uint8_t*, std::size_t) noexcept {
    if (ciphertextlen != 0) {
        std::memcpy(dest, ciphertext, ciphertextlen);
    }
    return 0;
}

int stub_hp_mask(std::uint8_t* dest, const ngtcp2_crypto_cipher*, const ngtcp2_crypto_cipher_ctx*, const std::uint8_t*) noexcept {
    std::memset(dest, 0, 5);
    return 0;
}

int stub_update_key(ngtcp2_conn*, std::uint8_t*, std::uint8_t*, ngtcp2_crypto_aead_ctx*, std::uint8_t*, ngtcp2_crypto_aead_ctx*, std::uint8_t*, const std::uint8_t*, const std::uint8_t*, std::size_t, void*) noexcept {
    return 0;
}

void stub_delete_aead_ctx(ngtcp2_conn*, ngtcp2_crypto_aead_ctx*, void*) noexcept {}

void stub_delete_cipher_ctx(ngtcp2_conn*, ngtcp2_crypto_cipher_ctx*, void*) noexcept {}

int stub_version_negotiation(ngtcp2_conn*, std::uint32_t, const ngtcp2_cid*, void*) noexcept {
    return 0;
}

int stub_get_path_challenge_data2(ngtcp2_conn*, ngtcp2_path_challenge_data* data, void*) noexcept {
    std::memset(data->data, 0x22, sizeof(data->data));
    return 0;
}

void stub_rand(std::uint8_t* dest, std::size_t size, const ngtcp2_rand_ctx*) noexcept {
    std::memset(dest, 0x33, size);
}

void install_stub_client_crypto(ngtcp2_callbacks& callbacks) noexcept {
    callbacks.client_initial = stub_client_initial;
    callbacks.recv_crypto_data = stub_recv_crypto_data;
    callbacks.recv_retry = stub_recv_retry;
    callbacks.encrypt = stub_encrypt;
    callbacks.decrypt = stub_decrypt;
    callbacks.hp_mask = stub_hp_mask;
    callbacks.update_key = stub_update_key;
    callbacks.delete_crypto_aead_ctx = stub_delete_aead_ctx;
    callbacks.delete_crypto_cipher_ctx = stub_delete_cipher_ctx;
    callbacks.version_negotiation = stub_version_negotiation;
    callbacks.get_path_challenge_data2 = stub_get_path_challenge_data2;
    callbacks.rand = stub_rand;
}

void install_stub_server_crypto(ngtcp2_callbacks& callbacks) noexcept {
    callbacks.recv_client_initial = stub_recv_client_initial;
    callbacks.recv_crypto_data = stub_recv_crypto_data;
    callbacks.encrypt = stub_encrypt;
    callbacks.decrypt = stub_decrypt;
    callbacks.hp_mask = stub_hp_mask;
    callbacks.update_key = stub_update_key;
    callbacks.delete_crypto_aead_ctx = stub_delete_aead_ctx;
    callbacks.delete_crypto_cipher_ctx = stub_delete_cipher_ctx;
    callbacks.version_negotiation = stub_version_negotiation;
    callbacks.get_path_challenge_data2 = stub_get_path_challenge_data2;
    callbacks.rand = stub_rand;
}

bool stub_get_new_cid(ruvia::quic_cid& cid, ruvia::http3_quic_stateless_reset_token& token, std::size_t cid_size, void*) noexcept {
    std::array<std::byte, ruvia::quic_cid::max_bytes> bytes{};
    bytes.fill(std::byte{0x44});
    cid = ruvia::quic_cid(std::span<const std::byte>(bytes.data(), cid_size));
    token.fill(std::byte{0x55});
    return true;
}

}  // namespace

TEST(Ruvia, http3_failed_owned_data_copy_returns_credit_without_publishing_the_chunk) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate in noexcept container constructors";
    }
    std::size_t returned = 0;
    const auto return_credit = [](void* context, ruvia::http_stream_id, std::size_t bytes) noexcept {
        *static_cast<std::size_t*>(context) += bytes;
    };
    auto client = ruvia::http3_connection::client({.own_data_events_ = true, .received_data_credit_sink_ = return_credit, .received_data_credit_context_ = &returned});
    ASSERT_EQ(client.bind_control_streams(2, 6, 10), ruvia::http3_transport_status::accepted);
    ASSERT_EQ(client.submit_request_head(0, {.authority_ = "example.test"}), ruvia::http_submit_status::accepted);
    // HEADERS (:status 200, QPACK static index 25), then the DATA frame header.
    constexpr std::string_view prefix{"\x01\x03\x00\x00\xd9\x00\x03", 7};
    ASSERT_EQ(client.read_stream(0, ruvia::as_bytes(prefix), ruvia::http_stream_end::keep_open, 1).status_, ruvia::http3_transport_status::accepted);
    const auto head = client.next_event();
    ASSERT_TRUE(head && head->response_head());
    constexpr std::string_view body{"abc"};
    EXPECT_THROW({
        const allocation_scope fault(0);
        (void)client.read_stream(0, ruvia::as_bytes(body), ruvia::http_stream_end::keep_open, 2);
    },
        std::bad_alloc);
    EXPECT_EQ(client.connection_error(), ruvia::http3_error_code::internal_error);
    EXPECT_FALSE(client.next_event());
    EXPECT_EQ(returned, body.size());
}

TEST(Ruvia, http3_body_growth_failure_preserves_queued_bytes_and_allows_retry_with_fin) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate in noexcept container constructors";
    }
    const std::string suffix(1024, 'x');
    // Fail each allocation both when extending a short copy and when a
    // separate payload must be queued behind an existing large write.
    for (const auto prefix_size : {3U, 8192U}) {
        const std::string prefix(prefix_size, 'a');
        const auto size = prefix.size() + suffix.size();
        auto client = ruvia::http3_connection::client({.max_stream_output_bytes_ = size});
        ASSERT_EQ(client.bind_control_streams(2, 6, 10), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/", .content_ = ruvia::http_request_content_plan::known_length(size)}), ruvia::http_submit_status::accepted);
        ASSERT_EQ(client.submit_data(0, prefix).consumed_bytes_, prefix.size());

        for (std::size_t failure = 0;; ++failure) {
            ruvia::http_data_submit_result result;
            try {
                const allocation_scope fault(failure);
                result = client.submit_data(0, suffix, ruvia::http_stream_end::end_stream);
            } catch (const std::bad_alloc&) {
                EXPECT_EQ(client.unacknowledged_data_bytes(0), prefix.size());
                EXPECT_EQ(client.available_output_bytes(0), suffix.size());
                continue;
            }
            EXPECT_GT(failure, 0U);
            ASSERT_EQ(result.consumed_bytes_, suffix.size());
            break;
        }
        EXPECT_EQ(client.unacknowledged_data_bytes(0), size);
        EXPECT_THROW((void)client.finish_stream(0), std::logic_error);
    }
}

TEST(Ruvia, http3_server_bind_control_streams_propagates_bad_alloc_on_peer_goaway) {
    const auto baseline_live = live_allocations.load(std::memory_order_relaxed);
    std::size_t allocation_failures = 0;

    for (std::size_t fail_after = 0; fail_after < 64; ++fail_after) {
        auto client = ruvia::http3_connection::client({});
        auto server = ruvia::http3_connection::server({});
        ASSERT_EQ(client.bind_control_streams(2, 6, 10), ruvia::http3_transport_status::accepted);
        ASSERT_EQ(client.begin_drain(), ruvia::http_submit_status::accepted);

        std::vector<std::byte> wire;
        ruvia::http3_stream_output output;
        std::uint64_t timestamp = 1;
        for (;;) {
            const auto peek = client.peek_output(4096, output);
            if (peek.status_ == ruvia::http3_transport_status::would_block) {
                break;
            }
            ASSERT_EQ(peek.status_, ruvia::http3_transport_status::accepted);
            wire.clear();
            for (std::size_t idx = 0; idx < output.buffer_count_; ++idx) {
                wire.insert(wire.end(), output.buffers_[idx].begin(), output.buffers_[idx].end());
            }
            const auto byte_count = output.byte_size();
            ASSERT_EQ(client.commit_output(output.stream_id_, byte_count), ruvia::http3_transport_status::accepted);
            ASSERT_EQ(server.read_stream(output.stream_id_, wire, output.fin_ ? ruvia::http_stream_end::end_stream : ruvia::http_stream_end::keep_open, timestamp++).status_, ruvia::http3_transport_status::accepted);
            while (server.next_event().has_value()) {
            }
        }
        ASSERT_TRUE(server.peer_draining());

        bool threw_bad_alloc = false;
        ruvia::http3_transport_status bind_status = ruvia::http3_transport_status::invalid_state;
        {
            allocation_scope scope(fail_after);
            try {
                bind_status = server.bind_control_streams(3, 7, 11);
            } catch (const std::bad_alloc&) {
                threw_bad_alloc = true;
            }
        }
        if (threw_bad_alloc) {
            ++allocation_failures;
            continue;
        }
        ASSERT_EQ(bind_status, ruvia::http3_transport_status::accepted);
        break;
    }

    EXPECT_GT(allocation_failures, 0U);
    EXPECT_EQ(live_allocations.load(std::memory_order_relaxed), baseline_live);
}

TEST(Ruvia, http3_quic_connection_reset_stream_records_nomem_for_next_step) {
    const auto baseline_live = live_allocations.load(std::memory_order_relaxed);
    std::size_t allocation_failures = 0;
    {
        const std::array<std::byte, 8> cid_a{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
        const std::array<std::byte, 8> cid_b{std::byte{9}, std::byte{10}, std::byte{11}, std::byte{12}, std::byte{13}, std::byte{14}, std::byte{15}, std::byte{16}};
        const std::array<std::byte, 8> cid_orig{std::byte{21}, std::byte{22}, std::byte{23}, std::byte{24}, std::byte{25}, std::byte{26}, std::byte{27}, std::byte{28}};
        const ruvia::http3_quic_path path{
            .local_ = ruvia::ip_endpoint(ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number{12345}),
            .remote_ = ruvia::ip_endpoint(ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number{443}),
        };
        const ruvia::http3_quic_path server_path{
            .local_ = path.remote_,
            .remote_ = path.local_,
        };
        ruvia::http3_quic_stateless_reset_token server_reset_token{};
        server_reset_token.fill(std::byte{0x77});

        auto server = ruvia::http3_quic_connection::server({
            .configure_crypto_callbacks_ = install_stub_server_crypto,
            .owner_callbacks_ = {.get_new_connection_id_ = stub_get_new_cid},
            .source_connection_id_ = ruvia::quic_cid(cid_b),
            .destination_connection_id_ = ruvia::quic_cid(cid_a),
            .original_destination_connection_id_ = ruvia::quic_cid(cid_orig),
            .stateless_reset_token_ = server_reset_token,
            .initial_path_ = server_path,
            .initial_timestamp_ = 1'000'000'000ULL,
        });
        std::array<std::byte, 512> params_storage{};
        const auto params_size = server.encode_early_transport_parameters(params_storage);
        ASSERT_TRUE(params_size.has_value());
        const ruvia::byte_view early_params(params_storage.data(), *params_size);

        for (std::size_t fail_after = 0; fail_after < 64; ++fail_after) {
            auto client = ruvia::http3_quic_connection::client({
                .configure_crypto_callbacks_ = install_stub_client_crypto,
                .owner_callbacks_ = {.get_new_connection_id_ = stub_get_new_cid},
                .source_connection_id_ = ruvia::quic_cid(cid_a),
                .destination_connection_id_ = ruvia::quic_cid(cid_b),
                .initial_path_ = path,
                .initial_timestamp_ = 1'000'000'000ULL,
            });
            ASSERT_EQ(client.start_early_http3(early_params, {}), ruvia::http3_quic_status::accepted);
            const auto stream_id = client.open_request_stream();
            ASSERT_TRUE(stream_id.has_value());

            {
                allocation_scope scope(fail_after);
                client.reset_stream(*stream_id, ruvia::http3_error_code::request_cancelled);
            }
            if (client.closed()) {
                ++allocation_failures;
                std::array<std::byte, 1350> egress{};
                EXPECT_THROW((void)client.next_datagram(egress, 1'000'001'000ULL), std::bad_alloc);
                continue;
            }
            break;
        }
    }

    EXPECT_GT(allocation_failures, 0U);
    EXPECT_EQ(live_allocations.load(std::memory_order_relaxed), baseline_live);
}

TEST(Ruvia, http3_quic_connection_enforces_shared_native_memory_budget) {
    const std::array<std::byte, 8> cid_a{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}, std::byte{6}, std::byte{7}, std::byte{8}};
    const std::array<std::byte, 8> cid_b{std::byte{9}, std::byte{10}, std::byte{11}, std::byte{12}, std::byte{13}, std::byte{14}, std::byte{15}, std::byte{16}};
    const std::array<std::byte, 8> cid_orig{std::byte{21}, std::byte{22}, std::byte{23}, std::byte{24}, std::byte{25}, std::byte{26}, std::byte{27}, std::byte{28}};
    const ruvia::http3_quic_path path{
        .local_ = ruvia::ip_endpoint(ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number(12345)),
        .remote_ = ruvia::ip_endpoint(ruvia::ip_address::ipv4({127, 0, 0, 1}), ruvia::port_number(443)),
    };
    const ruvia::http3_quic_path server_path{
        .local_ = path.remote_,
        .remote_ = path.local_,
    };
    ruvia::http3_quic_stateless_reset_token server_reset_token{};
    server_reset_token.fill(std::byte{0x77});
    auto server = ruvia::http3_quic_connection::server({
        .configure_crypto_callbacks_ = install_stub_server_crypto,
        .owner_callbacks_ = {.get_new_connection_id_ = stub_get_new_cid},
        .source_connection_id_ = ruvia::quic_cid(cid_b),
        .destination_connection_id_ = ruvia::quic_cid(cid_a),
        .original_destination_connection_id_ = ruvia::quic_cid(cid_orig),
        .stateless_reset_token_ = server_reset_token,
        .initial_path_ = server_path,
        .initial_timestamp_ = 1'000'000'000ULL,
    });
    std::array<std::byte, 512> params_storage{};
    const auto params_size = server.encode_early_transport_parameters(params_storage);
    ASSERT_TRUE(params_size.has_value());
    const ruvia::byte_view early_params(params_storage.data(), *params_size);

    auto baseline = ruvia::http3_quic_connection::client({
        .configure_crypto_callbacks_ = install_stub_client_crypto,
        .owner_callbacks_ = {.get_new_connection_id_ = stub_get_new_cid},
        .source_connection_id_ = ruvia::quic_cid(cid_a),
        .destination_connection_id_ = ruvia::quic_cid(cid_b),
        .initial_path_ = path,
        .initial_timestamp_ = 1'000'000'000ULL,
    });
    const auto live_before_http3 = baseline.live_native_memory_bytes();
    EXPECT_GT(live_before_http3, 0U);
    ASSERT_EQ(baseline.start_early_http3(early_params, {}), ruvia::http3_quic_status::accepted);
    EXPECT_GT(baseline.live_native_memory_bytes(), live_before_http3);

    EXPECT_THROW((void)ruvia::http3_quic_connection::client({
                     .configure_crypto_callbacks_ = install_stub_client_crypto,
                     .owner_callbacks_ = {.get_new_connection_id_ = stub_get_new_cid},
                     .source_connection_id_ = ruvia::quic_cid(cid_a),
                     .destination_connection_id_ = ruvia::quic_cid(cid_b),
                     .initial_path_ = path,
                     .initial_timestamp_ = 1'000'000'000ULL,
                     .max_native_memory_bytes_ = 0,
                 }),
        std::invalid_argument);
    EXPECT_THROW((void)ruvia::http3_quic_connection::client({
                     .configure_crypto_callbacks_ = install_stub_client_crypto,
                     .owner_callbacks_ = {.get_new_connection_id_ = stub_get_new_cid},
                     .source_connection_id_ = ruvia::quic_cid(cid_a),
                     .destination_connection_id_ = ruvia::quic_cid(cid_b),
                     .initial_path_ = path,
                     .initial_timestamp_ = 1'000'000'000ULL,
                     .max_native_memory_bytes_ = 64,
                 }),
        std::bad_alloc);
}
#endif

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http_request_header_block_avoids_heap_allocation_within_inline_sbo) {
    auto client = ruvia::http2_connection::client({});
    auto server = ruvia::http2_connection::server({});
    const auto relay_once = [](ruvia::http2_connection& from, ruvia::http2_connection& to) {
        std::string out;
        while (from.wants_write()) {
            out.clear();
            static_cast<void>(from.drain_output_batch(4096, out));
            if (!out.empty()) {
                EXPECT_EQ(to.feed(out), ruvia::http2_feed_status::accepted);
            }
        }
    };
    relay_once(client, server);
    relay_once(server, client);
    relay_once(client, server);

    std::array<ruvia::http_header_view, 15> headers{
        ruvia::http_header_view{"x-h01", "v"},
        ruvia::http_header_view{"x-h02", "v"},
        ruvia::http_header_view{"x-h03", "v"},
        ruvia::http_header_view{"x-h04", "v"},
        ruvia::http_header_view{"x-h05", "v"},
        ruvia::http_header_view{"x-h06", "v"},
        ruvia::http_header_view{"x-h07", "v"},
        ruvia::http_header_view{"x-h08", "v"},
        ruvia::http_header_view{"x-h09", "v"},
        ruvia::http_header_view{"x-h10", "v"},
        ruvia::http_header_view{"x-h11", "v"},
        ruvia::http_header_view{"x-h12", "v"},
        ruvia::http_header_view{"x-h13", "v"},
        ruvia::http_header_view{"x-h14", "v"},
        ruvia::http_header_view{"x-h15", "v"},
    };
    ASSERT_TRUE(client.submit_request_head({.authority_ = "example.test", .headers_ = headers}).has_value());
    relay_once(client, server);
    std::optional<ruvia::http_stream_request_head_event> head;
    while (auto ev = server.next_event()) {
        if (auto* req = ev->request_head()) {
            head.emplace(std::move(*req));
        }
    }
    ASSERT_TRUE(head.has_value());
    {
        // 15 custom headers + 1 synthesized Host == 16 inline slots (0 allocations).
        allocation_scope scope(0);
        const auto built = head->build_request();
        EXPECT_EQ(built.headers().size(), std::size_t{16});
    }
}

TEST(Ruvia, http2_shared_codec_memory_reconciles_reallocate_growth_and_budget_failures) {
    const auto baseline_live = live_allocations.load(std::memory_order_relaxed);
    struct tracked_memory final {
        const ruvia::http_codec_memory* memory_{nullptr};
        std::size_t storage_live_{0};
        std::size_t peak_budget_{0};
        static void* alloc(std::size_t bytes, std::size_t alignment, void* ctx) {
            auto& self = *static_cast<tracked_memory*>(ctx);
            if (self.memory_ != nullptr) {
                self.peak_budget_ = (std::max)(self.peak_budget_, self.memory_->live_bytes());
            }
            void* ptr = ::operator new(bytes, std::align_val_t{alignment});
            self.storage_live_ += bytes;
            return ptr;
        }
        static void free(void* ptr, std::size_t bytes, std::size_t alignment, void* ctx) noexcept {
            auto& self = *static_cast<tracked_memory*>(ctx);
            self.storage_live_ -= bytes;
            ::operator delete(ptr, bytes, std::align_val_t{alignment});
        }
    };

    std::size_t handshake_peak_bytes = 0;
    std::size_t peak_client_bytes = 0;
    {
        tracked_memory tracker;
        ruvia::http_codec_memory memory((std::numeric_limits<std::size_t>::max)(), {&tracker, &tracked_memory::alloc, &tracked_memory::free});
        tracker.memory_ = &memory;
        {
            auto client = ruvia::http2_connection::client({.max_concurrent_streams_ = 64, .memory_ = &memory});
            auto server = ruvia::http2_connection::server({.max_concurrent_streams_ = 64});
            std::string wire;
            (void)client.drain_output_batch((std::numeric_limits<std::size_t>::max)(), wire);
            ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
            wire.clear();
            (void)server.drain_output_batch((std::numeric_limits<std::size_t>::max)(), wire);
            ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);
            EXPECT_EQ(memory.live_bytes(), client.live_native_memory_bytes());
            handshake_peak_bytes = (std::max)(tracker.peak_budget_, memory.live_bytes());

            const std::string big_value(4096, 'v');
            const std::array fields{ruvia::http_header_view{"x-large", big_value}};
            for (unsigned idx = 0; idx < 40; ++idx) {
                const auto id = client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/grow", .headers_ = fields, .content_ = ruvia::http_request_content_plan::streaming()});
                ASSERT_TRUE(id.has_value());
                EXPECT_EQ(memory.live_bytes(), client.live_native_memory_bytes());
            }
            peak_client_bytes = (std::max)(tracker.peak_budget_, memory.live_bytes());
        }
        EXPECT_EQ(memory.live_bytes(), 0U);
        EXPECT_EQ(tracker.storage_live_, 0U);
    }
    ASSERT_GT(peak_client_bytes, handshake_peak_bytes);

    const std::size_t tight_limit = handshake_peak_bytes + (peak_client_bytes - handshake_peak_bytes) / 2;
    {
        tracked_memory tracker;
        ruvia::http_codec_memory memory(tight_limit, {&tracker, &tracked_memory::alloc, &tracked_memory::free});
        tracker.memory_ = &memory;
        bool threw_bad_alloc = false;
        {
            auto client = ruvia::http2_connection::client({.max_concurrent_streams_ = 64, .memory_ = &memory});
            auto server = ruvia::http2_connection::server({.max_concurrent_streams_ = 64});
            std::string wire;
            (void)client.drain_output_batch((std::numeric_limits<std::size_t>::max)(), wire);
            ASSERT_EQ(server.feed(wire), ruvia::http2_feed_status::accepted);
            wire.clear();
            (void)server.drain_output_batch((std::numeric_limits<std::size_t>::max)(), wire);
            ASSERT_EQ(client.feed(wire), ruvia::http2_feed_status::accepted);

            const std::string big_value(4096, 'v');
            const std::array fields{ruvia::http_header_view{"x-large", big_value}};
            try {
                for (unsigned idx = 0; idx < 40; ++idx) {
                    (void)client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/grow", .headers_ = fields, .content_ = ruvia::http_request_content_plan::streaming()});
                }
            } catch (const std::bad_alloc&) {
                threw_bad_alloc = true;
            }
            EXPECT_LE(memory.live_bytes(), tight_limit);
            EXPECT_EQ(memory.live_bytes(), client.live_native_memory_bytes());
        }
        EXPECT_TRUE(threw_bad_alloc);
        EXPECT_EQ(memory.live_bytes(), 0U);
        EXPECT_EQ(tracker.storage_live_, 0U);
    }
    EXPECT_EQ(live_allocations.load(std::memory_order_relaxed), baseline_live);
}
#endif

TEST(Ruvia, outbound_bytes_from_byte_view_moves_into_string_without_reallocating) {
    if (has_msvc_debug_container_proxies()) {
        GTEST_SKIP() << "MSVC debug iterator proxies allocate in noexcept moves";
    }
    std::vector<std::byte> source(512, std::byte{'b'});
    ruvia::outbound_bytes payload(ruvia::byte_view{source});
    const char* const stored = payload.text().data();
    const auto taken = [&] {
        const allocation_scope scope(0);
        return std::move(payload).take_text();
    }();
    EXPECT_EQ(taken.data(), stored);
    EXPECT_EQ(taken, std::string(512, 'b'));
}
