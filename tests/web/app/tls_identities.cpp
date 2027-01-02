#include <fstream>
#include <future>
#include <semaphore>
#include <sstream>
#include <variant>

#include <asio/ip/address.hpp>

#include "request_stream_fixture.h"
#include "route_test_state.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_connection.h"
#include "ruvia/streaming.h"
#include "ruvia/tls_certificate_store.h"
#if defined(RUVIA_ENABLE_HTTP3)
#include <asio/ip/udp.hpp>

#include "http3_test_client.h"
#endif

namespace tls_identities_test {

using namespace std::chrono_literals;
using namespace request_stream_test;
using tls_stream = asio::ssl::stream<asio::ip::tcp::socket>;

std::string read_text(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    if (!in) {
        throw std::runtime_error("cannot read TLS PEM");
    }
    return std::string(ss.view());
}

ruvia::tls_identity_config file_id(const ruvia::test::tls_identity& id) {
    return {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = id.private_key_file()}};
}
ruvia::tls_identity_config pem_id(const ruvia::test::tls_identity& id) {
    return {.source_ = ruvia::tls_identity_pem{.certificate_chain_pem_ = read_text(id.ca_file_), .private_key_pem_ = read_text(id.private_key_file())}};
}
ruvia::tls_server_identity_config srv_file_id(const ruvia::test::tls_identity& id) {
    return {.identity_ = file_id(id)};
}
ruvia::tls_server_identity_config srv_pem_id(const ruvia::test::tls_identity& id) {
    return {.identity_ = pem_id(id)};
}
asio::ssl::context tls_client(int version = 0) {
    return make_tls_client_ctx(nullptr, version);
}

struct io_result final {
    asio::error_code error_;
    std::size_t size_{};
};

template <typename init_type>
io_result timed_io(asio::ip::tcp::socket& sock, std::chrono::steady_clock::time_point deadline, init_type&& initiate) {
    auto& io = static_cast<asio::io_context&>(sock.get_executor().context());
    io_result res;
    bool done = false;
    initiate([&](const asio::error_code& ec, auto... sz) {
        res.error_ = ec;
        ((res.size_ = sz), ...);
        done = true;
    });
    io.restart();
    io.run_until(deadline);
    if (!done) {
        asio::error_code ignored;
        sock.close(ignored);
        io.restart();
        io.run();
        res.error_ = asio::error::timed_out;
    }
    return res;
}

std::unique_ptr<tls_stream> connect_tls(asio::io_context& io, asio::ssl::context& client, const asio::ip::tcp::endpoint& ep, const char* sni, SSL_SESSION* session = nullptr) {
    auto stream = std::make_unique<tls_stream>(io, client);
    const std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> copy(session ? SSL_SESSION_dup(session) : nullptr, SSL_SESSION_free);
    if ((sni != nullptr && SSL_set_tlsext_host_name(stream->native_handle(), sni) != 1) || (session != nullptr && (!copy || SSL_set_session(stream->native_handle(), copy.get()) != 1))) {
        throw std::runtime_error("cannot configure TLS connection");
    }
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    auto res = timed_io(stream->next_layer(), deadline, [&](auto cb) {
        stream->next_layer().async_connect(ep, std::move(cb));
    });
    if (!res.error_) {
        res = timed_io(stream->next_layer(), deadline, [&](auto cb) {
            stream->async_handshake(asio::ssl::stream_base::client, std::move(cb));
        });
    }
    if (res.error_) {
        throw std::system_error(res.error_, "TLS connection failed");
    }
    return stream;
}

std::string served_name(asio::io_context& io, asio::ssl::context& client, const asio::ip::tcp::endpoint& ep, const char* sni) {
    try {
        return peer_cn(connect_tls(io, client, ep, sni)->native_handle());
    } catch (const std::exception&) {
        return {};
    }
}

std::string https_exchange(tls_stream& stream, std::string_view host, bool close_conn, asio::error_code* ec_out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    const auto req = "GET /hello HTTP/1.1\r\nHost: " + std::string(host) + (close_conn ? "\r\nConnection: close\r\n\r\n" : "\r\n\r\n");
    if (const auto w = timed_io(stream.next_layer(), deadline, [&](auto cb) {
        asio::async_write(stream, asio::buffer(req), std::move(cb));
    });
        w.error_) {
        if (ec_out) {
            *ec_out = w.error_;
            return {};
        }
        throw std::system_error(w.error_);
    }
    std::string resp;
    std::array<char, 1024> buf{};
    for (;;) {
        if (!close_conn) {
            const auto pos = resp.find("\r\n\r\n");
            if (pos != std::string::npos && resp.size() >= pos + 9) {
                return resp;
            }
        }
        const auto rd = timed_io(stream.next_layer(), deadline, [&](auto cb) {
            stream.async_read_some(asio::buffer(buf), std::move(cb));
        });
        resp.append(buf.data(), rd.size_);
        if (close_conn && rd.error_ == asio::error::eof) {
            return resp;
        }
        if (rd.error_) {
            if (ec_out) {
                *ec_out = rd.error_;
                return {};
            }
            throw std::system_error(rd.error_);
        }
    }
}

bool serves_hello(tls_stream& stream) {
    asio::error_code ec;
    const auto resp = https_exchange(stream, "localhost", false, &ec);
    const auto pos = resp.find("\r\n\r\n");
    return !ec && resp.starts_with("HTTP/1.1 200 ") && pos != std::string::npos && resp.find("hello", pos + 4) != std::string::npos;
}

