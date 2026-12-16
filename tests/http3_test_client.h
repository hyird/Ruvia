#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/ip/udp.hpp>
#include <openssl/ssl.h>

#include "ruvia/function_ref.h"
#include "ruvia/http3_quic_connection.h"

struct ngtcp2_conn;

namespace ruvia::test {

using http3_test_fields = std::vector<std::pair<std::string, std::string>>;

struct http3_test_resumption final {
    std::shared_ptr<SSL_SESSION> session_;
    std::vector<std::byte> transport_parameters_{};
    http3_peer_settings settings_;

    [[nodiscard]] bool permits_early_data() const noexcept;
};

struct http3_test_response final {
    int status_{0};
    http3_test_fields headers_{};
    std::string body_{};
    http3_test_fields trailers_{};
    std::vector<int> interim_statuses_{};
    std::optional<http3_error_code> reset_error_;
    std::optional<http3_error_code> stop_sending_error_;
    bool unprocessed_{false};

    [[nodiscard]] std::optional<std::string> header(std::string_view name) const;
};

bool http3_test_new_connection_id(quic_cid& cid, http3_quic_stateless_reset_token& token, std::size_t size, void*) noexcept;
[[nodiscard]] quic_cid http3_test_random_connection_id(std::size_t size);
[[nodiscard]] http3_quic_configure_crypto_callbacks http3_test_configure_crypto_callbacks(http_connection_role role) noexcept;

class http3_test_client_tls final {
public:
    http3_test_client_tls(const std::filesystem::path& ca_file, std::string_view server_name, const http3_test_resumption* resumption = nullptr, bool early_data = false);
    ~http3_test_client_tls();

    http3_test_client_tls(const http3_test_client_tls&) = delete;
    http3_test_client_tls& operator=(const http3_test_client_tls&) = delete;
    http3_test_client_tls(http3_test_client_tls&&) = delete;
    http3_test_client_tls& operator=(http3_test_client_tls&&) = delete;

    void bind(http3_quic_connection& connection) noexcept;
    [[nodiscard]] bool h3_selected() const noexcept;
    [[nodiscard]] long verify_result() const noexcept;
    [[nodiscard]] bool has_ticket() const noexcept;
    [[nodiscard]] std::shared_ptr<SSL_SESSION> ticket() const;
    [[nodiscard]] bool resumed() const noexcept;
    [[nodiscard]] int early_data_status() const noexcept;

private:
    friend class http3_raw_request_client;
    struct impl;
    std::unique_ptr<impl> impl_;
};

class http3_test_client final {
public:
    http3_test_client(asio::ip::udp::endpoint server, const std::filesystem::path& ca_file, std::string_view server_name, std::chrono::milliseconds timeout, const http3_test_resumption* resumption = nullptr, bool early_data = false, bool datagrams = true);
    ~http3_test_client();

    http3_test_client(const http3_test_client&) = delete;
    http3_test_client& operator=(const http3_test_client&) = delete;
    http3_test_client(http3_test_client&&) = delete;
    http3_test_client& operator=(http3_test_client&&) = delete;

    void complete_handshake();
    [[nodiscard]] http3_test_resumption capture_resumption();
    [[nodiscard]] bool resumed() const noexcept;
    [[nodiscard]] bool early_data_attempted() const noexcept;
    [[nodiscard]] bool early_data_accepted() const noexcept;
    [[nodiscard]] bool early_data_rejected() const noexcept;

    [[nodiscard]] http3_test_response request(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers = {}, std::string_view body = {});
    [[nodiscard]] http_stream_id start_request(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers = {}, std::string_view body = {});
    [[nodiscard]] http_stream_id start_streaming_request(std::string_view method, std::string_view path, std::optional<http_content_length> length = std::nullopt);
    [[nodiscard]] http_stream_id start_early_request(std::string_view method, std::string_view path, std::initializer_list<std::pair<std::string_view, std::string_view>> headers = {}, std::string_view authority_override = {});
    [[nodiscard]] http_stream_id start_tunnel(const http_request_head_view& request);
    void send_stream_data(http_stream_id stream_id, std::span<const std::byte> payload, bool finish = false);
    void send_datagram(http_stream_id stream_id, std::span<const std::byte> payload);
    [[nodiscard]] std::string receive_datagram(http_stream_id stream_id);
    [[nodiscard]] http3_peer_settings peer_settings();
    [[nodiscard]] std::uint16_t local_port() const;
    void rebind();
    void migrate();
    [[nodiscard]] const http3_test_response& wait_for_response_head(http_stream_id stream_id);
    [[nodiscard]] std::optional<std::string> read_body_chunk(http_stream_id stream_id, std::chrono::milliseconds wait);
    [[nodiscard]] http3_test_response finish_response(http_stream_id stream_id);
    [[nodiscard]] bool request_closed(http_stream_id stream_id);
    [[nodiscard]] std::size_t unacknowledged_data_bytes(http_stream_id stream_id) const noexcept;
    void keep_alive(std::chrono::milliseconds interval) noexcept;
    void reset_request(http_stream_id stream_id, http3_error_code application_error);
    template <typename predicate_type>
    [[nodiscard]] bool wait_until(predicate_type&& done, std::chrono::milliseconds wait) {
        auto predicate = std::forward<predicate_type>(done);
        return wait_until_fn(predicate, wait);
    }
    [[nodiscard]] const std::vector<std::optional<http_stream_id>>& goaway_ids() const noexcept;
    [[nodiscard]] bool closed() const noexcept;
    void close();
    [[nodiscard]] std::optional<http3_error_code> application_error() const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> transport_error() const noexcept;
    [[nodiscard]] bool after_retry() const noexcept;
    [[nodiscard]] const ngtcp2_conn* native() const noexcept;

private:
    [[nodiscard]] bool wait_until_fn(function_ref<bool()> done, std::chrono::milliseconds wait);

    struct impl;
    std::unique_ptr<impl> impl_;
};

class http3_raw_request_client final {
public:
    http3_raw_request_client(asio::ip::udp::endpoint server, const std::filesystem::path& ca_file, std::string_view server_name, std::chrono::milliseconds timeout);
    ~http3_raw_request_client();

    http3_raw_request_client(const http3_raw_request_client&) = delete;
    http3_raw_request_client& operator=(const http3_raw_request_client&) = delete;
    http3_raw_request_client(http3_raw_request_client&&) = delete;
    http3_raw_request_client& operator=(http3_raw_request_client&&) = delete;

    [[nodiscard]] http3_test_response request(std::initializer_list<std::pair<std::string_view, std::string_view>> fields, bool end_stream = true);
    void start_request(std::initializer_list<std::pair<std::string_view, std::string_view>> fields, std::string content);
    [[nodiscard]] http3_test_response finish_response();
    template <typename predicate_type>
    [[nodiscard]] bool wait_until(predicate_type&& done) {
        auto predicate = std::forward<predicate_type>(done);
        return wait_until_fn(predicate);
    }
    [[nodiscard]] std::size_t acknowledged_bytes() const noexcept;
    [[nodiscard]] bool response_head_received() const noexcept;
    [[nodiscard]] const std::optional<http3_error_code>& reset_error() const noexcept;
    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] const ngtcp2_conn* native() const noexcept;

private:
    [[nodiscard]] bool wait_until_fn(function_ref<bool()> done);

    struct impl;
    std::unique_ptr<impl> impl_;
};

}  // namespace ruvia::test
