#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <utility>

#include <asio/read_until.hpp>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#if defined(__linux__)
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#ifdef _WIN32
#include <windows.h>
#endif

#include "request_stream_fixture.h"
#include "route_test_state.h"
#include "ruvia/connection_info.h"
#include "ruvia/http_client.h"
#include "ruvia/server_connection.h"
#include "ruvia/streaming.h"
#include "ruvia/tcp_client.h"
#include "ruvia/websocket.h"
#include "transport/tls/client_tls.h"

namespace tls_paths_test {

using namespace std::chrono_literals;
using namespace request_stream_test;
using ruvia::http_client_test::check_client;
constexpr std::size_t hot_stream_writes = std::size_t{16} * 1024;
constexpr std::size_t hot_stream_tail_bytes = std::size_t{1024} * 1024;

void register_tls_routes(ruvia::router& router_val) {
    class tls_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/tls", &tls_controller::secure);
            r.get("/tls-peer", &tls_controller::peer);
            r.get("/tls-truncated", &tls_controller::truncated);
            r.get("/tls-hot-stream", &tls_controller::hot_stream);
        }

    private:
        ruvia::task<ruvia::http_response> secure(ruvia::buffered_context&) {
            co_return ruvia::response::text("secure");
        }
        ruvia::task<ruvia::http_response> peer(ruvia::buffered_context& c) {
            const auto subject = c.transport().connection().tls()->client_certificate_subject();
            co_return ruvia::response::text(!subject ? std::string_view("absent") : (subject->empty() ? std::string_view("present-empty") : *subject));
        }
        ruvia::task<void> truncated(ruvia::stream_context& c) {
            auto writer = co_await c.response().stream_text().commit();
            if (!writer) {
                co_return;
            }
            co_await writer->write("partial");
            throw std::runtime_error("upstream failed");
        }
        ruvia::task<void> hot_stream(ruvia::stream_context& c) {
            auto w = co_await c.response().stream_text().commit();
            if (!w) {
                co_return;
            }
            auto control_ran = std::make_shared<bool>(false);
            if (!c.worker().defer_completion([control_ran] {
                *control_ran = true;
            })) {
                throw std::runtime_error("cannot defer TLS control completion");
            }
            for (std::size_t n = 0; !*control_ran && n != hot_stream_writes; ++n) {
                co_await w->write("x");
            }
            co_await w->write(*control_ran ? "|control-ran|" : "|control-starved|");
            co_await w->write(std::string(hot_stream_tail_bytes, 'y'));
            co_await std::move(*w).finish();
        }
    };
    router_val.controller<tls_controller>();
}

class non_ascii_directory final {
public:
    non_ascii_directory() :
        dir_("ruvia-tls-\xe8\xaf\x81\xe4\xb9\xa6-\xd1\x82\xd0\xb5\xd1\x81\xd1\x82-\xf0\x9f\x94\x92") {}
    [[nodiscard]] std::filesystem::path file(std::u8string_view name) const {
        return dir_.path() / std::filesystem::path(name);
    }

private:
    ruvia::test::scoped_temp_directory dir_;
};

void write_file(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        throw std::runtime_error("cannot write TLS test file");
    }
}

template <typename fn_type>
std::string bio_to_string(fn_type&& writer) {
    const std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), &BIO_free);
    char* data = nullptr;
    const long size = (bio && writer(bio.get()) == 1) ? BIO_get_mem_data(bio.get(), &data) : 0;
    if (size <= 0 || data == nullptr) {
        throw std::runtime_error("cannot encode PEM");
    }
    return std::string(data, static_cast<std::size_t>(size));
}

asio::ssl::context empty_subject_client(ruvia::test::tls_identity& issuer, const std::filesystem::path& trust_bundle) {
    auto* const key = SSL_CTX_get0_privatekey(issuer.context_.native_handle());
    auto make_cert = [&](long serial, const char* cn, X509_NAME* issuer_name) {
        std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), X509_free);
        std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> subj(X509_NAME_new(), X509_NAME_free);
        if (!cert || !subj || X509_set_version(cert.get(), 2) != 1 || ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial) != 1 || !X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60) || !X509_gmtime_adj(X509_getm_notAfter(cert.get()), 86400) || X509_set_pubkey(cert.get(), key) != 1 || (cn != nullptr && X509_NAME_add_entry_by_txt(subj.get(), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn), -1, -1, 0) != 1) || X509_set_subject_name(cert.get(), subj.get()) != 1 || X509_set_issuer_name(cert.get(), issuer_name != nullptr ? issuer_name : subj.get()) != 1) {
            throw std::runtime_error("cannot build X509 certificate");
        }
        return cert;
    };
    auto add_ext_and_sign = [&](X509* iss, X509* cert, int nid, const char* value) {
        X509V3_CTX ctx{};
        X509V3_set_ctx(&ctx, iss, cert, nullptr, nullptr, 0);
        std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> ext(X509V3_EXT_nconf_nid(nullptr, &ctx, nid, value), X509_EXTENSION_free);
        if (!ext || X509_add_ext(cert, ext.get(), -1) != 1 || ruvia::test::sign_tls_certificate(cert, key) <= 0) {
            throw std::runtime_error("cannot sign X509 certificate");
        }
    };
    auto ca = make_cert(3, "empty-subject-client-ca", nullptr);
    add_ext_and_sign(ca.get(), ca.get(), NID_basic_constraints, "critical,CA:TRUE");
    auto leaf = make_cert(2, nullptr, X509_get_subject_name(ca.get()));
    add_ext_and_sign(ca.get(), leaf.get(), NID_subject_alt_name, "critical,URI:urn:ruvia:test:client");
    asio::ssl::context client(asio::ssl::context::tls_client);
    if (SSL_CTX_use_certificate(client.native_handle(), leaf.get()) != 1 || SSL_CTX_use_PrivateKey(client.native_handle(), key) != 1) {
        throw std::runtime_error("cannot load empty-subject client identity");
    }
    const auto pem = bio_to_string([&](BIO* b) {
        return PEM_write_bio_X509(b, ca.get());
    });
    std::ofstream out(trust_bundle, std::ios::binary | std::ios::app);
    if (!out.write(pem.data(), static_cast<std::streamsize>(pem.size()))) {
        throw std::runtime_error("cannot append trust bundle");
    }
    return client;
}