bool serves_hello(asio::io_context& io, asio::ssl::context& client, const asio::ip::tcp::endpoint& ep) {
    try {
        return serves_hello(*connect_tls(io, client, ep, "localhost"));
    } catch (const std::system_error&) {
        return false;
    }
}

std::string https_response(asio::io_context& io, asio::ssl::context& client, const asio::ip::tcp::endpoint& ep, const char* sni, std::string_view host) {
    return https_exchange(*connect_tls(io, client, ep, sni), host, true);
}

std::shared_ptr<SSL_SESSION> resumable_session(asio::io_context& io, asio::ssl::context& client, const asio::ip::tcp::endpoint& ep) {
    const auto stream = connect_tls(io, client, ep, "localhost");
    if (!serves_hello(*stream)) {
        throw std::runtime_error("TLS session exchange failed");
    }
    std::shared_ptr<SSL_SESSION> sess(SSL_SESSION_dup(SSL_get0_session(stream->native_handle())), SSL_SESSION_free);
    if (!sess || SSL_SESSION_is_resumable(sess.get()) != 1) {
        throw std::runtime_error("TLS session not resumable");
    }
    return sess;
}

bool resumes(asio::io_context& io, asio::ssl::context& client, const asio::ip::tcp::endpoint& ep, const std::shared_ptr<SSL_SESSION>& sess) {
    const auto stream = connect_tls(io, client, ep, "localhost", sess.get());
    return SSL_session_reused(stream->native_handle()) == 1 && serves_hello(*stream);
}

#if defined(RUVIA_ENABLE_HTTP3)
bool serves_hello(ruvia::test::http3_test_client& client) {
    const auto r = client.request("GET", "/hello");
    return r.status_ == 200 && r.body_ == "hello";
}
bool http3_serves(std::uint16_t port, const std::filesystem::path& ca_file, const std::string& sni) {
    try {
        ruvia::test::http3_test_client client({asio::ip::address_v4::loopback(), port}, ca_file, sni, 3s);
        return serves_hello(client);
    } catch (const std::exception&) {
        return false;
    }
}
#endif

ruvia::http_server_callbacks make_hello_router_callbacks(const ruvia::worker_ref& worker, ruvia::http_server_group* replace_target = nullptr, std::uint16_t replace_port = 0, const ruvia::server_tls_config* replacement = nullptr) {
    auto r = std::make_shared<ruvia::router>(worker);
    class hello_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/hello", &hello_controller::hello);
        }

    private:
        ruvia::task<ruvia::http_response> hello(ruvia::buffered_context&) {
            co_return ruvia::response::text("hello");
        }
    };
    r->controller<hello_controller>();
    if (replace_target != nullptr && replacement != nullptr) {
        struct replacement_config final {
            ruvia::http_server_group* target_;
            std::uint16_t port_;
            const ruvia::server_tls_config* replacement_;
        };
        class replace_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/replace", &replace_controller::replace);
            }

        private:
            ruvia::task<ruvia::http_response> replace(ruvia::buffered_context& c) {
                const auto& [replace_target, replace_port, replacement] = c.state().get<replacement_config>();
                co_await replace_target->replace_tls_identities(c.worker(), {.address_ = "127.0.0.1", .port_ = replace_port}, *replacement);
                co_return ruvia::response::text("none");
            }
        };
        r->use(ruvia::test::provide_state{replacement_config{replace_target, replace_port, replacement}}).controller<replace_controller>();
    }
    r->freeze();
    return {.request_stream_ = [r = std::move(r)](ruvia::request_stream& s) {
        return r->dispatch(s);
    }};
}

ruvia::task<void> answer_hello_stream(ruvia::request_stream& s) {
    s.response().set(ruvia::response::text("hello"));
    co_return;
}
ruvia::task<void> consume_op(ruvia::task<void> op, std::atomic_bool& completed) {
    try {
        co_await std::move(op);
    } catch (...) {
        completed = true;
        throw;
    }
    completed = true;
}
ruvia::task<void> signal_ran(std::binary_semaphore& sem) {
    sem.release();
    co_return;
}
ruvia::task<void> sleep_and_signal(ruvia::worker_ref worker, std::binary_semaphore& sem) {
    EXPECT_EQ(co_await ruvia::sleep_for(worker, 10ms), ruvia::sleep_status::elapsed);
    sem.release();
}
ruvia::task<void> start_single_with_listeners(ruvia::http_server& single, std::vector<ruvia::listen_config> configs) {
    for (auto& cfg : configs) {
        single.append_listener(std::move(cfg));
    }
    co_await single.start();
}

struct hold_job final {
    struct signals final {
        std::binary_semaphore entered_{0};
        std::binary_semaphore release_{0};
    };
    std::shared_ptr<signals> gate_{std::make_shared<signals>()};
    explicit hold_job(ruvia::blocking_pool& pool) {
        if (pool.post([gate = gate_] {
            gate->entered_.release();
            gate->release_.acquire();
        }) != ruvia::post_status::accepted) {
            throw std::runtime_error("cannot occupy pool");
        }
        gate_->entered_.acquire();
    }
    void release() {
        if (gate_) {
            gate_->release_.release();
            gate_.reset();
        }
    }
    ~hold_job() {
        release();
    }
};

