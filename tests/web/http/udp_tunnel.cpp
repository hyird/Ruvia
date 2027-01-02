#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio.hpp>
#include <gtest/gtest.h>

#include "http_client_result.h"
#include "http_server_fixture.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/task_group.h"
#include "worker_task_fixture.h"

namespace udp_tunnel_test {
using namespace std::chrono_literals;
using ruvia::http_client_test::check_client;
using ruvia::http_client_test::unwrap_client;

struct udp_obs final {
    std::atomic<bool> eof_{}, read_ov_{}, write_ov_{}, bound_rej_{}, failed_{}, dyn_{};
};

struct retained_results final {
    std::optional<ruvia::http_capsule> capsule_;
    std::optional<ruvia::http_datagram> datagram_;
    bool cold_expired_{};
};

class udp_tunnel_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.connect_protocol("connect-udp", "/.well-known/masque/udp/target.test/53/", &udp_tunnel_controller::echo);
        r.connect_protocol("connect-udp", "/.well-known/masque/udp/retained-capsule.test/53/", &udp_tunnel_controller::retain_capsule);
        r.connect_protocol("connect-udp", "/.well-known/masque/udp/retained-datagram.test/53/", &udp_tunnel_controller::retain_datagram);
        r.get("/udp-tunnel-retained", &udp_tunnel_controller::take_retained);
        r.connect_protocol("Connect-UDP", "/udp-tunnel/:host/:port", &udp_tunnel_controller::dynamic);
        r.get("/udp-tunnel-sibling", &udp_tunnel_controller::sibling);
    }

private:
    ruvia::task<void> retain_capsule(ruvia::upgraded_context& c, ruvia::http_tunnel& t) {
        auto& ret = c.worker_state<retained_results>();
        {
            [[maybe_unused]] auto pending = t.read_text();
            EXPECT_THROW((void)t.capsules(), std::logic_error);
        }
        std::optional stream(t.capsules());
        unsigned rej = 0, exp = 0;
        const auto sync = [&](auto fn) {
            try {
                (void)fn();
            } catch (const std::logic_error&) {
                ++rej;
            }
        };
        sync([&] {
            return t.capsules();
        });
        sync([&] {
            return t.datagrams();
        });
        sync([&] {
            return t.udp();
        });
        sync([&] {
            return t.read();
        });
        sync([&] {
            return t.write("raw");
        });
        ret.capsule_ = unwrap_client(co_await stream->read());
        auto late = stream->write(42, "late");
        auto r = stream->read();
        auto w = stream->write(42, "unstarted");
        auto f = stream->finish();
        check_client(co_await stream->finish());
        const auto async_chk = [&](auto op) -> ruvia::task<void> {
            try {
                check_client(co_await std::move(op));
            } catch (const std::logic_error&) {
                ++exp;
            }
        };
        co_await async_chk(std::move(late));
        const auto second = unwrap_client(co_await stream->read());
        EXPECT_TRUE(second && second->type() == 42 && second->text() == std::string(1024, 's'));
        stream.reset();
        co_await async_chk(std::move(r));
        co_await async_chk(std::move(w));
        co_await async_chk(std::move(f));
        ret.cold_expired_ = exp == 4 && rej == 5;
    }
    ruvia::task<void> retain_datagram(ruvia::upgraded_context& c, ruvia::http_tunnel& raw) {
        auto t = raw.udp();
        c.worker_state<retained_results>().datagram_ = unwrap_client(co_await t.read());
        check_client(co_await t.finish());
    }
    ruvia::task<ruvia::http_response> take_retained(ruvia::buffered_context& c) {
        auto& r = c.worker_state<retained_results>();
        if (r.capsule_) {
            auto resp = ruvia::response::text(r.cold_expired_ && r.capsule_->type() == 42 ? r.capsule_->text() : std::string_view("invalid"));
            r.capsule_.reset();
            co_return resp;
        }
        if (r.datagram_) {
            auto resp = ruvia::response::text(r.datagram_->text());
            r.datagram_.reset();
            co_return resp;
        }
        co_return ruvia::response::text("empty");
    }
    ruvia::task<void> dynamic(ruvia::upgraded_context& c, ruvia::http_tunnel& raw) {
        c.worker_state<std::shared_ptr<udp_obs>>()->dyn_ = true;
        auto t = raw.udp();
        check_client(co_await t.finish());
    }
    ruvia::task<void> echo(ruvia::upgraded_context& c, ruvia::http_tunnel& raw) {
        auto& o = *c.worker_state<std::shared_ptr<udp_obs>>();
        auto orig = raw.udp({.max_capsule_bytes_ = 13});
        try {
            try {
                (void)co_await orig.write(std::string(13, 'x'));
            } catch (const std::length_error&) {
                o.bound_rej_ = true;
            }
            auto r1 = orig.read(), r2 = orig.read();
            auto w1 = orig.write(std::string("ready")), w2 = orig.write("second-ready");
            auto fin = orig.finish();
            auto t = std::move(orig);
            (void)t.write("discarded");
            std::optional<ruvia::http_datagram> dg;
            ruvia::task_group operations(c.worker());
            std::exception_ptr failure;
            try {
                operations.spawn([](decltype(r1) read, std::optional<ruvia::http_datagram>& out) -> ruvia::task<void> {
                    out = unwrap_client(co_await std::move(read));
                }(std::move(r1), dg));
                try {
                    check_client(co_await t.read());
                } catch (const std::logic_error&) {
                    o.read_ov_ = true;
                }
                operations.spawn([](decltype(w1) first, decltype(w2) second) -> ruvia::task<void> {
                    check_client(co_await std::move(first));
                    check_client(co_await std::move(second));
                }(std::move(w1), std::move(w2)));
                try {
                    check_client(co_await t.write("ov"));
                } catch (const std::logic_error&) {
                    o.write_ov_ = true;
                }
            } catch (...) {
                failure = std::current_exception();
                t.abort();
            }
            co_await operations.join();
            if (failure) {
                std::rethrow_exception(failure);
            }
            o.eof_ = !unwrap_client(co_await std::move(r2));
            if (dg) {
                check_client(co_await t.write(dg->bytes()));
            }
            check_client(co_await std::move(fin));
        } catch (...) {
            o.failed_ = true;
            throw;
        }
    }
    ruvia::task<ruvia::http_response> sibling(ruvia::buffered_context&) {
        co_return ruvia::response::text("sibling");
    }
};