asio::ssl::stream<asio::ip::tcp::socket> dial_tls(asio::io_context& io, asio::ssl::context& ctx, const asio::ip::tcp::endpoint& ep, const char* host, bool verify_host, std::string_view alpn, asio::error_code& ec, SSL_CTX* client_id = nullptr) {
    return dial_tls_client(io, ctx, ep, host, alpn, &ec, verify_host, client_id);
}

std::string https_get(asio::io_context& io, const asio::ip::tcp::endpoint& ep, const std::filesystem::path& ca_file, const char* host, bool verify_host, std::string_view target = "/tls", SSL_CTX* client_id = nullptr, int version = 0) {
    auto ctx = make_tls_client_ctx(&ca_file, version);
    asio::error_code ec;
    auto s = dial_tls(io, ctx, ep, host, verify_host, {}, ec, client_id);
    const auto req = "GET " + std::string(target) + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
    if (!ec) {
        asio::write(s, asio::buffer(req), ec);
    }
    return ec ? std::string{} : ruvia::test::read_to_end(s, ec);
}

bool has_body(const std::string& resp, std::string_view expected = "secure") {
    const auto pos = resp.find("\r\n\r\n");
    return resp.starts_with("HTTP/1.1 200 ") && pos != std::string::npos && std::string_view(resp).substr(pos + 4) == expected;
}

struct alpn_result final {
    asio::error_code error_;
    std::string selected_, response_;
};

