#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <utility>

#include <asio/read_until.hpp>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "request_stream_fixture.h"
#include "ruvia/client_tls.h"
#include "ruvia/connection_info.h"
#include "ruvia/streaming.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http_client.h"
#endif

namespace tls_paths_test {

using namespace std::chrono_literals;
using namespace request_stream_test;
constexpr std::size_t hot_stream_writes = std::size_t{16} * 1024;
constexpr std::size_t hot_stream_tail_bytes = std::size_t{1024} * 1024;

void register_tls_routes(ruvia::router& r) {
    r.get("/tls", [](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
        co_return c.text("secure");
    });
    r.get("/tls-peer", [](ruvia::buffered_context& c) -> ruvia::task<ruvia::http_response> {
        const auto subject = c.connection().tls()->client_certificate_subject();
        co_return c.text(!subject ? std::string_view("absent") : (subject->empty() ? std::string_view("present-empty") : *subject));
    });
    r.stream("GET", "/tls-truncated", [](ruvia::stream_context& c) -> ruvia::task<void> {
        auto writer = co_await c.stream_text().commit();
        if (!writer) {
            co_return;
        }
        co_await writer->write("partial");
        throw std::runtime_error("upstream failed");
    });
    r.stream("GET", "/tls-hot-stream", [](ruvia::stream_context& c) -> ruvia::task<void> {
        auto w = co_await c.stream_text().commit();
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
    });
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
ruvia::task<void> verify_http2_client_get(const ruvia::event_loop_ref& loop, std::uint16_t port, std::filesystem::path ca_file) {
    const auto origin = "https://127.0.0.1:" + std::to_string(port);
    ruvia::http_client_config cfg{.base_url_ = origin, .versions_ = {.http1_ = false}};
    cfg.tls_.ca_file_ = std::move(ca_file);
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
                                                                         .primary_ = {.certificate_chain_file_ = std::move(chain), .private_key_file_ = key, .private_key_password_ = std::string(pw)},
                                                                         .sni_ = {
                                                                             {.host_ = "sni.test", .identity_ = {.certificate_chain_file_ = cert, .private_key_file_ = key, .private_key_password_ = password}},
                                                                             {.host_ = "ecdsa.test", .identity_ = {.certificate_chain_file_ = ec_identity.ca_file_, .private_key_file_ = ec_identity.private_key_file()}},
                                                                         },
                                                                     },
                                                                     .client_certificates_ = {.ca_file_ = client_ca},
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
    ruvia::test::run_on_loop([&](const ruvia::event_loop_ref& loop) {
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

}  // namespace tls_paths_test
