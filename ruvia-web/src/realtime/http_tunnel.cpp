#include "ruvia/http_tunnel.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include "client/pool/http_client_pool.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_client.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "server/connection/inbound_buffer_ops.h"
#include "transport/inbound_buffer.h"
#include "transport/tcp/duplex_byte_lane.h"
#include "transport/tcp/transport_stream_end.h"
namespace ruvia::detail {
class http_capsule_stream_state final {
public:
    http_capsule_stream_state(http_tunnel& tunnel, http_capsule_options config) :
        worker_(tunnel.worker_),
        tunnel_(&tunnel),
        decoder_(config),
        config_(config),
        inbound_(tunnel.inbound_),
        input_reservation_(inbound_),
        payload_reservation_(inbound_),
        held_capsules_reservation_(inbound_),
        lane_(worker_) {
        if (tunnel.client_ != nullptr) {
            memory_pin_.emplace(http_client_response(tunnel.client_));
            auto* domain = &memory_pin_->state_->memory_domain();
            client_input_reservation_ = http_client_in_flight_reservation(domain);
            client_payload_reservation_ = http_client_in_flight_reservation(domain);
            client_held_capsules_reservation_ = http_client_in_flight_reservation(domain);
        }
    }
    // A client tunnel whose owner was destroyed (which closes its output
    // scope) or whose pool has shut down: the pinned response state keeps
    // results and the borrowed input readable, the transport is gone.
    [[nodiscard]] bool client_closed() const noexcept {
        return memory_pin_ && (memory_pin_->state_->pool_ == nullptr || !memory_pin_->state_->tunnel()->output_.output_scope_.active());
    }
    void require() const {
        if (!worker_.is_current()) {
            throw std::logic_error("capsule stream requires its owner worker");
        }
        if (tunnel_ == nullptr || client_closed()) {
            throw std::logic_error("capsule stream is closed");
        }
    }
    [[nodiscard]] bool tunnel_aborted() const noexcept {
        return memory_pin_ ? memory_pin_->state_->flags_.abandoned_ : tunnel_->aborted();
    }
    [[nodiscard]] std::error_code read_error() const {
        // Local abort discards queued input. Otherwise let the transport
        // deliver queued bytes before its error, just like a raw read.
        if (tunnel_aborted()) {
            return std::make_error_code(std::errc::operation_canceled);
        }
        // Peer FIN only ends input. Once the decoder caches EOF it no
        // longer reads the transport, but the open send half can still fail.
        if (lane_.receive_ended() && memory_pin_ && memory_pin_->state_->failure_) {
            try {
                std::rethrow_exception(memory_pin_->state_->failure_);
            } catch (const client_failure_exception& error) {
                return error.code();
            }
        }
        return {};
    }
    [[nodiscard]] lane_lease claim_lane(bool output) {
        constexpr const char* message = "capsule stream operation is already active";
        return output ? lane_.claim_write(message) : lane_.claim_read(message);
    }
    void retain() noexcept {
        ++references_;
    }
    void release() noexcept {
        if (!worker_.is_current()) {
            std::terminate();
        }
        if (--references_ != 0) {
            return;
        }
        if (memory_pin_) {
            client_held_capsules_reservation_.clear();
        }
        auto pin = std::move(memory_pin_);
        delete this;
    }
    [[nodiscard]] std::size_t adopt_capsule_bytes(const std::string& payload_value) {
        const auto bytes = inbound_string_heap_bytes(payload_value);
        const auto next = saturating_add(held_capsule_bytes_, bytes);
        if (memory_pin_) {
            // Transfer the already charged storage, including any spare capacity.
            (native_input_ ? client_input_reservation_ : client_payload_reservation_).clear();
            client_held_capsules_reservation_.resize_to(next);
        } else {
            // Transfer on the same worker without charging the payload twice.
            (native_input_ ? input_reservation_ : payload_reservation_).clear();
            if (!inbound_) {
                return 0;
            }
            held_capsules_reservation_.resize_to(next);
        }
        held_capsule_bytes_ = next;
        return bytes;
    }
    void release_capsule_bytes(std::size_t bytes) noexcept {
        if (bytes == 0) {
            return;
        }
        held_capsule_bytes_ = bytes >= held_capsule_bytes_ ? 0 : held_capsule_bytes_ - bytes;
        if (memory_pin_) {
            client_held_capsules_reservation_.shrink_to(held_capsule_bytes_);
        } else if (inbound_) {
            held_capsules_reservation_.shrink_to(held_capsule_bytes_);
        }
    }
    void abort() noexcept {
        abort_input(false);
    }
    void abort_malformed() noexcept {
        abort_input(true);
    }
    void abort_input(bool malformed) noexcept {
        lane_.require_current_worker();
        if (tunnel_ == nullptr || client_closed()) {
            return;
        }
        // Abort ends I/O, not the adapter's lifetime. Cold operations must
        // observe the same cancellation as an abort on the underlying tunnel.
        if (!tunnel_aborted()) {
            tunnel_->abort_(tunnel_->target_, malformed);
        }
    }
    void clear_input() noexcept {
        input_ = {};
        owned_input_.reset();
        input_reservation_.clear();
        client_input_reservation_.clear();
        offset_ = 0;
        native_input_ = false;
    }
    void close() noexcept {
        lane_.require_current_worker();
        if (lane_.any_active()) {
            std::terminate();
        }
        lane_.scope().close();
        inbound_discard(payload_, payload_reservation_);
        client_payload_reservation_.clear();
        payload_reservation_.release();
        clear_input();
        input_reservation_.release();
        held_capsules_reservation_.release();
        inbound_ = nullptr;
        tunnel_ = nullptr;
    }
    [[nodiscard]] tl::expected<bool, std::error_code> poll_capsule(bool fin, http_capsule_retention retention) try {
        const auto collect = [](void* raw, http_capsule_event event) {
            auto& state = *static_cast<http_capsule_stream_state*>(raw);
            state.type_ = event.type_;
            if (!event.payload_.empty()) {
                if (state.memory_pin_) {
                    inbound_append(state.payload_, state.client_payload_reservation_, as_chars(event.payload_));
                } else {
                    inbound_append(state.payload_, state.payload_reservation_, as_chars(event.payload_));
                }
            }
        };
        const auto bytes_value = as_bytes(input_.substr(offset_));
        const auto result_value = decoder_.feed_one(bytes_value, fin ? http_stream_end::end_stream : http_stream_end::keep_open, collect, this, retention);
        offset_ += result_value.consumed_bytes();
        if (const auto* failure = result_value.get_if<http_capsule_decode_failure>()) {
            abort_malformed();
            const auto code = failure->error() == http_capsule_decode_error::limit_exceeded ? std::errc::message_size : std::errc::protocol_error;
            return tl::unexpected(std::make_error_code(code));
        }
        if (decoder_.state() == codec_state::finished) {
            lane_.mark_receive_ended();
        }
        return result_value.holds<http_capsule_boundary>();
    } catch (const client_failure_exception& error) {
        abort();
        return tl::unexpected(error.code());
    }
    [[nodiscard]] static bool step_interrupted(const operation_steps& steps, std::error_code code) noexcept {
        if (code == std::errc::timed_out) {
            return steps.interrupted_by(operation_abort_cause::timed_out);
        }
        if (code == std::errc::operation_canceled) {
            return steps.interrupted_by(operation_abort_cause::cancelled);
        }
        return false;
    }
    [[nodiscard]] task<tl::expected<bool, std::error_code>> read_input(bool datagrams, const operation_steps& steps) {
        clear_input();
        auto step = steps.try_next();
        if (!step.has_value()) {
            co_return tl::unexpected(std::make_error_code(std::errc::timed_out));
        }
        if (datagrams && has_native_transport()) {
            auto chunk = co_await tunnel_->read_datagram_(tunnel_->target_, std::move(*step));
            if (!chunk) {
                co_return tl::unexpected(chunk.error());
            }
            if (!*chunk) {
                co_return false;
            }
            // The HTTP/3 read completed on this worker without yielding
            // after dequeuing; its capacity is now charged here.
            const auto bytes = inbound_string_heap_bytes((*chunk)->bytes_);
            if (!client_input_reservation_.try_resize_to(bytes)) {
                co_return tl::unexpected(make_error_code(http_client_errc::result_budget_exceeded));
            }
            input_reservation_.resize_to(bytes);
            native_input_ = (*chunk)->datagram_;
            owned_input_.emplace(std::move((*chunk)->bytes_));
            input_ = *owned_input_;
            co_return true;
        }
        // The tunnel keeps this chunk until its next read starts.
        const auto chunk = co_await tunnel_->read_(tunnel_->target_, std::move(*step));
        if (!chunk) {
            co_return tl::unexpected(chunk.error());
        }
        if (!*chunk) {
            co_return false;
        }
        input_ = as_chars(**chunk);
        co_return true;
    }
    [[nodiscard]] bool has_native_transport() const noexcept {
        return tunnel_->read_datagram_ != nullptr && tunnel_->write_datagram_ != nullptr;
    }
    [[nodiscard]] task<tl::expected<bool, std::error_code>> send_datagram(std::string_view bytes, const operation_steps& steps) {
        auto step = steps.try_next();
        if (!step.has_value()) {
            co_return tl::unexpected(std::make_error_code(std::errc::timed_out));
        }
        co_return co_await tunnel_->write_datagram_(tunnel_->target_, bytes, std::move(*step));
    }
    [[nodiscard]] task<tl::expected<void, std::error_code>> write_raw(outbound_bytes bytes, const operation_steps& steps) {
        auto step = steps.try_next();
        if (!step.has_value()) {
            co_return tl::unexpected(std::make_error_code(std::errc::timed_out));
        }
        co_return co_await tunnel_->write_(tunnel_->target_, std::move(bytes), std::move(*step));
    }
    [[nodiscard]] std::size_t write_limit(std::size_t bytes) const noexcept {
        // A client tunnel bounds each write; the server can send the whole frame.
        return memory_pin_ ? memory_pin_->state_->tunnel()->config_.max_chunk_bytes_.value() : bytes;
    }
    [[nodiscard]] task<tl::expected<void, std::error_code>> finish_output(operation_options operation) {
        return tunnel_->finish_(tunnel_->target_, std::move(operation));
    }
    worker_ref worker_;
    std::optional<http_client_response> memory_pin_;
    http_tunnel* tunnel_{};
    http_capsule_decoder decoder_;
    http_capsule_options config_;
    std::optional<std::string> owned_input_;
    std::string_view input_;
    std::size_t offset_{};
    bool native_input_{};
    inbound_buffer_account* inbound_{nullptr};
    inbound_buffer_reservation input_reservation_{};
    std::string payload_;
    inbound_buffer_reservation payload_reservation_{};
    inbound_buffer_reservation held_capsules_reservation_{};
    http_client_in_flight_reservation client_input_reservation_{};
    http_client_in_flight_reservation client_payload_reservation_{};
    http_client_in_flight_reservation client_held_capsules_reservation_{};
    std::size_t held_capsule_bytes_{0};
    std::uint64_t type_{};
    std::size_t references_{1};
    duplex_byte_lane lane_;
};
class capsule_state_pin final {
public:
    explicit capsule_state_pin(http_capsule_stream_state& state_value) noexcept :
        state_(&state_value) {
        state_->retain();
    }
    capsule_state_pin(capsule_state_pin&& other) noexcept :
        state_(std::exchange(other.state_, nullptr)) {}
    capsule_state_pin(const capsule_state_pin&) = delete;
    ~capsule_state_pin() {
        if (state_) {
            state_->release();
        }
    }
    [[nodiscard]] http_capsule_stream_state& state() const {
        // A pin keeps storage alive, not the tunnel. Check the owner when
        // the cold operation starts, before even a cancelled or expired call.
        state_->require();
        return *state_;
    }

private:
    http_capsule_stream_state* state_;
};
namespace {
// A buffered read may never enter the tunnel, and an expired output has
// not started a frame. Reject both before claiming the lane or abort guard.
[[nodiscard]] std::error_code capsule_admission_error(const operation_options& operation) noexcept {
    if (operation.stop_token_.stop_requested()) {
        return std::make_error_code(std::errc::operation_canceled);
    }
    if (operation.timeout_) {
        if (const auto deadline = operation.timeout_->deadline(); deadline && *deadline <= operation_timeout::clock_type::now()) {
            return std::make_error_code(std::errc::timed_out);
        }
    }
    return {};
}

struct capsule_write_input final {
    capsule_state_pin pin_;
    std::string bytes_;
    bool datagram_{};
    operation_options operation_;
};
// Failure aborts the stream, except an interrupted read, which keeps the
// partly received capsule for the next read.
class running_capsule_operation final {
public:
    running_capsule_operation(http_capsule_stream_state& state_value, bool output) :
        state_(state_value),
        exceptions_(std::uncaught_exceptions()),
        lane_(state_value.claim_lane(output)) {}
    ~running_capsule_operation() {
        if (std::uncaught_exceptions() > exceptions_) {
            state_.abort();
        }
    }

private:
    http_capsule_stream_state& state_;
    int exceptions_;
    lane_lease lane_;
};
}  // namespace
}  // namespace ruvia::detail