alpn_result negotiate_alpn(asio::io_context& io, const asio::ip::tcp::endpoint& ep, const std::filesystem::path& ca_file, std::string_view protos, int version) {
    auto ctx = make_tls_client_ctx(&ca_file, version);
    alpn_result out;
    auto s = dial_tls(io, ctx, ep, "localhost", true, protos, out.error_);
    if (!out.error_) {
        const unsigned char* sel = nullptr;
        unsigned int len = 0;
        SSL_get0_alpn_selected(s.native_handle(), &sel, &len);
        if (len != 0) {
            out.selected_.assign(reinterpret_cast<const char*>(sel), len);
        }
        if (out.selected_ == "http/1.1" || out.selected_.empty()) {
            asio::write(s, asio::buffer(std::string_view("GET /tls HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
            out.response_ = ruvia::test::read_to_end(s);
        }
    }
    return out;
}

bool is_no_application_protocol(const alpn_result& r) {
    return r.error_.category() == asio::error::get_ssl_category() && ERR_GET_REASON(static_cast<unsigned long>(r.error_.value())) == SSL_R_TLSV1_ALERT_NO_APPLICATION_PROTOCOL;
}

std::string selected_cipher(asio::io_context& io, const asio::ip::tcp::endpoint& ep, const char* offer, int version = TLS1_2_VERSION, const char* host = "localhost") {
    auto ctx = make_tls_client_ctx(nullptr, version, offer);
    asio::error_code ec;
    auto s = dial_tls(io, ctx, ep, host, false, {}, ec);
    return ec ? std::string{} : std::string(SSL_get_cipher_name(s.native_handle()));
}

bool bounded_tls_connection_ends(asio::io_context& io, const asio::ip::tcp::endpoint& ep, int version) {
    auto ctx = make_tls_client_ctx(nullptr, version);
    asio::error_code ec;
    auto s = dial_tls(io, ctx, ep, nullptr, false, {}, ec);
    if (ec) {
        return false;
    }
    for (unsigned n = 0; n != 64; ++n) {
        if (version == TLS1_3_VERSION && n % 4 == 0 && SSL_key_update(s.native_handle(), SSL_KEY_UPDATE_REQUESTED) != 1) {
            return false;
        }
        ec.clear();
        asio::write(s, asio::buffer(std::string_view("GET /tls HTTP/1.1\r\nHost: localhost\r\n\r\n")), ec);
        if (ec) {
            return n != 0;
        }
        bool done = false;
        std::string resp;
        asio::async_read_until(s, asio::dynamic_buffer(resp), "\r\n\r\nsecure", [&](const asio::error_code& res, std::size_t) {
            ec = res;
            done = true;
        });
        io.restart();
        io.run_for(1s);
        if (!done) {
            s.next_layer().close();
            io.restart();
            io.run();
            return false;
        }
        if (ec) {
            return n != 0;
        }
    }
    return false;
}

bool resumes_under(asio::io_context& io, const asio::ip::tcp::endpoint& ep, int version, const char* first, const char* second) {
    auto ctx = make_tls_client_ctx(nullptr, version);
    std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> sess(nullptr, SSL_SESSION_free);
    for (const char* name : {first, second}) {
        asio::ssl::stream<asio::ip::tcp::socket> s(io, ctx);
        if (SSL_set_tlsext_host_name(s.native_handle(), name) != 1 || (sess && SSL_set_session(s.native_handle(), sess.get()) != 1)) {
            throw std::runtime_error("cannot prepare resumption client");
        }
        asio::error_code ec;
        s.next_layer().connect(ep, ec);
        if (!ec) {
            s.handshake(asio::ssl::stream_base::client, ec);
        }
        if (ec) {
            throw std::system_error(ec);
        }
        if (sess) {
            return SSL_session_reused(s.native_handle()) == 1;
        }
        if (version == TLS1_3_VERSION) {
            asio::write(s, asio::buffer("GET /tls HTTP/1.1\r\nHost: " + std::string(name) + "\r\nConnection: close\r\n\r\n"), ec);
            (void)ruvia::test::read_to_end(s, ec);
            if (ec != asio::error::eof) {
                throw std::system_error(ec);
            }
        }
        sess.reset(SSL_get1_session(s.native_handle()));
        if (!sess || SSL_SESSION_is_resumable(sess.get()) != 1) {
            throw std::runtime_error("TLS session not resumable");
        }
        SSL_set_shutdown(s.native_handle(), SSL_SENT_SHUTDOWN);
    }
    return false;
}

bool resumes_fresh_tls13_tickets(asio::io_context& io, const asio::ip::tcp::endpoint& ep, const std::filesystem::path& ca_file) {
    auto ctx = make_tls_client_ctx(&ca_file, TLS1_3_VERSION);
    (void)SSL_CTX_set_session_cache_mode(ctx.native_handle(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
    static const int slot = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    using owned_session = std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)>;
    owned_session next(nullptr, SSL_SESSION_free);
    SSL_CTX_sess_set_new_cb(ctx.native_handle(), [](SSL* ssl, SSL_SESSION* s) {
        if (auto* target = static_cast<owned_session*>(SSL_get_ex_data(ssl, slot)); target != nullptr && SSL_SESSION_up_ref(s) == 1) {
            target->reset(s);
        }
        return 0;
    });
    for (unsigned round = 0; round != 3; ++round) {
        auto offered = std::move(next);
        if (round != 0 && !offered) {
            return false;
        }
        asio::ssl::stream<asio::ip::tcp::socket> s(io, ctx);
        auto* const n = s.native_handle();
        if (SSL_set_ex_data(n, slot, &next) != 1 || SSL_set_tlsext_host_name(n, "localhost") != 1 || SSL_set1_host(n, "localhost") != 1 || (offered && SSL_set_session(n, offered.get()) != 1)) {
            return false;
        }
        asio::error_code ec;
        s.next_layer().connect(ep, ec);
        if (!ec) {
            s.handshake(asio::ssl::stream_base::client, ec);
        }
        if (ec || (round != 0) != (SSL_session_reused(n) == 1)) {
            return false;
        }
        asio::write(s, asio::buffer(std::string_view("GET /tls HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")), ec);
        if (const auto resp = ruvia::test::read_to_end(s, ec); ec != asio::error::eof || !has_body(resp)) {
            return false;
        }
        SSL_set_shutdown(n, SSL_get_shutdown(n) | SSL_SENT_SHUTDOWN);
    }
    return next && SSL_SESSION_is_resumable(next.get()) == 1;
}

#if defined(RUVIA_ENABLE_HTTP2)
ruvia::task<void> verify_http2_client_get(const ruvia::worker_ref& loop, std::uint16_t port, std::filesystem::path ca_file) {
    const auto origin = "https://127.0.0.1:" + std::to_string(port);
    ruvia::http_client_config cfg{.base_url_ = origin, .versions_ = {.http1_ = false}};
    cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = std::move(ca_file)};
    ruvia::http_client client(loop, cfg);
    auto resp = co_await client.executor().get("/tls").send();
    EXPECT_TRUE(resp && resp->status() == ruvia::http_status::ok && resp->protocol_version() == ruvia::http_protocol_version::http2);
    if (resp) {
        const auto content = co_await resp->bytes();
        EXPECT_TRUE(content && content->text() == "secure");
    }
    co_await client.shutdown();
}
#endif

TEST(Ruvia, https_serves_credentials_from_non_ascii_paths_and_enforces_tls_policy) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,DNS:sni.test"), ec_identity("ecdsa.test", "DNS:ecdsa.test", true);
    const non_ascii_directory dir;
    const auto cert = dir.file(u8"\u8bc1\u4e66.pem"), key = dir.file(u8"\u79c1\u94a5-\U0001F511.pem"), client_ca = dir.file(u8"\u4fe1\u4efb-\u0434\u043e\u0432\u0435\u0440\u0438\u0435.pem");
    const std::string password{"correct horse battery staple"};
    std::filesystem::copy_file(identity.ca_file_, cert);
    std::filesystem::copy_file(identity.ca_file_, client_ca);
    write_file(key, bio_to_string([&](BIO* b) {
        return ruvia::test::write_tls_private_key(b, SSL_CTX_get0_privatekey(identity.context_.native_handle()), password, true);
    }));
    auto empty_client = empty_subject_client(identity, client_ca);

    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    const auto ep = res.endpoint();
    const auto make_listener = [&](std::string_view pw, std::filesystem::path chain) {
        return ruvia::listen_config{
            .address_ = "127.0.0.1",
            .service_ = ruvia::https_service{.port_ = ep.port(), .tls_ = {
                                                                     .identities_ = ruvia::tls_fixed_identities{
                                                                         .primary_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = std::move(chain), .private_key_file_ = key}, .private_key_password_ = std::string(pw)}},
                                                                         .sni_ = {
                                                                             {.host_ = "sni.test", .identity_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = cert, .private_key_file_ = key}, .private_key_password_ = password}}},
                                                                             {.host_ = "ecdsa.test", .identity_ = {.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = ec_identity.ca_file_, .private_key_file_ = ec_identity.private_key_file()}}}},
                                                                         },
                                                                     },
                                                                     .client_certificates_ = {.ca_ = ruvia::tls_ca_file{.path_ = client_ca}},
                                                                     .max_outgoing_records_ = 32,
                                                                 }}
        };
    };
    EXPECT_THROW((void)ruvia::test::standalone_server_runner(register_tls_routes, {.listener_ = make_listener("wrong password", cert)}), std::system_error);
    EXPECT_THROW((void)ruvia::test::standalone_server_runner(register_tls_routes, {.listener_ = make_listener(password, dir.file(u8"\u7f3a\u5931.pem"))}), std::system_error);

    ruvia::test::standalone_server_runner server(register_tls_routes, {.listener_ = make_listener(password, cert)});
    EXPECT_TRUE(has_body(https_get(io, ep, identity.ca_file_, "localhost", true)) && has_body(https_get(io, ep, identity.ca_file_, "sni.test", false)) && !has_body(https_get(io, ep, identity.ca_file_, "localhost", true, "/tls", nullptr, TLS1_1_VERSION)));
    for (const int ver : {TLS1_VERSION, TLS1_1_VERSION}) {
        EXPECT_TRUE(selected_cipher(io, ep, "ECDHE-RSA-AES128-SHA", ver).empty() && selected_cipher(io, ep, "ECDHE-ECDSA-AES128-SHA", ver, "ecdsa.test").empty());
    }
    EXPECT_TRUE(has_body(https_get(io, ep, identity.ca_file_, "localhost", true, "/tls-peer"), "absent") && has_body(https_get(io, ep, identity.ca_file_, "localhost", true, "/tls-peer", identity.context_.native_handle()), "CN=localhost") && has_body(https_get(io, ep, identity.ca_file_, "localhost", true, "/tls-peer", empty_client.native_handle()), "present-empty"));

    {
        auto ctx = make_tls_client_ctx(nullptr, 0);
        asio::error_code ec;
        auto s = dial_tls(io, ctx, ep, nullptr, false, {}, ec);
        ASSERT_FALSE(ec);
        asio::write(s, asio::buffer(std::string_view("GET /tls-truncated HTTP/1.0\r\nHost: localhost\r\n\r\n")));
        const auto resp = ruvia::test::read_to_end(s, ec);
        EXPECT_TRUE(resp.starts_with("HTTP/1.1 200 ") && resp.ends_with("\r\n\r\npartial") && ec == asio::ssl::error::stream_truncated);
    }
    EXPECT_TRUE(negotiate_alpn(io, ep, identity.ca_file_, "\x08http/1.0", TLS1_3_VERSION).selected_ == "http/1.0" && negotiate_alpn(io, ep, identity.ca_file_, "\x08http/1.0\x08http/1.1", TLS1_3_VERSION).selected_ == "http/1.1");
    EXPECT_TRUE(selected_cipher(io, ep, "AES128-SHA").empty() && selected_cipher(io, ep, "ECDHE-RSA-AES128-SHA").empty() && selected_cipher(io, ep, "ECDHE-ECDSA-AES128-SHA", TLS1_2_VERSION, "ecdsa.test").empty());
    for (const char* offer : {"AES128-SHA:ECDHE-RSA-AES128-GCM-SHA256", "ECDHE-RSA-AES128-SHA:ECDHE-RSA-AES128-GCM-SHA256", "ECDHE-RSA-AES256-GCM-SHA384:ECDHE-RSA-AES128-GCM-SHA256"}) {
        EXPECT_EQ(selected_cipher(io, ep, offer), "ECDHE-RSA-AES128-GCM-SHA256");
    }
    for (const int ver : {TLS1_2_VERSION, TLS1_3_VERSION}) {
        EXPECT_TRUE(bounded_tls_connection_ends(io, ep, ver) && resumes_under(io, ep, ver, "localhost", "localhost") && resumes_under(io, ep, ver, "sni.test", "SNI.test") && !resumes_under(io, ep, ver, "localhost", "sni.test") && !resumes_under(io, ep, ver, "localhost", "unknown.test"));
    }
    EXPECT_TRUE(resumes_fresh_tls13_tickets(io, ep, identity.ca_file_));
}

