#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/capability_scope.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/ip_address.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

namespace detail {
class tcp_client_state;
}

struct tcp_client_config final {
    // An unbracketed IP literal or ASCII DNS name. DNS requires a blocking pool
    // on the bound event loop. Configuration is owned before construction returns.
    std::string host_{};
    port_number port_{};
    client_tls_config tls_{};
    client_tcp_config tcp_{};
    // RFC 7301 opaque protocol names, in preference order: 1..255 bytes each,
    // at most 65535 encoded bytes in total. Non-empty offers require TLS.
    std::vector<std::string> alpn_{};
    std::optional<timeout_duration> connect_timeout_{std::chrono::seconds(5)};
    std::optional<timeout_duration> read_timeout_{};
    std::optional<timeout_duration> write_timeout_{};
};

// Address-stable owner of one outbound byte stream, with the shared DNS,
// Happy Eyeballs and SAN-authenticating TLS/mTLS transport.
// Operations run on worker(); construction, request_stop and destruction may run on
// another thread. Connect once; one read and one write may run concurrently,
// but overlapping operations in the same direction throw std::logic_error.
// Timeouts begin when awaited; each call's `operation` may tighten the configured
// timeout. Cancellation or I/O failure closes both directions, never permitting
// reuse of a partially transmitted TLS record. Remote/network/TLS/timeout/cancel
// failures return tl::unexpected(std::error_code) (timed_out / operation_canceled
// for deadlines / cancellation). Programmer contract violations throw
// std::invalid_argument or std::logic_error.
// Cold tasks retain their input and owner; shutdown and loop stop retire cold
// read/write operations and join running ones before retiring the transport.
class tcp_client final {
public:
    tcp_client(worker_ref worker, const tcp_client_config& config);
    ~tcp_client();
    tcp_client(const tcp_client&) = delete;
    tcp_client& operator=(const tcp_client&) = delete;
    tcp_client(tcp_client&&) = delete;
    tcp_client& operator=(tcp_client&&) = delete;

    [[nodiscard]] task<tl::expected<void, std::error_code>> connect(operation_options operation = {}) &;
    // Owner loop, after connect(). Empty for TCP or if the peer skipped ALPN.
    // The view borrows this connection until request_stop, shutdown or I/O failure.
    [[nodiscard]] std::string_view alpn() const& RUVIA_LIFETIMEBOUND;
    std::string_view alpn() const&& = delete;
    // Owner loop, after connect(). Whether kernel TLS (kTLS) offloads this
    // connection's transmit or receive path; false for plain TCP or user-space TLS.
    [[nodiscard]] bool ktls_send() const&;
    bool ktls_send() const&& = delete;
    [[nodiscard]] bool ktls_recv() const&;
    bool ktls_recv() const&& = delete;
    // Owner loop, after connect().
    [[nodiscard]] ip_endpoint local_endpoint() const&;
    ip_endpoint local_endpoint() const&& = delete;
    [[nodiscard]] ip_endpoint peer_endpoint() const&;
    ip_endpoint peer_endpoint() const&& = delete;
    // At most 4 KiB. nullopt is EOF (TCP FIN, TLS close_notify or truncation).
    // Borrowed bytes remain valid until the next read starts or shutdown joins;
    // retain this owner while using the view. EOF does not end the write lane.
    [[nodiscard]] task<tl::expected<std::optional<std::span<const std::byte>>, std::error_code>> read(operation_options operation = {}) &;
    [[nodiscard]] task<tl::expected<std::optional<std::string_view>, std::error_code>> read_text(operation_options operation = {}) &;
    // Owns the bytes before returning the cold task (exact std::string rvalues
    // move without copying); completes after all bytes are written. Failure may
    // have sent a prefix and always retires the stream.
    [[nodiscard]] task<tl::expected<void, std::error_code>> write(outbound_bytes bytes, operation_options operation = {}) &;
    // Borrowed segments are copied before returning. Use writev to transfer
    // owned segments or shared slices without copying the payload.
    [[nodiscard]] task<tl::expected<void, std::error_code>> write(argument_list<byte_view> chunks, operation_options operation = {}) &;
    // One write lane and deadline for the whole sequence. Empty segments
    // are ignored. A single syscall or atomic delivery is not guaranteed.
    [[nodiscard]] task<tl::expected<void, std::error_code>> writev(std::vector<outbound_bytes> chunks, operation_options operation = {}) &;
    // Ends the send direction (TCP FIN or TLS outbound close_notify) while
    // keeping read() available until peer EOF. Idempotent once completed;
    // subsequent write() and writev() calls throw std::logic_error.
    [[nodiscard]] task<tl::expected<void, std::error_code>> finish(operation_options operation = {}) &;

    // Immediate whole-connection teardown, not a send half-close. TLS uses
    // the shared transport's bounded best-effort close_notify before closing.
    void request_stop() & noexcept;
    // Aborts and waits for operation and socket retirement. This
    // is not a TLS graceful shutdown or a send half-close. Run on worker().
    [[nodiscard]] task<void> shutdown() &;
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

private:
    std::shared_ptr<detail::tcp_client_state> state_;
};

}  // namespace ruvia
