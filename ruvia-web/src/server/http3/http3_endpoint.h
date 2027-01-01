#pragma once

#if defined(RUVIA_ENABLE_HTTP3)

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <asio/cancellation_signal.hpp>
#include <asio/ip/udp.hpp>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <openssl/ssl.h>

#if defined(_WIN32)
#include "context/response_send_tracker.h"
#include "host/runtime_control.h"
#endif
#include "ruvia/detail/indexed_stream_table.h"
#include "ruvia/http_server.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/connection_scanner.h"
#include "server/listener/server_listener.h"
#include "server/server_options.h"
#include "transport/quic/http3_quic_connection.h"
#include "transport/quic/http3_quic_driver.h"
#include "transport/quic/quic_connection_id.h"
#include "transport/quic/quic_connection_id_internal.h"

// Server-chosen connection IDs are routed QUIC IDs ("transport/quic/quic_connection_id.h")
// keyed by the listener secret. Every worker of a POSIX HTTP/3 listener binds
// the UDP port with SO_REUSEPORT (on Linux steered in the kernel by
// SO_ATTACH_REUSEPORT_CBPF, which recomputes the routed ID's digest and tag),
// and on Windows the acceptor receives every datagram. A datagram whose
// destination ID names another worker is steered to it (by the kernel cBPF
// filter on Linux, or handed through the worker directory). Any other unknown
// ID (a client's first Initial) goes to quic_initial_worker().

namespace ruvia::detail {

// A connection ID as a map key: up to NGTCP2_MAX_CIDLEN bytes.
struct http3_cid_key final {
    std::array<std::uint8_t, NGTCP2_MAX_CIDLEN> bytes_{};
    std::uint8_t size_{0};

    [[nodiscard]] static http3_cid_key from(std::span<const std::uint8_t> value) noexcept {
        http3_cid_key key;
        key.size_ = static_cast<std::uint8_t>(value.size() < key.bytes_.size() ? value.size() : key.bytes_.size());
        if (key.size_ != 0) {
            std::memcpy(key.bytes_.data(), value.data(), key.size_);
        }
        return key;
    }

    [[nodiscard]] static http3_cid_key from(const ngtcp2_cid& cid) noexcept {
        return from(std::span<const std::uint8_t>(cid.data, cid.datalen));
    }

    [[nodiscard]] static http3_cid_key from(const quic_cid& cid) noexcept {
        return from(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(cid.data()), cid.size()));
    }

    friend bool operator==(const http3_cid_key& left, const http3_cid_key& right) noexcept {
        return left.size_ == right.size_ && std::memcmp(left.bytes_.data(), right.bytes_.data(), left.size_) == 0;
    }
};

struct http3_cid_key_hash final {
    [[nodiscard]] std::size_t operator()(const http3_cid_key& key) const noexcept;
};

class http3_endpoint;

#if defined(_WIN32)
class windows_acceptor;

// One receipt group per awaited response, including its live DATA counter.
struct http3_datagram_writes final {
    explicit http3_datagram_writes(const worker_ref& worker) :
        completion_(worker) {}

    [[nodiscard]] static std::shared_ptr<http3_datagram_writes> start(const worker_ref& worker, response_send_tracker& tracker) {
        auto writes = std::make_shared<http3_datagram_writes>(worker);
        tracker.observe_datagrams({writes, &writes->progress_});
        return writes;
    }

    runtime_control_completion completion_;
    std::size_t submitted_{};
    response_send_tracker::datagram_progress progress_;
};
#endif

// Inline payload capacity covering standard <= 1500B Ethernet MTU QUIC packets
// without per-packet heap allocation on cross-worker handoffs.
inline constexpr std::size_t http3_inline_handoff_bytes = 1500;

// One datagram handed to a worker that did not receive it. Typical <= 1500B
// payloads stay in the slot's inline buffer; rare jumbo frames spill to
// `overflow_` for the duration of the handoff and release on completion.
struct http3_handoff_datagram final {
    std::array<std::byte, http3_inline_handoff_bytes> inline_bytes_{};
    std::vector<std::byte> overflow_{};
    std::size_t size_{0};
    asio::ip::udp::endpoint remote_{};
    std::uint32_t ecn_{0};
    asio::ip::udp::endpoint local_{};
    std::uint32_t interface_index_{0};