std::exception_ptr queued_preparation(worker_pool_fixture& rt, ruvia::task<void> op) {
    hold_job occupied(*rt.blocking_);

    std::atomic_bool completed{false};
    auto pending = rt.submit0(consume_op(std::move(op), completed));
    ruvia::test::wait_until([&] {
        return rt.blocking_->stats().queued_ > 0 || completed.load();
    }, 2s);
    EXPECT_EQ(rt.blocking_->stats().queued_, 1u);

    std::binary_semaphore task_ran{0}, timer_ran{0};
    auto t1 = rt.submit0(signal_ran(task_ran));
    auto t2 = rt.submit0(sleep_and_signal(rt.w0(), timer_ran));
    EXPECT_TRUE(task_ran.try_acquire_for(2s) && timer_ran.try_acquire_for(2s) && !completed.load());
    occupied.release();
    std::move(t1).take_value();
    std::move(t2).take_value();
    try {
        std::move(pending).take_value();
        return {};
    } catch (...) {
        return std::current_exception();
    }
}

std::shared_ptr<const ruvia::tls_certificate_selector> retiring_selector(ruvia::move_only_function<void()> action, std::exception_ptr& failure) {
    struct guard final {
        ruvia::move_only_function<void()> fn_;
        std::exception_ptr& fail_;
        ~guard() {
            try {
                fn_();
            } catch (...) {
                fail_ = std::current_exception();
            }
        }
    };
    return std::make_shared<const ruvia::tls_certificate_selector>([g = std::make_unique<guard>(std::move(action), failure)](const ruvia::tls_certificate_selection&) -> std::optional<ruvia::tls_certificate_selection_result> {
        return 1;
    });
}

TEST(Ruvia, https_selects_identity_by_exact_and_wildcard_sni_then_local_address) {
    const ruvia::test::tls_identity primary("primary", "DNS:localhost,IP:127.0.0.1"), exact("exact", "DNS:api.example.test"), wildcard("wildcard", "DNS:*.example.test"), local("local", "IP:::1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    const auto port = res.endpoint().port();
    const asio::ip::tcp::endpoint first(asio::ip::make_address("127.0.0.1"), port), second(asio::ip::make_address("::1"), port);

    worker_pool_fixture rt(2, 1, 64);
    ruvia::http_server_group group(rt.loops_, [](const ruvia::worker_ref& w) {
        return make_hello_router_callbacks(w);
    });
    group.set_listeners({{
        .address_ = "::",
        .ipv6_only_ = false,
        .service_ = ruvia::https_service{
            .port_ = port,
            .tls_ = {.identities_ = ruvia::tls_fixed_identities{
                         .primary_ = srv_pem_id(primary),
                         .sni_ = {{.host_ = "*.example.test", .identity_ = srv_pem_id(wildcard)}, {.host_ = "api.example.test", .identity_ = srv_file_id(exact)}},
                         .local_addresses_ = {{.address_ = "::1", .identity_ = srv_file_id(local)}},
                     }},
            .dispatch_ = ruvia::http_dispatch::request_stream,
        },
    }});
    rt.call0(group.start(rt.w0()));

    struct sni_case final {
        const asio::ip::tcp::endpoint* ep_;
        const char* sni_;
        const char* expected_;
    };
    const std::array cases{sni_case{&first, nullptr, "primary"}, sni_case{&second, nullptr, "local"}, sni_case{&first, "api.example.test", "exact"}, sni_case{&second, "API.Example.Test", "exact"}, sni_case{&first, "www.example.test", "wildcard"}, sni_case{&second, "WWW.example.TEST", "wildcard"}, sni_case{&first, "example.test", "primary"}, sni_case{&first, "a.b.example.test", "primary"}, sni_case{&second, "a.b.example.test", "local"}, sni_case{&second, "other.test", "local"}};
    for (const int ver : {TLS1_2_VERSION, TLS1_3_VERSION}) {
        auto client = tls_client(ver);
        for (const auto& tc : cases) {
            EXPECT_EQ(served_name(io, client, *tc.ep_, tc.sni_), tc.expected_);
        }
    }
    auto client = tls_client();
    struct host_case final {
        const asio::ip::tcp::endpoint* ep_;
        const char* sni_;
        std::string_view host_, status_;
    };
    for (const auto& hc : std::array{host_case{&first, "www.example.test", "www.example.test", "HTTP/1.1 200 "}, host_case{&first, "www.example.test", "localhost", "HTTP/1.1 421 "}, host_case{&second, nullptr, "[::1]", "HTTP/1.1 200 "}, host_case{&second, nullptr, "localhost", "HTTP/1.1 421 "}, host_case{&first, nullptr, "localhost", "HTTP/1.1 200 "}}) {
        EXPECT_TRUE(https_response(io, client, *hc.ep_, hc.sni_, hc.host_).starts_with(hc.status_));
    }
    rt.call0(group.shutdown(rt.w0()));
}

TEST(Ruvia, https_identities_are_replaced_at_runtime_for_new_handshakes) {
    const ruvia::test::tls_identity first("first", "DNS:localhost,IP:127.0.0.1"), second("second", "DNS:localhost,IP:127.0.0.1"), exact("exact", "DNS:api.example.test"), local("local", "DNS:localhost,IP:127.0.0.1");
    worker_pool_fixture rt(2, 1, 64);
    asio::io_context io;
    ruvia::test::tcp_port_reservation http_res(io), https_res(io);
    const auto http_ep = http_res.endpoint(), https_ep = https_res.endpoint();
    const ruvia::listener_endpoint https{.address_ = "127.0.0.1", .port_ = https_ep.port()};
    const ruvia::server_tls_config worker_repl{.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_file_id(first)}};
    ruvia::listen_config listener{.address_ = "127.0.0.1", .service_ = ruvia::mixed_http_service{.http_port_ = http_ep.port(), .https_ = {.port_ = https_ep.port(), .tls_ = worker_repl, .dispatch_ = ruvia::http_dispatch::request_stream}}};
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation udp_res(io);
    const auto http3_port = udp_res.endpoint().port();
    std::get<ruvia::mixed_http_service>(listener.service_).https_.transport_ = ruvia::http3_service{.port_ = http3_port};
#endif

    ruvia::http_server_group* group_ptr = nullptr;
    ruvia::http_server_group group(rt.loops_, [&](const ruvia::worker_ref& w) {
        return make_hello_router_callbacks(w, group_ptr, https_ep.port(), &worker_repl);
    });
    group_ptr = &group;
    group.set_listeners({listener});

    const auto make_second = [&] {
        return ruvia::server_tls_config{.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_file_id(second)}};
    };
    EXPECT_THROW(rt.call0(group.replace_tls_identities(rt.w0(), https, make_second())), std::logic_error);
    rt.call0(group.start(rt.w0()));

    auto client = tls_client(), tls12 = tls_client(TLS1_2_VERSION), tls13 = tls_client(TLS1_3_VERSION);
    const auto established = connect_tls(io, client, https_ep, "localhost");
    ASSERT_TRUE(serves_hello(*established) && peer_cn(established->native_handle()) == "first");
    const auto sess12 = resumable_session(io, tls12, https_ep), sess13 = resumable_session(io, tls13, https_ep);
