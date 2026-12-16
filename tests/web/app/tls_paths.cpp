#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read_until.hpp>
#include <asio/ssl/error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/client_tls.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/controller.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http_client.h"
#endif
#include "ruvia/streaming.h"
#include "worker_task_fixture.h"
namespace tls_paths_test {

using namespace std::chrono_literals;

// A bound far above any cooperative yield of the worker, so only a starved
// control lane reaches it; the tail spans many TLS records.
constexpr std::size_t hot_stream_writes = std::size_t{16} * 1024;
constexpr std::size_t hot_stream_tail_bytes = std::size_t{1024} * 1024;

class tls_path_controller final {
public:
    RUVIA_ROUTES_BEGIN(tls_path_controller)
    RUVIA_GET("/tls", secure);
    RUVIA_GET("/tls-peer", peer_identity);
    RUVIA_GET("/tls-truncated", truncated);
    RUVIA_GET("/tls-hot-stream", hot_stream);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> secure(ruvia::context& context) {
        co_return context.text(std::string_view("secure"));
    }

    ruvia::task<ruvia::http_response> peer_identity(ruvia::context& context) {
        const auto connection = context.connection();
        const auto subject = connection.tls()->client_certificate_subject();
        co_return context.text(!subject ? std::string_view("absent") : (subject->empty() ? std::string_view("present-empty") : *subject));
    }

    // Commits the response, then fails before the body is complete.
    ruvia::task<void> truncated(ruvia::context& context) {
        if (co_await context.stream_text().commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        co_await context.stream().write("partial");
        throw std::runtime_error("upstream failed");
    }

    // Writes the peer takes at once must still let the worker run its
    // control lane; a body spanning many TLS records then arrives whole.
    ruvia::task<void> hot_stream(ruvia::context& context) {
        if (co_await context.stream_text().commit() == ruvia::stream_commit_result::completed) {
            co_return;
        }
        auto control_ran = std::make_shared<bool>(false);
        if (!context.worker().defer_completion([control_ran] {
            *control_ran = true;
        })) {
            throw std::runtime_error("cannot defer the TLS control completion");
        }
        auto& writer = context.stream();
        for (std::size_t written = 0; !*control_ran && written != hot_stream_writes; ++written) {
            co_await writer.write("x");
        }
        co_await writer.write(*control_ran ? "|control-ran|" : "|control-starved|");
        co_await writer.write(std::string(hot_stream_tail_bytes, 'y'));
        co_await writer.finish();
    }
};

// A directory whose name no legacy ANSI code page can represent: CJK,
// Cyrillic and a character outside the Basic Multilingual Plane.
class non_ascii_directory final {
public:
    non_ascii_directory() :
        directory_("ruvia-tls-\xe8\xaf\x81\xe4\xb9\xa6-\xd1\x82\xd0\xb5\xd1\x81\xd1\x82-\xf0\x9f\x94\x92") {}

    non_ascii_directory(const non_ascii_directory&) = delete;
    non_ascii_directory& operator=(const non_ascii_directory&) = delete;

