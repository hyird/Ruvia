#include "ruvia/server_connection.h"

#include <chrono>
#include <semaphore>

#include <openssl/bio.h>

#include "request_stream_fixture.h"
#include "ruvia/connection_info.h"

namespace server_connection_test {

using namespace std::chrono_literals;
using namespace request_stream_test;

[[nodiscard]] std::string drain_stream(auto& stream) {
    asio::error_code ignored;
    return ruvia::test::read_to_end(stream, ignored);
}

struct connection_view final {
    std::uint64_t id_{};
    std::string local_addr_, remote_addr_, alpn_, sni_;
    std::uint16_t local_port_{}, remote_port_{};
    bool tls_{}, client_cert_{}, end_repeated_{}, read_failed_{}, stop_requested_{};
};

[[nodiscard]] connection_view describe(const ruvia::server_connection& c) {
    connection_view v{c.connection_id(), c.local().address().to_string(), c.remote().address().to_string(), {}, {}, c.local().port().value(), c.remote().port().value()};
    if (const auto* tls = c.tls()) {
        v.tls_ = true;
        v.alpn_ = tls->alpn();
        v.sni_ = tls->server_name();
        v.client_cert_ = tls->client_certificate_subject().has_value();
    }
    return v;
}

ruvia::task<void> send_abort_output(ruvia::server_connection& conn, char cmd, bool& completed, std::atomic<unsigned>& canceled_outputs) {
    try {
        if (cmd == 'w') {
            const std::string payload(256 * 1024, 'x');
            co_await conn.write(bytes_of(payload));
        } else {
            co_await conn.finish();
        }
    } catch (const std::system_error&) {
        completed = true;
        ++canceled_outputs;
        throw;
    }
    completed = true;
}

ruvia::task<std::string> read_exact_bytes(ruvia::server_connection& conn, std::size_t count) {
    std::string out;
    while (out.size() < count) {
        const auto chunk = co_await conn.read();
        if (!chunk) {
            break;
        }
        out.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
    }
    co_return out;
}

asio::ssl::stream<asio::ip::tcp::socket> dial_tls(asio::io_context& io, asio::ssl::context& ctx, const asio::ip::tcp::endpoint& ep, std::string_view alpn, const char* sni, asio::error_code* ec_out = nullptr) {
    ctx.set_verify_mode(asio::ssl::verify_none);
    return dial_tls_client(io, ctx, ep, sni, alpn, ec_out);
}

template <typename fn_type>
void open_stream(asio::io_context& io, bool tls, const asio::ip::tcp::endpoint& plain_ep, const asio::ip::tcp::endpoint& tls_ep, fn_type&& fn) {
    if (tls) {
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        auto stream = dial_tls(io, ctx, tls_ep, {}, nullptr);
        fn(stream);
    } else {
        asio::ip::tcp::socket sock(io);
        sock.connect(plain_ep);
        fn(sock);
    }
}

TEST(Ruvia, connection_listeners_serve_byte_streams_beside_routes) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation raw_res(io), raw_tls_res(io), routes_res(io), routes_tls_res(io);
    const auto raw_ep = raw_res.endpoint(), raw_tls_ep = raw_tls_res.endpoint(), routes_ep = routes_res.endpoint(), routes_tls_ep = routes_tls_res.endpoint();
    const ruvia::tls_server_identity_config srv_id{.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}};

    const ruvia::listen_config raw_l{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = raw_tls_ep.port(), .tls_ = ruvia::connection_tls{.config_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_id}}, .alpn_ = {"echo/1", "h2"}, .plaintext_port_ = raw_ep.port()}}};
    const ruvia::listen_config routes_l{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = routes_ep.port(), .https_ = {.port_ = routes_tls_ep.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_id}}, .dispatch_ = ruvia::http_dispatch::request_stream}}};

    std::mutex mutex;
    std::vector<connection_view> views;
    group_host host(
        2,
        [&mutex, &views](const ruvia::worker_ref& worker) {
        auto r = std::make_shared<ruvia::router>(worker);
        class ping_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/ping", &ping_controller::ping);
                r.get("/tls", &ping_controller::tls);
            }

        private:
            ruvia::task<ruvia::http_response> ping(ruvia::buffered_context&) {
                co_return ruvia::response::text("pong");
            }
            ruvia::task<ruvia::http_response> tls(ruvia::buffered_context& c) {
                const auto* t = c.transport().connection().tls();
                co_return ruvia::response::text(t == nullptr ? std::string("plain") : std::string(t->alpn()) + "|" + std::string(t->server_name()));
            }
        };
        r->controller<ping_controller>();
        r->freeze();
        return ruvia::http_server_callbacks{
            .request_stream_ = [r = std::move(r)](ruvia::request_stream& s) {
            return r->dispatch(s);
        },
            .connection_ = [&mutex, &views](ruvia::server_connection& c) -> ruvia::task<void> {
            auto v = describe(c);
            while (auto chunk = co_await c.read()) {
                co_await c.write(*chunk);
            }
            if (c.tls() == nullptr) {
                co_await c.write(bytes_of("|eof"));
            }
            co_await c.finish();
            v.end_repeated_ = !(co_await c.read()).has_value();
            std::lock_guard lock(mutex);
            views.push_back(std::move(v));
        },
        };
    },
        {raw_l, routes_l});

    constexpr std::string_view payload = "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n";
    std::uint16_t plain_client_port = 0, tls_client_port = 0;
    {
        asio::ip::tcp::socket sock(io);
        sock.connect(raw_ep);
        plain_client_port = sock.local_endpoint().port();
        asio::write(sock, asio::buffer(payload));
        sock.shutdown(asio::ip::tcp::socket::shutdown_send);
        EXPECT_EQ(drain_stream(sock), std::string(payload) + "|eof");
    }
    {
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        auto stream = dial_tls(io, ctx, raw_tls_ep,
            "\x02h2\x06"
            "echo/1",
            "localhost");
        tls_client_port = stream.next_layer().local_endpoint().port();
        asio::write(stream, asio::buffer(payload));
        std::string echoed(payload.size(), '\0');
        asio::read(stream, asio::buffer(echoed));
        asio::error_code ec;
        stream.shutdown(ec);
        EXPECT_TRUE(echoed == payload && !ec);
    }
    {
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        asio::error_code ec;
        (void)dial_tls(io, ctx, raw_tls_ep, "\x08http/1.1", nullptr, &ec);
        EXPECT_TRUE(ec);
    }
    const auto pong = ruvia::test::exchange(io, routes_ep, "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_TRUE(pong.starts_with("HTTP/1.1 200 ") && pong.ends_with("pong"));
    {
        asio::ssl::context ctx(asio::ssl::context::tls_client);
        auto stream = dial_tls(io, ctx, routes_tls_ep, "\x08http/1.1", "localhost");
        asio::write(stream, asio::buffer(std::string_view("GET /tls HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
        const auto resp = ruvia::test::read_to_end(stream);
        EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 ") && resp.ends_with("http/1.1|localhost"));
    }

    ruvia::test::wait_until([&] {
        std::lock_guard lock(mutex);
        return views.size() == 2;
    }, 10s);
    host.shutdown();

    ASSERT_EQ(views.size(), 2U);
    const auto& plain = views[0].tls_ ? views[1] : views[0];
    const auto& tls = views[0].tls_ ? views[0] : views[1];
    EXPECT_TRUE(plain.id_ != 0U && tls.id_ != 0U && plain.id_ != tls.id_);
    EXPECT_TRUE(plain.local_addr_ == "127.0.0.1" && plain.local_port_ == raw_ep.port() && plain.remote_addr_ == "127.0.0.1" && plain.remote_port_ == plain_client_port && plain.end_repeated_);
    EXPECT_TRUE(tls.local_port_ == raw_tls_ep.port() && tls.remote_port_ == tls_client_port && tls.alpn_ == "echo/1" && tls.sni_ == "localhost" && !tls.client_cert_ && tls.end_repeated_);
}

TEST(Ruvia, raw_connection_abort_cancels_outputs_without_reporting_faults) {
    struct counts final {
        std::atomic<unsigned> closed_reads_{0}, closed_writes_{0}, canceled_finishes_{0}, canceled_outputs_{0}, app_cancels_{0}, app_failures_{0}, unexpected_{0};
    };
    const auto res = std::make_shared<counts>();
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation plain_res(io), tls_res(io);
    ruvia::listen_config listener{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = tls_res.endpoint().port(), .tls_ = ruvia::connection_tls{.config_ = tls_cfg(identity), .plaintext_port_ = plain_res.endpoint().port()}}};

    group_host host(
        1,
        [res](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{
            .connection_ = [res](ruvia::server_connection& c) -> ruvia::task<void> {
            const auto input = co_await c.read();
            if (!input || input->empty()) {
                throw std::runtime_error("missing abort command");
            }
            const auto cmd = std::to_integer<char>((*input)[0]);
            if (cmd == 'h') {
                co_await c.finish();
                co_await c.finish();
                auto pending = c.finish();
                c.abort();
                EXPECT_TRUE(co_await fails_with_errc(std::move(pending), std::errc::operation_canceled));
                co_return;
            }
            if (cmd == 'f') {
                c.abort();
                res->closed_reads_ += co_await fails_with_errc(c.read(), std::errc::operation_canceled);
                res->closed_writes_ += co_await fails_with_errc(c.write(bytes_of("closed")), std::errc::operation_canceled);
                EXPECT_TRUE(co_await fails_with_errc(c.write(bytes_of("")), std::errc::operation_canceled));
                try {
                    co_await c.finish();
                } catch (const std::system_error& error) {
                    res->canceled_finishes_ += error.code() == std::errc::operation_canceled;
                    throw;
                }
                co_return;
            }
            if (cmd == 'w' || cmd == 'n') {
                ruvia::task_group outputs(c.worker());
                bool completed = false;
                outputs.spawn(send_abort_output(c, cmd, completed, res->canceled_outputs_));
                EXPECT_FALSE(completed);
                c.abort();
                co_await outputs.join();
                co_return;
            }
            c.abort();
            if (cmd == 'c') {
                throw std::system_error(std::make_error_code(std::errc::operation_canceled), "raw application cancelled");
            }
            throw std::runtime_error("raw application failed after abort");
        },
            .connection_failure_ = [res](const ruvia::connection_failure_record& rec) noexcept {
            try {
                std::rethrow_exception(rec.exception());
            } catch (const std::system_error& e) {
                ++(e.code() == std::errc::operation_canceled && std::string_view(e.what()).starts_with("raw application cancelled") ? res->app_cancels_ : res->unexpected_);
            } catch (const std::runtime_error& e) {
                ++(std::string_view(e.what()) == "raw application failed after abort" ? res->app_failures_ : res->unexpected_);
            } catch (...) {
                ++res->unexpected_;
            }
        },
        };
    },
        {listener});

    unsigned expected_faults = 0;
    for (const bool tls : {false, true}) {
        for (const char cmd : std::string_view("fhwnac")) {
            if (!tls && cmd == 'n') {
                continue;
            }
            open_stream(io, tls, plain_res.endpoint(), tls_res.endpoint(), [cmd](auto& s) {
                asio::write(s, asio::buffer(&cmd, 1));
                (void)drain_stream(s);
            });
            expected_faults += (cmd == 'a' || cmd == 'c') ? 1U : 0U;
            ruvia::test::wait_until([&] {
                return host.stats().active_connections_ == 0;
            }, 10s);
            EXPECT_EQ(host.stats().connection_failures_, expected_faults);
        }
    }
    host.shutdown();
    EXPECT_TRUE(res->closed_reads_ == 2U && res->closed_writes_ == 2U && res->canceled_finishes_ == 2U && res->canceled_outputs_ == 3U && res->app_cancels_ == 2U && res->app_failures_ == 2U && res->unexpected_ == 0U);
}

TEST(Ruvia, raw_connection_idle_timeout_stop_failure_hook_and_expired_tasks) {
    asio::io_context io;
    const auto make_read_capture = [](std::counting_semaphore<>& entered, std::mutex& m, std::vector<connection_view>& views) {
        return [&](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{.connection_ = [&](ruvia::server_connection& c) -> ruvia::task<void> {
                auto v = describe(c);
                entered.release();
                std::exception_ptr failure;
                try {
                    (void)co_await c.read();
                } catch (const std::system_error&) {
                    failure = std::current_exception();
                    v.read_failed_ = true;
                    v.stop_requested_ = c.stop_token().stop_requested();
                }
                if (failure) {
                    EXPECT_TRUE(co_await fails_with_errc(c.write(bytes_of("")), std::errc::operation_canceled));
                    {
                        std::lock_guard lock(m);
                        views.push_back(std::move(v));
                    }
                    std::rethrow_exception(failure);
                }
            }};
        };
    };
    // 1) Idle timeout closes cleanly without fault count; 2) shutdown disconnects all raw connections with stop_token.
    for (const bool shutdown_case : {false, true}) {
        ruvia::test::tcp_port_reservation res(io);
        std::counting_semaphore<> entered{0};
        std::mutex m;
        std::vector<connection_view> views;
        group_host host(shutdown_case ? 2 : 1, make_read_capture(entered, m, views), {raw_cfg(res.endpoint().port())}, shutdown_case ? ruvia::server_config{} : ruvia::server_config{.idle_timeout_ = 300ms, .connection_scan_interval_ = 50ms});
        std::vector<asio::ip::tcp::socket> socks;
        const std::size_t n = shutdown_case ? 3 : 1;
        for (std::size_t i = 0; i != n; ++i) {
            socks.emplace_back(io).connect(res.endpoint());
            ASSERT_TRUE(entered.try_acquire_for(10s));
        }
        const auto t0 = std::chrono::steady_clock::now();
        if (shutdown_case) {
            EXPECT_EQ(host.stats().active_connections_, n);
            host.shutdown();
        }
        for (auto& s : socks) {
            EXPECT_TRUE(drain_stream(s).empty());
        }
        if (!shutdown_case) {
            EXPECT_GE(std::chrono::steady_clock::now() - t0, 200ms);
            ruvia::test::wait_until([&] {
                std::lock_guard lock(m);
                return views.size() == 1;
            }, 10s);
            EXPECT_EQ(host.stats().connection_failures_, 0U);
            host.shutdown();
        }
        ASSERT_EQ(views.size(), n);
        for (const auto& v : views) {
            EXPECT_TRUE(v.read_failed_ && v.stop_requested_ == shutdown_case);
        }
    }

    // 3) Escaping exception reaches connection_failure_ and increments counter.
    {
        ruvia::test::tcp_port_reservation res(io);
        std::mutex m;
        std::vector<std::pair<std::string, std::string>> failures;
        group_host host(
            1,
            [&](const ruvia::worker_ref&) {
            return ruvia::http_server_callbacks{
                .connection_ = [](ruvia::server_connection& c) -> ruvia::task<void> {
                (void)co_await c.read();
                throw std::runtime_error("raw handler failed");
            },
                .connection_failure_ = [&](const ruvia::connection_failure_record& rec) noexcept {
                std::string msg;
                try {
                    std::rethrow_exception(rec.exception());
                } catch (const std::exception& e) {
                    msg = e.what();
                } catch (...) {
                }
                std::lock_guard lock(m);
                failures.emplace_back(rec.remote_address().to_string(), std::move(msg));
            },
            };
        },
            {raw_cfg(res.endpoint().port())});
        asio::ip::tcp::socket sock(io);
        sock.connect(res.endpoint());
        asio::write(sock, asio::buffer(std::string_view("x")));
        EXPECT_EQ(drain_stream(sock), "");
        ruvia::test::wait_until([&] {
            return host.stats().connection_failures_ == 1;
        }, 10s);
        host.shutdown();
        EXPECT_TRUE(failures.size() == 1U && failures[0].first == "127.0.0.1" && failures[0].second == "raw handler failed");
    }

    // 4) Returning expires unstarted read/read_text/write/finish cold tasks.
    struct unstarted final {
        std::optional<ruvia::task<std::optional<std::span<const std::byte>>>> read_;
        std::optional<ruvia::task<std::optional<std::string_view>>> read_text_;
        std::optional<ruvia::task<void>> write_, finish_;
    };
    const auto pending = std::make_shared<unstarted>();
    ruvia::test::tcp_port_reservation res(io);
    group_host host(
        1,
        [pending](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = [pending](ruvia::server_connection& c) -> ruvia::task<void> {
            if (!pending->read_) {
                pending->read_.emplace(c.read());
                pending->read_text_.emplace(c.read_text());
                pending->write_.emplace(c.write(bytes_of("must-not-be-sent")));
                pending->finish_.emplace(c.finish());
                co_return;
            }
            unsigned expired = 0;
            expired += co_await throws_as<std::logic_error>(std::move(*pending->read_));
            expired += co_await throws_as<std::logic_error>(std::move(*pending->read_text_));
            expired += co_await throws_as<std::logic_error>(std::move(*pending->write_));
            expired += co_await throws_as<std::logic_error>(std::move(*pending->finish_));
            pending->read_.reset();
            pending->read_text_.reset();
            pending->write_.reset();
            pending->finish_.reset();
            co_await c.write(bytes_of(expired == 4 ? "expired" : "invalid"));
        }};
    },
        {raw_cfg(res.endpoint().port())});
    for (const std::string_view expected : {"", "expired"}) {
        asio::ip::tcp::socket s(io);
        s.connect(res.endpoint());
        EXPECT_EQ(drain_stream(s), expected);
    }
    ruvia::test::wait_until([&] {
        return host.stats().active_connections_ == 0;
    }, 10s);
    EXPECT_EQ(host.stats().connection_failures_, 0U);
}

TEST(Ruvia, connection_dispatch_configuration_is_validated) {
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io), tls_res(io);
    const auto port = res.endpoint().port(), tls_port = tls_res.endpoint().port();
    ruvia::test::tls_identity identity("localhost");
    const ruvia::server_tls_config tls{.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}}};

    worker_pool_fixture rt(1);
    ruvia::http_server_group missing_cb(rt.loops_, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{};
    });
    missing_cb.append_listener(raw_cfg(port));
    EXPECT_THROW(rt.call0(missing_cb.start(rt.w0())), std::invalid_argument);

    ruvia::http_server_group host(rt.loops_, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = [](ruvia::server_connection&) -> ruvia::task<void> {
            co_return;
        }};
    });
    for (const auto& invalid : {std::string{}, std::string(256, 'x')}) {
        const ruvia::listen_config bad{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = tls_port, .tls_ = ruvia::connection_tls{.config_ = tls, .alpn_ = {"h2", invalid}}}};
        EXPECT_THROW(host.append_listener(bad), std::invalid_argument);
    }
}