TEST(Ruvia, https_hot_stream_yields_and_alpn_selects_only_served_versions) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation res(io);
    const auto ep = res.endpoint();
    ruvia::test::standalone_server_runner server(register_tls_routes, {.listener_ = ruvia::listen_config{.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = ep.port(), .tls_ = tls_cfg(identity)}}});

    const auto hot = https_get(io, ep, identity.ca_file_, "localhost", true, "/tls-hot-stream");
    const auto body_pos = hot.find("\r\n\r\n");
    ASSERT_TRUE(hot.starts_with("HTTP/1.1 200 ") && body_pos != std::string::npos);
    const auto body = std::string_view(hot).substr(body_pos + 4);
    EXPECT_TRUE(body.find("|control-ran|") != std::string_view::npos && static_cast<std::size_t>(std::count(body.begin(), body.end(), 'y')) == hot_stream_tail_bytes);

    for (const int ver : {TLS1_2_VERSION, TLS1_3_VERSION}) {
        SCOPED_TRACE(ver);
        const auto neg = [&](std::string_view p) {
            return negotiate_alpn(io, ep, identity.ca_file_, p, ver);
        };
        const auto none = neg({}), h1 = neg("\x08http/1.1"), mixed = neg("\x08http/1.1\x02h2");
        EXPECT_TRUE(!none.error_ && none.selected_.empty() && has_body(none.response_) && !h1.error_ && h1.selected_ == "http/1.1" && has_body(h1.response_) && is_no_application_protocol(neg("\x02h3")) && !mixed.error_);
#if defined(RUVIA_ENABLE_HTTP2)
        EXPECT_TRUE(mixed.selected_ == "h2" && neg("\x02h2").selected_ == "h2");
#else
        EXPECT_TRUE(mixed.selected_ == "http/1.1" && has_body(mixed.response_) && is_no_application_protocol(neg("\x02h2")));
#endif
    }
#if defined(RUVIA_ENABLE_HTTP2)
    ruvia::test::run_on_loop([&](const ruvia::worker_ref& loop) {
        return verify_http2_client_get(loop, ep.port(), identity.ca_file_);
    });
#endif
}