    [[nodiscard]] std::filesystem::path file(std::u8string_view name) const {
        return directory_.path() / std::filesystem::path(name);
    }

private:
    ruvia::test::scoped_temp_directory directory_;
};

// Written through the native path API, independent of the server's loader.
void write_file(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream output(path, std::ios::binary);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!output) {
        throw std::runtime_error("cannot write TLS test file");
    }
}

std::string encrypted_private_key(ruvia::test::tls_identity& identity, std::string_view password) {
    const std::unique_ptr<BIO, decltype(&BIO_free)> output(BIO_new(BIO_s_mem()), BIO_free);
    if (!output || ruvia::test::write_tls_private_key(output.get(), SSL_CTX_get0_privatekey(identity.context_.native_handle()), password, true) != 1) {
        throw std::runtime_error("cannot encrypt TLS test private key");
    }
    char* data = nullptr;
    const auto size = BIO_get_mem_data(output.get(), &data);
    if (size <= 0 || data == nullptr) {
        throw std::runtime_error("cannot read encrypted TLS test private key");
    }
    return std::string(data, static_cast<std::size_t>(size));
}

// A verified identity may have no Subject attributes (RFC 5280 section 4.1.2.6).
// A separate, conforming CA avoids relying on direct trust of an empty-subject
// leaf. The existing named test identity remains separately trusted.
asio::ssl::context empty_subject_client(ruvia::test::tls_identity& issuer, const std::filesystem::path& trust_bundle) {
    auto* const key = SSL_CTX_get0_privatekey(issuer.context_.native_handle());
    const auto authority = std::unique_ptr<X509, decltype(&X509_free)>(X509_new(), X509_free);
    const auto authority_name = std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)>(X509_NAME_new(), X509_NAME_free);
    if (!authority || !authority_name || X509_set_version(authority.get(), 2) != 1 || ASN1_INTEGER_set(X509_get_serialNumber(authority.get()), 3) != 1 || !X509_gmtime_adj(X509_getm_notBefore(authority.get()), -60) || !X509_gmtime_adj(X509_getm_notAfter(authority.get()), 86400) || X509_set_pubkey(authority.get(), key) != 1 || X509_NAME_add_entry_by_txt(authority_name.get(), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("empty-subject-client-ca"), -1, -1, 0) != 1 || X509_set_subject_name(authority.get(), authority_name.get()) != 1 || X509_set_issuer_name(authority.get(), authority_name.get()) != 1) {
        throw std::runtime_error("cannot create empty-subject client CA");
    }
    X509V3_CTX authority_context{};
    X509V3_set_ctx(&authority_context, authority.get(), authority.get(), nullptr, nullptr, 0);
    const auto constraints = std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)>(X509V3_EXT_nconf_nid(nullptr, &authority_context, NID_basic_constraints, "critical,CA:TRUE"), X509_EXTENSION_free);
    if (!constraints || X509_add_ext(authority.get(), constraints.get(), -1) != 1 || ruvia::test::sign_tls_certificate(authority.get(), key) <= 0) {
        throw std::runtime_error("cannot sign empty-subject client CA");
    }
    const auto certificate = std::unique_ptr<X509, decltype(&X509_free)>(X509_new(), X509_free);
    const auto subject = std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)>(X509_NAME_new(), X509_NAME_free);
    if (!certificate || !subject || X509_set_version(certificate.get(), 2) != 1 || ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 2) != 1 || !X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60) || !X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 86400) || X509_set_pubkey(certificate.get(), key) != 1 || X509_set_subject_name(certificate.get(), subject.get()) != 1 || X509_set_issuer_name(certificate.get(), authority_name.get()) != 1) {
        throw std::runtime_error("cannot create empty-subject client identity");
    }
    X509V3_CTX extension_context{};
    X509V3_set_ctx(&extension_context, authority.get(), certificate.get(), nullptr, nullptr, 0);
    const auto alternative_name = std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)>(X509V3_EXT_nconf_nid(nullptr, &extension_context, NID_subject_alt_name, "critical,URI:urn:ruvia:test:client"), X509_EXTENSION_free);
    if (!alternative_name || X509_add_ext(certificate.get(), alternative_name.get(), -1) != 1 || ruvia::test::sign_tls_certificate(certificate.get(), key) <= 0) {
        throw std::runtime_error("cannot sign empty-subject client identity");
    }
    asio::ssl::context client(asio::ssl::context::tls_client);
    if (SSL_CTX_use_certificate(client.native_handle(), certificate.get()) != 1 || SSL_CTX_use_PrivateKey(client.native_handle(), key) != 1) {
        throw std::runtime_error("cannot load empty-subject client identity");
    }
    const auto encoded = std::unique_ptr<BIO, decltype(&BIO_free)>(BIO_new(BIO_s_mem()), BIO_free);
    if (!encoded || PEM_write_bio_X509(encoded.get(), authority.get()) != 1) {
        throw std::runtime_error("cannot encode empty-subject client certificate");
    }
    char* bytes = nullptr;
    const auto size = BIO_get_mem_data(encoded.get(), &bytes);
    std::ofstream output(trust_bundle, std::ios::binary | std::ios::app);
    if (size <= 0 || bytes == nullptr || !output.write(bytes, size)) {
        throw std::runtime_error("cannot trust empty-subject client certificate");
    }
    return client;
}

template <typename fn_type>
bool throws_system_error(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::system_error&) {
        return true;
    }
}

// The peer deliberately permits legacy algorithms so TLS 1.0 and 1.1 rejection
// exercises the listener, not the test client's defaults.
void configure_client_version(asio::ssl::context& context, int version) {
    if (version == 0) {
        return;
    }
    if (SSL_CTX_set_min_proto_version(context.native_handle(), version) != 1 || SSL_CTX_set_max_proto_version(context.native_handle(), version) != 1) {
        throw std::runtime_error("cannot configure the TLS test client version");
    }
    if (version <= TLS1_1_VERSION) {
        SSL_CTX_set_security_level(context.native_handle(), 0);
    }
}

// Verifies the server chain against the test CA; `host` is both the SNI name
// and, when `verify_host` is set, the name the certificate must match.
std::string https_get(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, const std::filesystem::path& ca_file, const char* host, bool verify_host, std::string_view target = "/tls", SSL_CTX* client_identity = nullptr, int version = 0) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.load_verify_file(ca_file.string());
    client.set_verify_mode(asio::ssl::verify_peer);
    configure_client_version(client, version);
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
    if (client_identity != nullptr && (SSL_use_certificate(stream.native_handle(), SSL_CTX_get0_certificate(client_identity)) != 1 || SSL_use_PrivateKey(stream.native_handle(), SSL_CTX_get0_privatekey(client_identity)) != 1)) {
        throw std::runtime_error("cannot present TLS test client identity");
    }
    if (SSL_set_tlsext_host_name(stream.native_handle(), host) != 1 || (verify_host && SSL_set1_host(stream.native_handle(), host) != 1)) {
        return std::string{};
    }
    asio::error_code error;
    stream.next_layer().connect(endpoint, error);
    if (!error) {
        stream.handshake(asio::ssl::stream_base::client, error);
    }
    const auto request = std::string("GET ") + std::string(target) + " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n";
    if (!error) {
        asio::write(stream, asio::buffer(request), error);
    }
    std::string response{};
    std::array<char, 1024> buffer;
    while (!error) {
        const auto size = stream.read_some(asio::buffer(buffer), error);
        response.append(buffer.data(), size);
    }
    return response;
}