#if defined(RUVIA_ENABLE_HTTP3)
    const asio::ip::udp::endpoint h3_ep(asio::ip::address_v4::loopback(), http3_port);
    ruvia::test::http3_test_client established_h3(h3_ep, first.ca_file_, "localhost", 5s);
    ASSERT_TRUE(serves_hello(established_h3));
    const auto h3_ticket = ruvia::test::http3_test_client(h3_ep, first.ca_file_, "localhost", 5s).capture_resumption();
#endif

    EXPECT_TRUE(ruvia::test::exchange(io, http_ep, "GET /replace HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n").ends_with("\r\n\r\nnone"));

    const auto check_bad = [&](auto bad) {
        EXPECT_THROW(rt.call0(group.replace_tls_identities(rt.w0(), https, bad)), std::invalid_argument);
    };
    for (const auto& bad_ep : std::array<ruvia::listener_endpoint, 3>{{{.address_ = "127.0.0.2", .port_ = https_ep.port()}, {.address_ = "localhost", .port_ = https_ep.port()}, {.address_ = "127.0.0.1", .port_ = http_ep.port()}}}) {
        EXPECT_THROW(rt.call0(group.replace_tls_identities(rt.w0(), bad_ep, make_second())), std::invalid_argument);
    }
    check_bad(ruvia::server_tls_config{.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_file_id(second)}, .minimum_version_ = ruvia::tls_version::tls_1_3});
    check_bad(ruvia::server_tls_config{.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_file_id(second)}, .max_outgoing_records_ = 32});
    check_bad(ruvia::server_tls_config{.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_file_id(second)}, .client_certificates_ = {.ca_ = ruvia::tls_ca_file{.path_ = first.ca_file_}}});
    check_bad(ruvia::server_tls_config{.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_file_id(second), .sni_ = {{.host_ = "*", .identity_ = srv_file_id(exact)}}}});
    check_bad(ruvia::server_tls_config{.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_pem{.certificate_chain_pem_ = read_text(second.ca_file_)}}}}});
    for (const auto& bad_sys : std::array<ruvia::server_tls_config, 2>{{{.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = first.ca_file_.parent_path() / "missing.pem", .private_key_file_ = first.private_key_file()}}}}}, {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.identity_ = {.source_ = ruvia::tls_identity_pem{.certificate_chain_pem_ = read_text(second.ca_file_), .private_key_pem_ = read_text(first.private_key_file())}}}}}}}) {
        EXPECT_THROW(rt.call0(group.replace_tls_identities(rt.w0(), https, bad_sys)), std::system_error);
    }
    EXPECT_EQ(served_name(io, client, https_ep, "localhost"), "first");

    rt.call0(group.replace_tls_identities(rt.w0(), https, {.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_pem_id(second), .sni_ = {{.host_ = "api.example.test", .identity_ = srv_file_id(exact)}}}}));
    EXPECT_TRUE(served_name(io, client, https_ep, "localhost") == "second" && served_name(io, client, https_ep, nullptr) == "second" && served_name(io, client, https_ep, "api.example.test") == "exact");
    EXPECT_TRUE(serves_hello(*established) && peer_cn(established->native_handle()) == "first" && resumes(io, tls12, https_ep, sess12) && resumes(io, tls13, https_ep, sess13));
#if defined(RUVIA_ENABLE_HTTP3)
    EXPECT_TRUE(serves_hello(established_h3) && http3_serves(http3_port, second.ca_file_, "localhost") && !http3_serves(http3_port, first.ca_file_, "localhost"));
    {
        ruvia::test::http3_test_client resumed(h3_ep, first.ca_file_, "localhost", 5s, &h3_ticket);
        EXPECT_TRUE(resumed.resumed() && serves_hello(resumed));
    }