TEST(Ruvia, default_trust_store_loads_unicode_cert_dir_and_deduplicates_crl) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    auto* const ca_cert = SSL_CTX_get0_certificate(identity.context_.native_handle());
    auto* const ca_key = SSL_CTX_get0_privatekey(identity.context_.native_handle());
    ASSERT_TRUE(ca_cert != nullptr && ca_key != nullptr);

    int hashed = 0;
    const unsigned long subject_hash = X509_NAME_hash_ex(X509_get_subject_name(ca_cert), nullptr, nullptr, &hashed);
    ASSERT_EQ(hashed, 1);

    const std::unique_ptr<X509_CRL, decltype(&X509_CRL_free)> crl(X509_CRL_new(), &X509_CRL_free);
    const std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> t1(ASN1_TIME_new(), &ASN1_TIME_free), t2(ASN1_TIME_new(), &ASN1_TIME_free);
    ASSERT_TRUE(crl && t1 && t2 && X509_gmtime_adj(t1.get(), -60) && X509_gmtime_adj(t2.get(), 86400) && X509_CRL_set_version(crl.get(), 1) == 1 && X509_CRL_set_issuer_name(crl.get(), X509_get_subject_name(ca_cert)) == 1 && X509_CRL_set1_lastUpdate(crl.get(), t1.get()) == 1 && X509_CRL_set1_nextUpdate(crl.get(), t2.get()) == 1 && X509_CRL_sign(crl.get(), ca_key, EVP_sha256()) > 0);

    const auto cert_pem = bio_to_string([&](BIO* b) {
        return PEM_write_bio_X509(b, ca_cert);
    });
    const auto crl_pem = bio_to_string([&](BIO* b) {
        return PEM_write_bio_X509_CRL(b, crl.get());
    });

    non_ascii_directory unicode_dir;
    const auto bundle = unicode_dir.file(u8"bundle-\u8bc1\u4e66.pem");
    write_file(bundle, cert_pem + crl_pem);
    std::array<char, 24> hash_prefix{};
    ASSERT_EQ(std::snprintf(hash_prefix.data(), hash_prefix.size(), "%08lx", subject_hash), 8);
    const auto to_u8 = [](std::string_view s) {
        return std::u8string(s.begin(), s.end());
    };
    const std::string pfx(hash_prefix.data(), 8);
    write_file(unicode_dir.file(to_u8(pfx + ".0")), cert_pem);
    write_file(unicode_dir.file(to_u8(pfx + ".r0")), crl_pem);
    write_file(unicode_dir.file(to_u8(pfx + ".2")), "not a valid pem");

    const char* const cert_file_env = X509_get_default_cert_file_env();
    const char* const cert_dir_env = X509_get_default_cert_dir_env();
    const auto set_env = [](const char* k, const std::filesystem::path* target) {
#ifdef _WIN32
        const int n = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, k, -1, nullptr, 0);
        std::wstring wk(static_cast<std::size_t>(n - 1), L'\0');
        (void)::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, k, -1, wk.data(), n);
        (void)::_wputenv_s(wk.c_str(), target ? target->native().c_str() : L"");
#else
        if (target == nullptr) {
            (void)::unsetenv(k);
        } else {
            (void)::setenv(k, target->native().c_str(), 1);
        }
#endif
    };
    const auto get_env = [](const char* k) -> std::optional<std::filesystem::path> {
#ifdef _WIN32
        const int n = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, k, -1, nullptr, 0);
        std::wstring wk(static_cast<std::size_t>(n - 1), L'\0');
        (void)::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, k, -1, wk.data(), n);
        wchar_t* buf = nullptr;
        std::size_t cnt = 0;
        if (::_wdupenv_s(&buf, &cnt, wk.c_str()) != 0 || !buf) {
            std::free(buf);
            return std::nullopt;
        }
        std::unique_ptr<wchar_t, decltype(&std::free)> hold(buf, &std::free);
        return std::filesystem::path(hold.get());
#else
        const char* v = std::getenv(k);
        return v ? std::optional<std::filesystem::path>(v) : std::nullopt;
#endif
    };
    struct env_guard final {
        const char *f_, *d_;
        std::optional<std::filesystem::path> of_, od_;
        decltype(set_env) set_;
        ~env_guard() {
            set_(f_, of_ ? &*of_ : nullptr);
            set_(d_, od_ ? &*od_ : nullptr);
        }
    } guard{cert_file_env, cert_dir_env, get_env(cert_file_env), get_env(cert_dir_env), set_env};

    const auto dir_path = bundle.parent_path();
    set_env(cert_file_env, &bundle);
    set_env(cert_dir_env, &dir_path);

    const auto trust = ruvia::tls_trust_store::load_default();
    asio::ssl::context verify_ctx(asio::ssl::context::tls_client);
    trust.install(*verify_ctx.native_handle());
    const std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> store_ctx(X509_STORE_CTX_new(), &X509_STORE_CTX_free);
    ASSERT_TRUE(store_ctx && X509_STORE_CTX_init(store_ctx.get(), SSL_CTX_get_cert_store(verify_ctx.native_handle()), ca_cert, nullptr) == 1);
    EXPECT_EQ(X509_verify_cert(store_ctx.get()), 1);
}

bool linux_kernel_supports_ktls() {
#if defined(__linux__) && !defined(OPENSSL_NO_KTLS)
    asio::io_context io;
    asio::error_code ec;
    asio::ip::tcp::acceptor acceptor(io);
    acceptor.open(asio::ip::tcp::v4(), ec);
    if (ec) {
        return false;
    }
    acceptor.bind(asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), 0), ec);
    if (ec) {
        return false;
    }
    acceptor.listen(1, ec);
    if (ec) {
        return false;
    }
    asio::ip::tcp::socket client(io);
    client.connect(acceptor.local_endpoint(), ec);
    if (ec) {
        return false;
    }
    asio::ip::tcp::socket server = acceptor.accept(ec);
    if (ec) {
        return false;
    }
    (void)server;
#ifndef TCP_ULP
#define TCP_ULP 31
#endif
    return ::setsockopt(client.native_handle(), IPPROTO_TCP, TCP_ULP, "tls", sizeof("tls")) == 0;
#else
    return false;
#endif
}

std::string make_patterned_bytes(std::size_t size, unsigned seed) {
    std::string out(size, '\0');
    for (std::size_t i = 0; i < size; ++i) {
        out[i] = static_cast<char>('A' + ((i * 7U + seed) % 26U));
    }
    return out;
}