bool serves_secure_body(const std::string& response, std::string_view expected = "secure") {
    const auto body_start = response.find("\r\n\r\n");
    return response.starts_with("HTTP/1.1 200 ") && body_start != std::string::npos && std::string_view(response).substr(body_start + 4) == expected;
}

// The hot stream reports that the control lane ran before the stream gave up
// on it, and its many-record tail arrives byte for byte.
bool hot_stream_yields_then_completes(const std::string& response) {
    const auto body_start = response.find("\r\n\r\n");
    if (!response.starts_with("HTTP/1.1 200 ") || body_start == std::string::npos) {
        return false;
    }
    const auto body = std::string_view(response).substr(body_start + 4);
    return body.find("|control-ran|") != std::string_view::npos && static_cast<std::size_t>(std::count(body.begin(), body.end(), 'y')) == hot_stream_tail_bytes;
}

// RFC 9112 §9.8: an HTTP/1.0 response body is delimited by the close, so a
// stream that fails after its head must end without close_notify; a clean TLS
// close would make the truncated body read as complete.
bool truncated_close_delimited_stream_lacks_close_notify(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.set_verify_mode(asio::ssl::verify_none);
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
    asio::error_code error;
    stream.next_layer().connect(endpoint, error);
    if (!error) {
        stream.handshake(asio::ssl::stream_base::client, error);
    }
    constexpr std::string_view request = "GET /tls-truncated HTTP/1.0\r\nHost: localhost\r\n\r\n";
    if (!error) {
        asio::write(stream, asio::buffer(request), error);
    }
    if (error) {
        return false;
    }
    std::string response{};
    std::array<char, 1024> buffer;
    while (!error) {
        const auto size = stream.read_some(asio::buffer(buffer), error);
        response.append(buffer.data(), size);
    }
    return response.starts_with("HTTP/1.1 200 ") && response.ends_with("\r\n\r\npartial") && error == asio::ssl::error::stream_truncated;
}

struct alpn_handshake final {
    asio::error_code error_;
    std::string selected_{};
    std::string response_{};
};

// Handshakes with a verified localhost certificate and exchanges a request
// whenever the selected protocol is HTTP/1.1 (including the no-ALPN default).
alpn_handshake negotiate_alpn(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, const std::filesystem::path& ca_file, std::string_view protocols, int version) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.load_verify_file(ca_file.string());
    client.set_verify_mode(asio::ssl::verify_peer);
    configure_client_version(client, version);
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
    auto* native = stream.native_handle();
    if (SSL_set_tlsext_host_name(native, "localhost") != 1 || SSL_set1_host(native, "localhost") != 1 ||
        (!protocols.empty() && SSL_set_alpn_protos(native, reinterpret_cast<const unsigned char*>(protocols.data()), static_cast<unsigned int>(protocols.size())) != 0)) {
        throw std::runtime_error("cannot configure ALPN test client");
    }
    alpn_handshake result;
    stream.next_layer().connect(endpoint, result.error_);
    if (!result.error_) {
        stream.handshake(asio::ssl::stream_base::client, result.error_);
    }
    if (!result.error_) {
        const unsigned char* selected = nullptr;
        unsigned int size = 0;
        SSL_get0_alpn_selected(native, &selected, &size);
        if (size != 0) {
            result.selected_.assign(reinterpret_cast<const char*>(selected), size);
        }
        if (result.selected_ == "http/1.1" || result.selected_.empty()) {
            constexpr std::string_view request = "GET /tls HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
            asio::write(stream, asio::buffer(request));
            result.response_ = ruvia::test::read_to_end(stream);
        }
    }
    return result;
}

// RFC 7301 §3.2: a client offering no protocol the server speaks gets a fatal
// no_application_protocol alert rather than a connection without ALPN.
bool refuses_with_no_application_protocol(const alpn_handshake& handshake) {
    return handshake.error_.category() == asio::error::get_ssl_category() && ERR_GET_REASON(static_cast<unsigned long>(handshake.error_.value())) == SSL_R_TLSV1_ALERT_NO_APPLICATION_PROTOCOL;
}

