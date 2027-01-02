#include "server/http3/http3_endpoint.h"

#if defined(RUVIA_ENABLE_HTTP3)

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/error.hpp>
#include <asio/ip/udp.hpp>
#include <asio/socket_base.hpp>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/crypto.h"
#include "ruvia/detail/fnv1a.h"
#include "ruvia/failure_report.h"
#include "server/connection/connection_lifecycle.h"
#include "server/http3/http3_session.h"
#include "server/listener/server_listener.h"
#include "transport/quic/http3_quic_driver.h"
#include "transport/quic/http3_udp_socket.h"
#if defined(_WIN32)
#include "server/listener/windows_acceptor.h"
#endif

namespace ruvia::detail {
namespace {

#if !defined(_WIN32)
// Datagrams read after one completed wait before waiting again, so a busy
// socket neither costs a wait per datagram nor monopolizes its worker.
constexpr std::size_t receive_burst = 32;
#endif
// RFC 9000 §14.1: a client Initial is padded to 1200 bytes; smaller
// datagrams never get a Version Negotiation reply (§6.1), which keeps it no
// larger than what triggered it.
constexpr std::size_t min_initial_datagram_bytes = 1200;

}  // namespace

http3_endpoint::http3_endpoint(const http3_worker_services& services, http_server_session_config& session, asio::ip::udp::endpoint endpoint, std::size_t listener_index, task_group& tasks, connection_count& listener_connections)
#if !defined(_WIN32)
    :
    activated_(services.worker_),
    services_(services),
#else
    :
    services_(services),
#endif
    session_(session),
    configured_endpoint_(endpoint),
    listener_index_(listener_index),
    tasks_(tasks),
    listener_connections_(listener_connections),
#if !defined(_WIN32)
    socket_(services.io_),
    receive_buffer_(),
#endif
    connections_() {
    if (!session_.http3_.has_value() || session_.http3_->secret_ == nullptr) {
        throw std::logic_error("HTTP/3 endpoint requires a validated HTTP/3 service");
    }
}

http3_endpoint::~http3_endpoint() {
    close();
    if (generation_) {
        services_.placement_.directory_->unregister_endpoint(services_.placement_.worker_index_, *this);
    }
}

void http3_endpoint::open([[maybe_unused]] inherited_listener_sockets* inherited, [[maybe_unused]] http3_endpoint* previous) {
#if defined(_WIN32)
    // The acceptor binds exactly the configured endpoint (its port is never 0).
    local_endpoint_ = configured_endpoint_;
#else
    receive_buffer_.resize(http3_max_udp_payload_bytes);
    if (previous) {
        // A second bind could divert packets into an inactive SO_REUSEPORT
        // member, even on rollback. A duplicate keeps the same receive queue
        // and packet-info policy; CID routing already spans generations.
        duplicate_native_socket(previous->socket_.native_handle(), socket_duplication::internal).assign_to(socket_, configured_endpoint_.protocol(), "failed to share an HTTP/3 listener socket");
        socket_.non_blocking(true);
        local_endpoint_ = previous->local_endpoint_;
    } else {
        services_.placement_.directory_->open_listener_socket(services_.placement_.worker_index_, listener_index_, configured_endpoint_, secret(), inherited, socket_, session_.ipv6_only_);
        local_endpoint_ = socket_.local_endpoint();
        enable_http3_packet_info(socket_);
    }
#endif
    generation_ = services_.placement_.directory_->register_endpoint(services_.placement_.worker_index_, *this);
    open_ = true;
#if !defined(_WIN32)
    tasks_.spawn(run_receive_loop());
#endif
}

void http3_endpoint::start() noexcept {
    admitting_ = true;
#if !defined(_WIN32)
    activated_.notify();
#endif
}

void http3_endpoint::retire() noexcept {
    admitting_ = false;
    retiring_ = true;
    if (sessions_ == 0) {
        release_after_last_connection();
    }
}

void http3_endpoint::release_after_last_connection() noexcept {
#if defined(_WIN32)
    // The other workers' connections may still need the acceptor's socket.
    if (std::exchange(open_, false)) {
        services_.placement_.acceptor_->release_http3_listener(listener_index_);
    }
#else
    close();
#endif
}

void http3_endpoint::close() noexcept {
    if (!std::exchange(open_, false)) {
        return;
    }
    admitting_ = false;
#if !defined(_WIN32)
    activated_.notify();
    std::error_code ignored;
    socket_.close(ignored);
#endif
}

#if !defined(_WIN32)
socket_owner http3_endpoint::duplicate_socket() {
    if (!socket_.is_open()) {
        throw std::logic_error("the HTTP/3 listener socket is closed");
    }
    return duplicate_native_socket(socket_.native_handle(), socket_duplication::export_for_exec);
}
#endif

#if defined(_WIN32)
std::error_code http3_endpoint::send(const asio::ip::udp::endpoint& remote, std::span<const std::byte> bytes, const asio::ip::udp::endpoint& local, std::uint32_t interface_index, std::shared_ptr<http3_datagram_writes> writes, std::size_t data_bytes) noexcept {
    const auto& placement = services_.placement_;
    if (!placement.acceptor_->transmit(placement.worker_index_, listener_index_, remote, bytes, local, interface_index, std::move(writes), data_bytes)) {
        return asio::error::no_buffer_space;
    }
    return {};
}
#else
std::error_code http3_endpoint::send(const asio::ip::udp::endpoint& remote, std::span<const std::byte> bytes, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept {
    return send_http3_packet(socket_, remote, bytes, local, interface_index);
}

task<std::error_code> http3_endpoint::wait_writable(asio::cancellation_slot cancellation) {
    const auto completion = co_await ruvia::async_asio([this, cancellation](auto handler) {
        socket_.async_wait(asio::socket_base::wait_write, asio::bind_cancellation_slot(cancellation, std::move(handler)));
    });
    co_return completion.code();
}
#endif

bool http3_endpoint::register_connection_id(const http3_cid_key& key, http3_session& session) {
    return connections_.try_emplace(key, &session).second;
}

void http3_endpoint::unregister_connection_id(const http3_cid_key& key) noexcept {
    connections_.erase(key);
}

#if !defined(_WIN32)
task<void> http3_endpoint::run_receive_loop() {
    co_await activated_.wait();
    try {
        while (socket_.is_open()) {
            const auto completion = co_await ruvia::async_asio([this](auto handler) {
                socket_.async_wait(asio::socket_base::wait_read, std::move(handler));
            });
            if (!socket_.is_open()) {
                co_return;
            }
            if (const auto error = completion.code()) {
                if (http3_ignorable_receive_error(error)) {
                    continue;
                }
                throw std::system_error(error, "HTTP/3 UDP receive failed");
            }
            for (std::size_t burst = 0; burst < receive_burst && socket_.is_open(); ++burst) {
                asio::ip::udp::endpoint remote;
                auto local = local_endpoint_;
                std::uint32_t interface_index{};
                std::error_code error;
                const auto size = receive_http3_packet(socket_, receive_buffer_, remote, local, interface_index, error);
                if (error == asio::error::would_block || error == asio::error::try_again) {
                    break;
                }
                if (error) {
                    if (http3_ignorable_receive_error(error)) {
                        continue;
                    }
                    throw std::system_error(error, "HTTP/3 UDP receive failed");
                }
                receive(std::span<const std::byte>(receive_buffer_.data(), size), remote, local, interface_index);
            }
        }
    } catch (...) {
        // The listener cannot receive any more: its connections time out and
        // the failure is reported once.
        admitting_ = false;
        ruvia::report_unhandled_failure("HTTP/3 receive", std::current_exception());
    }
}
#endif

void http3_endpoint::receive_handoff(const http3_handoff_datagram& datagram) noexcept {
    receive(datagram.payload(), datagram.remote_, datagram.local_, datagram.interface_index_);
}

void http3_endpoint::receive(std::span<const std::byte> bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept {
    const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
    ngtcp2_version_cid header{};
    const auto decoded = ngtcp2_pkt_decode_version_cid(&header, data, bytes.size(), quic_routed_cid_bytes);
    const bool negotiate = decoded == NGTCP2_ERR_VERSION_NEGOTIATION;
    if (decoded != 0 && !negotiate) {
        return;
    }
    // A server ignores Version Negotiation packets (RFC 9368 §2.1).
    // ngtcp2 also reports version zero for short headers.
    if (header.version == 0 && (data[0] & 0x80U) != 0) {
        return;
    }
    const auto destination = std::span<const std::uint8_t>(header.dcid, header.dcidlen);
    // Only supported versions and short headers can name a live connection.
    // Never truncate an unknown version's up-to-255-byte CID to a v1/v2
    // lookup key (RFC 9000 §§5.2.2, 17.2.1).
    const auto key = negotiate ? std::nullopt : std::optional{http3_cid_key::from(destination)};
    if (open_ && key) {
        if (const auto found = connections_.find(*key); found != connections_.end()) {
            found->second->receive(bytes, remote, local, interface_index);
            return;
        }
    }
    const auto& placement = services_.placement_;
    auto* const group = placement.directory_->find_local_group(placement.worker_index_, local_endpoint_);
    if (group == nullptr) {
        return;
    }
    http3_endpoint* admitting = nullptr;
    // SO_REUSEPORT may choose any socket, including a removed listener's.
    // Check sibling live endpoints bound to `local_endpoint_` and sweep any
    // retired generations that have since completely drained across workers.
    for (auto* const candidate_endpoint : group->open_endpoints_) {
        if (!candidate_endpoint->open_) {
            continue;
        }
        if (candidate_endpoint != this && key) {
            if (const auto found = candidate_endpoint->connections_.find(*key); found != candidate_endpoint->connections_.end()) {
                found->second->receive(bytes, remote, local, interface_index);
                return;
            }
        }
        if (candidate_endpoint->admitting_) {
            admitting = candidate_endpoint;
        }
    }

    http3_endpoint* authenticated_endpoint = nullptr;
    std::shared_ptr<http3_listener_generation> retired_generation;
    std::optional<std::size_t> owner;
    const auto worker_count = placement.directory_->worker_count();

    bool saw_drained_retired = false;
    for (const auto& retired : group->retired_generations_) {
        if (retired->drained()) {
            saw_drained_retired = true;
            continue;
        }
        if (const auto candidate = routed_quic_cid_owner(*retired->secret_, std::as_bytes(destination), worker_count)) {
            retired_generation = retired;
            owner = candidate;
        }
    }
    if (saw_drained_retired) {
        group->sweep_retired();
    }
    for (auto* const candidate_endpoint : group->open_endpoints_) {
        if (const auto candidate = routed_quic_cid_owner(candidate_endpoint->secret(), std::as_bytes(destination), worker_count)) {
            authenticated_endpoint = candidate_endpoint;
            owner = candidate;
        }
    }
    if (owner.has_value() && *owner != placement.worker_index_) {
        const auto& generation = authenticated_endpoint ? authenticated_endpoint->generation_ : retired_generation;
        (void)placement.directory_->hand_off(*owner, generation->listener_index_, generation, bytes, remote, local, interface_index);
        return;
    }
    auto* endpoint = owner.has_value() ? authenticated_endpoint : admitting;
    if (endpoint == nullptr || !endpoint->open_) {
        return;
    }
    if (!owner.has_value() && header.version != 0) {
        owner = quic_initial_worker(endpoint->secret(), std::as_bytes(destination), worker_count);
        if (*owner != placement.worker_index_) {
            (void)placement.directory_->hand_off(*owner, endpoint->listener_index_, endpoint->generation_, bytes, remote, local, interface_index);
            return;
        }
    }
    if (negotiate) {
        if (bytes.size() >= min_initial_datagram_bytes && endpoint->admitting_) {
            if (const auto admission = services_.options_.connection_admission_) {
                const connection_event event(services_.connection_ids_.next(), {to_ip_address(local.address()), port_number(local.port())}, {to_ip_address(remote.address()), port_number(remote.port())}, connection_carrier::quic);
                if (!pass_connection_admission(admission, event, services_.state_, services_.refused_)) {
                    return;
                }
            }
            endpoint->send_version_negotiation(header, remote, local, interface_index);
        }
    } else if (header.version != 0) {
        endpoint->accept(bytes, remote, local, interface_index);
    } else if (endpoint->admitting_ && owner == placement.worker_index_) {
        endpoint->send_stateless_reset(destination, bytes.size(), remote, local, interface_index);
    }
}

void http3_endpoint::accept(std::span<const std::byte> bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept {
    if (!admitting_ || !http_server_worker_running(services_.state_)) {
        return;
    }
    ngtcp2_pkt_hd header{};
    if (ngtcp2_accept(&header, reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()) != 0) {
        return;
    }
    const auto connection_id = services_.connection_ids_.next();
    connection_event event(connection_id, {to_ip_address(local.address()), port_number(local.port())}, {to_ip_address(remote.address()), port_number(remote.port())}, connection_carrier::quic);
    if (!pass_connection_admission(services_.options_.connection_admission_, event, services_.state_, services_.refused_)) {
        return;
    }
    ngtcp2_cid original_dcid = header.dcid;
    std::optional<ngtcp2_cid> retry_scid;
    std::span<const std::uint8_t> retry_token;
    if (header.tokenlen != 0 && header.token[0] == NGTCP2_CRYPTO_TOKEN_MAGIC_RETRY2) {
        const auto& server = services_.options_.server_;
        const ngtcp2_duration token_lifetime = (std::max)(http3_ngtcp2_duration(server.header_completion_timeout_), ngtcp2_duration{NGTCP2_MILLISECONDS});
        const auto timestamp = http3_quic_now();
        const int verified = ngtcp2_crypto_verify_retry_token2(&original_dcid, header.token, header.tokenlen, reinterpret_cast<const std::uint8_t*>(secret().data()), secret().size(), header.version, reinterpret_cast<const ngtcp2_sockaddr*>(remote.data()), static_cast<ngtcp2_socklen>(remote.size()), &header.dcid, token_lifetime, timestamp);
        if (verified == 0) {
            retry_scid = header.dcid;
            retry_token = std::span<const std::uint8_t>(header.token, header.tokenlen);
        } else if (verified == NGTCP2_CRYPTO_ERR_VERIFY_TOKEN) {
            send_stateless_connection_close(header, remote, NGTCP2_INVALID_TOKEN, local, interface_index);
            return;
        } else if (verified != NGTCP2_CRYPTO_ERR_UNREADABLE_TOKEN) {
            return;
        }
    }
    // RFC 9000 §§8.1.2-3, erratum 7861: an unreadable token may be a
    // NEW_TOKEN from another server, even if its prefix looks like Retry.
    if (!retry_scid) {
        if (header.dcid.datalen < NGTCP2_MIN_INITIAL_DCIDLEN) {
            return;
        }
        if (session_.http3_->retry_) {
            const auto max_bytes = bytes.size() > (std::numeric_limits<std::size_t>::max)() / 3 ? (std::numeric_limits<std::size_t>::max)() : bytes.size() * 3;
            send_retry(header, remote, max_bytes, local, interface_index);
            return;
        }
    }
    const auto& max_connections = services_.options_.server_.max_connections_per_worker_;
    // At the cap the connection idle longest gives up its slot, as for TCP.
    if (max_connections.has_value() && saturating_add(services_.connection_count_.active(), services_.pending_preparations_) >= *max_connections && !services_.scanner_.evict_oldest_reusable()) {
        services_.refused_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    try {
        connection_lifecycle lifecycle(services_.registry_, &session_, std::move(event), services_.options_.connection_open_, services_.options_.connection_close_, interface_index, connection_transport{}, services_.options_.inbound_budget_, services_.options_.server_.max_inbound_buffer_bytes_per_connection_);
        if (!http_server_worker_running(services_.state_)) {
            lifecycle.set_reason(connection_close_reason::cancelled);
            return;
        }
        auto session = std::make_unique<http3_session>(*this, connection_slot(listener_connections_), header, remote, original_dcid, retry_scid, retry_token, std::move(lifecycle));
        session->receive(bytes, remote, local, interface_index);
        tasks_.spawn(serve(std::move(session)));
    } catch (...) {
        auto failure = std::current_exception();
        std::string address;
        try {
            assign_peer_address(address, remote.address());
        } catch (...) {
            address.clear();
        }
        services_.options_.connection_failure_.invoke(address, std::move(failure));
    }
}

task<void> http3_endpoint::serve(session_pointer session) {
    // Spawning runs this task until its first suspension, so the count
    // includes every session spawned.
    ++sessions_;
    try {
        co_await session->run();
    } catch (...) {
        // run() already ended the connection; its reason goes to the
        // connection-failure sink rather than the worker's task scope.
        services_.options_.connection_failure_.invoke(session->remote_address(), std::current_exception());
    }
    // The session object itself is destroyed with this frame, which the
    // listener's scope joins before the endpoint goes away.
    if (--sessions_ == 0 && retiring_) {
        release_after_last_connection();
    }
}

void http3_endpoint::send_version_negotiation(const ngtcp2_version_cid& header, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept {
    // RFC 9000 §17.2.1: the client's IDs echoed back, swapped, with the
    // versions this server accepts.
    static constexpr std::array<std::uint32_t, 2> versions{NGTCP2_PROTO_VER_V1, NGTCP2_PROTO_VER_V2};
    std::array<std::uint8_t, 1 + 4 + 1 + 255 + 1 + 255 + sizeof(versions)> packet{};
    std::byte unused{};
    if (!fill_random_bytes(std::span<std::byte>(&unused, 1))) {
        return;
    }
    const auto written = ngtcp2_pkt_write_version_negotiation(packet.data(), packet.size(), static_cast<std::uint8_t>(unused), header.scid, header.scidlen, header.dcid, header.dcidlen, versions.data(), versions.size());
    if (written > 0) {
        (void)send(remote, std::as_bytes(std::span<const std::uint8_t>(packet.data(), static_cast<std::size_t>(written))), local, interface_index);
    }
}

void http3_endpoint::send_retry(const ngtcp2_pkt_hd& header, const asio::ip::udp::endpoint& remote, std::size_t max_packet_bytes, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept {
    const auto client_dcid = to_quic_cid(header.dcid);
    std::optional<quic_cid> minted;
    for (int attempt = 0; attempt < 4 && (!minted || *minted == client_dcid); ++attempt) {
        minted = make_routed_quic_cid(secret(), services_.placement_.worker_index_);
        if (!minted) {
            return;
        }
    }
    if (*minted == client_dcid) {
        return;
    }
    ngtcp2_cid retry_scid{};
    ngtcp2_cid_init(&retry_scid, reinterpret_cast<const std::uint8_t*>(minted->data()), minted->size());
    std::array<std::uint8_t, NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2> token{};
    const auto timestamp = http3_quic_now();
    const auto token_len = ngtcp2_crypto_generate_retry_token2(token.data(), reinterpret_cast<const std::uint8_t*>(secret().data()), secret().size(), header.version, reinterpret_cast<const ngtcp2_sockaddr*>(remote.data()), static_cast<ngtcp2_socklen>(remote.size()), &retry_scid, &header.dcid, timestamp);
    if (token_len < 0) {
        return;
    }
    std::array<std::uint8_t, http3_max_datagram_bytes> packet{};
    const auto capacity = (std::min)(packet.size(), max_packet_bytes);
    const auto written = ngtcp2_crypto_write_retry(packet.data(), capacity, header.version, &header.scid, &retry_scid, &header.dcid, token.data(), static_cast<std::size_t>(token_len));
    if (written > 0) {
        (void)send(remote, std::as_bytes(std::span<const std::uint8_t>(packet.data(), static_cast<std::size_t>(written))), local, interface_index);
    }
}

void http3_endpoint::send_stateless_connection_close(const ngtcp2_pkt_hd& header, const asio::ip::udp::endpoint& remote, std::uint64_t error_code, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept {
    std::array<std::uint8_t, http3_max_datagram_bytes> packet{};
    const auto written = ngtcp2_crypto_write_connection_close(packet.data(), packet.size(), header.version, &header.scid, &header.dcid, error_code, nullptr, 0);
    if (written > 0) {
        (void)send(remote, std::as_bytes(std::span<const std::uint8_t>(packet.data(), static_cast<std::size_t>(written))), local, interface_index);
    }
}

bool http3_endpoint::consume_stateless_reset_budget() noexcept {
    constexpr std::size_t max_burst = 32;
    constexpr auto refill_interval = std::chrono::milliseconds(25);
    const auto current = std::chrono::steady_clock::now();
    if (stateless_reset_refill_at_ == std::chrono::steady_clock::time_point{}) {
        stateless_reset_refill_at_ = current;
    } else if (current > stateless_reset_refill_at_) {
        const auto steps = static_cast<std::size_t>((current - stateless_reset_refill_at_) / refill_interval);
        if (steps != 0) {
            stateless_reset_tokens_ = steps >= max_burst - stateless_reset_tokens_ ? max_burst : stateless_reset_tokens_ + steps;
            stateless_reset_refill_at_ = current - ((current - stateless_reset_refill_at_) % refill_interval);
        }
    }
    if (stateless_reset_tokens_ == 0) {
        return false;
    }
    --stateless_reset_tokens_;
    return true;
}

void http3_endpoint::send_stateless_reset(std::span<const std::uint8_t> destination_cid, std::size_t trigger_bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept {
    constexpr std::size_t min_stateless_reset_bytes = NGTCP2_MIN_STATELESS_RESET_RANDLEN + NGTCP2_STATELESS_RESET_TOKENLEN;
    if (trigger_bytes <= min_stateless_reset_bytes || !consume_stateless_reset_budget()) {
        return;
    }
    const auto token = make_quic_stateless_reset_token(secret(), std::as_bytes(destination_cid));
    // RFC 9000 §10.3: for triggers up to 43 bytes, send one byte less.
    constexpr std::size_t packet_bytes = quic_routed_cid_bytes + 22;
    std::array<std::byte, packet_bytes - quic_stateless_reset_token_bytes> random_bytes{};
    if (!token || !fill_random_bytes(random_bytes)) {
        return;
    }
    std::array<std::byte, packet_bytes> packet{};
    const auto written = write_http3_quic_stateless_reset(*token, random_bytes, packet, trigger_bytes - 1);
    if (written != 0) {
        (void)send(remote, std::span<const std::byte>(packet.data(), written), local, interface_index);
    }
}

std::size_t http3_cid_key_hash::operator()(const http3_cid_key& key) const noexcept {
    return static_cast<std::size_t>(fnv1a_accumulate(fnv1a_offset_basis, std::string_view(reinterpret_cast<const char*>(key.bytes_.data()), key.size_)));
}

}  // namespace ruvia::detail

#endif