#endif

    rt.call0(group.replace_tls_identities(rt.w0(), https, {.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_file_id(second), .local_addresses_ = {{.address_ = "127.0.0.1", .identity_ = srv_pem_id(local)}}}}));
    EXPECT_TRUE(served_name(io, client, https_ep, nullptr) == "local" && served_name(io, client, https_ep, "localhost") == "local");
#if defined(RUVIA_ENABLE_HTTP3)
    EXPECT_TRUE(http3_serves(http3_port, local.ca_file_, "127.0.0.1"));
#endif
    rt.call0(group.shutdown(rt.w0()));
    EXPECT_THROW(rt.call0(group.replace_tls_identities(rt.w0(), https, make_second())), std::logic_error);
}

TEST(Ruvia, certificate_selector_applies_tcp_policy_to_http_and_raw_alpn) {
    const ruvia::test::tls_identity identity("localhost");
    worker_pool_fixture rt(1);
    const auto store = std::make_shared<ruvia::tls_certificate_store>();
    rt.call0(store->insert_or_assign(rt.w0(), 1, file_id(identity)));
    const auto selector = std::make_shared<const ruvia::tls_certificate_selector>([](const ruvia::tls_certificate_selection& input) {
        if (input.server_name_ == "invalid.test") {
            return ruvia::tls_certificate_selection_result{1, static_cast<ruvia::tls_version>(0)};
        }
        return ruvia::tls_certificate_selection_result{1, std::nullopt, input.server_name_ == "allow.test"};
    });
    const ruvia::server_tls_config tls{.identities_ = ruvia::tls_selected_identities{.store_ = store, .select_ = selector}};
    asio::io_context io;
    ruvia::test::tcp_port_reservation http(io), raw(io), custom(io);
    ruvia::http_server server(rt.primary(), {.request_stream_ = &answer_hello_stream, .connection_ = [](ruvia::server_connection& connection) {
        return connection.finish();
    }});
    rt.call0(start_single_with_listeners(server, {
                                                     {.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = http.endpoint().port(), .tls_ = tls, .dispatch_ = ruvia::http_dispatch::request_stream}},
                                                     {.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = raw.endpoint().port(), .tls_ = ruvia::connection_tls{.config_ = tls}}},
                                                     {.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = custom.endpoint().port(), .tls_ = ruvia::connection_tls{.config_ = tls, .alpn_ = {"unused", "h2", "h2x", "echo/1"}}}},
                                                 }));
    auto client = tls_client(TLS1_2_VERSION);
    const auto negotiate = [&](const asio::ip::tcp::endpoint& endpoint, const char* sni, std::string_view offer) {
        if (SSL_CTX_set_alpn_protos(client.native_handle(), reinterpret_cast<const unsigned char*>(offer.data()), static_cast<unsigned int>(offer.size())) != 0) {
            throw std::runtime_error("cannot configure test ALPN");
        }
        const auto stream = connect_tls(io, client, endpoint, sni);
        const unsigned char* selected = nullptr;
        unsigned int size = 0;
        SSL_get0_alpn_selected(stream->native_handle(), &selected, &size);
        return std::string(reinterpret_cast<const char*>(selected), size);
    };
    constexpr std::string_view both = "\x02h2\x08http/1.1";
    for (const auto& endpoint : {http.endpoint(), raw.endpoint()}) {
        EXPECT_EQ(negotiate(endpoint, "disable.test", both), "http/1.1");
        EXPECT_THROW(negotiate(endpoint, "disable.test", "\x02h2"), std::system_error);
        EXPECT_THROW(negotiate(endpoint, "invalid.test", both), std::system_error);
    }
    constexpr std::string_view custom_offer =
        "\x02h2\x06"
        "echo/1\x03h2x";
    EXPECT_EQ(negotiate(custom.endpoint(), "disable.test", custom_offer), "h2x");
    EXPECT_EQ(negotiate(custom.endpoint(), "allow.test", custom_offer), "h2");
    rt.call0(server.shutdown());
}