std::string format_ktls_flags(const ruvia::tls_connection_transport* tls) {
    if (tls == nullptr) {
        return "plain";
    }
    std::string s = "ks=";
    s.push_back(tls->ktls_send() ? '1' : '0');
    s.append(",kr=");
    s.push_back(tls->ktls_recv() ? '1' : '0');
    return s;
}

TEST(Ruvia, ktls_offload_zero_copy_sendfile_opt_out_and_record_budget) {
    using ruvia::http_client_test::unwrap_client;

    const bool expect_ktls = linux_kernel_supports_ktls();
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    ruvia::test::scoped_temp_directory temp_dir("ruvia-ktls-e2e");
    const auto file_path = temp_dir.path() / "large-payload.bin";
    const auto stream_file_path = temp_dir.path() / "stream-slice.bin";
    const std::string file_payload = make_patterned_bytes(180 * 1024 + 37, 3);
    const std::string stream_slice = make_patterned_bytes(24 * 1024 + 19, 11);
    const std::string large_payload = make_patterned_bytes(40 * 1024 + 13, 5);
    const std::string ws_large = make_patterned_bytes(36 * 1024 + 7, 9);
    const std::string tunnel_large = make_patterned_bytes(36 * 1024 + 29, 17);
    write_file(file_path, file_payload);
    write_file(stream_file_path, stream_slice);

    worker_pool_fixture rt(2, 2, 64);
    asio::io_context port_io;
    ruvia::test::tcp_port_reservation on_res(port_io), off_res(port_io), lim_res(port_io), raw_res(port_io);
    const auto on_port = on_res.endpoint().port();
    const auto off_port = off_res.endpoint().port();
    const auto lim_port = lim_res.endpoint().port();
    const auto raw_port = raw_res.endpoint().port();

    std::shared_ptr<ruvia::router> router_ptr;
    std::optional<ruvia::http_server> server;
    rt.call0([&]() -> ruvia::task<void> {
        router_ptr = std::make_shared<ruvia::router>(rt.w0());
        struct ktls_files final {
            const std::string& payload_;
            const std::filesystem::path& path_;
            const std::filesystem::path& stream_path_;
            const std::string& slice_;
        };
        class ktls_controller final {
        public:
            static void routes(ruvia::routes& r) {
                r.get("/ktls-state", &ktls_controller::state);
                r.get("/ktls-file", &ktls_controller::file);
                r.get("/ktls-stream", &ktls_controller::stream);
                r.websocket("/ktls-ws", &ktls_controller::websocket);
                r.connect("echo.test:443", &ktls_controller::tunnel);
            }

        private:
            ruvia::task<ruvia::http_response> state(ruvia::buffered_context& c) {
                const auto& large_payload = c.state().get<ktls_files>().payload_;
                co_return ruvia::response::text(format_ktls_flags(c.transport().connection().tls()) + "|" + large_payload);
            }
            ruvia::task<ruvia::http_response> file(ruvia::buffered_context& c) {
                const auto& file_path = c.state().get<ktls_files>().path_;
                co_return co_await c.response().file({.path_ = file_path});
            }
            ruvia::task<void> stream(ruvia::stream_context& c) {
                const auto& files = c.state().get<ktls_files>();
                const auto& stream_slice = files.slice_;
                const auto prefix = format_ktls_flags(c.transport().connection().tls()) + "|";
                const std::string tail_a(9000, 'M');
                const std::string tail_b(9000, 'N');
                const std::size_t total = prefix.size() + stream_slice.size() + tail_a.size() + tail_b.size();
                const auto len_str = std::to_string(total);
                const std::array<ruvia::http_header_view, 1> headers{ruvia::http_header_view{"Content-Length", len_str}};
                auto writer = co_await c.response().stream({.headers_ = headers}).commit();
                if (!writer) {
                    co_return;
                }
                co_await writer->write(prefix);
                std::size_t sent_from_file = 0;
#if defined(__linux__)
                const int fd = ::open(files.stream_path_.c_str(), O_RDONLY | O_CLOEXEC);
                if (fd < 0) {
                    throw std::runtime_error("cannot open stream slice file");
                }
                struct close_fd final {
                    int fd_;
                    ~close_fd() {
                        ::close(fd_);
                    }
                } guard{fd};
                const bool server_ktls_tx = c.transport().connection().tls() != nullptr && c.transport().connection().tls()->ktls_send();
                const bool is_h1 = c.request().protocol_version() == ruvia::http_protocol_version::http11;
                while (sent_from_file < stream_slice.size()) {
                    const auto step = co_await writer->write_file_some(fd, sent_from_file, stream_slice.size() - sent_from_file);
                    if (step == 0) {
                        break;
                    }
                    sent_from_file += step;
                }
                if (is_h1 && server_ktls_tx) {
                    EXPECT_EQ(sent_from_file, stream_slice.size());
                } else {
                    EXPECT_EQ(sent_from_file, 0U);
                }
#endif
                std::vector<ruvia::outbound_bytes> chunks;
                if (sent_from_file < stream_slice.size()) {
                    chunks.emplace_back(std::string_view(stream_slice).substr(sent_from_file));
                }
                chunks.emplace_back(tail_a);
                chunks.emplace_back(tail_b);
                co_await writer->writev(std::move(chunks));
                co_await std::move(*writer).finish();
            }
            ruvia::task<void> websocket(ruvia::upgraded_context& c, ruvia::websocket& ws) {
                check_client(co_await ws.text(format_ktls_flags(c.transport().connection().tls())));
                while (auto msg = unwrap_client(co_await ws.read())) {
                    if (msg->is_text()) {
                        check_client(co_await ws.text(msg->text()));
                    } else {
                        check_client(co_await ws.binary(msg->bytes()));
                    }
                }
                check_client(co_await ws.close());
            }
            ruvia::task<void> tunnel(ruvia::upgraded_context& c, ruvia::http_tunnel& tunnel) {
                check_client(co_await tunnel.write(format_ktls_flags(c.transport().connection().tls()) + "|"));
                while (auto chunk = unwrap_client(co_await tunnel.read())) {
                    check_client(co_await tunnel.write(*chunk));
                }
                check_client(co_await tunnel.finish());
            }
        };
        router_ptr->use(ruvia::test::provide_state{ktls_files{large_payload, file_path, stream_file_path, stream_slice}}).controller<ktls_controller>();
        router_ptr->freeze();

        auto make_tls_local = [&](bool ktls, std::uint64_t record_limit = ruvia::max_outgoing_tls_records) {
            auto cfg = tls_cfg(identity);
            cfg.ktls_ = ktls;
            cfg.max_outgoing_records_ = record_limit;
            return cfg;
        };

        server.emplace(
            rt.primary(),
            ruvia::http_server_callbacks{
                .request_stream_ = [router_ptr](ruvia::request_stream& s) {
            return router_ptr->dispatch(s);
        },
                .connection_ = [](ruvia::server_connection& conn) -> ruvia::task<void> {
            std::string acc;
            while (auto chunk = co_await conn.read_text()) {
                acc.append(*chunk);
            }
            acc.push_back('|');
            acc.append(format_ktls_flags(conn.tls()));
            co_await conn.write(std::move(acc));
            co_await conn.finish();
        },
            });
        server->append_listener({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = on_port, .tls_ = make_tls_local(true), .dispatch_ = ruvia::http_dispatch::request_stream}});
        server->append_listener({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = off_port, .tls_ = make_tls_local(false), .dispatch_ = ruvia::http_dispatch::request_stream}});
        server->append_listener({.address_ = "127.0.0.1", .service_ = ruvia::https_service{.port_ = lim_port, .tls_ = make_tls_local(true, 6), .dispatch_ = ruvia::http_dispatch::request_stream}});
        server->append_listener({.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = raw_port, .tls_ = ruvia::connection_tls{.config_ = make_tls_local(true), .alpn_ = {"ktls-raw/1"}}}});
        co_await server->start();
    }());

    auto make_tls = [&](bool ktls, std::uint64_t record_limit = ruvia::max_outgoing_tls_records) {
        auto cfg = tls_cfg(identity);
        cfg.ktls_ = ktls;
        cfg.max_outgoing_records_ = record_limit;
        return cfg;
    };

    // replace_tls_identities rejects mutating ktls_ at runtime.
    const ruvia::listener_endpoint on_listener{.address_ = "127.0.0.1", .port_ = on_port};
    EXPECT_THROW(rt.call0(server->replace_tls_identities(on_listener, make_tls(false))), std::invalid_argument);
    EXPECT_NO_THROW(rt.call0(server->replace_tls_identities(on_listener, make_tls(true))));

    // Also verify ChaCha20-Poly1305 negotiates and serves seamlessly (automatic user-space fallback if kernel/headers lack ChaCha20 kTLS).
    {
        asio::io_context raw_io;
        auto chacha_ctx = make_tls_client_ctx(&identity.ca_file_, TLS1_2_VERSION, "ECDHE-RSA-CHACHA20-POLY1305");
        asio::error_code ec;
        auto s = dial_tls(raw_io, chacha_ctx, asio::ip::tcp::endpoint(asio::ip::address_v4::loopback(), on_port), "localhost", true, "\x08http/1.1", ec);
        ASSERT_FALSE(ec);
        asio::write(s, asio::buffer(std::string_view("GET /ktls-state HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")), ec);
        ASSERT_FALSE(ec);
        const auto resp = ruvia::test::read_to_end(s, ec);
        EXPECT_TRUE(ec == asio::error::eof && resp.find("|" + large_payload) != std::string::npos);
    }

    const auto expected_flag_str = [](bool ktls) {
        return ktls ? std::string("ks=1,kr=1") : std::string("ks=0,kr=0");
    };

    const auto client_loop = rt.loops_[1];
    auto run_client = [&](auto&& fn) {
        client_loop.submit(fn()).take_value().take_value();
    };

    const auto verify_http_suite = [&](std::uint16_t port, bool client_ktls, bool server_ktls, ruvia::http_client_versions versions, ruvia::http_protocol_version expected_proto) {
        run_client([&]() -> ruvia::task<void> {
            const auto origin = "https://localhost:" + std::to_string(port);
            ruvia::http_client_config cfg{
                .base_url_ = origin,
                .versions_ = versions,
            };
            cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
            cfg.tls_.options_.ktls_ = client_ktls;
            ruvia::http_client client(client_loop, cfg);

            const bool exp_cli = client_ktls && expect_ktls;
            const bool exp_srv = server_ktls && expect_ktls;

            // 1. Buffered large multi-record response.
            {
                auto resp = unwrap_client(co_await client.executor().get("/ktls-state").send());
                EXPECT_EQ(resp.protocol_version(), expected_proto);
                EXPECT_EQ(resp.connection_info().ktls_send_, exp_cli);
                EXPECT_EQ(resp.connection_info().ktls_recv_, exp_cli);
                const auto body = unwrap_client(co_await resp.bytes());
                EXPECT_EQ(body.text(), expected_flag_str(exp_srv) + "|" + large_payload);
            }

            // 2. Large file response (triggers Linux sendfile directly into SOL_TLS on HTTP/1.1 + kTLS TX) over reused connection.
            {
                auto resp = unwrap_client(co_await client.executor().get("/ktls-file").send());
                EXPECT_EQ(resp.protocol_version(), expected_proto);
                EXPECT_TRUE(resp.connection_info().reused_);
                EXPECT_EQ(resp.connection_info().ktls_send_, exp_cli);
                EXPECT_EQ(resp.connection_info().ktls_recv_, exp_cli);
                const auto body = unwrap_client(co_await resp.bytes());
                EXPECT_EQ(body.text(), file_payload);
            }

            // 3. Streamed response combining write_file_some (kTLS sendfile) + scattered writev.
            {
                auto resp = unwrap_client(co_await client.executor().get("/ktls-stream").send());
                EXPECT_EQ(resp.protocol_version(), expected_proto);
                EXPECT_EQ(resp.connection_info().ktls_send_, exp_cli);
                EXPECT_EQ(resp.connection_info().ktls_recv_, exp_cli);
                const auto body = unwrap_client(co_await resp.bytes());
                const std::string expected_stream = expected_flag_str(exp_srv) + "|" + stream_slice + std::string(9000, 'M') + std::string(9000, 'N');
                EXPECT_EQ(body.text(), expected_stream);
            }

            // 4. WebSocket over TLS (small + >32 KiB zero-copy gather frames).
            {
                auto ws = unwrap_client(co_await client.executor().websocket("/ktls-ws").connect());
                const auto banner = unwrap_client(co_await ws.read());
                EXPECT_TRUE(banner.has_value());
                if (banner) {
                    EXPECT_EQ(banner->text(), expected_flag_str(exp_srv));
                }

                check_client(co_await ws.text("small-ktls-frame"));
                const auto small_echo = unwrap_client(co_await ws.read());
                EXPECT_TRUE(small_echo && small_echo->is_text());
                if (small_echo) {
                    EXPECT_EQ(small_echo->text(), "small-ktls-frame");
                }

                check_client(co_await ws.binary(bytes_of(ws_large)));
                const auto large_echo = unwrap_client(co_await ws.read());
                EXPECT_TRUE(large_echo && large_echo->is_binary());
                if (large_echo) {
                    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(large_echo->bytes().data()), large_echo->bytes().size()), ws_large);
                }

                check_client(co_await ws.close());
                EXPECT_FALSE(unwrap_client(co_await ws.read()).has_value());
            }

            // 5. CONNECT tunnel over TLS (full-duplex write + send half-close + read to EOF).
            {
                auto opened = unwrap_client(co_await client.executor().connect("echo.test:443").open());
                auto* tun = opened.tunnel();
                EXPECT_NE(tun, nullptr);
                if (tun != nullptr) {
                    EXPECT_EQ(tun->connection_info().ktls_send_, exp_cli);
                    EXPECT_EQ(tun->connection_info().ktls_recv_, exp_cli);
                    check_client(co_await tun->stream().write(std::string_view(tunnel_large)));
                    check_client(co_await tun->stream().finish());
                    std::string received;
                    while (auto chunk = unwrap_client(co_await tun->stream().read_text())) {
                        received.append(*chunk);
                    }
                    EXPECT_EQ(received, expected_flag_str(exp_srv) + "|" + tunnel_large);
                }
            }

            co_await client.shutdown();
        });
    };

    // HTTP/1.1: both enabled, server disabled, client disabled.
    verify_http_suite(on_port, true, true, {.http1_ = true, .http2_ = false}, ruvia::http_protocol_version::http11);
    verify_http_suite(off_port, true, false, {.http1_ = true, .http2_ = false}, ruvia::http_protocol_version::http11);
    verify_http_suite(on_port, false, true, {.http1_ = true, .http2_ = false}, ruvia::http_protocol_version::http11);