namespace ruvia {
void http_tunnel::require_unadapted() const {
    if (adapted_) {
        throw std::logic_error("HTTP tunnel is already adapted to a capsule stream");
    }
}
task<tl::expected<std::optional<std::span<const std::byte>>, std::error_code>> http_tunnel::read(operation_options operation) & {
    require_unadapted();
    return read_(target_, std::move(operation));
}
task<tl::expected<std::optional<std::string_view>, std::error_code>> http_tunnel::read_text(operation_options operation) & {
    return detail::read_text_chunk(read(std::move(operation)));
}
task<tl::expected<void, std::error_code>> http_tunnel::write(outbound_bytes bytes_value, operation_options operation) & {
    require_unadapted();
    return write_(target_, std::move(bytes_value), std::move(operation));
}
task<tl::expected<void, std::error_code>> http_tunnel::finish(operation_options operation) & {
    require_unadapted();
    return finish_(target_, std::move(operation));
}
void http_tunnel::abort() & noexcept {
    abort_(target_, false);
}
bool http_tunnel::connected() const noexcept {
    return status_(target_).connected_;
}
bool http_tunnel::aborted() const noexcept {
    return status_(target_).aborted_;
}
std::uint64_t http_tunnel::bytes_received() const noexcept {
    return status_(target_).bytes_received_;
}
std::uint64_t http_tunnel::bytes_sent() const noexcept {
    return status_(target_).bytes_sent_;
}

http_capsule::http_capsule(detail::http_capsule_stream_state& state_value, std::uint64_t type, std::string payload_value, std::size_t reserved_bytes) noexcept :
    state_(&state_value),
    type_(type),
    reserved_bytes_(reserved_bytes),
    payload_(std::move(payload_value)) {
    state_->retain();
}
http_capsule::http_capsule(http_capsule&& other) noexcept :
    state_(std::exchange(other.state_, nullptr)),
    type_(other.type_),
    reserved_bytes_(std::exchange(other.reserved_bytes_, 0)),
    payload_(std::move(other.payload_)) {
    other.payload_.reset();
}
http_capsule& http_capsule::operator=(http_capsule&& other) noexcept {
    if (this != &other) {
        release();
        state_ = std::exchange(other.state_, nullptr);
        type_ = other.type_;
        reserved_bytes_ = std::exchange(other.reserved_bytes_, 0);
        if (other.payload_) {
            payload_.emplace(std::move(*other.payload_));
            other.payload_.reset();
        }
    }
    return *this;
}
http_capsule::~http_capsule() {
    release();
}
std::string http_capsule::take_text() && noexcept {
    std::string extracted = payload_ ? std::move(*payload_) : std::string{};
    release();
    return extracted;
}
std::vector<std::byte> http_capsule::take_bytes() && {
    const auto view = bytes();
    std::vector<std::byte> extracted(view.begin(), view.end());
    release();
    return extracted;
}
std::string http_datagram::take_text() && {
    auto extracted = std::move(capsule_).take_text();
    if (offset_ != 0) {
        extracted.erase(0, (std::min)(offset_, extracted.size()));
    }
    offset_ = 0;
    return extracted;
}
std::vector<std::byte> http_datagram::take_bytes() && {
    const auto view = bytes();
    std::vector<std::byte> extracted(view.begin(), view.end());
    capsule_.release();
    offset_ = 0;
    return extracted;
}
void http_capsule::release() noexcept {
    // Payload storage is returned before its domain pin can retire the pool.
    if (state_ && !state_->worker_.is_current()) {
        std::terminate();
    }
    payload_.reset();
    const auto bytes = std::exchange(reserved_bytes_, 0);
    if (auto* state = std::exchange(state_, nullptr)) {
        state->release_capsule_bytes(bytes);
        state->release();
    }
}
http_capsule_stream::http_capsule_stream(http_tunnel& tunnel, http_capsule_options config) {
    if (!tunnel.worker_.is_current()) {
        throw std::logic_error("capsule stream requires its owner worker");
    }
    // A cold raw read could otherwise start after adaptation and invalidate
    // the decoder's unconsumed view; a raw write could split a capsule.
    if (tunnel.status_(tunnel.target_).operations_pending_) {
        throw std::logic_error("cannot adapt an HTTP tunnel with pending operations");
    }
    state_ = new detail::http_capsule_stream_state(tunnel, config);
    tunnel.adapted_ = true;
}
http_capsule_stream::http_capsule_stream(http_capsule_stream&& other) noexcept :
    state_(std::exchange(other.state_, nullptr)) {}
http_capsule_stream& http_capsule_stream::operator=(http_capsule_stream&& other) noexcept {
    if (this != &other) {
        release();
        state_ = std::exchange(other.state_, nullptr);
    }
    return *this;
}
http_capsule_stream::~http_capsule_stream() {
    release();
}
void http_capsule_stream::release() noexcept {
    if (auto* state = std::exchange(state_, nullptr)) {
        state->close();
        state->release();
    }
}
void http_capsule_stream::abort() & noexcept {
    if (state_) {
        state_->abort();
    }
}
http_capsule_stream http_tunnel::capsules(http_capsule_options config) & {
    // The tunnel's protocol owns Capsule Protocol negotiation (RFC 9297
    // section 3.4); a server route that did not declare datagrams never
    // advertised it.
    if (!negotiated_.capsules_) {
        throw std::logic_error("HTTP tunnel did not negotiate the Capsule Protocol");
    }
    require_unadapted();
    return http_capsule_stream(*this, config);
}
task<tl::expected<std::optional<http_capsule>, std::error_code>> http_capsule_stream::read(operation_options operation) & {
    if (!state_) {
        throw std::logic_error("capsule stream is empty");
    }
    state_->require();
    return state_->lane_.attach(read_owned(detail::capsule_state_pin(*state_), std::move(operation)));
}
task<tl::expected<std::optional<http_capsule>, std::error_code>> http_capsule_stream::read_owned(detail::capsule_state_pin pin, operation_options operation) {
    auto& state_value = pin.state();
    if (const auto error = detail::capsule_admission_error(operation)) {
        co_return tl::unexpected(error);
    }
    const ruvia::operation_steps steps(std::move(operation));
    detail::running_capsule_operation running(state_value, false);
    if (const auto error = state_value.read_error()) {
        co_return tl::unexpected(error);
    }
    if (state_value.lane_.receive_ended()) {
        co_return std::optional<http_capsule>{std::nullopt};
    }
    for (;;) {
        bool fin{};
        if (state_value.offset_ == state_value.input_.size()) {
            const auto more = co_await state_value.read_input(false, steps);
            if (!more) {
                if (!state_value.tunnel_aborted() && !detail::http_capsule_stream_state::step_interrupted(steps, more.error())) {
                    state_value.abort();
                }
                co_return tl::unexpected(more.error());
            }
            fin = !*more;
        }
        const auto polled = state_value.poll_capsule(fin, http_capsule_retention::all);
        if (!polled) {
            co_return tl::unexpected(polled.error());
        }
        if (*polled) {
            auto payload_value = std::move(state_value.payload_);
            state_value.payload_ = std::string{};
            const auto reserved = state_value.adopt_capsule_bytes(payload_value);
            co_return std::optional<http_capsule>{http_capsule(state_value, state_value.type_, std::move(payload_value), reserved)};
        }
        if (state_value.lane_.receive_ended()) {
            co_return std::optional<http_capsule>{std::nullopt};
        }
    }
}
task<tl::expected<void, std::error_code>> http_capsule_stream::write(std::uint64_t type, outbound_bytes payload_value, operation_options operation) & {
    if (!state_) {
        throw std::logic_error("capsule stream is empty");
    }
    state_->require();
    state_->lane_.require_send_open("capsule sending direction is closed");
    std::array<std::byte, 16> header{};
    const auto encoded = encode_http_capsule_header(header, type, payload_value.size());
    if (!encoded || payload_value.size() > state_->config_.max_capsule_bytes_) {
        throw std::length_error("invalid capsule type or payload length");
    }
    return write_frame(as_chars(byte_view(header.data(), *encoded)), std::move(payload_value), false, std::move(operation));
}
namespace {

[[nodiscard]] task<tl::expected<void, std::error_code>> write_capsule_frame(detail::capsule_write_input input) {
    auto& state_value = input.pin_.state();
    if (const auto error = detail::capsule_admission_error(input.operation_)) {
        co_return tl::unexpected(error);
    }
    const ruvia::operation_steps steps(std::move(input.operation_));
    // A cold write may start after finish(). Reject it before arming the
    // failure guard: no frame has started, and the read lane is still usable.
    state_value.lane_.require_send_open("capsule sending direction is closed");
    detail::running_capsule_operation running(state_value, true);
    if (input.datagram_) {
        const auto sent = co_await state_value.send_datagram(input.bytes_, steps);
        if (!sent) {
            state_value.abort();
            co_return tl::unexpected(sent.error());
        }
        if (*sent) {
            co_return tl::expected<void, std::error_code>{};
        }
        std::array<std::byte, 16> header{};
        const auto encoded = encode_http_capsule_header(header, http_datagram_capsule_type, input.bytes_.size());
        if (!encoded) {
            throw std::length_error("HTTP Datagram exceeds capsule bound");
        }
        input.bytes_.insert(0, as_chars(byte_view(header.data(), *encoded)));
    }
    const auto limit = state_value.write_limit(input.bytes_.size());
    if (input.bytes_.size() <= limit) {
        const auto written = co_await state_value.write_raw(std::move(input.bytes_), steps);
        if (!written) {
            state_value.abort();
            co_return tl::unexpected(written.error());
        }
    } else {
        std::string_view remaining = input.bytes_;
        while (!remaining.empty()) {
            const auto chunk = remaining.substr(0, limit);
            const auto written = co_await state_value.write_raw(chunk, steps);
            if (!written) {
                state_value.abort();
                co_return tl::unexpected(written.error());
            }
            remaining.remove_prefix(chunk.size());
        }
    }
    co_return tl::expected<void, std::error_code>{};
}

[[nodiscard]] task<tl::expected<void, std::error_code>> finish_capsule_stream(detail::capsule_state_pin pin, operation_options finish_operation) {
    auto& state_value = pin.state();
    if (const auto error = detail::capsule_admission_error(finish_operation)) {
        co_return tl::unexpected(error);
    }
    detail::running_capsule_operation running(state_value, true);
    // A cached FIN must not hide a later abort or transport failure.
    if (state_value.lane_.send_ended() && !state_value.tunnel_->aborted()) {
        co_return tl::expected<void, std::error_code>{};
    }
    const auto finished = co_await state_value.finish_output(std::move(finish_operation));
    if (!finished) {
        state_value.abort();
        co_return tl::unexpected(finished.error());
    }
    state_value.lane_.mark_send_ended();
    co_return tl::expected<void, std::error_code>{};
}

}  // namespace

task<tl::expected<void, std::error_code>> http_capsule_stream::write_frame(std::string_view prefix, outbound_bytes payload_value, bool datagram, operation_options operation) {
    auto bytes_value = std::move(payload_value).take_text();
    if (!prefix.empty()) {
        bytes_value.insert(0, prefix);
    }
    return state_->lane_.attach(write_capsule_frame(detail::capsule_write_input{detail::capsule_state_pin(*state_), std::move(bytes_value), datagram, std::move(operation)}));
}
task<tl::expected<void, std::error_code>> http_capsule_stream::finish(operation_options operation) & {
    if (!state_) {
        throw std::logic_error("capsule stream is empty");
    }
    state_->require();
    return state_->lane_.attach(finish_capsule_stream(detail::capsule_state_pin(*state_), std::move(operation)));
}

http_datagram_stream::http_datagram_stream(http_capsule_stream&& stream, http_datagram_mode mode) :
    stream_(std::move(stream)),
    mode_(mode) {}
http_datagram_stream http_tunnel::datagram_stream(http_capsule_options config, http_datagram_mode mode) {
    if (!negotiated_.datagrams_) {
        throw std::logic_error("HTTP tunnel did not negotiate HTTP Datagrams");
    }
    return http_datagram_stream(capsules(config), mode);
}
http_datagram_stream http_tunnel::datagrams(http_capsule_options config) & {
    return datagram_stream(config, http_datagram_mode::raw);
}
http_datagram_stream http_tunnel::udp(http_capsule_options config) & {
    return datagram_stream(config, http_datagram_mode::connect_udp);
}
task<tl::expected<std::optional<http_datagram>, std::error_code>> http_datagram_stream::read(operation_options operation) & {
    if (!stream_.state_) {
        throw std::logic_error("HTTP Datagram stream is empty");
    }
    stream_.state_->require();
    return stream_.state_->lane_.attach(read_owned(detail::capsule_state_pin(*stream_.state_), mode_, std::move(operation)));
}
task<tl::expected<std::optional<http_datagram>, std::error_code>> http_datagram_stream::read_owned(detail::capsule_state_pin pin, http_datagram_mode mode, operation_options operation) {
    auto& state_value = pin.state();
    if (const auto error = detail::capsule_admission_error(operation)) {
        co_return tl::unexpected(error);
    }
    const ruvia::operation_steps steps(std::move(operation));
    detail::running_capsule_operation running(state_value, false);
    if (const auto error = state_value.read_error()) {
        co_return tl::unexpected(error);
    }
    for (;;) {
        if (state_value.lane_.receive_ended()) {
            co_return std::optional<http_datagram>{std::nullopt};
        }
        bool fin{};
        if (state_value.offset_ == state_value.input_.size()) {
            const auto more = co_await state_value.read_input(true, steps);
            if (!more) {
                if (!state_value.tunnel_aborted() && !detail::http_capsule_stream_state::step_interrupted(steps, more.error())) {
                    state_value.abort();
                }
                co_return tl::unexpected(more.error());
            }
            fin = !*more;
        }
        // The decoder drops other capsule types and, for CONNECT-UDP, unknown
        // Context IDs before the length limit applies (RFC 9297 section 3.2).
        if (!state_value.native_input_) {
            const auto polled = state_value.poll_capsule(fin, mode == http_datagram_mode::connect_udp ? http_capsule_retention::udp_payloads : http_capsule_retention::datagrams);
            if (!polled) {
                co_return tl::unexpected(polled.error());
            }
            if (!*polled) {
                continue;
            }
        }
        const bool native = state_value.native_input_;
        auto& owned = native ? *state_value.owned_input_ : state_value.payload_;
        if (native) {
            state_value.offset_ = state_value.input_.size();
        }
        const auto bytes_value = as_bytes(std::string_view(owned));
        http_datagram_session datagrams;
        // Only CONNECT-UDP mode can report an error here.
        const auto decoded = datagrams.receive_datagram(mode, bytes_value);
        if (!decoded) {
            state_value.abort_malformed();
            const auto code = decoded.error() == http_datagram_error::payload_too_large ? std::errc::message_size : std::errc::protocol_error;
            co_return tl::unexpected(std::make_error_code(code));
        }
        if (!*decoded) {
            if (!native) {
                detail::inbound_clear_retaining_small(state_value.payload_, state_value.payload_reservation_);
                state_value.client_payload_reservation_.shrink_to(detail::inbound_string_heap_bytes(state_value.payload_));
            }
            continue;
        }
        const std::size_t offset = bytes_value.size() - (*decoded)->size();
        if (native && owned.size() > state_value.config_.max_capsule_bytes_) {
            state_value.abort_malformed();
            co_return tl::unexpected(std::make_error_code(std::errc::message_size));
        }
        auto result_value = std::move(owned);
        const auto reserved = state_value.adopt_capsule_bytes(result_value);
        if (native) {
            state_value.clear_input();
        } else {
            state_value.payload_ = std::string{};
        }
        co_return std::optional<http_datagram>{http_datagram(http_capsule(state_value, http_datagram_capsule_type, std::move(result_value), reserved), offset)};
    }
}
task<tl::expected<void, std::error_code>> http_datagram_stream::write(outbound_bytes payload_value, operation_options operation) & {
    if (!stream_.state_) {
        throw std::logic_error("HTTP Datagram stream is empty");
    }
    auto& state_value = *stream_.state_;
    state_value.require();
    state_value.lane_.require_send_open("HTTP Datagram sending direction is closed");
    const bool udp = mode_ == http_datagram_mode::connect_udp;
    const auto context_bytes = udp ? std::size_t{1} : std::size_t{0};
    if (context_bytes > state_value.config_.max_capsule_bytes_ || payload_value.size() > state_value.config_.max_capsule_bytes_ - context_bytes) {
        throw std::length_error("HTTP Datagram exceeds capsule bound");
    }
    const auto payload_view = payload_value.bytes();
    http_datagram_session session_value;
    const auto plan = session_value.prepare_datagram(mode_, payload_view);
    if (!plan) {
        throw std::length_error("HTTP Datagram payload exceeds its bound");
    }
    if (state_value.has_native_transport()) {
        return stream_.write_frame(udp ? std::string_view("\0", 1) : std::string_view{}, std::move(payload_value), true, std::move(operation));
    }
    return stream_.write_frame(as_chars(plan->prefix()), std::move(payload_value), false, std::move(operation));
}
}  // namespace ruvia
