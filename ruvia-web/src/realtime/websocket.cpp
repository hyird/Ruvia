#include "ruvia/websocket.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "realtime/websocket_runtime.h"
#include "ruvia/byte_view.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/server_observation.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_ref.h"
namespace {
void require_free_data_lane(const ruvia::detail::websocket_state& state) {
    if (state.fragmented_message_active_) {
        throw std::logic_error("a fragmented websocket message is in progress");
    }
}

bool owns_fragmented_message(const ruvia::detail::websocket_state& state, std::uint64_t message_id) noexcept {
    return state.fragmented_message_active_ && state.fragmented_message_sequence_ == message_id;
}

// Ensures an unawaited or failed final-fragment task aborts the fragmented
// message just as destroying an unfinished websocket_message_writer would.
struct final_fragment_guard final {
    ruvia::detail::websocket_state* state_{nullptr};
    std::uint64_t message_id_{0};

    final_fragment_guard(ruvia::detail::websocket_state* state, std::uint64_t message_id) noexcept :
        state_(state),
        message_id_(message_id) {}
    final_fragment_guard(const final_fragment_guard&) = delete;
    final_fragment_guard& operator=(const final_fragment_guard&) = delete;
    final_fragment_guard(final_fragment_guard&& other) noexcept :
        state_(std::exchange(other.state_, nullptr)),
        message_id_(other.message_id_) {}
    final_fragment_guard& operator=(final_fragment_guard&&) = delete;
    ~final_fragment_guard() {
        if (state_ != nullptr && state_->lane_.active() && owns_fragmented_message(*state_, message_id_)) {
            state_->fragmented_message_active_ = false;
            state_->abort();
        }
    }
    void release() noexcept {
        if (state_ != nullptr && owns_fragmented_message(*state_, message_id_)) {
            state_->fragmented_message_active_ = false;
        }
        state_ = nullptr;
    }
};

// A cold operation can start after another writer has claimed the data lane.
// RFC 6455 §5.4: only control frames may interrupt that writer's message.
// The final fragment releases the data lane of its fragmented message.
ruvia::task<tl::expected<void, std::error_code>> write_websocket_payload(ruvia::detail::websocket_state& state, ruvia::websocket_opcode opcode, ruvia::outbound_bytes payload_value, bool compress, ruvia::detail::websocket_write_extent extent, ruvia::operation_options operation, std::uint64_t message_id, final_fragment_guard final_guard) {
    // Resolve the final fragment before reporting completion, even if the
    // caller retains the completed coroutine frame.
    auto pending_final = std::move(final_guard);
    auto lease = state.lane_.claim_write("concurrent websocket output operations are not supported");
    if (extent == ruvia::detail::websocket_write_extent::message) {
        if (opcode == ruvia::websocket_opcode::text || opcode == ruvia::websocket_opcode::binary) {
            require_free_data_lane(state);
        }
    } else if (!owns_fragmented_message(state, message_id)) {
        throw std::logic_error("websocket message writer is finished");
    }
    const auto result = co_await state.core_.write(opcode, payload_value.text(), compress, extent, std::move(operation));
    if (result && extent == ruvia::detail::websocket_write_extent::final_fragment) {
        pending_final.release();
    }
    co_return result;
}

// The read leases are claimed by the caller before this task exists: the
// payload borrows the connection's read storage, and no read may run, even one
// started while this operation is still unstarted, until the frame has been written.
ruvia::task<tl::expected<void, std::error_code>> write_websocket_message(ruvia::detail::websocket_state& state, ruvia::websocket_message message, ruvia::lane_lease read_lease, ruvia::lane_lease message_lease, bool compress, ruvia::operation_options operation) {
    auto held_read = std::move(read_lease);
    auto held_message = std::move(message_lease);
    auto lease = state.lane_.claim_write("concurrent websocket output operations are not supported");
    require_free_data_lane(state);
    co_return co_await state.core_.write(message.opcode(), message.text(), compress, ruvia::detail::websocket_write_extent::message, std::move(operation));
}

ruvia::task<tl::expected<void, std::error_code>> close_websocket_with_reason(ruvia::detail::websocket_runtime_core& core, ruvia::websocket_close_code code, std::string reason, ruvia::operation_options operation, ruvia::detail::duplex_byte_lane& lane, const bool& message_send_active) {
    // The write lane also excludes another close.
    auto write_lease = lane.claim_write("websocket close cannot overlap an output operation");
    if (message_send_active) {
        throw std::logic_error("websocket close cannot overlap a message send");
    }
    // A pending read observes the peer Close itself; otherwise close reads,
    // and holds the read lane while it does.
    const auto read_lease = lane.try_claim_read();
    static_cast<void>(read_lease);
    co_return co_await core.close(code, std::move(reason), std::move(operation));
}

}  // namespace