    void assign_payload(std::span<const std::byte> source) {
        size_ = source.size();
        if (size_ == 0) {
            return;
        }
        if (size_ <= inline_bytes_.size()) {
            std::memcpy(inline_bytes_.data(), source.data(), size_);
            return;
        }
        overflow_.assign(source.begin(), source.end());
    }

    void reset_payload() noexcept {
        size_ = 0;
        if (overflow_.capacity() != 0) {
            std::vector<std::byte>{}.swap(overflow_);
        }
    }

    [[nodiscard]] std::span<const std::byte> payload() const noexcept {
        if (size_ <= inline_bytes_.size()) {
            return std::span<const std::byte>(inline_bytes_.data(), size_);
        }
        return std::span<const std::byte>(overflow_.data(), size_);
    }
};

// Shared liveness accounting for one listener registration generation across
// all workers. Retired registrations remain discoverable for cross-worker CID
// authentication until the last endpoint and in-flight handoff drain. Each
// endpoint stays registered until its listener has joined every session.
struct http3_listener_generation final {
    std::size_t listener_index_{0};
    asio::ip::udp::endpoint bound_local_{};
    std::shared_ptr<const quic_endpoint_secret> secret_;
    std::atomic<std::size_t> registered_endpoints_{0};
    std::atomic<std::size_t> in_flight_handoffs_{0};

    [[nodiscard]] bool drained() const noexcept {
        return registered_endpoints_.load(std::memory_order_acquire) == 0 && in_flight_handoffs_.load(std::memory_order_acquire) == 0;
    }
};

// Datagrams in flight from one producer to one worker, product limit. A
// datagram past it is dropped, as UDP may drop it anyway; QUIC loss recovery
// retransmits what matters.
inline constexpr std::size_t http3_max_datagrams_in_flight = 256;