bool bounded_tls_connection_ends(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, int version) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.set_verify_mode(asio::ssl::verify_none);
    configure_client_version(client, version);
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
    std::error_code error;
    stream.next_layer().connect(endpoint, error);
    if (error) {
        return false;
    }
    stream.handshake(asio::ssl::stream_base::client, error);
    if (error) {
        return false;
    }
    unsigned completed = 0;
    for (; completed != 64; ++completed) {
        if (version == TLS1_3_VERSION && completed % 4 == 0 && SSL_key_update(stream.native_handle(), SSL_KEY_UPDATE_REQUESTED) != 1) {
            return false;
        }
        error.clear();
        constexpr std::string_view request = "GET /tls HTTP/1.1\r\nHost: localhost\r\n\r\n";
        asio::write(stream, asio::buffer(request), error);
        if (error) {
            return completed != 0;
        }
        bool done = false;
        std::string response{};
        asio::async_read_until(stream, asio::dynamic_buffer(response), "\r\n\r\nsecure", [&](const std::error_code& result, std::size_t) {
            error = result;
            done = true;
        });
        io.restart();
        io.run_for(1s);
        if (!done) {
            stream.next_layer().close();
            io.restart();
            io.run();
            return false;
        }
        if (error) {
            return completed != 0;
        }
    }
    return false;
}

// A client context that authenticates nothing; tests choose version and offer.
asio::ssl::context cipher_client(const char* cipher_suites, int version) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.set_verify_mode(asio::ssl::verify_none);
    configure_client_version(client, version);
    if (SSL_CTX_set_cipher_list(client.native_handle(), cipher_suites) != 1) {
        throw std::runtime_error("cannot configure the TLS test client ciphers");
    }
    return client;
}

// The suite selected from the client's offer; empty when the handshake fails.
std::string selected_cipher(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, const char* offer, int version = TLS1_2_VERSION, const char* host = "localhost") {
    auto client = cipher_client(offer, version);
    asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
    if (SSL_set_tlsext_host_name(stream.native_handle(), host) != 1) {
        throw std::runtime_error("cannot configure the TLS test SNI");
    }
    asio::error_code error;
    stream.next_layer().connect(endpoint, error);
    if (!error) {
        stream.handshake(asio::ssl::stream_base::client, error);
    }
    if (error) {
        return std::string{};
    }
    return std::string(SSL_get_cipher_name(stream.native_handle()));
}

// 在指定 TLS 版本下建立会话，再以第二个 SNI 尝试恢复。
bool resumes_tls_session_under(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, int version, const char* first, const char* second) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.set_verify_mode(asio::ssl::verify_none);
    configure_client_version(client, version);
    std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)> session(nullptr, SSL_SESSION_free);
    for (const char* name : {first, second}) {
        asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
        if (SSL_set_tlsext_host_name(stream.native_handle(), name) != 1 || (session && SSL_set_session(stream.native_handle(), session.get()) != 1)) {
            throw std::runtime_error("cannot prepare the TLS resumption client");
        }
        asio::error_code error;
        stream.next_layer().connect(endpoint, error);
        if (!error) {
            stream.handshake(asio::ssl::stream_base::client, error);
        }
        if (error) {
            throw std::system_error(error, "TLS resumption handshake failed");
        }
        if (session) {
            return SSL_session_reused(stream.native_handle()) == 1;
        }
        if (version == TLS1_3_VERSION) {
            // TLS 1.3 的 ticket 在握手后发送；读取实际响应以处理 NewSessionTicket。
            const auto request = std::string("GET /tls HTTP/1.1\r\nHost: ") + name + "\r\nConnection: close\r\n\r\n";
            asio::write(stream, asio::buffer(request), error);
            std::array<char, 1024> buffer;
            while (!error) {
                (void)stream.read_some(asio::buffer(buffer), error);
            }
            if (error != asio::error::eof) {
                throw std::system_error(error, "TLS session ticket read failed");
            }
        }
        session.reset(SSL_get1_session(stream.native_handle()));
        if (!session || SSL_SESSION_is_resumable(session.get()) != 1) {
            throw std::runtime_error("TLS session is not resumable");
        }
        // A session whose SSL is freed without a local shutdown is marked
        // unresumable; record a clean local close instead.
        SSL_set_shutdown(stream.native_handle(), SSL_SENT_SHUTDOWN);
    }
    return false;
}

