#include <charconv>

#include <asio/socket_base.hpp>
#include <asio/ssl.hpp>

#include "request_stream_fixture.h"
#include "ruvia/http_header.h"
#include "ruvia/streaming.h"

namespace accept_ownership_test {

using namespace std::chrono_literals;

struct observations final {
    std::atomic<unsigned> live_{};
    std::atomic<unsigned> destroyed_{};
    std::atomic<unsigned> wrong_owner_{};
};

struct worker_state final {
    explicit worker_state(std::shared_ptr<observations> observed) :
        observed_(std::move(observed)),
        owner_(std::this_thread::get_id()) {
        ++observed_->live_;
    }
    worker_state(worker_state&&) noexcept = default;
    worker_state(const worker_state&) = delete;
    ~worker_state() {
        if (observed_) {
            if (owner_ != std::this_thread::get_id()) {
                ++observed_->wrong_owner_;
            }
            --observed_->live_;
            ++observed_->destroyed_;
        }
    }
    void check(const ruvia::buffered_context& context) const {
        if (owner_ != std::this_thread::get_id() || !context.worker().is_current()) {
            ++observed_->wrong_owner_;
            throw std::logic_error("connection resumed on another worker");
        }
    }
    std::shared_ptr<observations> observed_;
    std::thread::id owner_;
};

std::string_view find_header(std::string_view head, std::string_view name) {
    while (!head.empty()) {
        const auto end = head.find("\r\n");
        const auto line = head.substr(0, end);
        if (const auto colon = line.find(':'); colon != std::string_view::npos && ruvia::http_ascii_equals_ignore_case(line.substr(0, colon), name)) {
            auto value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
                value.remove_prefix(1);
            }
            return value;
        }
        if (end == std::string_view::npos) {
            break;
        }
        head.remove_prefix(end + 2);
    }
    return {};
}

template <typename stream_type>
std::string exchange_split(stream_type& stream, std::string_view expected) {
    const auto req = "POST /accept-owner HTTP/1.1\r\nHost: localhost\r\nContent-Length: " + std::to_string(expected.size()) + "\r\n\r\n";
    asio::write(stream, asio::buffer(req));
    asio::write(stream, asio::buffer(expected.substr(0, expected.size() / 2)));
    asio::write(stream, asio::buffer(expected.substr(expected.size() / 2)));
    std::string response;
    std::array<char, 4096> buffer{};
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    for (;;) {
        asio::error_code error;
        const auto count = stream.read_some(asio::buffer(buffer), error);
        response.append(buffer.data(), count);
        if (error && error != asio::error::would_block && error != asio::error::try_again) {
            throw std::system_error(error);
        }
        if (const auto head_end = response.find("\r\n\r\n"); head_end != std::string::npos) {
            const auto head = std::string_view(response).substr(0, head_end);
            const auto length_text = find_header(head, "Content-Length");
            std::size_t length{};
            const auto parsed = std::from_chars(length_text.data(), length_text.data() + length_text.size(), length);
            if (length_text.empty() || parsed.ec != std::errc{} || parsed.ptr != length_text.data() + length_text.size() || length != expected.size()) {
                throw std::runtime_error("missing response content length");
            }
            if (response.size() >= head_end + 4 + length) {
                if (!response.starts_with("HTTP/1.1 200 ") || std::string_view(response).substr(head_end + 4) != expected) {
                    throw std::runtime_error("incorrect affinity echo response");
                }
                const auto worker = find_header(head, "X-Connection-Worker");
                if (worker.empty()) {
                    throw std::runtime_error("missing connection owner identity");
                }
                return std::string(worker);
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("connection ownership response timed out");
        }
        if (count == 0) {
            std::this_thread::sleep_for(1ms);
        }
    }
}

template <typename stream_type>
void verify_affinity(stream_type& stream) {
    const auto first = exchange_split(stream, "first split body");
    for (unsigned i = 0; i < 3; ++i) {
        EXPECT_EQ(exchange_split(stream, "next split body"), first);
    }
}

TEST(Ruvia, multi_listener_tcp_tls_preserves_connection_worker_and_joins_pending_accepts) {
    using namespace request_stream_test;
    auto observed = std::make_shared<observations>();
    ruvia::test::tls_identity identity("localhost");
    asio::io_context io;
    ruvia::test::tcp_port_reservation http_res(io), https_res(io);
    const auto http = http_res.endpoint(), https = https_res.endpoint();
    worker_pool_fixture rt(3);

    for (unsigned cycle = 0; cycle < 3; ++cycle) {
        ruvia::http_server_group group(
            rt.loops_,
            [observed](const ruvia::worker_ref& worker) {
            auto routes = std::make_shared<ruvia::router>(worker);
            routes->use_worker_state<worker_state>([observed] {
                return worker_state(observed);
            });
            class accept_owner_controller final {
            public:
                static void routes(ruvia::routes& r) {
                    r.post("/accept-owner", &accept_owner_controller::accept_owner);
                }

            private:
                ruvia::task<ruvia::http_response> accept_owner(ruvia::buffered_context& c) {
                    auto& owner = c.worker_state<worker_state>();
                    owner.check(c);
                    const auto worker_id = c.worker().id();
                    std::string body;
                    auto& reader = c.body().stream();
                    while (const auto chunk = co_await reader.read_text()) {
                        owner.check(c);
                        body.append(*chunk);
                    }
                    owner.check(c);
                    (void)co_await ruvia::sleep_for(c.worker(), 1ms, c.stop_token());
                    owner.check(c);
                    const auto id_text = std::to_string(worker_id);
                    const std::array headers{ruvia::http_header_view{"X-Connection-Worker", id_text}};
                    co_return ruvia::response::text(std::move(body), {.headers_ = headers});
                }
            };
            routes->controller<accept_owner_controller>();
            routes->freeze();
            return ruvia::http_server_callbacks{.request_stream_ = [r = std::move(routes)](ruvia::request_stream& s) {
                return r->dispatch(s);
            }};
        },
            {.connection_scan_interval_ = 5ms});
        group.set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = http.port(), .https_ = {.port_ = https.port(), .tls_ = tls_cfg(identity), .dispatch_ = ruvia::http_dispatch::request_stream}}}});
        rt.call0(group.start(rt.w0()));
        EXPECT_EQ(observed->live_.load(), 3U);

        std::vector<asio::ip::tcp::socket> idle;
        if (cycle != 0) {
            for (unsigned i = 0; i < 12; ++i) {
                idle.emplace_back(io).connect(i % 2 == 0 ? http : https);
            }
            for (unsigned i = 0; i < 12; ++i) {
                asio::ip::tcp::socket aborted(io);
                aborted.connect(i % 2 == 0 ? http : https);
                aborted.set_option(asio::socket_base::linger(true, 0));
                aborted.close();
            }
            auto tls = make_tls_client_ctx(&identity.ca_file_);
            for (unsigned i = 0; i < 6; ++i) {
                asio::ip::tcp::socket plain(io);
                plain.connect(http);
                plain.non_blocking(true);
                verify_affinity(plain);
                auto secure = dial_tls_client(io, tls, https, "localhost", {}, nullptr, true);
                secure.next_layer().non_blocking(true);
                verify_affinity(secure);
            }
        }
        rt.call0(group.shutdown(rt.w0()));
        EXPECT_TRUE(observed->live_.load() == 0U && observed->destroyed_.load() == (cycle + 1) * 3U && observed->wrong_owner_.load() == 0U && refuses_connect(io, http) && refuses_connect(io, https));
    }
}

}  // namespace accept_ownership_test
