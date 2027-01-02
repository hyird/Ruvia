#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <tl/expected.hpp>

#include "content_decoding_fixture.h"
#include "ruvia/http1_chunked_body.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_message_body.h"
#include "ruvia/http1_server_request.h"
#include "ruvia/http1_server_response.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "http2_fixture.h"
#include "ruvia/http2_connection.h"
#include "support/http2_hpack_fixture.h"
#endif
#if defined(RUVIA_ENABLE_HTTP3)
#include "ruvia/http3_connection.h"
#endif
#include "ruvia/http_cache.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_cookie_jar.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_range.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_server_sent_events.h"
#include "ruvia/proxy_protocol.h"
#include "ruvia/url_encoding.h"
#include "ruvia/websocket_protocol.h"

// Replacement operators belong only to this isolated test executable.
// The thread-local arm confines each fault to one public operation.
namespace {

using namespace ruvia;

std::atomic<std::size_t> live_allocations{};
thread_local bool counting = false;
thread_local std::size_t allocation_index = 0;
thread_local std::size_t failure_index = (std::numeric_limits<std::size_t>::max)();

void before_allocation() {
    if (counting && allocation_index++ == failure_index) {
        throw std::bad_alloc();
    }
}
void release_allocation(void* ptr) noexcept {
    if (ptr != nullptr) {
        std::free(ptr);
        --live_allocations;
    }
}
void release_aligned_allocation(void* ptr) noexcept {
    if (ptr != nullptr) {
        void* storage = nullptr;
        std::memcpy(&storage, static_cast<char*>(ptr) - sizeof(storage), sizeof(storage));
        std::free(storage);
        --live_allocations;
    }
}
template <typename... args_type>
void* try_new(args_type... args) noexcept {
    try {
        return ::operator new(args...);
    } catch (...) {
        return nullptr;
    }
}

struct allocation_scope final {
    explicit allocation_scope(std::size_t failure) {
        allocation_index = 0;
        failure_index = failure;
        counting = true;
    }
    ~allocation_scope() {
        counting = false;
    }
};

// MSVC debug strings allocate an iterator proxy even for an empty string.
[[nodiscard]] std::size_t empty_string_allocations() {
    const allocation_scope scope((std::numeric_limits<std::size_t>::max)());
    const std::string empty;
    return allocation_index;
}
[[nodiscard]] bool has_msvc_debug_container_proxies() noexcept {
#if defined(_MSC_VER) && defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL > 0
    return true;
#else
    return false;
#endif
}

template <typename op_type, typename rollback_type>
std::size_t retry_each_bad_alloc(op_type&& op, rollback_type&& on_rollback, bool check_live = true) {
    for (std::size_t failure = 0;; ++failure) {
        const auto before = live_allocations.load();
        try {
            const allocation_scope scope(failure);
            op();
            return failure;
        } catch (const std::bad_alloc&) {
            if (check_live) {
                EXPECT_EQ(live_allocations.load(), before);
            }
            on_rollback();
        }
    }
}

template <typename parser_type>
[[nodiscard]] auto retry_http1_head(parser_type& parser, std::string_view wire) {
    for (std::size_t failure = 0;; ++failure) {
        try {
            const allocation_scope scope(failure);
            return parser.parse(wire);
        } catch (const std::bad_alloc&) {
            EXPECT_EQ(parser.state(), codec_state::active);
        }
    }
}

std::string repeat_text(std::string_view text, std::size_t count) {
    std::string out;
    out.reserve(text.size() * count);
    for (std::size_t i = 0; i < count; ++i) {
        out.append(text);
    }
    return out;
}

#if defined(RUVIA_ENABLE_HTTP2)
struct outbound_hpack_result final {
    std::size_t allocations_{};
    bool failed_{};
    bool terminal_{};
};

outbound_hpack_result exercise_warmed_outbound_hpack(std::size_t failure) {
    const auto initial_live = live_allocations.load();
    outbound_hpack_result obs;
    {
        test::output_relay relay;
        auto [client, server] = test::http2::connected_peers(relay);
        for (unsigned round = 0; round != 2; ++round) {
            EXPECT_TRUE(client.submit_request_head({.method_ = "GET", .scheme_ = "https", .authority_ = "example.test", .target_ = "/fault"}).has_value());
            relay.transfer(client, server);
            auto req = server.next_event(), end = server.next_event();
            auto* head = req ? req->request_head() : nullptr;
            if (head == nullptr || !end || !end->message_end()) {
                ADD_FAILURE() << "missing H2 request head/end";
                return obs;
            }
            const std::string value(round == 0 ? 16 : 2000, round == 0 ? 'a' : 'b');
            http_response response;
            response.header("x-fault", value);
            response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");
            bool committed = false;
            if (round == 1) {
                allocation_scope scope(failure);
                try {
                    committed = server.submit_response_head(head->stream_id(), response).has_value();
                } catch (const std::bad_alloc&) {
                    obs.failed_ = true;
                }
                obs.allocations_ = allocation_index;
            } else {
                committed = server.submit_response_head(head->stream_id(), response).has_value();
            }
            obs.terminal_ = server.connection_error().has_value();
            if (obs.failed_ && obs.terminal_) {
                const auto retry = server.submit_response_head(head->stream_id(), response);
                EXPECT_TRUE(!retry && retry.error() == http_response_head_error::closed);
            } else {
                if (obs.failed_) {
                    committed = server.submit_response_head(head->stream_id(), response).has_value();
                }
                EXPECT_TRUE(committed);
                relay.transfer(server, client);
                auto rec = client.next_event(), rec_end = client.next_event();
                auto* rec_head = rec ? rec->response_head() : nullptr;
                EXPECT_TRUE(rec_head != nullptr && rec_end && rec_end->message_end() && !client.connection_error());
                if (rec_head != nullptr) {
                    bool matched = false;
                    for (const auto& f : rec_head->head().headers()) {
                        matched = matched || (f.name() == "x-fault" && f.value() == value);
                    }
                    EXPECT_TRUE(matched);
                }
            }
        }
    }
    EXPECT_EQ(live_allocations.load(), initial_live);
    return obs;
}
#endif

}  // namespace

#define EXPECT_BAD_ALLOC(idx, stmt) EXPECT_THROW({ const allocation_scope ruvia_fault_scope_(idx); stmt; }, std::bad_alloc)
#define ASSERT_BAD_ALLOC(idx, stmt) ASSERT_THROW({ const allocation_scope ruvia_fault_scope_(idx); stmt; }, std::bad_alloc)
#define SKIP_IF_MSVC_DEBUG_PROXIES()                                            \
    if (has_msvc_debug_container_proxies()) {                                   \
        GTEST_SKIP() << "MSVC debug iterator proxies allocate in noexcept ops"; \
    }