TEST(Ruvia, certificate_library_mutations_selection_and_shared_hosts) {
    const ruvia::test::tls_identity rsa("rsa", "DNS:localhost,IP:127.0.0.1"), repl("replacement", "DNS:localhost,IP:127.0.0.1");
    const ruvia::test::tls_identity ec("ec", "DNS:localhost,DNS:deny.test,DNS:unknown.test,DNS:throw.test,IP:127.0.0.1", true), next_ec("next-ec", "DNS:localhost,DNS:deny.test,DNS:unknown.test,DNS:throw.test,IP:127.0.0.1", true);
    worker_pool_fixture rt(2, 1, 64), caller(1, 1, 64);
    const auto store = std::make_shared<ruvia::tls_certificate_store>();

    const ruvia::test::tls_identity removable("removable", "DNS:localhost");
    caller.call0(store->insert_or_assign(caller.w0(), 1, file_id(rsa)));
    caller.call0(store->insert_or_assign(caller.w0(), 2, pem_id(ec)));
    caller.call0(store->insert_or_assign(caller.w0(), 3, file_id(removable)));
    EXPECT_EQ(store->size(), 3u);
    std::filesystem::remove(removable.private_key_file());
    caller.call0(store->insert_or_assign(caller.w0(), 2, pem_id(ec)));
    EXPECT_TRUE(store->contains(3));
    EXPECT_THROW(caller.call0(store->insert_or_assign(caller.w0(), 3, file_id(removable))), std::system_error);
    EXPECT_THROW(caller.call0(store->insert_or_assign(caller.w0(), 0, pem_id(ec))), std::invalid_argument);
    EXPECT_TRUE(caller.call0(store->erase(caller.w0(), 3)));
    {
        std::array<std::jthread, 4> writers;
        for (std::size_t i = 0; i < writers.size(); ++i) {
            writers[i] = std::jthread([&, id = i + 10] {
                for (int n = 0; n < 8; ++n) {
                    caller.call0(store->insert_or_assign(caller.w0(), id, pem_id(ec)));
                    EXPECT_TRUE(store->contains(id) && caller.call0(store->erase(caller.w0(), id)));
                }
            });
        }
    }
    EXPECT_EQ(store->size(), 2u);

    asio::io_context io;
    ruvia::test::tcp_port_reservation group_port(io), single_port(io), mtls_port(io), limited_port(io);
    std::binary_semaphore selecting{0}, release{0};
    std::atomic<unsigned> bad_meta{0}, calls{0};
    const auto selector = std::make_shared<const ruvia::tls_certificate_selector>([&](const ruvia::tls_certificate_selection& in) -> std::optional<ruvia::tls_certificate_selection_result> {
        ++calls;
        if (in.connection_id_ == 0 || in.remote_address_ != *ruvia::ip_address::try_parse("127.0.0.1") || in.remote_port_ == 0 || !in.local_address_ || *in.local_address_ != *ruvia::ip_address::try_parse("127.0.0.1") || in.local_port_ == 0 || in.cipher_suites_.empty()) {
            ++bad_meta;
        }
        if (in.server_name_ == "deny.test") {
            return std::nullopt;
        }
        if (in.server_name_ == "unknown.test") {
            return 999;
        }
        if (in.server_name_ == "throw.test") {
            throw std::runtime_error("policy failed");
        }
        if (in.server_name_ == "hold.test") {
            selecting.release();
            if (!release.try_acquire_for(10s)) {
                throw std::runtime_error("hold not released");
            }
            return 1;
        }
        return in.offers_signature_algorithm(0x0403) ? 2 : 1;
    });

    ruvia::listen_config group_cfg{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = group_port.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_selected_identities{.store_ = store, .select_ = selector}}, .dispatch_ = ruvia::http_dispatch::request_stream}};
    ruvia::listen_config single_cfg{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = single_port.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_stored_identity{.store_ = store, .id_ = 1}}, .dispatch_ = ruvia::http_dispatch::request_stream}};
#if defined(RUVIA_ENABLE_HTTP3)
    ruvia::test::udp_port_reservation group_udp(io), single_udp(io);
    std::get<ruvia::https_service>(group_cfg.service_).transport_ = ruvia::http3_service{.port_ = group_udp.endpoint().port()};
    std::get<ruvia::https_service>(single_cfg.service_).transport_ = ruvia::http3_service{.port_ = single_udp.endpoint().port()};