// One handed-off datagram's place in its in-flight bound: reserved before the
// datagram is posted, released when the posted job ran or was abandoned, on
// whichever thread that is.
class http3_in_flight_token final {
public:
    // Empty when the bound is full.
    [[nodiscard]] static http3_in_flight_token reserve(std::atomic<std::size_t>& count) noexcept {
        if (count.fetch_add(1, std::memory_order_relaxed) >= http3_max_datagrams_in_flight) {
            count.fetch_sub(1, std::memory_order_relaxed);
            return http3_in_flight_token(nullptr);
        }
        return http3_in_flight_token(&count);
    }
    http3_in_flight_token(http3_in_flight_token&& other) noexcept :
        count_(std::exchange(other.count_, nullptr)) {}
    http3_in_flight_token(const http3_in_flight_token&) = delete;
    http3_in_flight_token& operator=(const http3_in_flight_token&) = delete;
    http3_in_flight_token& operator=(http3_in_flight_token&&) = delete;
    ~http3_in_flight_token() {
        if (count_ != nullptr) {
            count_->fetch_sub(1, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return count_ != nullptr;
    }

private:
    explicit http3_in_flight_token(std::atomic<std::size_t>* count) noexcept :
        count_(count) {}

    std::atomic<std::size_t>* count_;
};

// The HTTP/3 rendezvous of every worker of one application run. A datagram
// for a connection a worker owns (see routed_quic_cid_owner()) is handed to
// that worker here when another thread received it: on POSIX another worker
// whose SO_REUSEPORT socket the kernel chose, on Windows the acceptor that
// receives every datagram. It travels on the owner's bounded worker queue,
// at most http3_max_datagrams_in_flight per owner at a time, and is dropped
// when either bound is full or the owner no longer serves.
class http3_worker_directory final {
public:
    explicit http3_worker_directory(std::size_t worker_count);
    http3_worker_directory(const http3_worker_directory&) = delete;
    ~http3_worker_directory();
    http3_worker_directory& operator=(const http3_worker_directory&) = delete;

    [[nodiscard]] std::size_t worker_count() const noexcept {
        return slots_.size();
    }

    // Construction thread, before any worker serves -- for a directory
    // application::add_listener() creates, before any worker uses it.
    void bind_worker(std::size_t index, const worker_ref& worker_value);
    // The owning worker drops queued and future handoffs once shutdown starts.
    void stop_receiving(std::size_t index) noexcept;

    struct local_endpoint_group final {
        asio::ip::udp::endpoint local_{};
        std::vector<http3_endpoint*> open_endpoints_{};
        std::vector<std::shared_ptr<http3_listener_generation>> retired_generations_{};

        void sweep_retired() noexcept {
            std::erase_if(retired_generations_, [](const auto& generation) noexcept {
                return generation->drained();
            });
        }
    };

    // Worker-local endpoint registrations share packet routing across removed
    // and re-added listeners bound to the same UDP endpoint, garbage-collecting
    // retired generations once their last session and handoff drain.
    [[nodiscard]] std::shared_ptr<http3_listener_generation> register_endpoint(std::size_t worker_index, http3_endpoint& endpoint);
    void unregister_endpoint(std::size_t worker_index, http3_endpoint& endpoint) noexcept;
    [[nodiscard]] local_endpoint_group* find_local_group(std::size_t worker_index, const asio::ip::udp::endpoint& local) noexcept;

#if !defined(_WIN32)
    // Pre-binds every worker's SO_REUSEPORT socket (or claims `inherited`'s
    // UDP sockets) for `listener_index` before worker control rounds run, so
    // active workers only claim their ready fd without waiting on bind_cv_.
    void prepare_listener_sockets(std::size_t listener_index, const asio::ip::udp::endpoint& configured_endpoint, const quic_endpoint_secret& secret, inherited_listener_sockets* inherited, std::optional<bool> ipv6_only);
    // The first call for `listener_index` binds every worker's SO_REUSEPORT
    // socket in worker index order 0..N-1 -- or takes `inherited`'s UDP
    // sockets, in that order already, when it holds them -- and attaches
    // SO_ATTACH_REUSEPORT_CBPF on Linux; each call assigns `worker_index`'s
    // socket to `socket`.
    void open_listener_socket(std::size_t worker_index, std::size_t listener_index, const asio::ip::udp::endpoint& configured_endpoint, const quic_endpoint_secret& secret, inherited_listener_sockets* inherited, asio::ip::udp::socket& socket, std::optional<bool> ipv6_only);
    // Closes the sockets of `listener_index` no worker claimed, for a listener
    // whose addition was rolled back.
    void close_unclaimed_listener_sockets(std::size_t listener_index) noexcept;
#endif
    // Any thread. False when the datagram was dropped.
    [[nodiscard]] bool hand_off(std::size_t owner, std::size_t listener_index, std::span<const std::byte> bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index, std::uint32_t ecn = 0) noexcept;
    [[nodiscard]] bool hand_off(std::size_t owner, std::size_t listener_index, const std::shared_ptr<http3_listener_generation>& generation, std::span<const std::byte> bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index, std::uint32_t ecn = 0) noexcept;

private:
    static constexpr std::size_t handoff_bank_slots = 64;
    static constexpr std::size_t handoff_bank_count = http3_max_datagrams_in_flight / handoff_bank_slots;
    static_assert(handoff_bank_count * handoff_bank_slots == http3_max_datagrams_in_flight);
    static constexpr std::uint32_t no_handoff_slot = (std::numeric_limits<std::uint32_t>::max)();

    struct handoff_slot final {
        http3_handoff_datagram datagram_{};
        std::size_t listener_index_{0};
        std::shared_ptr<http3_listener_generation> generation_{};
    };

    struct handoff_bank final {
        std::array<handoff_slot, handoff_bank_slots> slots_{};
    };

    struct receiver final {
        receiver() noexcept = default;
        receiver(const receiver&) = delete;
        receiver& operator=(const receiver&) = delete;
        ~receiver() noexcept;

        [[nodiscard]] local_endpoint_group* find_local_group(const asio::ip::udp::endpoint& local) noexcept;
        [[nodiscard]] local_endpoint_group& ensure_local_group(const asio::ip::udp::endpoint& local);
        void sweep_retired_generations() noexcept;

        [[nodiscard]] handoff_bank* ensure_bank(std::size_t bank_index) noexcept;
        [[nodiscard]] std::uint32_t try_acquire_handoff_slot() noexcept;
        void release_handoff_slot(std::uint32_t slot_index) noexcept;
        void deliver_handoff_slot(std::uint32_t slot_index) noexcept;

        worker_ref owner_worker_{};
        // Read and written only on the owning worker's thread.
        bool stopped_{false};
        indexed_stream_table<std::size_t, http3_endpoint&> live_by_index_;
        std::vector<local_endpoint_group> local_groups_{};

        // Cross-thread bounded recycled handoff slot pool (256 slots across 4
        // lazily allocated 64-slot banks).
        std::array<std::atomic<std::uint64_t>, handoff_bank_count> free_slots_{
            ~std::uint64_t{0},
            ~std::uint64_t{0},
            ~std::uint64_t{0},
            ~std::uint64_t{0},
        };
        std::array<std::atomic<handoff_bank*>, handoff_bank_count> banks_{nullptr, nullptr, nullptr, nullptr};
        std::atomic<std::uint32_t> next_bank_hint_{0};
    };

    struct pending_handoff;

    struct worker_slot final {
        worker_ref worker_;
        std::shared_ptr<receiver> receiver_{std::make_shared<receiver>()};
    };

    struct listener_socket_group final {
        std::vector<int> fds_{};
        std::size_t remaining_claims_{0};
        std::exception_ptr init_error_{};
        bool initializing_{false};
    };

    std::vector<worker_slot> slots_;
    std::mutex bind_mutex_;
    std::condition_variable bind_cv_;
    std::unordered_map<std::size_t, listener_socket_group> listener_sockets_;
    std::unordered_map<std::size_t, std::shared_ptr<http3_listener_generation>> active_generations_;
};

// Where one worker's HTTP/3 endpoints sit among the application's workers:
// the directory (null without an HTTP/3 listener) and this worker's index in
// it, which the connection IDs it issues carry.
struct http3_worker_placement final {
    http3_worker_directory* directory_;
    std::size_t worker_index_;
#if defined(_WIN32)
    // Sends this worker's datagrams from the listener's one UDP socket.
    windows_acceptor* acceptor_;
#endif
};

class http3_session;
class route_table;
class worker_capabilities;

// The worker-owned services every HTTP/3 connection of a worker borrows.
// Each outlives the worker's connections, which their listeners' task scopes
// join.
struct http3_worker_services final {
    asio::io_context& io_;
    const worker_ref& worker_;
    const route_table& routes_;
    worker_capabilities& capabilities_;
    http_server_options& options_;
    connection_scanner& scanner_;
    connection_count& connection_count_;
    const std::size_t& pending_preparations_;
    connection_id_sequence& connection_ids_;
    connection_registry& registry_;
    const stop_token& stop_token_;
    const http_server_worker_state& state_;
    std::atomic<std::size_t>& refused_;
    // Where this worker sits among the application's workers. Its directory
    // (and on Windows its acceptor) is set whenever an endpoint exists.
    http3_worker_placement placement_;
};

// One worker's QUIC endpoint of one HTTP/3 listener: the table from
// connection ID to this worker's connections, connection admission, packet
// steering and the datagram path.
//
// On POSIX the endpoint owns a UDP socket bound with SO_REUSEPORT. On Windows
// the application's acceptor owns the listener's only socket: every datagram
// arrives here handed over through the directory, and every datagram this
// worker sends leaves through the acceptor's bounded queue, so every worker
// serves HTTP/3 alike.
//
// A datagram is delivered to the connection its destination ID names in the
// table. Otherwise an ID that names another worker (routed_quic_cid_owner())
// is handed to it through the directory; an unknown ID with a valid client
// Initial opens a connection on this worker, bounded like TCP by
// max_connections_per_worker_ (the connection idle longest is evicted
// first); an unsupported version gets Version Negotiation (RFC 9000 §6); a
// short header naming a retired ID of this worker gets a rate-limited
// Stateless Reset (RFC 9000 §10.3); any other datagram is dropped.
class http3_endpoint final {
public:
    // `listener_index` names this listener's endpoint on every worker (and in
    // the Windows acceptor), for datagrams handed between them. Its receive
    // loop and connections run in `tasks`, its listener's scope.
    http3_endpoint(const http3_worker_services& services, http_server_session_config& session, asio::ip::udp::endpoint endpoint, std::size_t listener_index, task_group& tasks, connection_count& listener_connections);
    ~http3_endpoint();
    http3_endpoint(const http3_endpoint&) = delete;
    http3_endpoint& operator=(const http3_endpoint&) = delete;

    // On POSIX, bind, inherit or share a serving generation's receive queue.
    // On Windows the acceptor owns that queue. All generations register
    // separately so a retiring connection keeps its own session and IDs.
    void open(inherited_listener_sockets* inherited, http3_endpoint* previous = nullptr);
    // Starts admitting connections, and on POSIX receiving.
    void start() noexcept;
    // The listener was removed: no connection is admitted any more, while
    // established ones are served. After the last one ends the POSIX socket
    // closes; on Windows the acceptor learns that this worker no longer
    // needs the listener's socket.
    void retire() noexcept;
    // The worker stops: no connection is admitted any more, and the POSIX
    // socket closes. Its connections were already closed by the scanner.
    void close() noexcept;
#if !defined(_WIN32)
    // A dup() of the open socket, for application::duplicate_listener_sockets().
    [[nodiscard]] socket_owner duplicate_socket();
#endif

    // A datagram another thread received for this worker.
    void receive_handoff(const http3_handoff_datagram& datagram) noexcept;

    // Session interface.
    [[nodiscard]] const http3_worker_services& services() const noexcept {
        return services_;
    }
    [[nodiscard]] http_server_session_config& session_config() const noexcept {
        return session_;
    }
    [[nodiscard]] const quic_endpoint_secret& secret() const noexcept {
        return *session_.http3_->secret_;
    }
    [[nodiscard]] const asio::ip::udp::endpoint& local_endpoint() const noexcept {
        return local_endpoint_;
    }
    [[nodiscard]] std::size_t listener_index() const noexcept {
        return listener_index_;
    }
    [[nodiscard]] const std::shared_ptr<http3_listener_generation>& generation() const noexcept {
        return generation_;
    }
    [[nodiscard]] bool is_open() const noexcept {
        return open_;
    }
    [[nodiscard]] bool is_admitting() const noexcept {
        return admitting_;
    }
    // Sends one datagram without blocking. On POSIX would_block means the
    // socket's send buffer is full (then wait with wait_writable()); on
    // Windows the datagram is queued to the acceptor, or lost when that
    // bounded queue is full (no_buffer_space).
#if defined(_WIN32)
    [[nodiscard]] std::error_code send(const asio::ip::udp::endpoint& remote, std::span<const std::byte> bytes, const asio::ip::udp::endpoint& local, std::uint32_t interface_index, std::shared_ptr<http3_datagram_writes> writes = {}, std::size_t data_bytes = 0) noexcept;
#else
    [[nodiscard]] std::error_code send(const asio::ip::udp::endpoint& remote, std::span<const std::byte> bytes, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept;
    // A connection can end while the listener socket stays open for others.
    [[nodiscard]] task<std::error_code> wait_writable(asio::cancellation_slot cancellation);
#endif
    // False when another connection already holds the ID.
    [[nodiscard]] bool register_connection_id(const http3_cid_key& key, http3_session& session);
    void unregister_connection_id(const http3_cid_key& key) noexcept;

private:
    using session_pointer = std::unique_ptr<http3_session>;

#if !defined(_WIN32)
    task<void> run_receive_loop();
    worker_signal activated_;
#endif
    task<void> serve(session_pointer session);
    void receive(std::span<const std::byte> bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept;
    void accept(std::span<const std::byte> bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept;
    void send_version_negotiation(const ngtcp2_version_cid& header, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept;
    void send_retry(const ngtcp2_pkt_hd& header, const asio::ip::udp::endpoint& remote, std::size_t max_packet_bytes, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept;
    void send_stateless_connection_close(const ngtcp2_pkt_hd& header, const asio::ip::udp::endpoint& remote, std::uint64_t error_code, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept;
    void send_stateless_reset(std::span<const std::uint8_t> destination_cid, std::size_t trigger_bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept;
    [[nodiscard]] bool consume_stateless_reset_budget() noexcept;
    // A retiring endpoint whose last connection ended.
    void release_after_last_connection() noexcept;

    const http3_worker_services& services_;
    http_server_session_config& session_;
    asio::ip::udp::endpoint configured_endpoint_;
    asio::ip::udp::endpoint local_endpoint_;
    std::size_t listener_index_;
    task_group& tasks_;
    connection_count& listener_connections_;
#if !defined(_WIN32)
    asio::ip::udp::socket socket_;
    // One received datagram at a time; a UDP payload never exceeds it.
    std::vector<std::byte> receive_buffer_;
#endif
    std::unordered_map<http3_cid_key, http3_session*, http3_cid_key_hash> connections_;
    std::chrono::steady_clock::time_point stateless_reset_refill_at_{};
    std::size_t stateless_reset_tokens_{32};
    std::shared_ptr<http3_listener_generation> generation_{};
    // Sessions serve() is running.
    std::size_t sessions_{0};
    // Between open() and close(): datagrams are processed.
    bool open_{false};
    bool admitting_{false};
    bool retiring_{false};
};

}  // namespace ruvia::detail

#endif