TEST(Ruvia, raw_connection_operation_options_bound_each_wait) {
    struct counts final {
        std::atomic<unsigned> rejected_{0}, read_timeouts_{0}, read_cancels_{0}, prestopped_{0}, write_timeouts_{0}, write_cancels_{0}, aborted_after_{0}, handled_{0};
        std::counting_semaphore<> arrived_{0};
    };
    const auto res = std::make_shared<counts>();
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation plain_res(io), tls_res(io);
    ruvia::listen_config listener{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = tls_res.endpoint().port(), .tls_ = ruvia::connection_tls{.config_ = tls_cfg(identity), .plaintext_port_ = plain_res.endpoint().port()}}};

    group_host host(
        1,
        [res](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.connection_ = [res](ruvia::server_connection& c) -> ruvia::task<void> {
            const auto cmd = co_await read_exact_bytes(c, 1);
            if (cmd == "r") {
                res->rejected_ += throws_invalid_arg([&] {
                    (void)c.read({.timeout_ = 0ms});
                }) + throws_invalid_arg([&] {
                    (void)c.write(bytes_of("x"), {.timeout_ = -1ms});
                }) + throws_invalid_arg([&] {
                    (void)c.finish({.timeout_ = 0ms});
                });
                res->read_timeouts_ += co_await fails_with_errc(c.read({.timeout_ = 50ms}), std::errc::timed_out);
                co_await c.write(bytes_of("1"));
                EXPECT_EQ(co_await read_exact_bytes(c, 3), "abc");
                ruvia::stop_source stop;
                std::thread cancel([&] {
                    std::this_thread::sleep_for(50ms);
                    stop.request_stop();
                });
                res->read_cancels_ += co_await fails_with_errc(c.read({.stop_token_ = stop.token()}), std::errc::operation_canceled);
                cancel.join();
                co_await c.write(bytes_of("2"));
                EXPECT_EQ(co_await read_exact_bytes(c, 3), "def");
                res->prestopped_ += co_await fails_with_errc(c.write(bytes_of("must-not-be-sent"), {.stop_token_ = stop.token()}), std::errc::operation_canceled);
                res->prestopped_ += co_await fails_with_errc(c.finish({.stop_token_ = stop.token()}), std::errc::operation_canceled);
                co_await c.write(bytes_of("3"));
                co_await c.finish();
                EXPECT_TRUE(co_await fails_with_errc(c.finish({.stop_token_ = stop.token()}), std::errc::operation_canceled));
                EXPECT_TRUE(co_await fails_with_errc(c.finish({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::time_point{})}), std::errc::timed_out));
                co_await c.finish();
                ++res->handled_;
                co_return;
            }
            const std::string payload(64 * 1024 * 1024, 'x');
            ruvia::stop_source stop;
            std::optional<std::thread> cancel;
            ruvia::operation_options op{.timeout_ = 200ms};
            if (cmd == "c") {
                op = {.stop_token_ = stop.token()};
                cancel.emplace([res, &stop] {
                    EXPECT_TRUE(res->arrived_.try_acquire_for(10s));
                    stop.request_stop();
                });
            }
            try {
                co_await c.write(bytes_of(payload), op);
            } catch (const std::system_error& e) {
                res->write_timeouts_ += e.code() == std::errc::timed_out;
                res->write_cancels_ += e.code() == std::errc::operation_canceled;
            }
            if (cancel) {
                cancel->join();
            }
            res->aborted_after_ += co_await fails_with_errc(c.write(bytes_of("after")), std::errc::operation_canceled);
            ++res->handled_;
        }};
    },
        {listener});

    const auto read_n = [](auto& s, std::size_t n) {
        std::string out(n, '\0');
        asio::read(s, asio::buffer(out));
        return out;
    };
    unsigned handled = 0;
    for (const bool tls : {false, true}) {
        open_stream(io, tls, plain_res.endpoint(), tls_res.endpoint(), [&](auto& s) {
            if constexpr (requires { s.next_layer(); }) {
                // Withhold the last byte of the next record until the read
                // times out. Retrying must recover exactly its plaintext.
                auto* ssl = s.native_handle();
                auto* previous = SSL_get_wbio(ssl);
                const std::unique_ptr<BIO, decltype(&BIO_free)> wire(BIO_new(BIO_s_mem()), &BIO_free);
                ASSERT_NE(wire, nullptr);
                ASSERT_EQ(BIO_up_ref(previous), 1);
                ASSERT_EQ(BIO_up_ref(wire.get()), 1);
                SSL_set0_wbio(ssl, wire.get());
                const int command = SSL_write(ssl, "r", 1);
                const int payload = SSL_write(ssl, "abc", 3);
                SSL_set0_wbio(ssl, previous);
                ASSERT_EQ(command, 1);
                ASSERT_EQ(payload, 3);
                char* data = nullptr;
                const auto size = BIO_get_mem_data(wire.get(), &data);
                ASSERT_GT(size, 1);
                asio::write(s.next_layer(), asio::buffer(data, static_cast<std::size_t>(size - 1)));
                EXPECT_EQ(read_n(s, 1), "1");
                asio::write(s.next_layer(), asio::buffer(data + size - 1, 1));
            } else {
                asio::write(s, asio::buffer(std::string_view("r")));
                EXPECT_EQ(read_n(s, 1), "1");
                asio::write(s, asio::buffer(std::string_view("abc")));
            }
            EXPECT_EQ(read_n(s, 1), "2");
            asio::write(s, asio::buffer(std::string_view("def")));
            EXPECT_EQ(drain_stream(s), "3");
        });
        ++handled;
        for (const char cmd : {'w', 'c'}) {
            ++handled;
            open_stream(io, tls, plain_res.endpoint(), tls_res.endpoint(), [&](auto& s) {
                asio::write(s, asio::buffer(&cmd, 1));
                if (cmd == 'c') {
                    EXPECT_EQ(read_n(s, 1), "x");
                    res->arrived_.release();
                }
                ruvia::test::wait_until([&] {
                    return res->handled_.load() == handled;
                }, 10s);
                (void)drain_stream(s);
            });
        }
    }
    ruvia::test::wait_until([&] {
        return host.stats().active_connections_ == 0;
    }, 10s);
    EXPECT_EQ(host.stats().connection_failures_, 0U);
    host.shutdown();
    EXPECT_TRUE(res->rejected_ == 6U && res->read_timeouts_ == 2U && res->read_cancels_ == 2U && res->prestopped_ == 4U && res->write_timeouts_ == 2U && res->write_cancels_ == 2U && res->aborted_after_ == 4U);
}

}  // namespace server_connection_test
