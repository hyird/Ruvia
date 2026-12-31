#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/read.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/error.hpp>
#include <openssl/types.h>

#include "ruvia/app.h"
#include "ruvia/context.h"
#include "ruvia/http_server.h"
#include "ruvia/middleware.h"
#include "ruvia/move_only_function.h"
#include "ruvia/router.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"
#if defined(RUVIA_ENABLE_HTTP2)
#include "ruvia/http2_connection.h"
#endif

namespace ruvia::test {

inline void close_socket(asio::ip::tcp::socket& socket) noexcept {
    std::error_code ignored;
    socket.cancel(ignored);
    socket.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
    socket.close(ignored);
}

class tcp_port_reservation final {
public:
    explicit tcp_port_reservation(asio::io_context& io);

    [[nodiscard]] asio::ip::tcp::endpoint endpoint() const {
        return endpoint_;
    }

private:
#if defined(_WIN32)
    struct close_lease final {
        void operator()(void* descriptor) const noexcept;
    };
    using port_lease = std::unique_ptr<void, close_lease>;
    port_lease lease_;
#elif defined(__APPLE__)
    struct close_lease final {
        void operator()(std::filesystem::path* path) const noexcept;
    };
    std::unique_ptr<std::filesystem::path, close_lease> lease_;
#endif
    asio::ip::tcp::acceptor socket_;
    asio::ip::tcp::endpoint endpoint_;
};

class udp_port_reservation final {
public:
    explicit udp_port_reservation(asio::io_context& io);
    udp_port_reservation(udp_port_reservation&&) noexcept = default;
    udp_port_reservation& operator=(udp_port_reservation&&) noexcept = default;
    udp_port_reservation(const udp_port_reservation&) = delete;
    udp_port_reservation& operator=(const udp_port_reservation&) = delete;

    [[nodiscard]] static std::optional<udp_port_reservation> try_reserve(asio::io_context& io, std::uint16_t port);

    [[nodiscard]] asio::ip::udp::endpoint endpoint() const {
        return endpoint_;
    }

private:
    explicit udp_port_reservation(asio::io_context& io, std::nullptr_t);
#if defined(_WIN32)
    struct close_lease final {
        void operator()(void* descriptor) const noexcept;
    };
    using port_lease = std::unique_ptr<void, close_lease>;
    port_lease lease_;
#endif
    asio::ip::udp::socket socket_;
    asio::ip::udp::endpoint endpoint_;
};

int sign_tls_certificate(X509* certificate, EVP_PKEY* key);
int write_tls_private_key(BIO* output, const EVP_PKEY* key, std::string_view password = {}, bool encrypted = false);

class tls_identity final {
    scoped_temp_directory directory_{"ruvia-client-tls"};

public:
    explicit tls_identity(const char* name);
    tls_identity(const char* common_name, std::string_view subject_alt_name, bool elliptic_curve = false);

    [[nodiscard]] const std::filesystem::path& private_key_file() const noexcept {
        return private_key_file_;
    }
    asio::ssl::context context_;
    std::filesystem::path ca_file_;

private:
    std::filesystem::path private_key_file_;
};

// Startup hooks remain caller-owned: application retains them across runs.
class app_run final {
public:
    explicit app_run(application& app);
    app_run(const app_run&) = delete;
    app_run& operator=(const app_run&) = delete;
    ~app_run();

    void join();
    [[nodiscard]] std::exception_ptr failure() const;