void* operator new(std::size_t bytes) {
    before_allocation();
    void* ptr = std::malloc(bytes == 0 ? 1 : bytes);
    if (ptr == nullptr) {
        throw std::bad_alloc();
    }
    ++live_allocations;
    return ptr;
}
void* operator new(std::size_t bytes, std::align_val_t alignment) {
    before_allocation();
    const auto req_align = (std::max)(static_cast<std::size_t>(alignment), sizeof(void*));
    bytes = (std::max)(bytes, std::size_t{1});
    const auto overhead = sizeof(void*) + req_align - 1;
    if (bytes > (std::numeric_limits<std::size_t>::max)() - overhead) {
        throw std::bad_alloc();
    }
    void* storage = std::malloc(bytes + overhead);
    if (storage == nullptr) {
        throw std::bad_alloc();
    }
    void* ptr = static_cast<char*>(storage) + sizeof(storage);
    auto space = bytes + req_align - 1;
    if (std::align(req_align, bytes, ptr, space) == nullptr) {
        std::terminate();
    }
    std::memcpy(static_cast<char*>(ptr) - sizeof(storage), &storage, sizeof(storage));
    ++live_allocations;
    return ptr;
}
void* operator new[](std::size_t bytes) {
    return ::operator new(bytes);
}
void* operator new[](std::size_t bytes, std::align_val_t alignment) {
    return ::operator new(bytes, alignment);
}
void operator delete(void* ptr) noexcept {
    release_allocation(ptr);
}
void operator delete[](void* ptr) noexcept {
    release_allocation(ptr);
}
void operator delete(void* ptr, std::size_t) noexcept {
    release_allocation(ptr);
}
void operator delete[](void* ptr, std::size_t) noexcept {
    release_allocation(ptr);
}
void operator delete(void* ptr, std::align_val_t) noexcept {
    release_aligned_allocation(ptr);
}
void operator delete[](void* ptr, std::align_val_t) noexcept {
    release_aligned_allocation(ptr);
}
void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept {
    release_aligned_allocation(ptr);
}
void operator delete[](void* ptr, std::size_t, std::align_val_t) noexcept {
    release_aligned_allocation(ptr);
}
void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
    return try_new(bytes);
}
void* operator new[](std::size_t bytes, const std::nothrow_t&) noexcept {
    return try_new(bytes);
}
void* operator new(std::size_t bytes, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return try_new(bytes, alignment);
}
void* operator new[](std::size_t bytes, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return try_new(bytes, alignment);
}
void operator delete(void* ptr, const std::nothrow_t&) noexcept {
    release_allocation(ptr);
}
void operator delete[](void* ptr, const std::nothrow_t&) noexcept {
    release_allocation(ptr);
}
void operator delete(void* ptr, std::align_val_t, const std::nothrow_t&) noexcept {
    release_aligned_allocation(ptr);
}
void operator delete[](void* ptr, std::align_val_t, const std::nothrow_t&) noexcept {
    release_aligned_allocation(ptr);
}