// Model a client that consumes each TLS 1.3 ticket once instead of repeatedly
// offering the same session. Each resumed exchange must replenish the chain.
bool resumes_with_fresh_tls13_tickets(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, const std::filesystem::path& ca_file) {
    asio::ssl::context client(asio::ssl::context::tls_client);
    client.load_verify_file(ca_file.string());
    client.set_verify_mode(asio::ssl::verify_peer);
    configure_client_version(client, TLS1_3_VERSION);
    (void)SSL_CTX_set_session_cache_mode(client.native_handle(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
    // Asio owns SSL's app_data slot for its verify callback.
    static const int ticket_slot = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    if (ticket_slot < 0) {
        throw std::runtime_error("cannot allocate the TLS ticket test slot");
    }
    using owned_session = std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)>;
    owned_session next(nullptr, SSL_SESSION_free);
    SSL_CTX_sess_set_new_cb(client.native_handle(), [](SSL* ssl, SSL_SESSION* session) {
        auto* target = static_cast<owned_session*>(SSL_get_ex_data(ssl, ticket_slot));
        if (target != nullptr && SSL_SESSION_up_ref(session) == 1) {
            target->reset(session);
        }
        return 0;
    });
    for (unsigned round = 0; round != 3; ++round) {
        auto offered = std::move(next);
        if (round != 0 && !offered) {
            return false;
        }
        asio::ssl::stream<asio::ip::tcp::socket> stream(io, client);
        auto* const native = stream.native_handle();
        if (SSL_set_ex_data(native, ticket_slot, &next) != 1 || SSL_set_tlsext_host_name(native, "localhost") != 1 || SSL_set1_host(native, "localhost") != 1 || (offered && SSL_set_session(native, offered.get()) != 1)) {
            throw std::runtime_error("cannot prepare the single-use TLS ticket client");
        }
        asio::error_code error;
        stream.next_layer().connect(endpoint, error);
        if (!error) {
            stream.handshake(asio::ssl::stream_base::client, error);
        }
        if (error) {
            throw std::system_error(error, "single-use TLS ticket handshake failed");
        }
        if ((round != 0) != (SSL_session_reused(native) == 1)) {
            return false;
        }
        constexpr std::string_view request = "GET /tls HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        asio::write(stream, asio::buffer(request), error);
        std::string response;
        std::array<char, 1024> buffer;
        while (!error) {
            const auto size = stream.read_some(asio::buffer(buffer), error);
            response.append(buffer.data(), size);
        }
        if (error != asio::error::eof || !serves_secure_body(response)) {
            return false;
        }
        SSL_set_shutdown(native, SSL_get_shutdown(native) | SSL_SENT_SHUTDOWN);
    }
    return next && SSL_SESSION_is_resumable(next.get()) == 1;
}

// Every TLS file (certificate chain, encrypted private key, client CA bundle
// and the SNI identity) lives under a path that no ANSI code page can encode.
// Startup prepares the staged credentials off-worker and cleanses its password
// copy; the same listener must serve HTTPS on a second run without listen().
// TLS 1.0 and 1.1 are refused (RFC 8996 §2-3); TLS 1.2 stays ECDHE+AEAD
// in the server's order (RFC 9325 §4.1-4.2.1). Every supported version enforces
// the outgoing record budget and isolates resumed sessions by server_name.
TEST(Ruvia, https_serves_credentials_from_non_ascii_paths_across_runs) {
    // The SNI identity reuses this certificate, so it must also name sni.test
    // (RFC 9110 §7.4: other hosts get 421).
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,DNS:sni.test");
    ruvia::test::tls_identity elliptic_identity("ecdsa.test", "DNS:ecdsa.test", true);
    const non_ascii_directory directory;
    const auto certificate = directory.file(u8"\u8bc1\u4e66.pem");
    const auto private_key = directory.file(u8"\u79c1\u94a5-\U0001F511.pem");
    const auto client_ca = directory.file(u8"\u4fe1\u4efb-\u0434\u043e\u0432\u0435\u0440\u0438\u0435.pem");
    const std::string password{"correct horse battery staple"};
    std::filesystem::copy_file(identity.ca_file_, certificate);
    std::filesystem::copy_file(identity.ca_file_, client_ca);
    write_file(private_key, encrypted_private_key(identity, password));
    auto empty_client = empty_subject_client(identity, client_ca);

    asio::io_context io;
    ruvia::test::tcp_port_reservation reservation(io);
    const auto endpoint = reservation.endpoint();

    auto& app = ruvia::app();
    const auto listener = [&](std::string_view key_password, std::filesystem::path chain) {
        return ruvia::listen_config{
            .address_ = "127.0.0.1",
            .https_ = endpoint.port(),
            .tls_ = {
                .identities_ =
                    ruvia::tls_fixed_identities{
                        .primary_ =
                            {
                                .certificate_chain_file_ = std::move(chain),
                                .private_key_file_ = private_key,
                                .private_key_password_ = std::string(key_password),
                            },
                        .sni_ =
                            {
                                {
                                    .host_ = "sni.test",
                                    .identity_ =
                                        {
                                            .certificate_chain_file_ = certificate,
                                            .private_key_file_ = private_key,
                                            .private_key_password_ = password,
                                        },
                                },
                                {
                                    .host_ = "ecdsa.test",
                                    .identity_ =
                                        {
                                            .certificate_chain_file_ = elliptic_identity.ca_file_,
                                            .private_key_file_ = elliptic_identity.private_key_file(),
                                        },
                                },
                            },
                    },
                .client_certificates_ = {.ca_file_ = client_ca},
                .max_outgoing_records_ = 32,
            },
        };
    };
    // listen() owns configuration; credential failures belong to startup.
    app.set_workers({.worker_count_ = 1});
    app.set_listeners({listener("wrong password", certificate)});
    EXPECT_TRUE(throws_system_error([&] {
        app.run();
    }));
    app.set_listeners({listener(password, directory.file(u8"\u7f3a\u5931.pem"))});
    EXPECT_TRUE(throws_system_error([&] {
        app.run();
    }));

    static std::binary_semaphore started{0};
    app.set_workers({.worker_count_ = 1}).set_listeners({listener(password, certificate)}).add_start_hook([] {
        started.release();
    });
    for (int round = 0; round < 2; ++round) {
        ruvia::test::app_run runner(app);
        const bool ready = started.try_acquire_for(10s);
        EXPECT_TRUE(ready);
        if (ready) {
            EXPECT_TRUE(serves_secure_body(https_get(io, endpoint, identity.ca_file_, "localhost", true)));
            EXPECT_TRUE(serves_secure_body(https_get(io, endpoint, identity.ca_file_, "sni.test", false)));
            EXPECT_FALSE(serves_secure_body(https_get(io, endpoint, identity.ca_file_, "localhost", true, "/tls", nullptr, TLS1_1_VERSION)));
            for (const int version : {TLS1_VERSION, TLS1_1_VERSION}) {
                EXPECT_TRUE(selected_cipher(io, endpoint, "ECDHE-RSA-AES128-SHA", version).empty());
                EXPECT_TRUE(selected_cipher(io, endpoint, "ECDHE-ECDSA-AES128-SHA", version, "ecdsa.test").empty());
            }
            EXPECT_TRUE(serves_secure_body(https_get(io, endpoint, identity.ca_file_, "localhost", true, "/tls-peer"), "absent"));
            EXPECT_TRUE(serves_secure_body(https_get(io, endpoint, identity.ca_file_, "localhost", true, "/tls-peer", identity.context_.native_handle()), "CN=localhost"));
            EXPECT_TRUE(serves_secure_body(https_get(io, endpoint, identity.ca_file_, "localhost", true, "/tls-peer", empty_client.native_handle()), "present-empty"));
            EXPECT_TRUE(truncated_close_delimited_stream_lacks_close_notify(io, endpoint));
            EXPECT_EQ(negotiate_alpn(io, endpoint, identity.ca_file_, "\x08http/1.0", TLS1_3_VERSION).selected_, "http/1.0");
            EXPECT_EQ(negotiate_alpn(io, endpoint, identity.ca_file_, "\x08http/1.0\x08http/1.1", TLS1_3_VERSION).selected_, "http/1.1");
            EXPECT_TRUE(selected_cipher(io, endpoint, "AES128-SHA").empty());
            EXPECT_TRUE(selected_cipher(io, endpoint, "ECDHE-RSA-AES128-SHA").empty());
            EXPECT_TRUE(selected_cipher(io, endpoint, "ECDHE-ECDSA-AES128-SHA", TLS1_2_VERSION, "ecdsa.test").empty());
            EXPECT_EQ(selected_cipher(io, endpoint, "AES128-SHA:ECDHE-RSA-AES128-GCM-SHA256"), std::string("ECDHE-RSA-AES128-GCM-SHA256"));
            EXPECT_EQ(selected_cipher(io, endpoint, "ECDHE-RSA-AES128-SHA:ECDHE-RSA-AES128-GCM-SHA256"), std::string("ECDHE-RSA-AES128-GCM-SHA256"));
            EXPECT_EQ(selected_cipher(io, endpoint, "ECDHE-RSA-AES256-GCM-SHA384:ECDHE-RSA-AES128-GCM-SHA256"), std::string("ECDHE-RSA-AES128-GCM-SHA256"));
            for (const int version : {TLS1_2_VERSION, TLS1_3_VERSION}) {
                EXPECT_TRUE(bounded_tls_connection_ends(io, endpoint, version));
                EXPECT_TRUE(resumes_tls_session_under(io, endpoint, version, "localhost", "localhost"));
                EXPECT_TRUE(resumes_tls_session_under(io, endpoint, version, "sni.test", "SNI.test"));
                EXPECT_TRUE(!resumes_tls_session_under(io, endpoint, version, "localhost", "sni.test"));
                EXPECT_TRUE(!resumes_tls_session_under(io, endpoint, version, "localhost", "unknown.test"));
            }
            EXPECT_TRUE(resumes_with_fresh_tls13_tickets(io, endpoint, identity.ca_file_));
        }
        app.request_stop();
        runner.join();
    }
}

// TLS writes that complete within their initiation continue without a worker
// queue turn, yet a hot stream still yields to the worker's control lane, and
// a body spanning many TLS records still completes.
TEST(Ruvia, https_hot_stream_yields_to_worker_control_lane) {
    ruvia::test::tls_identity identity("localhost");
    asio::io_context io;
    ruvia::test::tcp_port_reservation reservation(io);
    const auto endpoint = reservation.endpoint();

    static std::binary_semaphore started{0};
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 1}).set_listeners({{.address_ = "127.0.0.1", .https_ = endpoint.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}}}).add_start_hook([] {
        started.release();
    });
    ruvia::test::app_run runner(app);
    const bool ready = started.try_acquire_for(10s);
    EXPECT_TRUE(ready);
    if (ready) {
        EXPECT_TRUE(hot_stream_yields_then_completes(https_get(io, endpoint, identity.ca_file_, "localhost", true, "/tls-hot-stream")));
    }
    app.request_stop();
    runner.join();
}