#if defined(RUVIA_ENABLE_HTTP2)
    // HTTP/2 over TLS: both enabled and asymmetric opt-out.
    verify_http_suite(on_port, true, true, {.http1_ = false, .http2_ = true}, ruvia::http_protocol_version::http2);
    verify_http_suite(off_port, false, false, {.http1_ = false, .http2_ = true}, ruvia::http_protocol_version::http2);
#endif

    // Raw tcp_client <-> server_connection with writev + half-close finish(), kTLS on and off.
    for (const bool cli_ktls : {true, false}) {
        run_client([&]() -> ruvia::task<void> {
            ruvia::tcp_client_config tcp_cfg{
                .host_ = "127.0.0.1",
                .port_ = ruvia::port_number(raw_port),
                .alpn_ = {"ktls-raw/1"},
            };
            tcp_cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
            tcp_cfg.tls_.options_.server_name_ = "localhost";
            tcp_cfg.tls_.options_.ktls_ = cli_ktls;
            ruvia::tcp_client raw_client(client_loop, tcp_cfg);
            EXPECT_THROW((void)raw_client.ktls_send(), std::logic_error);
            EXPECT_THROW((void)raw_client.ktls_recv(), std::logic_error);

            check_client(co_await raw_client.connect());
            EXPECT_EQ(raw_client.alpn(), "ktls-raw/1");
            EXPECT_EQ(raw_client.ktls_send(), cli_ktls && expect_ktls);
            EXPECT_EQ(raw_client.ktls_recv(), cli_ktls && expect_ktls);

            std::vector<ruvia::outbound_bytes> parts;
            parts.emplace_back(std::string_view(tunnel_large).substr(0, 5000));
            parts.emplace_back(std::string_view(tunnel_large).substr(5000));
            check_client(co_await raw_client.writev(std::move(parts)));
            check_client(co_await raw_client.finish());

            std::string echoed;
            while (const auto chunk = unwrap_client(co_await raw_client.read_text())) {
                echoed.append(*chunk);
            }
            EXPECT_EQ(echoed, tunnel_large + "|" + expected_flag_str(expect_ktls));
            co_await raw_client.shutdown();
        });
    }

    // Outgoing TLS record budget enforcement under active kTLS + sendfile.
    run_client([&]() -> ruvia::task<void> {
        const auto lim_origin = "https://localhost:" + std::to_string(lim_port);
        ruvia::http_client_config cfg{
            .base_url_ = lim_origin,
            .versions_ = {.http1_ = true, .http2_ = false},
        };
        cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_};
        ruvia::http_client client(client_loop, cfg);
        auto resp = co_await client.executor().get("/ktls-file").send();
        if (resp) {
            const auto body = co_await resp->bytes();
            EXPECT_FALSE(body.has_value());
        }
        co_await client.shutdown();
    });

    rt.call0([&]() -> ruvia::task<void> {
        co_await server->shutdown();
        server.reset();
        router_ptr.reset();
    }());
}

}  // namespace tls_paths_test