#endif
    ruvia::listen_config mtls_cfg{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = mtls_port.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_stored_identity{.store_ = store, .id_ = 1}, .client_certificates_ = {.ca_ = ruvia::tls_ca_pem{.pem_ = read_text(rsa.ca_file_)}, .requirement_ = ruvia::tls_client_certificate_requirement::required}, .minimum_version_ = ruvia::tls_version::tls_1_3}, .dispatch_ = ruvia::http_dispatch::request_stream}};
    ruvia::listen_config lim_cfg{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = limited_port.endpoint().port(), .tls_ = {.identities_ = ruvia::tls_stored_identity{.store_ = store, .id_ = 1}, .max_outgoing_records_ = 1}, .dispatch_ = ruvia::http_dispatch::request_stream}};

    ruvia::http_server_group group(rt.loops_, [](const ruvia::worker_ref& w) {
        return make_hello_router_callbacks(w);
    });
    group.append_listener(group_cfg);
    ruvia::http_server single(rt.primary(), {.request_stream_ = &answer_hello_stream});
    rt.call0(start_single_with_listeners(single, {single_cfg, mtls_cfg, lim_cfg}));
    rt.call0(group.start(rt.w0()));

    for (const int ver : {TLS1_2_VERSION, TLS1_3_VERSION}) {
        auto rsa_c = tls_client(ver), ec_c = tls_client(ver);
        ASSERT_TRUE(SSL_CTX_set1_sigalgs_list(rsa_c.native_handle(), "rsa_pss_rsae_sha256") == 1 && SSL_CTX_set1_sigalgs_list(ec_c.native_handle(), "ecdsa_secp256r1_sha256") == 1);
        EXPECT_TRUE(served_name(io, rsa_c, group_port.endpoint(), "localhost") == "rsa" && served_name(io, ec_c, group_port.endpoint(), "localhost") == "ec");
        for (const char* bad : {"deny.test", "unknown.test", "throw.test"}) {
            EXPECT_TRUE(served_name(io, rsa_c, group_port.endpoint(), bad).empty());
        }
        EXPECT_TRUE(https_response(io, ec_c, group_port.endpoint(), "localhost", "other.test").starts_with("HTTP/1.1 421 ") && served_name(io, rsa_c, single_port.endpoint(), "localhost") == "rsa" && !serves_hello(io, rsa_c, mtls_port.endpoint()) && !serves_hello(io, rsa_c, limited_port.endpoint()));
    }
    auto mtls_c = tls_client(TLS1_3_VERSION);
    mtls_c.use_certificate_chain_file(rsa.ca_file_.string());
    mtls_c.use_private_key_file(rsa.private_key_file().string(), asio::ssl::context::pem);
    EXPECT_TRUE(served_name(io, mtls_c, mtls_port.endpoint(), "localhost") == "rsa" && serves_hello(io, mtls_c, mtls_port.endpoint()));
    // Listener configured with minimum_version_ = tls_1_3 must reject TLS 1.2 even with a valid client cert.
    auto mtls_c12 = tls_client(TLS1_2_VERSION);
    mtls_c12.use_certificate_chain_file(rsa.ca_file_.string());
    mtls_c12.use_private_key_file(rsa.private_key_file().string(), asio::ssl::context::pem);
    EXPECT_FALSE(serves_hello(io, mtls_c12, mtls_port.endpoint()));

    auto rsa12 = tls_client(TLS1_2_VERSION), rsa13 = tls_client(TLS1_3_VERSION);
    ASSERT_TRUE(SSL_CTX_set1_sigalgs_list(rsa12.native_handle(), "rsa_pss_rsae_sha256") == 1 && SSL_CTX_set1_sigalgs_list(rsa13.native_handle(), "rsa_pss_rsae_sha256") == 1);
    const auto s12 = resumable_session(io, rsa12, group_port.endpoint()), s13 = resumable_session(io, rsa13, group_port.endpoint());
    const auto established = connect_tls(io, rsa13, group_port.endpoint(), "localhost");
    auto held = std::async(std::launch::async, [&] {
        asio::io_context held_io;
        auto c = tls_client();
        return served_name(held_io, c, group_port.endpoint(), "hold.test");
    });
    ASSERT_TRUE(selecting.try_acquire_for(10s));
    caller.call0(store->insert_or_assign(caller.w0(), 1, pem_id(repl)));
    EXPECT_TRUE(caller.call0(store->erase(caller.w0(), 1)) && !caller.call0(store->erase(caller.w0(), 1)));
    release.release();
    EXPECT_TRUE(held.get() == "rsa" && served_name(io, rsa13, group_port.endpoint(), "localhost").empty() && served_name(io, rsa13, single_port.endpoint(), "localhost").empty());
    EXPECT_THROW(connect_tls(io, rsa13, group_port.endpoint(), "localhost", s13.get()), std::system_error);
    EXPECT_TRUE(serves_hello(*established) && peer_cn(established->native_handle()) == "rsa");

    caller.call0(store->insert_or_assign(caller.w0(), 1, pem_id(repl)));
    EXPECT_TRUE(served_name(io, rsa13, group_port.endpoint(), "localhost") == "replacement" && served_name(io, rsa13, single_port.endpoint(), "localhost") == "replacement" && resumes(io, rsa12, group_port.endpoint(), s12) && resumes(io, rsa13, group_port.endpoint(), s13));
#if defined(RUVIA_ENABLE_HTTP3)
    const asio::ip::udp::endpoint h3_ep(asio::ip::address_v4::loopback(), group_udp.endpoint().port());
    ruvia::test::http3_test_client h3(h3_ep, ec.ca_file_, "localhost", 5s);
    EXPECT_TRUE(serves_hello(h3));
    const auto ticket = ruvia::test::http3_test_client(h3_ep, ec.ca_file_, "localhost", 5s).capture_resumption();
    caller.call0(store->insert_or_assign(caller.w0(), 2, pem_id(next_ec)));
    EXPECT_TRUE(serves_hello(h3) && http3_serves(group_udp.endpoint().port(), next_ec.ca_file_, "localhost") && http3_serves(single_udp.endpoint().port(), repl.ca_file_, "localhost"));
    {
        ruvia::test::http3_test_client resumed(h3_ep, ec.ca_file_, "localhost", 5s, &ticket);
        EXPECT_TRUE(resumed.resumed() && serves_hello(resumed));
    }
    for (const char* bad : {"deny.test", "unknown.test", "throw.test"}) {
        EXPECT_FALSE(http3_serves(group_udp.endpoint().port(), next_ec.ca_file_, bad));
    }
#endif
    EXPECT_TRUE(bad_meta.load() == 0u && calls.load() > 10u);
    rt.call0(group.shutdown(rt.w0()));
    rt.call0(single.shutdown());
}

TEST(Ruvia, certificate_waiting_writer_stops_independently_of_active_preparation) {
    const ruvia::test::tls_identity identity("first", "DNS:localhost");
    worker_pool_fixture active(1, 1), stopping(1, 1);
    ruvia::tls_certificate_store store;
    hold_job occupied(*active.blocking_);
    auto insert = active.submit0(store.insert_or_assign(active.w0(), 1, file_id(identity)));
    ruvia::test::wait_until([&] {
        return active.blocking_->stats().queued_ == 1 || insert.ready();
    }, 2s);
    ASSERT_FALSE(insert.ready());
    auto erase = stopping.submit0(store.erase(stopping.w0(), 1));
    stopping.sync_primary();
    EXPECT_FALSE(erase.ready());
    stopping.pool_.request_stop();
    const bool interrupted = erase.wait_for(2s);
    EXPECT_FALSE(store.contains(1));
    occupied.release();
    std::move(insert).take_value();
    EXPECT_TRUE(interrupted);
    EXPECT_THROW((void)std::move(erase).take_value(), std::runtime_error);
    EXPECT_TRUE(store.contains(1));
}