struct upgraded_conn final {
    asio::ip::tcp::socket sock_;
    std::string head_{}, in_{};
};

upgraded_conn open_udp_tunnel(asio::io_context& io, const asio::ip::tcp::endpoint& ep, std::string_view target) {
    upgraded_conn c{asio::ip::tcp::socket(io)};
    c.sock_.connect(ep);
    asio::write(c.sock_, asio::buffer("GET " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: connect-udp\r\nCapsule-Protocol: ?1\r\n\r\n"));
    const auto n = asio::read_until(c.sock_, asio::dynamic_buffer(c.in_), "\r\n\r\n");
    c.head_.assign(c.in_.data(), n);
    c.in_.erase(0, n);
    return c;
}

void append_capsule(std::string& out, std::uint64_t type, std::string_view payload) {
    std::array<std::byte, 16> hdr{};
    const auto n = ruvia::encode_http_capsule_header(hdr, type, payload.size() + (type == 0 ? 1 : 0));
    if (!n) {
        throw std::runtime_error("invalid test capsule header");
    }
    out.append(reinterpret_cast<const char*>(hdr.data()), *n);
    if (type == 0) {
        out.push_back('\0');
    }
    out.append(payload);
}

std::optional<std::string> read_datagram(upgraded_conn& c) {
    const auto vi_len = [](std::string_view in) {
        return in.empty() ? std::size_t{0} : (std::size_t{1} << (static_cast<unsigned char>(in.front()) >> 6));
    };
    const auto take_vi = [&](std::string_view& in) {
        const auto len = vi_len(in);
        std::uint64_t v = static_cast<unsigned char>(in.front()) & 0x3f;
        for (std::size_t i = 1; i != len; ++i) {
            v = (v << 8) | static_cast<unsigned char>(in[i]);
        }
        in.remove_prefix(len);
        return v;
    };
    for (;;) {
        std::string_view v = c.in_;
        if (vi_len(v) && v.size() >= vi_len(v)) {
            const auto type = take_vi(v);
            if (vi_len(v) && v.size() >= vi_len(v)) {
                const auto len = take_vi(v);
                if (v.size() >= len) {
                    if (type != 0 || len == 0 || v.front() != '\0') {
                        throw std::runtime_error("unexpected capsule");
                    }
                    std::string payload(v.substr(1, len - 1));
                    c.in_.erase(0, c.in_.size() - v.size() + len);
                    return payload;
                }
            }
        }
        std::array<char, 4096> buf{};
        std::error_code ec;
        const auto n = c.sock_.read_some(asio::buffer(buf), ec);
        if (ec == asio::error::eof) {
            if (!c.in_.empty()) {
                throw std::runtime_error("truncated test capsule");
            }
            return std::nullopt;
        }
        if (ec) {
            throw std::system_error(ec);
        }
        c.in_.append(buf.data(), n);
    }
}

TEST(Ruvia, http1_udp_tunnel_capsules_upgrade_rules_and_retained_lifetime) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    const auto obs_ptr = std::make_shared<udp_obs>();
    ruvia::test::standalone_server_runner server([obs_ptr](ruvia::router& router) {
        router.use_worker_state<std::shared_ptr<udp_obs>>([obs_ptr] {
            return obs_ptr;
        });
        router.use_worker_state<retained_results>([] {
            return retained_results{};
        });
        router.controller<udp_tunnel_controller>();
    });
    // 1. Echo, lane exclusivity, bound rejection, sibling HTTP request.
    {
        auto t = open_udp_tunnel(io, server.endpoint(), "/.well-known/masque/udp/target.test/53/");
        EXPECT_TRUE(t.head_.starts_with("HTTP/1.1 101 ") && (t.head_.find("\r\ncapsule-protocol: ?1\r\n") != std::string::npos || t.head_.find("\r\nCapsule-Protocol: ?1\r\n") != std::string::npos));
        EXPECT_TRUE(read_datagram(t) == std::optional<std::string>("ready") && read_datagram(t) == std::optional<std::string>("second-ready"));
        std::string query;
        append_capsule(query, 0, "dns-query");
        asio::write(t.sock_, asio::buffer(query));
        EXPECT_TRUE(ruvia::test::exchange(io, server.endpoint(), "GET /udp-tunnel-sibling HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n").ends_with("\r\n\r\nsibling"));
        t.sock_.shutdown(asio::ip::tcp::socket::shutdown_send);
        EXPECT_TRUE(read_datagram(t) == std::optional<std::string>("dns-query") && !read_datagram(t));
    }
    ruvia::test::wait_until([&obs_ptr] {
        return obs_ptr->eof_.load();
    }, 5s);
    EXPECT_TRUE(obs_ptr->eof_ && obs_ptr->bound_rej_ && obs_ptr->read_ov_ && obs_ptr->write_ov_ && !obs_ptr->failed_);

    // 2. Path normalization, HTTP/1.0 refusal, 100-continue upgrade.
    const auto upg = [&](std::string_view p, std::string_view extra = {}, std::string_view ver = "HTTP/1.1") {
        return ruvia::test::exchange(io, server.endpoint(), "GET " + std::string(p) + " " + std::string(ver) + "\r\nHost: localhost\r\nConnection: Upgrade, close\r\nUpgrade: connect-udp\r\nCapsule-Protocol: ?1\r\n" + std::string(extra) + "\r\n");
    };
    EXPECT_TRUE(upg("/udp-tunnel/../53").starts_with("HTTP/1.1 404 ") && upg("/udp-tunnel/%2E%2E/53").starts_with("HTTP/1.1 404 ") && !obs_ptr->dyn_);
    EXPECT_TRUE(upg("/udp-tunnel-sibling").ends_with("\r\n\r\nsibling"));
    EXPECT_TRUE(upg("/udp-tunnel/target.test/53").starts_with("HTTP/1.1 101 ") && obs_ptr->dyn_);
    EXPECT_TRUE(upg("/udp-tunnel/target.test/53", {}, "HTTP/1.0").starts_with("HTTP/1.1 404 "));
    EXPECT_TRUE(upg("/udp-tunnel/target.test/53", "Expect: 100-continue\r\n").starts_with("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 101 "));

    // 3. Retained capsule & datagram results outlive connection & invalidate expired cold ops.
    for (const bool capsule : {true, false}) {
        {
            auto t = open_udp_tunnel(io, server.endpoint(), capsule ? "/.well-known/masque/udp/retained-capsule.test/53/" : "/.well-known/masque/udp/retained-datagram.test/53/");
            EXPECT_TRUE(t.head_.starts_with("HTTP/1.1 101 "));
            std::string batch;
            for (const char fill : {'r', 's'}) {
                append_capsule(batch, capsule ? 42 : 0, std::string(1024, fill));
            }
            asio::write(t.sock_, asio::buffer(batch));
            t.sock_.shutdown(asio::ip::tcp::socket::shutdown_send);
            EXPECT_FALSE(read_datagram(t));
        }
        server.finish();
        for (const auto& exp : {std::string(1024, 'r'), std::string("empty")}) {
            EXPECT_TRUE(ruvia::test::exchange(io, server.endpoint(), "GET /udp-tunnel-retained HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n").ends_with("\r\n\r\n" + exp));
        }
        server.finish();
    }
    server.shutdown();
}

}  // namespace udp_tunnel_test
