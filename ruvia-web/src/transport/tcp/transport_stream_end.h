#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>

#include <asio/error.hpp>
#include <asio/ssl/error.hpp>
#include <tl/expected.hpp>

#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "transport/duplex_byte_transport.h"

// Which inbound transport errors end a connection rather than report a fault.
// http_stream_end, how a write ends a stream, belongs to the public
// duplex_byte_transport contract.
namespace ruvia::detail {

// Convert only the chunk view; the issued read owns the operation, including EOF.
[[nodiscard]] task<std::optional<std::string_view>> read_text_chunk(task<std::optional<std::span<const std::byte>>> read);
[[nodiscard]] task<tl::expected<std::optional<std::string_view>, std::error_code>> read_text_chunk(task<tl::expected<std::optional<std::span<const std::byte>>, std::error_code>> read);

// Whether a read error marks the end of input rather than a read failure: a
// TCP FIN or TLS close_notify (eof), or a TLS peer that closed TCP without
// close_notify (stream_truncated). Message-delimited protocols above the
// stream still detect a truncated message themselves; the transport only
// reports that no more bytes follow.
[[nodiscard]] inline bool is_stream_read_end(const std::error_code& error) noexcept {
    return error == asio::error::eof || error == asio::ssl::error::stream_truncated;
}

// A failed I/O operation on the inbound connection's own transport: the socket
// or TLS stream this server accepted. The type carries the failure's
// provenance, so connection_failure_sink can tell a connection that ended (the
// peer reset it, or this server cancelled its I/O) from a handler or upstream
// failure that happens to carry the same error code. Handlers still observe it
// as a std::system_error.
class inbound_transport_error final : public std::system_error {
public:
    inbound_transport_error(std::error_code code, const char* what_arg) :
        std::system_error(code, what_arg) {}
};

// Errors with which an inbound connection ends without any fault on this side:
// the peer closed it (including a TLS peer that closed TCP without
// close_notify), reset or aborted it, the network gave up on a vanished peer,
// or this server ended the I/O itself. Cancellation may carry Asio's native
// operation_aborted code or the generic operation_canceled condition used by
// the TLS output pump. Multiplexed drivers also report resets, aborts and
// timeouts in the generic category; bad_descriptor is I/O after our own close
// (stop, drain, or a timeout). Only this server closes an inbound socket, so
// these codes cannot come from anything else on the inbound transport.
[[nodiscard]] inline bool is_inbound_connection_end(const std::error_code& error) noexcept {
    return is_stream_read_end(error) || error == asio::error::connection_reset || error == std::errc::connection_reset || error == asio::error::connection_aborted || error == std::errc::connection_aborted || error == asio::error::broken_pipe || error == asio::error::operation_aborted || error == std::errc::operation_canceled || error == asio::error::bad_descriptor || error == asio::error::timed_out || error == std::errc::timed_out || error == asio::error::not_connected || error == asio::error::shut_down;
}

// The next step of `steps`; throws the operation's timeout, naming
// `operation_name`, once its deadline has passed.
[[nodiscard]] inline operation_options next_step_or_timeout(const operation_steps& steps, const char* operation_name) {
    auto step = steps.try_next();
    if (!step.has_value()) {
        operation_abort_guard::throw_cause(operation_abort_cause::timed_out, operation_name);
    }
    return *std::move(step);
}

}  // namespace ruvia::detail