TEST(Ruvia, https_alpn_selects_only_served_http_versions) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    asio::io_context io;
    ruvia::test::tcp_port_reservation reservation(io);
    const auto endpoint = reservation.endpoint();

    static std::binary_semaphore started{0};
    auto& app = ruvia::app();
    app.set_workers({.worker_count_ = 1}).set_listeners({{.address_ = "127.0.0.1", .https_ = endpoint.port(), .tls_ = {.identities_ = ruvia::tls_fixed_identities{.primary_ = {.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()}}}}}).clear_start_hooks().add_start_hook([] {
        started.release();
    });
    {
        ruvia::test::app_run runner(app);
        if (started.try_acquire_for(10s)) {
            for (const int version : {TLS1_2_VERSION, TLS1_3_VERSION}) {
                SCOPED_TRACE(version);
                const auto negotiate = [&](std::string_view protocols) {
                    return negotiate_alpn(io, endpoint, identity.ca_file_, protocols, version);
                };
                const auto without_alpn = negotiate({});
                EXPECT_FALSE(without_alpn.error_);
                EXPECT_TRUE(without_alpn.selected_.empty());
                EXPECT_TRUE(serves_secure_body(without_alpn.response_));

                const auto http11 = negotiate("\x08http/1.1");
                EXPECT_FALSE(http11.error_);
                EXPECT_EQ(http11.selected_, "http/1.1");
                EXPECT_TRUE(serves_secure_body(http11.response_));
                EXPECT_TRUE(refuses_with_no_application_protocol(negotiate("\x02h3")));

                const auto mixed = negotiate("\x08http/1.1\x02h2");
                EXPECT_FALSE(mixed.error_);
#if defined(RUVIA_ENABLE_HTTP2)
                EXPECT_EQ(mixed.selected_, "h2");
                EXPECT_EQ(negotiate("\x02h2").selected_, "h2");
#else
                EXPECT_EQ(mixed.selected_, "http/1.1");
                EXPECT_TRUE(serves_secure_body(mixed.response_));
                EXPECT_TRUE(refuses_with_no_application_protocol(negotiate("\x02h2")));
#endif
            }
#if defined(RUVIA_ENABLE_HTTP2)
            auto attachment = ruvia::event_loop_attachment(io);
            const auto get_http2 = [&]() -> ruvia::task<void> {
                const auto origin = "https://127.0.0.1:" + std::to_string(endpoint.port());
                ruvia::http_client_config config{.base_url_ = origin, .versions_ = {.http1_ = false}};
                config.tls_.ca_file_ = identity.ca_file_;
                ruvia::http_client client(attachment.loop(), config);
                auto response = co_await client.executor().get("/tls").send();
                EXPECT_TRUE(response.has_value());
                if (response) {
                    EXPECT_EQ(response->status(), ruvia::http_status::ok);
                    EXPECT_EQ(response->protocol_version(), ruvia::http_protocol_version::http2);
                    const auto content = co_await response->bytes();
                    EXPECT_TRUE(content.has_value());
                    if (content) {
                        EXPECT_EQ(content->text(), "secure");
                    }
                }
                co_await client.shutdown();
            };
            ruvia::test::run_worker_tasks(attachment, get_http2());
#endif
        } else {
            ADD_FAILURE() << "HTTPS listener did not start";
        }
        app.request_stop();
        runner.join();
    }
    app.clear_start_hooks();
}