namespace ruvia {
namespace {
detail::websocket_state& require_websocket(detail::websocket_state* state) {
    if (!state) {
        throw std::logic_error("websocket owner was moved");
    }
    return *state;
}
void retire_websocket(std::shared_ptr<detail::websocket_state> state) noexcept {
    if (!state) {
        return;
    }
    if (state->owner_) {
        state->abort();
    }
    state->lane_.scope().seal();
    if (auto owner = std::exchange(state->owner_, nullptr)) {
        if (state->retire_) {
            state->retire_(owner.get());
        }
    }
}
}  // namespace
websocket::websocket(std::shared_ptr<detail::websocket_state> state) noexcept :
    state_(std::move(state)) {}
websocket::websocket(websocket&&) noexcept = default;
websocket& websocket::operator=(websocket&& other) noexcept {
    if (this != &other) {
        retire_websocket(std::exchange(state_, std::move(other.state_)));
    }
    return *this;
}
websocket::~websocket() {
    retire_websocket(std::move(state_));
}
task<tl::expected<std::optional<websocket_message>, std::error_code>> websocket::read(operation_options operation) & {
    return require_websocket(state_.get()).read(std::move(operation));
}
namespace {
task<tl::expected<std::optional<websocket_owned_message>, std::error_code>> read_owned_websocket_message(task<tl::expected<std::optional<websocket_message>, std::error_code>> pending) {
    const auto message = co_await std::move(pending);
    if (!message) {
        co_return tl::unexpected(message.error());
    }
    if (!*message) {
        co_return std::optional<websocket_owned_message>{std::nullopt};
    }
    co_return std::optional<websocket_owned_message>{websocket_owned_message{
        .opcode_ = (*message)->opcode(),
        .payload_ = std::string((*message)->text()),
    }};
}
}  // namespace
task<tl::expected<std::optional<websocket_owned_message>, std::error_code>> websocket::read_owned(operation_options operation) & {
    return read_owned_websocket_message(read(std::move(operation)));
}
task<tl::expected<void, std::error_code>> websocket::text(outbound_bytes payload, websocket_send_options options, operation_options operation) & {
    return require_websocket(state_.get()).write(websocket_opcode::text, std::move(payload), options.compress_, std::move(operation));
}
task<tl::expected<void, std::error_code>> websocket::binary(outbound_bytes payload, websocket_send_options options, operation_options operation) & {
    return require_websocket(state_.get()).write(websocket_opcode::binary, std::move(payload), options.compress_, std::move(operation));
}
task<tl::expected<void, std::error_code>> websocket::ping(outbound_bytes payload, operation_options operation) & {
    return require_websocket(state_.get()).write(websocket_opcode::ping, std::move(payload), true, std::move(operation));
}
task<tl::expected<void, std::error_code>> websocket::pong(outbound_bytes payload, operation_options operation) & {
    return require_websocket(state_.get()).write(websocket_opcode::pong, std::move(payload), true, std::move(operation));
}
task<tl::expected<void, std::error_code>> websocket::send_borrowed(websocket_message message, websocket_send_options options, operation_options operation) & {
    return require_websocket(state_.get()).send(message, options, std::move(operation));
}
task<tl::expected<void, std::error_code>> websocket::close(websocket_close_options options, operation_options operation) & {
    return require_websocket(state_.get()).close(options, std::move(operation));
}
void websocket::abort() & noexcept {
    if (state_) {
        state_->abort();
    }
}
websocket_message_writer websocket::begin_text(websocket_send_options options) & {
    return require_websocket(state_.get()).begin_text(options);
}
websocket_message_writer websocket::begin_binary(websocket_send_options options) & {
    return require_websocket(state_.get()).begin_binary(options);
}
std::string_view websocket::subprotocol() const& noexcept {
    return state_ ? state_->subprotocol() : std::string_view{};
}
bool websocket::connected() const noexcept {
    if (!state_) {
        return false;
    }
    if (!state_->lane_.active()) {
        return false;
    }
    state_->require_active();
    return state_->core_.protocol().liveness_mode() == websocket_liveness_mode::open;
}
const worker_ref& websocket::worker() const& {
    const auto& state = require_websocket(state_.get());
    state.require_active();
    return state.worker_;
}
std::optional<websocket_close_code> websocket::peer_close_code() const noexcept {
    return state_ ? state_->peer_close_code() : std::nullopt;
}
std::string_view websocket::peer_close_reason() const& noexcept {
    return state_ ? state_->peer_close_reason() : std::string_view{};
}
websocket_termination websocket::termination() const noexcept {
    return state_ ? state_->termination() : websocket_termination::none;
}
std::uint64_t websocket::bytes_received() const noexcept {
    return state_ ? state_->bytes_received() : 0;
}
std::uint64_t websocket::bytes_sent() const noexcept {
    return state_ ? state_->bytes_sent() : 0;
}
task<tl::expected<std::optional<websocket_message>, std::error_code>> detail::websocket_state::read(operation_options operation) & {
    require_active();
    return lane_.attach(core_.read(std::move(operation), &lane_));
}
task<tl::expected<void, std::error_code>> detail::websocket_state::send(websocket_message message, websocket_send_options options, operation_options operation) & {
    require_active();
    require_free_data_lane(*this);
    auto read_lease = lane_.claim_read("websocket message send cannot overlap a read");
    auto message_lease = ruvia::acquire_lane(message_send_active_, "websocket message send is already pending");
    return lane_.attach(write_websocket_message(*this, message, std::move(read_lease), std::move(message_lease), options.compress_, std::move(operation)));
}

task<tl::expected<void, std::error_code>> detail::websocket_state::close(websocket_close_options options, operation_options operation) & {
    require_active();
    return lane_.attach(close_websocket_with_reason(core_, options.code_, std::string(options.reason_.view()), std::move(operation), lane_, message_send_active_));
}

void detail::websocket_state::abort() & noexcept {
    lane_.require_current_worker();
    if (!lane_.active()) {
        return;
    }
    core_.abort();
}

std::string_view detail::websocket_state::subprotocol() const noexcept {
    lane_.require_current_worker();
    return lane_.active() ? core_.subprotocol() : std::string_view{};
}

std::optional<websocket_close_code> detail::websocket_state::peer_close_code() const noexcept {
    lane_.require_current_worker();
    if (!lane_.active()) {
        return std::nullopt;
    }
    return core_.peer_close_code();
}

std::string_view detail::websocket_state::peer_close_reason() const& noexcept {
    lane_.require_current_worker();
    if (!lane_.active()) {
        return {};
    }
    return core_.peer_close_reason();
}

websocket_termination detail::websocket_state::termination() const noexcept {
    lane_.require_current_worker();
    if (!lane_.active()) {
        return websocket_termination::none;
    }
    return core_.protocol().termination();
}

std::uint64_t detail::websocket_state::bytes_received() const noexcept {
    lane_.require_current_worker();
    if (!lane_.active()) {
        return 0;
    }
    return core_.protocol().bytes_received();
}

std::uint64_t detail::websocket_state::bytes_sent() const noexcept {
    lane_.require_current_worker();
    if (!lane_.active()) {
        return 0;
    }
    return core_.protocol().bytes_sent();
}

task<tl::expected<void, std::error_code>> detail::websocket_state::write(websocket_opcode opcode, outbound_bytes payload_value, bool compress, operation_options operation, detail::websocket_write_extent extent, std::uint64_t message_id) {
    require_active();
    if (extent == detail::websocket_write_extent::message && (opcode == websocket_opcode::text || opcode == websocket_opcode::binary)) {
        require_free_data_lane(*this);
    }
    final_fragment_guard guard(extent == detail::websocket_write_extent::final_fragment ? this : nullptr, message_id);
    return lane_.attach(write_websocket_payload(*this, opcode, std::move(payload_value), compress, extent, std::move(operation), message_id, std::move(guard)));
}

websocket_message_writer detail::websocket_state::begin_text(websocket_send_options options) & {
    return begin_message(websocket_opcode::text, options.compress_);
}

websocket_message_writer detail::websocket_state::begin_binary(websocket_send_options options) & {
    return begin_message(websocket_opcode::binary, options.compress_);
}

websocket_message_writer detail::websocket_state::begin_message(websocket_opcode opcode, bool compress) {
    require_active();
    if (fragmented_message_active_) {
        throw std::logic_error("a fragmented websocket message is already open");
    }
    fragmented_message_active_ = true;
    ++fragmented_message_sequence_;
    return websocket_message_writer(*this, opcode, compress);
}

websocket_message_writer::websocket_message_writer(detail::websocket_state& owner, websocket_opcode opcode, bool compress) noexcept :
    owner_(&owner),
    message_id_(owner.fragmented_message_sequence_),
    opcode_(opcode),
    compress_(compress),
    registration_(owner.lane_.scope(), *this) {}

websocket_message_writer::websocket_message_writer(websocket_message_writer&& other) noexcept :
    owner_(std::exchange(other.owner_, nullptr)),
    message_id_(other.message_id_),
    opcode_(other.opcode_),
    compress_(other.compress_),
    registration_(std::move(other.registration_), *this) {}

websocket_message_writer::~websocket_message_writer() {
    abort();
}

void websocket_message_writer::expire_capability() noexcept {
    owner_ = nullptr;
}

bool websocket_message_writer::message_open() const noexcept {
    return owner_ != nullptr && owns_fragmented_message(*owner_, message_id_);
}

void websocket_message_writer::abort() & noexcept {
    if (!message_open()) {
        owner_ = nullptr;
        return;
    }
    // The peer cannot tell where an unfinished message ends.
    auto* owner = std::exchange(owner_, nullptr);
    owner->fragmented_message_active_ = false;
    owner->abort();
}

task<tl::expected<void, std::error_code>> websocket_message_writer::write(outbound_bytes chunk, operation_options operation) & {
    return submit(std::move(chunk), false, std::move(operation));
}

task<tl::expected<void, std::error_code>> websocket_message_writer::finish(outbound_bytes last_chunk, operation_options operation) && {
    auto pending = submit(std::move(last_chunk), true, std::move(operation));
    owner_ = nullptr;
    return pending;
}

task<tl::expected<void, std::error_code>> websocket_message_writer::submit(outbound_bytes chunk, bool final, operation_options operation) {
    registration_.require_active();
    if (!message_open()) {
        throw std::logic_error("websocket message writer is finished");
    }
    return owner_->write(opcode_, std::move(chunk), compress_, std::move(operation), final ? detail::websocket_write_extent::final_fragment : detail::websocket_write_extent::fragment, message_id_);
}

}  // namespace ruvia