    [[nodiscard]] std::thread::id id() const noexcept {
        return thread_.get_id();
    }

private:
    application& app_;
    mutable std::mutex mutex_;
    std::exception_ptr failure_;
    std::atomic<bool> exited_{false};
    std::thread thread_;
};

template <typename stream_type>
[[nodiscard]] inline std::string read_to_end(stream_type& stream, asio::error_code& terminal_error) {
    std::string result{};
    std::array<char, 4096> bytes;
    terminal_error.clear();
    while (!terminal_error) {
        const auto count = stream.read_some(asio::buffer(bytes), terminal_error);
        result.append(bytes.data(), count);
    }
    return result;
}

template <typename stream_type>
[[nodiscard]] inline std::string read_to_end(stream_type& stream) {
    asio::error_code error;
    auto result = read_to_end(stream, error);
    if (error != asio::error::eof && error != asio::ssl::error::stream_truncated) {
        throw std::system_error(error);
    }
    return result;
}

[[nodiscard]] std::string exchange(asio::io_context& io, const asio::ip::tcp::endpoint& endpoint, std::string_view request);

template <typename predicate_type, typename representation_type, typename period_type>
inline void wait_until(predicate_type predicate, std::chrono::duration<representation_type, period_type> timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("test observation timed out");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

class http_server_fixture final {
public:
    explicit http_server_fixture(server_config config = {.connection_scan_interval_ = std::chrono::milliseconds(5)}, application_worker_config workers = {.worker_count_ = 1});

    [[nodiscard]] const asio::ip::tcp::endpoint& endpoint() const noexcept;
    void finish();

private:
    class server_runtime;
    static server_runtime& shared_runtime(const server_config& config, const application_worker_config& workers);

    server_runtime& runtime_;
};

struct standalone_server_options final {
    server_config server_{.connection_scan_interval_ = std::chrono::milliseconds(5)};
    worker_pool_options workers_{.worker_count_ = 1};
    http_server_callbacks callbacks_{};
    std::optional<trusted_proxy_config> trusted_proxies_{};
    // Defaults to loopback HTTP on the runner's reserved port. The runner
    // dispatches every HTTP service to its local router via request_stream_.
    std::optional<listen_config> listener_{};
};

// Runs an isolated single-worker http_server + router without touching
// ruvia::app() or static controller discovery.
class standalone_server_runner final {
public:
    using router_setup = move_only_function<void(router&)>;

    explicit standalone_server_runner(router_setup setup_router, standalone_server_options options = {});
    standalone_server_runner(const standalone_server_runner&) = delete;
    standalone_server_runner& operator=(const standalone_server_runner&) = delete;
    ~standalone_server_runner();

    [[nodiscard]] const asio::ip::tcp::endpoint& endpoint() const noexcept {
        return endpoint_;
    }
    [[nodiscard]] http_server_stats stats() const;
    void finish();
    void request_stop() noexcept;
    void shutdown();

private:
    asio::io_context port_io_;
    std::optional<tcp_port_reservation> reservation_;
    asio::ip::tcp::endpoint endpoint_{};
    worker_pool pool_;
    std::unique_ptr<router> router_;
    std::unique_ptr<http_server> server_;
    bool shut_down_{false};
};

template <typename callback_type>
class context_callback final {
public:
    static constexpr bool ruvia_runs_on_unmatched_requests = true;

    explicit context_callback(callback_type* callback) noexcept :
        callback_(callback) {}

    ruvia::task<void> invoke(ruvia::context& context_value, ruvia::next&) {
        co_await (*callback_)(context_value);
    }

private:
    callback_type* callback_;
};

template <typename callback_type>
[[nodiscard]] inline ruvia::dispatch_response with_context(const ruvia::test_request& request, callback_type&& callback) {
    ruvia::test_app app;
    app.use<context_callback<std::remove_reference_t<callback_type>>>(&callback);
    return app.dispatch(request);
}

#if defined(RUVIA_ENABLE_HTTP2)

void append_frame(std::string& wire, http2_frame_type type, std::uint8_t flags, http_stream_id stream_id, std::string_view payload);

struct received_frame final {
    http2_frame_header header_;
    std::string payload_{};
};

template <typename stream_type>
[[nodiscard]] inline received_frame read_frame(stream_type& stream, std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt) {
    auto& socket = stream.lowest_layer();
    const auto was_non_blocking = socket.non_blocking();
    struct restore_mode final {
        decltype(socket) socket_;
        bool mode_;
        ~restore_mode() {
            asio::error_code ignored;
            socket_.non_blocking(mode_, ignored);
        }
    } restore{socket, was_non_blocking};
    if (deadline) {
        socket.non_blocking(true);
    }
    const auto read_exact = [&](char* bytes, std::size_t count) {
        if (!deadline) {
            asio::read(stream, asio::buffer(bytes, count));
            return;
        }
        while (count != 0) {
            if (std::chrono::steady_clock::now() >= *deadline) {
                throw std::runtime_error("HTTP/2 test frame timed out");
            }
            asio::error_code error;
            const auto received = stream.read_some(asio::buffer(bytes, count), error);
            if (error == asio::error::would_block || error == asio::error::try_again) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            if (error) {
                throw std::system_error(error);
            }
            bytes += received;
            count -= received;
        }
    };
    std::array<char, http2_frame_header_bytes> bytes{};
    read_exact(bytes.data(), bytes.size());
    const auto header = parse_http2_frame_header(std::as_bytes(std::span(bytes)));
    if (!header) {
        throw std::runtime_error("invalid HTTP/2 response frame");
    }
    received_frame result{*header, std::string(header->length_, '\0')};
    read_exact(result.payload_.data(), result.payload_.size());
    return result;
}

#endif

}  // namespace ruvia::test