TEST(Ruvia, default_trust_store_loads_unicode_cert_dir_and_deduplicates_crl) {
    ruvia::test::tls_identity identity("localhost", "DNS:localhost,IP:127.0.0.1");
    auto* const ca_cert = SSL_CTX_get0_certificate(identity.context_.native_handle());
    auto* const ca_key = SSL_CTX_get0_privatekey(identity.context_.native_handle());
    ASSERT_NE(ca_cert, nullptr);
    ASSERT_NE(ca_key, nullptr);

    int hashed = 0;
    const unsigned long subject_hash = X509_NAME_hash_ex(X509_get_subject_name(ca_cert), nullptr, nullptr, &hashed);
    ASSERT_EQ(hashed, 1);

    const std::unique_ptr<X509_CRL, decltype(&X509_CRL_free)> crl(X509_CRL_new(), &X509_CRL_free);
    const std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> last_update(ASN1_TIME_new(), &ASN1_TIME_free);
    const std::unique_ptr<ASN1_TIME, decltype(&ASN1_TIME_free)> next_update(ASN1_TIME_new(), &ASN1_TIME_free);
    ASSERT_TRUE(crl && last_update && next_update);
    ASSERT_NE(X509_gmtime_adj(last_update.get(), -60), nullptr);
    ASSERT_NE(X509_gmtime_adj(next_update.get(), 86400), nullptr);
    ASSERT_EQ(X509_CRL_set_version(crl.get(), 1), 1);
    ASSERT_EQ(X509_CRL_set_issuer_name(crl.get(), X509_get_subject_name(ca_cert)), 1);
    ASSERT_EQ(X509_CRL_set1_lastUpdate(crl.get(), last_update.get()), 1);
    ASSERT_EQ(X509_CRL_set1_nextUpdate(crl.get(), next_update.get()), 1);
    ASSERT_GT(X509_CRL_sign(crl.get(), ca_key, EVP_sha256()), 0);

    const auto encode_pem = [](auto&& write_fn) {
        const std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), &BIO_free);
        if (!bio || write_fn(bio.get()) != 1) {
            throw std::runtime_error("cannot encode PEM trust object");
        }
        char* data = nullptr;
        const long len = BIO_get_mem_data(bio.get(), &data);
        if (len <= 0 || data == nullptr) {
            throw std::runtime_error("cannot read encoded PEM trust object");
        }
        return std::string(data, static_cast<std::size_t>(len));
    };
    const std::string cert_pem = encode_pem([&](BIO* bio) {
        return PEM_write_bio_X509(bio, ca_cert);
    });
    const std::string crl_pem = encode_pem([&](BIO* bio) {
        return PEM_write_bio_X509_CRL(bio, crl.get());
    });

    non_ascii_directory unicode_dir;
    const auto bundle_path = unicode_dir.file(u8"bundle-\u8bc1\u4e66.pem");
    write_file(bundle_path, cert_pem + crl_pem);

    std::array<char, 24> hash_prefix{};
    ASSERT_EQ(std::snprintf(hash_prefix.data(), hash_prefix.size(), "%08lx", subject_hash), 8);
    const std::string prefix(hash_prefix.data(), 8);
    const auto to_u8 = [](std::string_view ascii) {
        return std::u8string(ascii.begin(), ascii.end());
    };
    write_file(unicode_dir.file(to_u8(prefix + ".0")), cert_pem);
    write_file(unicode_dir.file(to_u8(prefix + ".r0")), crl_pem);
    // Non-contiguous `.2` without `.1` must be skipped without failing.
    write_file(unicode_dir.file(to_u8(prefix + ".2")), "not a valid pem");

    const char* const cert_file_env = X509_get_default_cert_file_env();
    const char* const cert_dir_env = X509_get_default_cert_dir_env();
    const auto set_utf8_env = [](const char* key, const std::filesystem::path* target) {
#ifdef _WIN32
        const int key_len = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, key, -1, nullptr, 0);
        std::wstring wide_key(static_cast<std::size_t>(key_len - 1), L'\0');
        (void)::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, key, -1, wide_key.data(), key_len);
        if (target == nullptr) {
            (void)::_wputenv_s(wide_key.c_str(), L"");
        } else {
            (void)::_wputenv_s(wide_key.c_str(), target->native().c_str());
        }