TEST(Ruvia, websocket_takeover_retries_first_frame_after_compressor_allocation_failure) {
    const websocket_compression compression{.enabled_ = true, .server_no_context_takeover_ = false};
    const std::string payload(4096, 'x');
    websocket_protocol reference({.compression_ = compression});
    ASSERT_EQ(reference.submit_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
    const auto expected = reference.output_plan().frame_text();
    ASSERT_FALSE(expected.empty());
    ASSERT_EQ(static_cast<unsigned char>(expected.front()), 0xC2U);

    for (std::size_t failure = 0;; ++failure) {
        websocket_protocol sender({.compression_ = compression});
        websocket_frame_submit_status status;
        try {
            const allocation_scope scope(failure);
            status = sender.submit_frame(websocket_opcode::binary, payload);
        } catch (const std::bad_alloc&) {
            ASSERT_TRUE(sender.output_plan().frame_text().empty());
            ASSERT_EQ(sender.submit_frame(websocket_opcode::binary, payload), websocket_frame_submit_status::accepted);
            EXPECT_EQ(sender.output_plan().frame_text(), expected);
            continue;
        }
        ASSERT_EQ(status, websocket_frame_submit_status::accepted);
        EXPECT_EQ(sender.output_plan().frame_text(), expected);
        break;
    }
}

TEST(Ruvia, http_field_block_and_io_buffer_growth_failure_rollback_and_retry) {
    {
        http_io_buffer buffer;
        buffer.reserve(8);
        buffer.append("abcdefgh");
        buffer.consume(5);
        const auto before = live_allocations.load();
        const char* const data = buffer.data();
        EXPECT_BAD_ALLOC(0, buffer.append("ijklmnop"));
        EXPECT_TRUE(live_allocations.load() == before && buffer.data() == data && buffer.view() == "fgh" && buffer.capacity() == 8U);
        buffer.append("ijklmnop");
        EXPECT_EQ(buffer.view(), "fghijklmnop");
    }

    SKIP_IF_MSVC_DEBUG_PROXIES();
    const std::string value(512, 'v');
    for (std::size_t failure = 0;; ++failure) {
        http_header_block block;
        block.append("X-Id", "one");
        const auto name = block.front().name();
        const auto charge = block.heap_bytes();
        try {
            const allocation_scope scope(failure);
            block.append_lowercase(name, value);
        } catch (const std::bad_alloc&) {
            ASSERT_TRUE(block.size() == 1U && block.heap_bytes() == charge && block.front().name().data() == name.data());
            EXPECT_TRUE(name == "X-Id" && block.front().value() == "one");
            continue;
        }
        ASSERT_EQ(block.size(), 2U);
        EXPECT_TRUE(block.back().name() == "x-id" && block.back().value() == value);
        break;
    }
}

TEST(Ruvia, aliased_chunk_cookie_and_uri_encoders_preserve_input_on_bad_alloc) {
    {
        constexpr std::size_t suffix_size = 64;
        std::string wire(128, 'x');
        wire.resize(wire.capacity(), 'x');
        const auto orig_size = wire.size();
        auto expected = wire;
        expected.append("41\r\n").append(suffix_size, 'x').push_back('\0');
        expected.append("\r\n");
        const auto append = [&wire] {
            append_http1_chunk(wire, std::string_view(wire.data() + wire.size() - suffix_size, suffix_size + 1));
        };
        EXPECT_BAD_ALLOC(0, append());
        EXPECT_EQ(wire, std::string_view(expected).substr(0, orig_size));
        append();
        EXPECT_EQ(wire, expected);
    }
    {
        const std::string name(300, 'n'), value(300, 'v');
        std::string output = value + name;
        output.resize(name.size() + 1 + value.size());
        const auto before = output;
        const std::string_view b_name(output.data() + value.size(), name.size()), b_val(output.data(), value.size());
        EXPECT_BAD_ALLOC(0, (void)write_cookie_request_pair(output, b_name, b_val));
        ASSERT_EQ(output, before);
        (void)write_cookie_request_pair(output, b_name, b_val);
        EXPECT_EQ(output, name + "=" + value);
    }
    {
        std::string storage(256, ' ');
        storage.resize(storage.capacity(), ' ');
        const auto original = storage;
        EXPECT_BAD_ALLOC(empty_string_allocations(), (void)percent_encode_uri_reference(storage, storage));
        EXPECT_EQ(storage, original);
    }
}

TEST(Ruvia, vary_assignment_preserves_all_selectors_on_allocation_failure) {
    auto vary = parse_http_vary("Origin, User-Agent");
    const auto replacement = parse_http_vary("Accept, X-Long-Representation-Selector");
    const std::array first{http_header_view{"Origin", "https://first.test"}};
    const std::array second{http_header_view{"Origin", "https://second.test"}};
    retry_each_bad_alloc([&] {
        vary = replacement;
    }, [&] {
        EXPECT_FALSE(http_vary_requests_match(vary, first, second));
        EXPECT_EQ(format_http_vary_cache_key(vary, first), "origin:1:https://first.test\nuser-agent:0\n");
    });
    EXPECT_TRUE(http_vary_requests_match(vary, first, second));
    EXPECT_EQ(format_http_vary_cache_key(vary, first), "accept:0\nx-long-representation-selector:0\n");
}

TEST(Ruvia, borrowed_vary_batch_fails_closed_on_allocation_failure) {
    const std::array request{http_header_view{"Origin", "example"}};
    for (std::size_t failure = 0;; ++failure) {
        auto vary = parse_http_vary("X-Origin");
        const std::array fields{http_header_view{"Vary", "X-Long-Representation-Selector"}, http_header_view{"Vary", std::string_view(vary.field_names().front()).substr(2)}};
        try {
            const allocation_scope scope(failure);
            vary.update_headers(fields);
        } catch (const std::bad_alloc&) {
            EXPECT_TRUE(vary.is_wildcard());
            EXPECT_TRUE(vary.field_names().empty());
            EXPECT_FALSE(format_http_vary_cache_key(vary, request));
            continue;
        }
        EXPECT_EQ(format_http_vary_cache_key(vary, request), "origin:1:example\nx-long-representation-selector:0\nx-origin:0\n");
        break;
    }
}

TEST(Ruvia, incomplete_vary_cannot_select_a_cached_response_after_allocation_failure) {
    const std::array fields{http_header_view{"Vary", "Origin"}, http_header_view{"Vary", "Accept, X-Long-Representation-Selector"}};
    const std::array request{http_header_view{"Origin", "https://example.org"}};
    for (std::size_t failure = 0;; ++failure) {
        http_vary_spec vary;
        try {
            const allocation_scope scope(failure);
            vary.update_headers(fields);
        } catch (const std::bad_alloc&) {
            EXPECT_TRUE(vary.is_wildcard());
            EXPECT_TRUE(vary.field_names().empty());
            vary.update("Accept");
            EXPECT_FALSE(format_http_vary_cache_key(vary, request));
            EXPECT_FALSE(http_vary_requests_match(vary, request, request));
            vary.reset();
            vary.update_headers(fields);
            EXPECT_TRUE(http_vary_requests_match(vary, request, request));
            continue;
        }
        EXPECT_EQ(format_http_vary_cache_key(vary, request), "accept:0\norigin:1:https://example.org\nx-long-representation-selector:0\n");
        break;
    }
}

TEST(Ruvia, cache_rewrite_and_freshening_preserve_headers_on_allocation_failure) {
    constexpr std::string_view expires = "Wed, 21 Oct 2015 07:28:00 GMT";
    http_response ttl_res;
    ttl_res.header("Cache-Control", "public");
    ttl_res.header("Expires", expires);
    ttl_res.header("Cache-Control", "s-maxage=90", http_response_header_mode::append);
    EXPECT_BAD_ALLOC(empty_string_allocations(), rewrite_http_response_cache_max_age(ttl_res, 60));
    ASSERT_TRUE(ttl_res.headers().size() == 3U && ttl_res.header("Expires") == expires);
    EXPECT_TRUE(ttl_res.headers().begin()[0].value() == "public" && ttl_res.headers().begin()[2].value() == "s-maxage=90");
    rewrite_http_response_cache_max_age(ttl_res, 60);
    EXPECT_TRUE(ttl_res.header("Cache-Control") == "public, s-maxage=90, max-age=60" && !ttl_res.header("Expires") && ttl_res.headers().size() == 1U);

    SKIP_IF_MSVC_DEBUG_PROXIES();
    std::vector<http_header> raw;
    http_response response;
    for (auto target : {editable_http_headers(raw), editable_http_headers(response)}) {
        target.set("X-Source", "old:borrowed");
        target.set("Content-Type", "text/plain");
        target.set("Age", "30");
        std::array<http_header_view, 66> validation;
        validation.fill({"X-List", target.headers()[0].value().substr(4)});
        validation.front() = {"x-source", "updated"};
        bool merged = false;
        retry_each_bad_alloc([&] {
            merged = merge_http_304_response_headers(target, validation);
        }, [&] {
            const auto orig = target.headers();
            ASSERT_EQ(orig.size(), 3U);
            EXPECT_TRUE(orig[0].value() == "old:borrowed" && orig[1].value() == "text/plain" && orig[2].value() == "30");
        });
        ASSERT_TRUE(merged);
        const auto updated = target.headers();
        ASSERT_EQ(updated.size(), validation.size() + 1);
        EXPECT_TRUE(updated[0].value() == "text/plain" && updated[1].value() == "updated" && updated[validation.size()].value() == "borrowed");
    }
}

TEST(Ruvia, cors_assignment_and_preflight_preserve_grants_on_allocation_failure) {
    SKIP_IF_MSVC_DEBUG_PROXIES();
    http_cors_policy current({.allowed_origins_ = ruvia::cors_origins{}.exact("https://old.example"), .allowed_methods_ = {"GET", "HEAD"}, .allowed_headers_ = ruvia::cors_request_headers::named({"X-Old", "X-Trace"})});
    const http_cors_policy next({.allowed_origins_ = ruvia::cors_origins{}.exact("https://new.example").exact("https://second.example"), .allowed_methods_ = {"PUT", "PATCH"}, .allowed_headers_ = ruvia::cors_request_headers::named({"X-New", "X-Request-Identifier"})});
    ASSERT_GT(retry_each_bad_alloc([&] {
        current = next;
    }, [&] {
        EXPECT_TRUE(current.allows_origin("https://old.example") && !current.allows_origin("https://new.example"));
        EXPECT_TRUE(current.allows_method("HEAD") && !current.allows_method("PATCH"));
        EXPECT_TRUE(current.allows_request_header("x-old") && !current.allows_request_header("x-new"));
    }),
        0U);
    EXPECT_TRUE(current.allows_origin("https://new.example") && current.allows_method("PATCH") && current.allows_request_header("x-new"));

    const http_cors_policy policy({.allowed_origins_ = ruvia::cors_origins{}.exact("https://client.example"), .allowed_headers_ = ruvia::cors_request_headers::reflect(), .allow_credentials_ = true, .max_age_ = std::chrono::seconds{600}});
    const std::array fields{http_header_view{"Origin", "https://client.example"}, http_header_view{"Access-Control-Request-Method", "POST"}, http_header_view{"Access-Control-Request-Headers", "X-Token, X-Region"}};
    const auto request = make_http_request("OPTIONS", "/", fields);
    ASSERT_TRUE(request);
    const http_cors_response_plan plan(*request, policy);
    for (const bool cloned : {false, true}) {
        http_response response;
        response.header("Vary", "*");
        response.header("Allow", "GET, POST, OPTIONS");
        response.header("X-Trace", "original");
        response.header("X-Region", "west");
        if (cloned) {
            response.commit_headers(response.headers().clone());
        }
        retry_each_bad_alloc([&] {
            (void)plan.apply(response);
        }, [&] {
            EXPECT_TRUE(response.headers().size() == 4U && response.header("Vary") == "*" && response.header("Allow") == "GET, POST, OPTIONS");
            EXPECT_FALSE(response.header("Access-Control-Allow-Origin") || response.header("Access-Control-Allow-Credentials") || response.header("Access-Control-Allow-Methods") || response.header("Access-Control-Allow-Headers") || response.header("Access-Control-Max-Age"));
        });
        response.remove_header("Allow");
        EXPECT_TRUE(response.header("Access-Control-Allow-Methods") == "POST" && response.header("Access-Control-Allow-Origin") == "https://client.example" && response.header("Access-Control-Allow-Credentials") == "true" && response.header("Access-Control-Allow-Headers") == "X-Token, X-Region" && response.header("Access-Control-Max-Age") == "600" && response.header("X-Trace") == "original" && response.header("X-Region") == "west");
    }
}

TEST(Ruvia, http1_upgrade_allocation_failure_preserves_the_original_response) {
    SKIP_IF_MSVC_DEBUG_PROXIES();
    http1_server_request_parser parser;
    ASSERT_TRUE(parser.parse("GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: example-protocol-with-a-long-name/V1\r\n\r\n").holds<decode_complete>());
    http_response response;
    response.header("X-Trace", "original");
    std::optional<http1_upgrade_response_head> head;
    retry_each_bad_alloc([&] {
        auto prepared = prepare_http1_upgrade_response_head(response, parser.request());
        if (prepared) {
            head.emplace(std::move(*prepared));
        }
    }, [&] {
        EXPECT_EQ(response.status(), http_status::ok);
        EXPECT_EQ(response.headers().size(), 1U);
        EXPECT_EQ(response.header("X-Trace"), "original");
    });
    ASSERT_TRUE(head);
    http_response_head_buffer wire;
    ASSERT_TRUE(append_http1_response_head(*head, wire));
    EXPECT_NE(wire.view().find("\r\nUpgrade: example-protocol-with-a-long-name/V1\r\n"), std::string_view::npos);
}

TEST(Ruvia, connect_challenge_allocation_failure_keeps_the_head_retryable) {
    http_response response;
    constexpr std::string_view challenge = "Example a=1, b=2, c=3, d=4, e=5, f=6, g=7, h=8, i=9, j=10";
    response.header("WWW-Authenticate", challenge);
    bool accepted = false;
    retry_each_bad_alloc([&] {
        accepted = prepare_http1_connect_response_head(response, http_protocol_version::http11).has_value();
    }, [&] {
        EXPECT_EQ(response.header("WWW-Authenticate"), challenge);
    });
    ASSERT_TRUE(accepted);
    response.header("www-authenticate", "A=again", http_response_header_mode::append);
    EXPECT_EQ(prepare_http1_connect_response_head(response, http_protocol_version::http11), tl::unexpected(http_response_head_error::invalid_message));
}

TEST(Ruvia, response_header_transfer_and_growth_failure_allow_retry) {
    {
        http_response response;
        response.header("Content-Type", "application/vnd.ruvia+json");
        const std::string value(320, 'x');
        std::size_t failures = 0;
        for (std::size_t i = 0; i < 40; ++i) {
            const auto name = "X-Response-Field-" + std::to_string(i);
            const auto before = live_allocations.load();
            try {
                const allocation_scope scope(1);
                response.header(name, value);
            } catch (const std::bad_alloc&) {
                ++failures;
                EXPECT_TRUE(live_allocations.load() == before && response.headers().size() == i + 1 && !response.header(name).has_value());
                response.header(name, value);
            }
        }
        ASSERT_GT(failures, 0U);
        response.reserve_headers(128);
        EXPECT_EQ(response.header("Content-Type"), "application/vnd.ruvia+json");
        for (std::size_t i = 0; i < 40; ++i) {
            EXPECT_EQ(response.header("X-Response-Field-" + std::to_string(i)), value);
        }
    }

    SKIP_IF_MSVC_DEBUG_PROXIES();
    for (const std::size_t count : {8U, 16U, 40U}) {
        const auto make_dest = [count] {
            http_response_headers h;
            h.header("Vary", "Origin");
            for (std::size_t i = 1; i < count; ++i) {
                h.header("X-" + std::to_string(i), "preserved");
            }
            return h;
        };
        const auto original = make_dest();
        http_response_headers source;
        const bool overlap = count == 40;
        if (overlap) {
            source.header("x-1", "replaced!");
            source.header("Vary", "Accept", http_response_header_mode::append);
            for (std::size_t i = 0; i < 8; ++i) {
                source.header("X-Extra-" + std::to_string(i), "added");
            }
        }
        source.header("X-New", "first");
        source.header("X-Other", "second");
        for (const bool cloned : {false, true}) {
            for (std::size_t failure = 0;; ++failure) {
                auto dest = cloned ? original.clone() : make_dest();
                const auto* const first = dest.begin();
                const auto before = live_allocations.load();
                bool failed = false;
                try {
                    const allocation_scope scope(failure);
                    dest.transfer_from(source, http_response_header_transfer::apply);
                } catch (const std::bad_alloc&) {
                    failed = true;
                    EXPECT_TRUE(live_allocations.load() == before && dest.begin() == first && first->value() == "Origin" && dest.header("X-1") == "preserved" && dest.size() == original.size() && !dest.header("X-New") && !dest.header("X-Other"));
                    dest.transfer_from(source, http_response_header_transfer::apply);
                }
                EXPECT_TRUE(dest.header("X-New") == "first" && dest.header("X-Other") == "second" && dest.header("X-1") == (overlap ? "replaced!" : "preserved") && dest.header("Vary") == "Origin");
                if (!failed) {
                    break;
                }
            }
        }
    }
}

TEST(Ruvia, range_assignment_preserves_inline_intervals_on_failed_spill) {
    auto selected = resolve_http_byte_range_set("bytes=7-9", 40);
    const auto many = resolve_http_byte_range_set("bytes=0-0,2-2,4-4,6-6,8-8,10-10,12-12,14-14,16-16,18-18,20-20,22-22,24-24,26-26,28-28,30-30,32-32", 40, {.max_ranges_ = 17});
    ASSERT_BAD_ALLOC(0, selected = many);
    ASSERT_EQ(selected.size(), 1U);
    EXPECT_EQ(selected[0].offset(), 7U);
    EXPECT_EQ(selected[0].length(), 3U);
    selected = many;
    ASSERT_EQ(selected.size(), 17U);
    EXPECT_EQ(selected[16].offset(), 32U);
}

TEST(Ruvia, range_slicer_write_and_copy_assignment_recover_from_allocation_failure) {
    const auto ranges = resolve_http_byte_range_set("bytes=0-1,4-5", 6);
    http_byte_range_slicer slicer(ranges, 6, "text/plain", "parts");
    std::string output;
    slicer.write("a", output);
    ASSERT_EQ(output, "--parts\r\nContent-Type: text/plain\r\nContent-Range: bytes 0-1/6\r\n\r\na");
    output.reserve(output.size() + 1);
    output.resize(output.capacity() - 1, '_');
    const auto before = output;
    ASSERT_BAD_ALLOC(0, slicer.write("bcdef", output));
    ASSERT_TRUE(output == before && slicer.current_offset() == 1U && !slicer.complete());
    slicer.write("bcdef", output);
    EXPECT_TRUE(slicer.complete() && output == before + "b\r\n--parts\r\nContent-Type: text/plain\r\nContent-Range: bytes 4-5/6\r\n\r\nef\r\n--parts--\r\n");

    http_byte_range_slicer dest(resolve_http_byte_range_set("bytes=1-2", 4), 4);
    const http_byte_range_slicer src(ranges, 6, "text/plain", "parts");
    std::string slice_out;
    dest.write("ab", slice_out);
    ASSERT_EQ(slice_out, "b");
    EXPECT_BAD_ALLOC(0, dest = src);
    dest.write("cd", slice_out);
    EXPECT_TRUE(slice_out == "bc" && dest.complete());
}

TEST(Ruvia, cookie_jar_assignment_keeps_cookies_bound_to_their_origin_on_allocation_failure) {
    const auto now = std::chrono::system_clock::time_point{};
    http_cookie_jar jar(http_scheme::https, "old.test", {.max_cookies_ = 1});
    ASSERT_TRUE(jar.apply_set_cookie("/", "old=1; Secure; Max-Age=1", now));
    const auto bytes = jar.storage_bytes();

    http_cookie_jar source(http_scheme::http, "new.test");
    const auto field = "new=" + std::string(256, 'x');
    ASSERT_TRUE(source.apply_set_cookie("/", field, now));
    retry_each_bad_alloc([&] {
        jar = source;
    }, [&] {
        EXPECT_EQ(jar.format_cookie_header("https://old.test/", true, now), "old=1");
        EXPECT_TRUE(jar.format_cookie_header("http://new.test/", true, now).empty());
        EXPECT_EQ(jar.storage_bytes(), bytes);
        EXPECT_FALSE(jar.apply_set_cookie("/", "extra=2", now));
    });
    EXPECT_TRUE(jar.format_cookie_header("https://old.test/", true, now).empty());
    EXPECT_EQ(jar.format_cookie_header("http://new.test/", true, now + std::chrono::seconds{1}), field);
    EXPECT_EQ(jar.storage_bytes(), source.storage_bytes());
    EXPECT_TRUE(jar.apply_set_cookie("/", "extra=2", now));
}

TEST(Ruvia, sse_multipart_and_cookie_jar_recover_from_allocation_failure) {
    {
        sse_parser parser;
        const std::string id_chunk = "id: " + std::string(128 * 1024, 'x') + '\n';
        const std::string data_chunk = "data: " + std::string(128 * 1024, 'y') + "\n\n";
        ASSERT_TRUE(parser.parse("id: previous\n\n").holds<decode_need_input>());
        const auto baseline = live_allocations.load();
        ASSERT_TRUE(parser.parse(id_chunk).holds<decode_need_input>());
        ASSERT_BAD_ALLOC(0, (void)parser.parse(data_chunk));
        EXPECT_TRUE(parser.state() == codec_state::failed && parser.last_event_id() == "previous" && live_allocations.load() == baseline);
        EXPECT_THROW((void)parser.parse("\n"), std::logic_error);
        parser.reset();
        const auto res = parser.parse("data: ok\n\n");
        ASSERT_TRUE(res.holds<sse_event>() && res.get_if<sse_event>()->data() == "ok" && res.get_if<sse_event>()->last_event_id().empty());
    }
    {
        constexpr std::string_view body =
            "--b\r\nContent-Disposition: form-data; name=old\r\n\r\nfirst\r\n"
            "--b\r\nContent-Disposition: form-data; name=new; filename=\"large-escaped-\\\"filename-with-over-forty-characters.txt\"\r\nContent-Type: text/plain\r\n\r\nsecond\r\n--b--\r\n";
        auto parts = parse_multipart_body(body, {.boundary_ = multipart_boundary("b")});
        ASSERT_TRUE(parts.has_value() && parts->size() == 2U);
        auto& target = parts->front();
        const auto& source = parts->back();
        EXPECT_BAD_ALLOC(0, target = source);
        EXPECT_TRUE(target.name() == "old" && !target.has_filename() && target.body() == "first" && source.filename() == "large-escaped-\"filename-with-over-forty-characters.txt");
        target = source;
        EXPECT_TRUE(target.name().data() == source.name().data() && target.filename() == source.filename() && target.filename().data() != source.filename().data());

        const std::string payload = "first:" + std::string(8192, 'x') + ":last", larger(payload.size() * 2, 'y');
        multipart_parser feed_parser({.boundary_ = multipart_boundary("b")});
        feed_parser.feed("--b\r\nContent-Disposition: form-data; name=original\r\n\r\n" + payload + "\r\n--b\r\nContent-Disposition: form-data; name=copy\r\n\r\n");
        const auto first = feed_parser.poll();
        ASSERT_TRUE(first.holds<multipart_stream_part>());
        const auto borrowed = first.get_if<multipart_stream_part>()->body();
        EXPECT_BAD_ALLOC(0, feed_parser.feed(larger));
        EXPECT_EQ(borrowed, payload);
        feed_parser.feed(borrowed);
        feed_parser.feed("\r\n--b--\r\n");
        const auto second = feed_parser.poll();
        ASSERT_TRUE(second.holds<multipart_stream_part>() && second.get_if<multipart_stream_part>()->name() == "copy" && second.get_if<multipart_stream_part>()->body() == payload);
        EXPECT_TRUE(feed_parser.poll().holds<decode_complete>());
    }

    SKIP_IF_MSVC_DEBUG_PROXIES();
    {
        const std::string name(8192, 'a'), type = "text/plain; x=" + std::string(8192, 'b');
        const auto hdrs = "Content-Type:\r\n " + type + "\r\nContent-Disposition: form-data;\r\n name=" + name + "\r\n\r\n";
        constexpr std::string_view last_hdrs = "Content-Disposition: form-data; name=y\r\nContent-Type: text/plain\r\n\r\n";
        multipart_parser parser({.boundary_ = multipart_boundary("b"), .max_parts_ = 2, .max_metadata_bytes_ = hdrs.size() + last_hdrs.size()});
        parser.feed("--b\r\n" + hdrs + "one\r\n--b\r\n" + std::string(last_hdrs) + "two\r\n--b--\r\n");
        const auto baseline = live_allocations.load();
        EXPECT_BAD_ALLOC(1, (void)parser.poll());
        const auto first = parser.poll();
        ASSERT_TRUE(first.holds<multipart_stream_part>() && first.get_if<multipart_stream_part>()->name() == name && first.get_if<multipart_stream_part>()->content_type() == type && first.get_if<multipart_stream_part>()->body() == "one");
        const auto second = parser.poll();
        EXPECT_EQ(live_allocations.load(), baseline);
        ASSERT_TRUE(second.holds<multipart_stream_part>() && second.get_if<multipart_stream_part>()->name() == "y" && second.get_if<multipart_stream_part>()->body() == "two");
        EXPECT_TRUE(parser.poll().holds<decode_complete>());
    }
    {
        http_cookie_jar jar(http_scheme::https, "example.test", {.max_cookie_bytes_ = 4096});
        const auto now = std::chrono::system_clock::time_point{};
        const auto large = "id=" + std::string(4000, 'x'), shorter = "id=" + std::string(256, 'y');
        ASSERT_TRUE(jar.apply_set_cookie("/", "id=a", now));
        const auto small = live_allocations.load();
        ASSERT_TRUE(jar.apply_set_cookie("/", large, now) && live_allocations.load() > small);
        EXPECT_BAD_ALLOC(0, (void)jar.apply_set_cookie("/", shorter, now));
        EXPECT_EQ(jar.format_cookie_header("/", true, now), large);
        ASSERT_TRUE(jar.apply_set_cookie("/", "id=b", now));
        EXPECT_TRUE(jar.format_cookie_header("/", true, now) == "id=b" && live_allocations.load() == small);
    }
}

TEST(Ruvia, http1_head_chunked_and_proxy_parsers_handle_allocation_failure) {
    {
        const std::string wire = "\r\nPOST /upload HTTP/1.0\r\nConnection: keep-alive\r\n" + repeat_text("X-Trace: trace\r\n", 100) + "Content-Length: 3\r\n\r\nabc";
        http1_server_request_parser parser;
        ASSERT_TRUE(parser.parse(std::string_view(wire).substr(0, wire.size() - 4)).holds<decode_need_input>());
        const auto res = retry_http1_head(parser, wire);
        ASSERT_TRUE(res.holds<decode_complete>() && std::string_view(wire).substr(res.consumed_bytes()) == "abc");
        EXPECT_TRUE(parser.request().path() == "/upload" && parser.request().headers().size() == 102U && parser.connection_plan().close_policy() == http1_close_policy::allow_reuse && parser.body_plan().framing().kind() == http1_framing_kind::known_length && parser.body_plan().framing().content_length() == 3U);
    }
    {
        using namespace std::string_view_literals;
        constexpr auto tlv_item = "\xE0\x00\x10ghijklmnopqrstuv"sv;
        constexpr auto tlv_count = 512U, block_size = 12U + tlv_count * static_cast<unsigned>(tlv_item.size());
        auto wire = std::string("\r\n\r\n\0\r\nQUIT\n\x21\x11", 14) + static_cast<char>(block_size >> 8) + static_cast<char>(block_size & 0xffU) + std::string(12, '\0') + repeat_text(tlv_item, tlv_count);
        const auto bytes = std::as_bytes(std::span<const char>(wire.data(), wire.size()));
        proxy_protocol_parser parser({.max_v2_header_bytes_ = wire.size()});
        const auto empty = live_allocations.load();
        ASSERT_TRUE(parser.parse(bytes).holds<decode_complete>() && parser.header().tlvs().size() == tlv_count);
        parser.reset();
        EXPECT_EQ(live_allocations.load(), empty);
        ASSERT_TRUE(parser.parse(bytes.first(bytes.size() - 1)).holds<decode_need_input>());
        EXPECT_BAD_ALLOC(0, (void)parser.parse(bytes.last(1)));
        EXPECT_TRUE(parser.state() == codec_state::failed && live_allocations.load() == empty);
    }

    SKIP_IF_MSVC_DEBUG_PROXIES();
    {
        const http_request_head_view req{.method_ = "POST", .content_ = http_request_content_plan::bytes("x"), .expectation_ = http_client_request_expectation::continue_};
        const std::string wire = "HTTP/1.1 100 Continue\r\nX-First: one\r\n two\r\n" + repeat_text("X-Trace: trace\r\n", 100) + "X-Last: a-long-value\r\n continued\r\n\r\n";
        auto parser = test::exchange_parser(http_origin_view(http_scheme::https, {.host_ = "example.test"}), req);
        ASSERT_TRUE(parser.parse(std::string_view(wire).substr(0, wire.size() - 1)).holds<decode_need_input>());
        const auto out = retry_http1_head(parser, wire);
        const auto* interim = out.get_if<http1_parsed_client_response_head>();
        ASSERT_TRUE(interim != nullptr && out.consumed_bytes() == wire.size());
        EXPECT_TRUE(interim->head().header("x-first") == "one two" && interim->head().header("x-last") == "a-long-value continued" && interim->plan().request_content_signal() == http_client_request_content_signal::continue_);
        const auto dup = parser.parse("HTTP/1.1 100 Continue\r\n\r\n");
        ASSERT_TRUE(dup.holds<http1_parsed_client_response_head>() && !dup.get_if<http1_parsed_client_response_head>()->plan().request_content_signal());
    }
    {
        constexpr std::string_view ending = "\r\n0;ext\r\nX-First: retained\r\nX-Fold: a-long-value \t\r\n \t\r\n\tcontinued \t\r\n\r\n";
        for (std::size_t failure = 0;; ++failure) {
            http1_chunked_body_decoder decoder({.obs_fold_ = http1_trailer_obs_fold::accept});
            const auto body = decoder.decode("1\r\nx\r");
            ASSERT_TRUE(body.holds<decode_output>() && body.consumed_bytes() == 4U);
            bool failed = false;
            try {
                const allocation_scope scope(failure);
                (void)decoder.decode(ending);
            } catch (const std::bad_alloc&) {
                failed = true;
                ASSERT_EQ(decoder.state(), codec_state::active);
                const auto retried = decoder.decode(ending);
                ASSERT_TRUE(retried.holds<http1_chunk_decode_complete>() && retried.consumed_bytes() == ending.size());
            }
            const auto fields = decoder.extract_trailers();
            decoder.reset();
            ASSERT_EQ(fields.size(), 2U);
            EXPECT_TRUE(fields[0].name() == "x-first" && fields[0].value() == "retained" && fields[1].name() == "x-fold" && fields[1].value() == "a-long-value  continued");
            if (!failed) {
                break;
            }
        }
    }
}

TEST(Ruvia, http1_body_decoder_releases_trailers_before_finishing) {
    const std::string wire = "0\r\n" + repeat_text("X-Trace: ok\r\n", max_http_header_fields) + "\r\n";
    http1_body_decoder decoder(http1_message_framing::chunked());
    const auto baseline = live_allocations.load();
    const auto result = decoder.decode(wire, {});
    const auto* trailers = result.get_if<http1_body_trailers>();
    ASSERT_TRUE(trailers != nullptr && trailers->fields().size() == max_http_header_fields && trailers->fields().back().value() == "ok");
    const auto closed = decoder.finish_input("NEXT", {});
    EXPECT_TRUE(closed.holds<decode_complete>() && closed.consumed_bytes() == 0U && live_allocations.load() == baseline);
}

TEST(Ruvia, http1_body_decoder_preserves_unreported_chunk_progress_on_trailer_allocation_failure) {
    SKIP_IF_MSVC_DEBUG_PROXIES();
    for (const bool discard : {false, true}) {
        SCOPED_TRACE(discard);
        http_content_codings codings;
        if (!discard) {
            codings.push_back(http_content_coding::gzip);
        }
        http1_body_decoder decoder(http1_message_framing::chunked(codings), {.body_limit_ = protocol_byte_limit::limited(discard ? 2 : 20)});
        constexpr std::string_view gzip_empty{"\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff\x03\x00\x00\x00\x00\x00\x00\x00\x00\x00", 20};
        if (discard) {
            decoder.discard_content();
        }
        std::string wire = (discard ? "1\r\nx\r\n1\r\ny\r\n" : "14\r\n" + std::string(gzip_empty) + "\r\n") + "0\r\nX-Trace: retained\r\n\r\n";
        const auto body_size = wire.size();
        wire.append("NEXT");
        std::array<char, 64> scratch{};
        for (int attempt = 0; attempt < 2; ++attempt) {
            ASSERT_BAD_ALLOC(0, (void)decoder.finish_input(wire, scratch, 1));
            ASSERT_EQ(decoder.state(), codec_state::active);
        }
        const auto retried = decoder.decode(wire, scratch, 1);
        const auto* trailers = retried.get_if<http1_body_trailers>();
        ASSERT_TRUE(trailers != nullptr && trailers->fields().size() == 1U && trailers->fields().front().value() == "retained" && retried.consumed_bytes() == body_size);
        const auto completed = decoder.decode(std::string_view(wire).substr(retried.consumed_bytes()), scratch, 1);
        EXPECT_TRUE(completed.holds<decode_complete>() && completed.consumed_bytes() == 0U);
    }
}

TEST(Ruvia, http1_body_decoder_and_content_encoder_codec_allocation_failures) {
    http_content_codings codings;
    codings.push_back(http_content_coding::gzip);
    {
        http1_body_decoder decoder(http1_message_framing::chunked(codings));
        decoder.discard_content();
        ASSERT_TRUE(decoder.decode("0\r\n\r\n", {}).holds<http1_body_trailers>() && decoder.decode({}, {}).holds<decode_complete>());
        const auto baseline = live_allocations.load();
        for (const auto idx : {0U, 1U}) {
            EXPECT_BAD_ALLOC(idx, decoder.reset());
            ASSERT_TRUE(live_allocations.load() == baseline && decoder.state() == codec_state::finished);
            const auto rep = decoder.decode("NEXT", {});
            EXPECT_TRUE(rep.holds<decode_complete>() && rep.consumed_bytes() == 0U);
        }
        decoder.reset();
        std::array<char, 64> scratch{};
        const auto rej = decoder.decode("3\r\nbad\r\n0\r\n\r\n", scratch);
        ASSERT_TRUE(rej.holds<http1_body_decode_failure>() && rej.get_if<http1_body_decode_failure>()->error() == http1_body_decode_error::invalid_transfer_coding);
    }
    {
        http1_body_decoder decoder(http1_message_framing::close_delimited(codings));
        http_content_encoder enc(http_content_coding::gzip);
        std::string wire;
        enc.write("ordinary body", wire);
        enc.finish(wire);
        std::array<char, 64> scratch{};
        ASSERT_BAD_ALLOC(0, (void)decoder.decode(wire, std::span(scratch).first(1)));
        ASSERT_EQ(decoder.state(), codec_state::failed);
        decoder.discard_content();
        const auto rep = decoder.finish_input(wire, scratch);
        ASSERT_TRUE(rep.holds<http1_body_decode_failure>() && rep.get_if<http1_body_decode_failure>()->error() == http1_body_decode_error::invalid_transfer_coding && rep.consumed_bytes() == 0U);
        decoder.reset();
        const auto dec = decoder.finish_input(wire, scratch);
        ASSERT_TRUE(dec.holds<decode_output>() && dec.get_if<decode_output>()->text() == "ordinary body");
        EXPECT_TRUE(decoder.decode(std::string_view(wire).substr(dec.consumed_bytes()), scratch).holds<decode_complete>());
    }

    SKIP_IF_MSVC_DEBUG_PROXIES();
    const std::string input(4096, 'x');
    const http_content_encode_options opts{.max_encoded_bytes_ = input.size()};
    http_content_encoder encoder(http_content_coding::identity);
    ASSERT_BAD_ALLOC(0, (void)encoder.encode(input, opts));
    EXPECT_EQ(encoder.state(), codec_state::failed);
    std::string out;
    EXPECT_THROW(encoder.finish(out), std::logic_error);
    encoder.reset();
    const auto encoded = encoder.encode(input, opts);
    ASSERT_TRUE(encoded.has_value() && *encoded == input && encoder.state() == codec_state::finished);
}

#if defined(RUVIA_ENABLE_HTTP2)
TEST(Ruvia, http2_cookie_completion_and_batch_drain_allocation_failures) {
    {
        auto client = http2_connection::client();
        const auto req = client.submit_request_head({.method_ = "POST", .authority_ = "example.test", .content_ = http_request_content_plan::streaming()});
        ASSERT_TRUE(req.has_value());
        std::string output = "prefix";
        const std::string body(output.capacity() + 1, 'b');
        ASSERT_EQ(client.submit_data(*req, body).consumed_bytes_, body.size());
        std::size_t observations = 0;
        const auto drain = [&] {
            return client.drain_output_batch((std::numeric_limits<std::size_t>::max)(), output, [](void* ctx, http_stream_id, std::size_t) noexcept {
                ++*static_cast<std::size_t*>(ctx);
            }, &observations);
        };
        EXPECT_BAD_ALLOC(0, (void)drain());
        EXPECT_TRUE(output == "prefix" && observations == 0U && client.pending_data_output_bytes(0) == 0U && client.pending_data_output_bytes(*req) == body.size());
        ASSERT_EQ(drain().status_, http2_output_batch_status::drained);
        EXPECT_TRUE(std::string_view(output).substr(6).starts_with(http2_client_preface) && output.ends_with(body) && observations == 1U && !client.wants_write());
    }

    SKIP_IF_MSVC_DEBUG_PROXIES();
    std::optional<allocation_scope> fault;
    auto server = http2_connection::server({.observers_ = {.field_observer_ = [](void* ctx, const http2_field_metadata& h) noexcept {
        if (h.phase_ == http_field_observation_phase::end) {
            static_cast<std::optional<allocation_scope>*>(ctx)->emplace(0);
        }
    }, .context_ = &fault}});
    auto client = http2_connection::client({});
    const std::string second = "b=" + std::string(1024, 'c');
    const std::array fields{http_header_view{"cookie", "a=1"}, http_header_view{"x-tag", "kept"}, http_header_view{"cookie", second}};
    ASSERT_TRUE(client.submit_request_head({.authority_ = "example.test", .headers_ = fields}).has_value());
    const auto wire = test::drain_output(client);
    EXPECT_THROW((void)server.feed(wire), std::bad_alloc);
    fault.reset();
    EXPECT_EQ(server.connection_error(), http2_error_code::internal_error);
}

TEST(Ruvia, http2_connect_acceptance_allocation_failure_preserves_tunnel_end_contract) {
    SKIP_IF_MSVC_DEBUG_PROXIES();
    const auto exercise = [](std::size_t failure) {
        test::output_relay relay;
        test::http2::connected_peers peers(relay);
        auto& server = peers.server_;
        std::string block, wire;
        test::hpack_encoder::encode_header(block, ":method", "CONNECT");
        test::hpack_encoder::encode_header(block, ":authority", "example.test:443");
        test::http2::append_frame(wire, http2_frame_type::headers, 0x5, 1, block);
        test::http2::append_frame(wire, http2_frame_type::headers, 0x4, 3, test::http2::request_block("POST", "/"));
        test::http2::append_frame(wire, http2_frame_type::data, 0x1, 3, "x");
        EXPECT_EQ(server.feed(wire), http2_feed_status::accepted);
        const auto req = server.next_event();
        EXPECT_TRUE(req && req->request_head() && req->request_head()->stream_ended());
        http_response response;
        response.header("Date", "Wed, 21 Oct 2015 07:28:00 GMT");

        std::optional<tl::expected<void, http_response_head_error>> submitted;
        std::size_t allocations = 0;
        {
            allocation_scope fault(failure);
            try {
                submitted = server.submit_connect_response_head(1, response);
            } catch (const std::bad_alloc&) {
            }
            allocations = allocation_index;
        }
        if (!submitted) {
            if (server.connection_error()) {
                const auto retry = server.submit_connect_response_head(1, response);
                EXPECT_TRUE(!retry && retry.error() == http_response_head_error::closed);
                return allocations;
            }
            EXPECT_FALSE(server.wants_write());
            submitted = server.submit_connect_response_head(1, response);
        }
        EXPECT_TRUE(submitted->has_value());
        const auto post = server.next_event(), data = server.next_event(), post_end = server.next_event(), end = server.next_event();
        EXPECT_TRUE(post && post->request_head() && post->request_head()->stream_id() == 3);
        EXPECT_TRUE(data && data->data() && data->data()->text() == "x");
        EXPECT_TRUE(post_end && post_end->message_end() && post_end->message_end()->stream_id() == 3);
        EXPECT_TRUE(end && end->tunnel_end() && end->tunnel_end()->stream_id() == 1 && !server.next_event());
        EXPECT_TRUE(server.finish_stream(1) == http_finish_status::accepted && server.stream_receive_status(1) == http2_stream_receive_status::closed);
        return allocations;
    };
    const auto allocations = exercise((std::numeric_limits<std::size_t>::max)());
    for (std::size_t i = 0; i < allocations; ++i) {
        (void)exercise(i);
    }
}

TEST(Ruvia, http2_outbound_hpack_and_shared_codec_memory_budget_failures) {
    const auto baseline = exercise_warmed_outbound_hpack((std::numeric_limits<std::size_t>::max)());
    ASSERT_TRUE(!baseline.failed_ && !baseline.terminal_ && baseline.allocations_ != 0U);
    std::size_t terminal = 0;
    for (std::size_t i = 0; i != baseline.allocations_; ++i) {
        const auto obs = exercise_warmed_outbound_hpack(i);
        EXPECT_TRUE(obs.failed_) << "allocation " << i;
        terminal += obs.terminal_;
    }
    EXPECT_NE(terminal, 0U);

    const auto baseline_live = live_allocations.load(std::memory_order_relaxed);
    struct tracked_memory final {
        const http_codec_memory* memory_{nullptr};
        std::size_t storage_live_{0}, peak_budget_{0};
        static void* alloc(std::size_t bytes, std::size_t align, void* ctx) {
            auto& s = *static_cast<tracked_memory*>(ctx);
            if (s.memory_ != nullptr) {
                s.peak_budget_ = (std::max)(s.peak_budget_, s.memory_->live_bytes());
                EXPECT_LE(s.memory_->live_bytes(), s.memory_->max_bytes());
            }
            void* ptr = ::operator new(bytes, std::align_val_t{align});
            s.storage_live_ += bytes;
            return ptr;
        }
        static void free(void* ptr, std::size_t bytes, std::size_t align, void* ctx) noexcept {
            static_cast<tracked_memory*>(ctx)->storage_live_ -= bytes;
            ::operator delete(ptr, bytes, std::align_val_t{align});
        }
    };
    auto limit = (std::numeric_limits<std::size_t>::max)();
    for (const bool constrained : {false, true}) {
        tracked_memory tracker;
        http_codec_memory memory(limit, {&tracker, &tracked_memory::alloc, &tracked_memory::free});
        tracker.memory_ = &memory;
        {
            test::output_relay relay;
            auto client = http2_connection::client({.settings_ = {.max_concurrent_streams_ = 64}, .memory_ = {.budget_ = &memory}});
            auto server = http2_connection::server({.settings_ = {.max_concurrent_streams_ = 64}});
            relay.transfer(client, server);
            relay.transfer(server, client);
            const auto hs_peak = (std::max)(tracker.peak_budget_, memory.live_bytes());
            const std::string big_value(4096, 'v');
            const std::array fields{http_header_view{"x-large", big_value}};
            bool threw = false;
            try {
                for (unsigned i = 0; i < 40; ++i) {
                    ASSERT_TRUE(client.submit_request_head({.method_ = "POST", .scheme_ = "https", .authority_ = "example.test", .target_ = "/grow", .headers_ = fields, .content_ = http_request_content_plan::streaming()}).has_value());
                    EXPECT_EQ(memory.live_bytes(), client.live_native_memory_bytes());
                }
            } catch (const std::bad_alloc&) {
                threw = true;
            }
            EXPECT_TRUE(threw == constrained && memory.live_bytes() <= limit && memory.live_bytes() == client.live_native_memory_bytes());
            if (!constrained) {
                const auto peak = (std::max)(tracker.peak_budget_, memory.live_bytes());
                ASSERT_GT(peak, hs_peak);
                limit = hs_peak + (peak - hs_peak) / 2;
            }
        }
        EXPECT_TRUE(memory.live_bytes() == 0U && tracker.storage_live_ == 0U);
    }
    EXPECT_EQ(live_allocations.load(std::memory_order_relaxed), baseline_live);
}
#endif

#if defined(RUVIA_ENABLE_HTTP3)
TEST(Ruvia, http3_stream_data_and_body_growth_allocation_failures) {
    SKIP_IF_MSVC_DEBUG_PROXIES();
    {
        std::size_t returned = 0;
        const auto return_credit = [](void* ctx, http_stream_id, std::size_t bytes) noexcept {
            *static_cast<std::size_t*>(ctx) += bytes;
        };
        auto client = http3_connection::client({}, {.own_data_events_ = true, .received_data_credit_sink_ = return_credit, .received_data_credit_context_ = &returned});
        ASSERT_EQ(client.bind_control_streams(2, 6, 10), http3_transport_status::accepted);
        ASSERT_EQ(client.submit_request_head(0, {.authority_ = "example.test"}), http_submit_status::accepted);
        constexpr std::string_view prefix{"\x01\x03\x00\x00\xd9\x00\x03", 7};
        ASSERT_EQ(client.read_stream(0, as_bytes(prefix), http_stream_end::keep_open, 1).status_, http3_transport_status::accepted);
        const auto head = client.next_event();
        ASSERT_TRUE(head && head->response_head());
        constexpr std::string_view body{"abc"};
        EXPECT_BAD_ALLOC(0, (void)client.read_stream(0, as_bytes(body), http_stream_end::keep_open, 2));
        EXPECT_TRUE(client.connection_error() == http3_error_code::internal_error && !client.next_event() && returned == body.size());
    }
    const std::string suffix(1024, 'x');
    for (const auto prefix_size : {3U, 8192U}) {
        const std::string prefix(prefix_size, 'a');
        const auto size = prefix.size() + suffix.size();
        auto client = http3_connection::client({.settings_ = {.max_stream_output_bytes_ = size}});
        ASSERT_EQ(client.bind_control_streams(2, 6, 10), http3_transport_status::accepted);
        ASSERT_EQ(client.submit_request_head(0, {.method_ = "POST", .authority_ = "example.test", .target_ = "/", .content_ = http_request_content_plan::known_length(size)}), http_submit_status::accepted);
        ASSERT_EQ(client.submit_data(0, prefix).consumed_bytes_, prefix.size());
        http_data_submit_result res;
        EXPECT_GT(retry_each_bad_alloc([&] {
            res = client.submit_data(0, suffix, http_stream_end::end_stream);
        }, [&] {
            EXPECT_TRUE(client.unacknowledged_data_bytes(0) == prefix.size() && client.available_output_bytes(0) == suffix.size());
        }, false),
            0U);
        ASSERT_TRUE(res.consumed_bytes_ == suffix.size() && client.unacknowledged_data_bytes(0) == size);
        EXPECT_THROW((void)client.finish_stream(0), std::logic_error);
    }
}

TEST(Ruvia, http3_control_streams_and_quic_memory_allocation_failures) {
    const auto baseline_live = live_allocations.load(std::memory_order_relaxed);
    std::size_t goaway_failures = 0;
    for (std::size_t fail_after = 0; fail_after < 64; ++fail_after) {
        auto client = http3_connection::client({}), server = http3_connection::server({});
        ASSERT_TRUE(client.bind_control_streams(2, 6, 10) == http3_transport_status::accepted && client.begin_drain() == http_submit_status::accepted);
        std::vector<std::byte> wire;
        http3_stream_output out;
        for (std::uint64_t ts = 1;;) {
            const auto peek = client.peek_output(4096, out);
            if (peek.status_ == http3_transport_status::would_block) {
                break;
            }
            ASSERT_EQ(peek.status_, http3_transport_status::accepted);
            wire.clear();
            for (std::size_t i = 0; i < out.buffer_count_; ++i) {
                wire.insert(wire.end(), out.buffers_[i].begin(), out.buffers_[i].end());
            }
            ASSERT_EQ(client.commit_output(out.stream_id_, out.byte_size()), http3_transport_status::accepted);
            ASSERT_EQ(server.read_stream(out.stream_id_, wire, out.fin_ ? http_stream_end::end_stream : http_stream_end::keep_open, ts++).status_, http3_transport_status::accepted);
            while (server.next_event().has_value()) {
            }
        }
        ASSERT_TRUE(server.peer_draining());
        try {
            const allocation_scope scope(fail_after);
            ASSERT_EQ(server.bind_control_streams(3, 7, 11), http3_transport_status::accepted);
            break;
        } catch (const std::bad_alloc&) {
            ++goaway_failures;
        }
    }
    EXPECT_TRUE(goaway_failures > 0U && live_allocations.load(std::memory_order_relaxed) == baseline_live);
}
#endif