TEST(Ruvia, certificate_selector_retirement_and_async_preparation_leave_worker_responsive) {
    const ruvia::test::tls_identity first("first", "DNS:localhost"), second("second", "DNS:localhost"), third("third", "DNS:localhost");
    worker_pool_fixture rt(2, 1, 64);
    const auto store = std::make_shared<ruvia::tls_certificate_store>();
    EXPECT_FALSE(queued_preparation(rt, store->insert_or_assign(rt.w0(), 1, file_id(first))));
    rt.call0(store->insert_or_assign(rt.w0(), 2, pem_id(second)));
    rt.call0(store->insert_or_assign(rt.w0(), 3, pem_id(third)));

    asio::io_context io;
    ruvia::test::tcp_port_reservation single_port(io), group_port(io);
    const ruvia::listener_endpoint single_ep{.address_ = "127.0.0.1", .port_ = single_port.endpoint().port()}, group_ep{.address_ = "127.0.0.1", .port_ = group_port.endpoint().port()};
    std::exception_ptr single_fail, group_fail;
    std::promise<ruvia::root_task<void>> single_prom, group_prom;
    auto single_fut = single_prom.get_future(), group_fut = group_prom.get_future();

    ruvia::http_server single(rt.primary(), {.request_stream_ = &answer_hello_stream});
    ruvia::http_server_group group(rt.loops_, [](const ruvia::worker_ref&) {
        return ruvia::http_server_callbacks{.request_stream_ = &answer_hello_stream};
    });
    const auto make_retiring = [&](std::promise<ruvia::root_task<void>>& prom, std::exception_ptr& fail, auto&& submit_fn) {
        return retiring_selector([&, submit_fn = std::move(submit_fn)] {
            try {
                EXPECT_TRUE(store->contains(1));
                prom.set_value(rt.primary().submit(submit_fn()).take_value());
            } catch (...) {
                prom.set_exception(std::current_exception());
            }
        }, fail);
    };
    const ruvia::server_tls_config to_third{.identities_ = ruvia::tls_stored_identity{.store_ = store, .id_ = 3}};
    rt.call0(start_single_with_listeners(single, {{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = single_ep.port_, .tls_ = {.identities_ = ruvia::tls_selected_identities{.store_ = store, .select_ = make_retiring(single_prom, single_fail, [&] {
        return single.replace_tls_identities(single_ep, to_third);
    })}},
                                                                                .dispatch_ = ruvia::http_dispatch::request_stream}}}));
    group.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = group_ep.port_, .tls_ = {.identities_ = ruvia::tls_selected_identities{.store_ = store, .select_ = make_retiring(group_prom, group_fail, [&] {
        return group.replace_tls_identities(rt.w0(), group_ep, to_third);
    })}},
                                                        .dispatch_ = ruvia::http_dispatch::request_stream}});
    rt.call0(group.start(rt.w0()));

    auto client = tls_client();
    EXPECT_TRUE(served_name(io, client, single_port.endpoint(), "localhost") == "first" && served_name(io, client, group_port.endpoint(), "localhost") == "first");
    const ruvia::server_tls_config to_second{.identities_ = ruvia::tls_stored_identity{.store_ = store, .id_ = 2}};
    rt.call0(single.replace_tls_identities(single_ep, to_second));
    ASSERT_EQ(single_fut.wait_for(3s), std::future_status::ready);
    single_fut.get().take_value();
    rt.call0(group.replace_tls_identities(rt.w0(), group_ep, to_second));
    ASSERT_EQ(group_fut.wait_for(3s), std::future_status::ready);
    group_fut.get().take_value();
    EXPECT_TRUE(!single_fail && !group_fail && served_name(io, client, single_port.endpoint(), "localhost") == "third" && served_name(io, client, group_port.endpoint(), "localhost") == "third");

    const auto check_queued = [&](ruvia::task<void> ok_op, ruvia::task<void> bad_op, const asio::ip::tcp::endpoint& ep, const char* expected) {
        EXPECT_FALSE(queued_preparation(rt, std::move(ok_op)));
        EXPECT_EQ(served_name(io, client, ep, "localhost"), expected);
        const auto err = queued_preparation(rt, std::move(bad_op));
        ASSERT_TRUE(err);
        EXPECT_THROW(std::rethrow_exception(err), std::system_error);
        EXPECT_EQ(served_name(io, client, ep, "localhost"), expected);
    };
    const auto invalid = [&] {
        return ruvia::tls_identity_config{.source_ = ruvia::tls_identity_pem{.certificate_chain_pem_ = read_text(first.ca_file_), .private_key_pem_ = read_text(second.private_key_file())}};
    };
    const auto srv_invalid = [&] {
        return ruvia::tls_server_identity_config{.identity_ = invalid()};
    };
    check_queued(store->insert_or_assign(rt.w0(), 3, pem_id(second)), store->insert_or_assign(rt.w0(), 3, invalid()), single_port.endpoint(), "second");
    check_queued(single.replace_tls_identities(single_ep, {.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_file_id(first)}}), single.replace_tls_identities(single_ep, {.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_invalid()}}), single_port.endpoint(), "first");
    check_queued(group.replace_tls_identities(rt.w0(), group_ep, {.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_pem_id(second)}}), group.replace_tls_identities(rt.w0(), group_ep, {.identities_ = ruvia::tls_fixed_identities{.primary_ = srv_invalid()}}), group_port.endpoint(), "second");

    rt.call0(group.shutdown(rt.w0()));
    rt.call0(single.shutdown());
}

}  // namespace tls_identities_test
