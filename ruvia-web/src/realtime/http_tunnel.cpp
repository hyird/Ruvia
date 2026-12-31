#include "ruvia/http_tunnel.h"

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
#include "ruvia/http_client.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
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
            client_held_capsules_reservation_ = http_client_in_flight_reservation(&memory_pin_->state_->memory_domain());
        }
    }
    // A client tunnel whose owner was destroyed (which closes its output
    // scope) or whose pool has shut down: the pinned response state keeps
    // results and the borrowed input readable, the transport is gone.
    [[nodiscard]] bool client_closed() const noexcept {
        return memory_pin_ && (memory_pin_->state_->pool_ == nullptr || !memory_pin_->state_->tunnel()->output_.output_scope_.active());
    }
    void require() const {
        if (closed_ || client_closed()) {
            throw std::logic_error("capsule stream is closed");
        }
        if (!worker_.is_current()) {
            throw std::logic_error("capsule stream requires its owner worker");
        }
    }
    [[nodiscard]] lane_lease claim_lane(bool output) {
        require();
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
    [[nodiscard]] std::size_t adopt_capsule_bytes(const std::string& payload_value, bool from_input_reservation) {
        const auto bytes = inbound_string_heap_bytes(payload_value);
        if (memory_pin_) {
            const auto next = held_capsule_bytes_ > (std::numeric_limits<std::size_t>::max)() - bytes ? (std::numeric_limits<std::size_t>::max)() : held_capsule_bytes_ + bytes;
            client_held_capsules_reservation_.resize_to(next);
            held_capsule_bytes_ = next;
            if (from_input_reservation) {
                input_reservation_.clear();
            } else {
                payload_reservation_.clear();
            }
            return bytes;
        }
        if (inbound_ != nullptr && !server_budget_detached_) {
            if (from_input_reservation) {
                input_reservation_.clear();
            } else {
                payload_reservation_.clear();
            }
            const auto next = held_capsule_bytes_ > (std::numeric_limits<std::size_t>::max)() - bytes ? (std::numeric_limits<std::size_t>::max)() : held_capsule_bytes_ + bytes;
            held_capsules_reservation_.resize_to(next);
            held_capsule_bytes_ = next;
            return bytes;
        }
        if (from_input_reservation) {
            input_reservation_.clear();
        } else {
            payload_reservation_.clear();
        }
        return 0;
    }
    void release_capsule_bytes(std::size_t bytes) noexcept {
        if (bytes == 0) {
            return;
        }
        held_capsule_bytes_ = bytes >= held_capsule_bytes_ ? 0 : held_capsule_bytes_ - bytes;
        if (memory_pin_) {
            client_held_capsules_reservation_.shrink_to(held_capsule_bytes_);
        } else if (!server_budget_detached_) {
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
        if (closed_) {
            return;
        }
        if (client_closed()) {
            closed_ = true;
            return;
        }
        if (!worker_.is_current()) {
            std::terminate();
        }
        closed_ = true;
        tunnel_->abort_(tunnel_->target_, malformed);
    }
    void clear_input() noexcept {
        input_ = {};
        if (owned_input_) {
            std::string{}.swap(*owned_input_);
            owned_input_.reset();
        }
        input_reservation_.clear();
        offset_ = 0;
        native_input_ = false;
    }
    void close() noexcept {
        lane_.require_current_worker();
        if (lane_.any_active()) {
            std::terminate();
        }
        closed_ = true;
        lane_.scope().close();
        inbound_discard(payload_, payload_reservation_);
        payload_reservation_.release();
        clear_input();
        input_reservation_.release();
        held_capsules_reservation_.release();
        server_budget_detached_ = true;
        inbound_ = nullptr;
        tunnel_ = nullptr;
    }
    [[nodiscard]] bool poll_capsule(bool fin, http_capsule_retention retention) {
        const auto collect = [](void* raw, http_capsule_event event) {
            auto& state = *static_cast<http_capsule_stream_state*>(raw);
            state.type_ = event.type_;
            if (!event.payload_.empty()) {
                inbound_append(state.payload_, state.payload_reservation_, as_chars(event.payload_));
            }
        };
        const auto bytes_value = as_bytes(input_.substr(offset_));
        const auto result_value = decoder_.feed_one(bytes_value, fin ? http_stream_end::end_stream : http_stream_end::keep_open, collect, this, retention);
        offset_ += result_value.consumed_bytes();
        if (result_value.holds<http_capsule_decode_failure>()) {
            abort_malformed();
            throw std::runtime_error("invalid or oversized capsule stream");
        }
        if (decoder_.state() == codec_state::finished) {
            lane_.mark_receive_ended();
        }
        return result_value.holds<http_capsule_boundary>();
    }
    // Interruptions are std::system_error (timed_out / operation_canceled);
    // a client tunnel reports them as its http_client_error subclass.
    [[noreturn]] void throw_interrupted(operation_abort_cause cause, const char* operation_name) const {
        if (memory_pin_) {
            throw http_client_error(std::make_error_code(cause == operation_abort_cause::timed_out ? std::errc::timed_out : std::errc::operation_canceled), operation_name);
        }
        operation_abort_guard::throw_cause(cause, operation_name);
    }
    // A stop requested before an operation starts leaves the stream untouched.
    void throw_if_stopped_before_start(const operation_options& operation, const char* operation_name) const {
        if (operation.stop_token_.stop_requested()) {
            throw_interrupted(operation_abort_cause::cancelled, operation_name);
        }
    }
    [[nodiscard]] operation_options next_step(const operation_steps& steps, const char* operation_name) const {
        auto step = steps.try_next();
        if (!step.has_value()) {
            throw_interrupted(operation_abort_cause::timed_out, operation_name);
        }
        return std::move(*step);
    }
    // Whether the exception being handled is a step interrupted by `steps`.
    [[nodiscard]] static bool interrupted(const operation_steps& steps) noexcept {
        try {
            throw;
        } catch (const std::system_error& error) {
            return steps.interrupted(error);
        } catch (...) {
            return false;
        }
    }
    [[nodiscard]] task<bool> read_input(bool datagrams, const operation_steps& steps) {
        clear_input();
        if (datagrams && has_native_transport()) {
            auto chunk = co_await tunnel_->read_datagram_(tunnel_->target_, next_step(steps, "capsule read"));
            if (!chunk) {
                co_return false;
            }
            // The HTTP/3 read completed on this worker without yielding
            // after dequeuing; its capacity is now charged here.
            input_reservation_.resize_to(inbound_string_heap_bytes(chunk->bytes_));
            native_input_ = chunk->datagram_;
            owned_input_.emplace(std::move(chunk->bytes_));
            input_ = *owned_input_;
            co_return true;
        }
        // The tunnel keeps this chunk until its next read starts.
        const auto chunk = co_await tunnel_->read_(tunnel_->target_, next_step(steps, "capsule read"));
        if (!chunk) {
            co_return false;
        }
        input_ = as_chars(*chunk);
        co_return true;
    }
    [[nodiscard]] bool has_native_transport() const noexcept {
        return tunnel_->read_datagram_ != nullptr && tunnel_->write_datagram_ != nullptr;
    }
    [[nodiscard]] task<bool> send_datagram(std::string_view bytes, const operation_steps& steps) {
        return tunnel_->write_datagram_(tunnel_->target_, bytes, next_step(steps, "capsule write"));
    }
    [[nodiscard]] task<void> write_raw(outbound_bytes bytes, const operation_steps& steps) {
        return tunnel_->write_(tunnel_->target_, std::move(bytes), next_step(steps, "capsule write"));
    }
    [[nodiscard]] std::size_t write_limit(std::size_t bytes) const noexcept {
        // A client tunnel bounds each write; the server can send the whole frame.
        return memory_pin_ ? memory_pin_->state_->tunnel()->config_.max_chunk_bytes_ : bytes;
    }
    [[nodiscard]] task<void> finish_output(operation_options operation) {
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
    http_client_in_flight_reservation client_held_capsules_reservation_{};
    std::size_t held_capsule_bytes_{0};
    bool server_budget_detached_{false};
    std::uint64_t type_{};
    bool closed_{};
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
    [[nodiscard]] http_capsule_stream_state& state() const noexcept {
        return *state_;
    }

private:
    http_capsule_stream_state* state_;
};
namespace {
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
        if (aborts_ && std::uncaught_exceptions() > exceptions_) {
            state_.abort();
        }
    }
    void keep_stream() noexcept {
        aborts_ = false;
    }

private:
    http_capsule_stream_state& state_;
    int exceptions_;
    bool aborts_{true};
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
task<std::optional<std::span<const std::byte>>> http_tunnel::read(operation_options operation) & {
    require_unadapted();
    return read_(target_, std::move(operation));
}
task<std::optional<std::string_view>> http_tunnel::read_text(operation_options operation) & {
    return detail::read_text_chunk(read(std::move(operation)));
}
task<void> http_tunnel::write(outbound_bytes bytes_value, operation_options operation) & {
    require_unadapted();
    return write_(target_, std::move(bytes_value), std::move(operation));
}
task<void> http_tunnel::finish(operation_options operation) & {
    return finish_(target_, std::move(operation));
}
void http_tunnel::abort() & noexcept {
    abort_(target_, false);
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
task<std::optional<http_capsule>> http_capsule_stream::read(operation_options operation) & {
    if (!state_) {
        throw std::logic_error("capsule stream is empty");
    }
    state_->require();
    return state_->lane_.attach(read_owned(detail::capsule_state_pin(*state_), std::move(operation)));
}
task<std::optional<http_capsule>> http_capsule_stream::read_owned(detail::capsule_state_pin pin, operation_options operation) {
    auto& state_value = pin.state();
    state_value.throw_if_stopped_before_start(operation, "capsule read");
    const ruvia::operation_steps steps(std::move(operation));
    detail::running_capsule_operation running(state_value, false);
    if (state_value.lane_.receive_ended()) {
        co_return std::nullopt;
    }
    try {
        for (;;) {
            bool fin{};
            if (state_value.offset_ == state_value.input_.size()) {
                fin = !co_await state_value.read_input(false, steps);
            }
            if (state_value.poll_capsule(fin, http_capsule_retention::all)) {
                auto payload_value = std::move(state_value.payload_);
                state_value.payload_ = std::string{};
                const auto reserved = state_value.adopt_capsule_bytes(payload_value, false);
                co_return http_capsule(state_value, state_value.type_, std::move(payload_value), reserved);
            }
            if (state_value.lane_.receive_ended()) {
                co_return std::nullopt;
            }
        }
    } catch (...) {
        if (detail::http_capsule_stream_state::interrupted(steps)) {
            running.keep_stream();
        }
        throw;
    }
}
task<void> http_capsule_stream::write(std::uint64_t type, outbound_bytes payload_value, operation_options operation) & {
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

[[nodiscard]] task<void> write_capsule_frame(detail::capsule_write_input input) {
    auto& state_value = input.pin_.state();
    state_value.throw_if_stopped_before_start(input.operation_, "capsule write");
    const ruvia::operation_steps steps(std::move(input.operation_));
    detail::running_capsule_operation running(state_value, true);
    state_value.lane_.require_send_open("capsule sending direction is closed");
    try {
        if (input.datagram_) {
            if (co_await state_value.send_datagram(input.bytes_, steps)) {
                co_return;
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
            co_await state_value.write_raw(std::move(input.bytes_), steps);
        } else {
            std::string_view remaining = input.bytes_;
            while (!remaining.empty()) {
                const auto chunk = remaining.substr(0, limit);
                co_await state_value.write_raw(chunk, steps);
                remaining.remove_prefix(chunk.size());
            }
        }
    } catch (...) {
        state_value.abort();
        throw;
    }
}

[[nodiscard]] task<void> finish_capsule_stream(detail::capsule_state_pin pin, operation_options finish_operation) {
    auto& state_value = pin.state();
    state_value.throw_if_stopped_before_start(finish_operation, "capsule finish");
    detail::running_capsule_operation running(state_value, true);
    if (!state_value.lane_.send_ended()) {
        co_await state_value.finish_output(std::move(finish_operation));
        state_value.lane_.mark_send_ended();
    }
}

}  // namespace

task<void> http_capsule_stream::write_frame(std::string_view prefix, outbound_bytes payload_value, bool datagram, operation_options operation) {
    auto bytes_value = std::move(payload_value).take_text();
    if (!prefix.empty()) {
        bytes_value.insert(0, prefix);
    }
    return state_->lane_.attach(write_capsule_frame(detail::capsule_write_input{detail::capsule_state_pin(*state_), std::move(bytes_value), datagram, std::move(operation)}));
}
task<void> http_capsule_stream::finish(operation_options operation) & {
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
task<std::optional<http_datagram>> http_datagram_stream::read(operation_options operation) & {
    if (!stream_.state_) {
        throw std::logic_error("HTTP Datagram stream is empty");
    }
    stream_.state_->require();
    return stream_.state_->lane_.attach(read_owned(detail::capsule_state_pin(*stream_.state_), mode_, std::move(operation)));
}
task<std::optional<http_datagram>> http_datagram_stream::read_owned(detail::capsule_state_pin pin, http_datagram_mode mode, operation_options operation) {
    auto& state_value = pin.state();
    state_value.throw_if_stopped_before_start(operation, "HTTP Datagram read");
    const ruvia::operation_steps steps(std::move(operation));
    detail::running_capsule_operation running(state_value, false);
    try {
        for (;;) {
            if (state_value.lane_.receive_ended()) {
                co_return std::nullopt;
            }
            bool fin{};
            if (state_value.offset_ == state_value.input_.size()) {
                fin = !co_await state_value.read_input(true, steps);
            }
            // The decoder drops other capsule types and, for CONNECT-UDP, unknown
            // Context IDs before the length limit applies (RFC 9297 section 3.2).
            if (!state_value.native_input_ && !state_value.poll_capsule(fin, mode == http_datagram_mode::connect_udp ? http_capsule_retention::udp_payloads : http_capsule_retention::datagrams)) {
                continue;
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
                throw std::runtime_error("malformed CONNECT-UDP datagram");
            }
            if (!*decoded) {
                if (!native) {
                    detail::inbound_clear_retaining_small(state_value.payload_, state_value.payload_reservation_);
                }
                continue;
            }
            const std::size_t offset = bytes_value.size() - (*decoded)->size();
            if (native && owned.size() > state_value.config_.max_capsule_bytes_) {
                state_value.abort_malformed();
                throw std::runtime_error("oversized HTTP Datagram");
            }
            auto result_value = std::move(owned);
            const auto reserved = state_value.adopt_capsule_bytes(result_value, native);
            if (native) {
                state_value.clear_input();
            } else {
                state_value.payload_ = std::string{};
            }
            co_return http_datagram(http_capsule(state_value, http_datagram_capsule_type, std::move(result_value), reserved), offset);
        }
    } catch (...) {
        if (detail::http_capsule_stream_state::interrupted(steps)) {
            running.keep_stream();
        }
        throw;
    }
}
task<void> http_datagram_stream::write(outbound_bytes payload_value, operation_options operation) & {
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