#else
        if (target == nullptr) {
            (void)::unsetenv(key);
        } else {
            (void)::setenv(key, target->native().c_str(), 1);
        }
#endif
    };
    struct env_restore_guard final {
        const char* file_env_;
        const char* dir_env_;
        std::optional<std::filesystem::path> old_file_;
        std::optional<std::filesystem::path> old_dir_;
        decltype(set_utf8_env) restore_;
        ~env_restore_guard() {
            restore_(file_env_, old_file_ ? &*old_file_ : nullptr);
            restore_(dir_env_, old_dir_ ? &*old_dir_ : nullptr);
        }
    };
    const auto capture_env = [](const char* key) -> std::optional<std::filesystem::path> {
#ifdef _WIN32
        const int key_len = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, key, -1, nullptr, 0);
        std::wstring wide_key(static_cast<std::size_t>(key_len - 1), L'\0');
        (void)::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, key, -1, wide_key.data(), key_len);
        wchar_t* buf = nullptr;
        std::size_t count = 0;
        if (::_wdupenv_s(&buf, &count, wide_key.c_str()) != 0 || buf == nullptr) {
            std::free(buf);
            return std::nullopt;
        }
        const std::unique_ptr<wchar_t, decltype(&std::free)> holder(buf, &std::free);
        return std::filesystem::path(holder.get());
#else
        const char* val = std::getenv(key);
        return val != nullptr ? std::optional<std::filesystem::path>(val) : std::nullopt;
#endif
    };
    const env_restore_guard guard{cert_file_env, cert_dir_env, capture_env(cert_file_env), capture_env(cert_dir_env), set_utf8_env};
    const auto dir_path = bundle_path.parent_path();
    set_utf8_env(cert_file_env, &bundle_path);
    set_utf8_env(cert_dir_env, &dir_path);

    const auto trust = ruvia::tls_trust_store::load_default();
    asio::ssl::context verify_ctx(asio::ssl::context::tls_client);
    trust.install(*verify_ctx.native_handle());
    const std::unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> store_ctx(X509_STORE_CTX_new(), &X509_STORE_CTX_free);
    ASSERT_NE(store_ctx, nullptr);
    ASSERT_EQ(X509_STORE_CTX_init(store_ctx.get(), SSL_CTX_get_cert_store(verify_ctx.native_handle()), ca_cert, nullptr), 1);
    EXPECT_EQ(X509_verify_cert(store_ctx.get()), 1);
}

}  // namespace tls_paths_test
