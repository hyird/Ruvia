#pragma once

#if defined(RUVIA_ENABLE_HTTP3)

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include <ngtcp2/ngtcp2.h>

#include "transport/quic/http3_quic_connection.h"

namespace ruvia::test {

// Deterministic packet framing for sans-I/O tests. No TLS or network I/O.
inline void install_quic_test_crypto(ngtcp2_callbacks& callbacks) noexcept {
    callbacks.recv_crypto_data = [](ngtcp2_conn*, ngtcp2_encryption_level, std::uint64_t, const std::uint8_t*, std::size_t, void*) noexcept {
        return 0;
    };
    callbacks.encrypt = [](std::uint8_t* dest, const ngtcp2_crypto_aead*, const ngtcp2_crypto_aead_ctx*, const std::uint8_t* plaintext, std::size_t size, const std::uint8_t*, std::size_t, const std::uint8_t*, std::size_t) noexcept {
        if (size != 0) {
            std::memmove(dest, plaintext, size);
        }
        std::memset(dest + size, 0, 16);
        return 0;
    };
    callbacks.decrypt = [](std::uint8_t* dest, const ngtcp2_crypto_aead*, const ngtcp2_crypto_aead_ctx*, const std::uint8_t* ciphertext, std::size_t size, const std::uint8_t*, std::size_t, const std::uint8_t*, std::size_t) noexcept {
        if (size != 0) {
            std::memmove(dest, ciphertext, size);
        }
        return 0;
    };
    callbacks.hp_mask = [](std::uint8_t* dest, const ngtcp2_crypto_cipher*, const ngtcp2_crypto_cipher_ctx*, const std::uint8_t*) noexcept {
        std::memset(dest, 0, 5);
        return 0;
    };
    callbacks.update_key = [](ngtcp2_conn*, std::uint8_t*, std::uint8_t*, ngtcp2_crypto_aead_ctx*, std::uint8_t*, ngtcp2_crypto_aead_ctx*, std::uint8_t*, const std::uint8_t*, const std::uint8_t*, std::size_t, void*) noexcept {
        return 0;
    };
    callbacks.delete_crypto_aead_ctx = [](ngtcp2_conn*, ngtcp2_crypto_aead_ctx*, void*) noexcept {};
    callbacks.delete_crypto_cipher_ctx = [](ngtcp2_conn*, ngtcp2_crypto_cipher_ctx*, void*) noexcept {};
    callbacks.version_negotiation = [](ngtcp2_conn*, std::uint32_t, const ngtcp2_cid*, void*) noexcept {
        return 0;
    };
    callbacks.get_path_challenge_data2 = [](ngtcp2_conn*, ngtcp2_path_challenge_data* data, void*) noexcept {
        std::memset(data->data, 0x22, sizeof(data->data));
        return 0;
    };
    callbacks.rand = [](std::uint8_t* dest, std::size_t size, const ngtcp2_rand_ctx*) noexcept {
        std::memset(dest, 0x33, size);
    };
}

inline int quic_test_client_initial(ngtcp2_conn* conn, void*) noexcept {
    ngtcp2_crypto_ctx ctx{};
    ctx.aead.max_overhead = 16;
    ctx.max_encryption = 9999;
    ctx.max_decryption_failure = 9999;
    ngtcp2_conn_set_initial_crypto_ctx(conn, &ctx);
    ngtcp2_crypto_aead_ctx aead_ctx{};
    ngtcp2_crypto_cipher_ctx hp_ctx{};
    static constexpr std::array<std::uint8_t, 12> iv{};
    static constexpr std::array<std::uint8_t, 16> chlo{1, 0, 0, 12};
    if (ngtcp2_conn_install_initial_key(conn, &aead_ctx, iv.data(), &hp_ctx, &aead_ctx, iv.data(), &hp_ctx, iv.size()) != 0) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return ngtcp2_conn_submit_crypto_data(conn, NGTCP2_ENCRYPTION_LEVEL_INITIAL, chlo.data(), chlo.size()) == 0 ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
}

[[nodiscard]] inline http3_quic_client_options quic_client_options() {
    http3_quic_client_options client;
    client.transport_.configure_crypto_callbacks_ = [](ngtcp2_callbacks& callbacks) noexcept {
        install_quic_test_crypto(callbacks);
        callbacks.client_initial = quic_test_client_initial;
        callbacks.recv_retry = [](ngtcp2_conn*, const ngtcp2_pkt_hd*, void*) noexcept {
            return 0;
        };
    };
    client.transport_.owner_callbacks_.get_new_connection_id_ = [](quic_cid& cid, http3_quic_stateless_reset_token& token, std::size_t size, void*) noexcept {
        std::array<std::byte, quic_cid::max_bytes> bytes{};
        bytes.fill(std::byte{0x44});
        cid = quic_cid(std::span(bytes).first(size));
        token.fill(std::byte{0x55});
        return true;
    };
    client.transport_.source_connection_id_ = quic_cid(as_bytes("\x01\x02\x03\x04\x05\x06\x07\x08"));
    client.transport_.destination_connection_id_ = quic_cid(as_bytes("\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10"));
    const auto loopback = ip_address::ipv4({127, 0, 0, 1});
    client.transport_.initial_path_ = {.local_ = ip_endpoint(loopback, port_number{12345}), .remote_ = ip_endpoint(loopback, port_number{443})};
    client.transport_.initial_timestamp_ = 1'000'000'000ULL;
    return client;
}

[[nodiscard]] inline http3_quic_server_options quic_server_options(const http3_quic_client_options& client) {
    http3_quic_server_options server;
    server.transport_.configure_crypto_callbacks_ = [](ngtcp2_callbacks& callbacks) noexcept {
        install_quic_test_crypto(callbacks);
        callbacks.recv_client_initial = [](ngtcp2_conn*, const ngtcp2_cid*, void*) noexcept {
            return 0;
        };
    };
    server.transport_.owner_callbacks_ = client.transport_.owner_callbacks_;
    server.transport_.source_connection_id_ = client.transport_.destination_connection_id_;
    server.transport_.destination_connection_id_ = client.transport_.source_connection_id_;
    server.original_destination_connection_id_ = quic_cid(as_bytes("\x15\x16\x17\x18\x19\x1a\x1b\x1c"));
    server.stateless_reset_token_.emplace().fill(std::byte{0x77});
    server.transport_.initial_path_ = {.local_ = client.transport_.initial_path_.remote_, .remote_ = client.transport_.initial_path_.local_};
    server.transport_.initial_timestamp_ = client.transport_.initial_timestamp_;
    return server;
}

}  // namespace ruvia::test

#endif  // defined(RUVIA_ENABLE_HTTP3)
