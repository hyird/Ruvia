#pragma once

#include <cstddef>
#include <exception>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace ruvia::detail {

// A database stream or transaction owns one pool lease. Cold guards only
// register lifetime obligations that forbid destroying their owner; they do
// not reserve the operation right. Operating is the sole state that grants
// that right. Closed and Failed are terminal states so a failed lease can
// never be reused accidentally.
template <typename payload>
class db_operation_guard;

template <typename payload>
class db_operation_state final {
public:
    struct closed_type final {};
    struct failed_type final {};

    // Starting or finishing a command only changes the operation right. The
    // lease (including the transaction's write sets) stays in place.
    struct open_type final {
        payload payload_;
        bool operating_{false};
    };

    db_operation_state() noexcept = default;

    explicit db_operation_state(payload payload_value) noexcept :
        state_(std::in_place_type<open_type>, std::move(payload_value)) {
        static_assert(std::is_nothrow_move_constructible_v<payload>);
    }

    db_operation_state(const db_operation_state&) = delete;
    db_operation_state& operator=(const db_operation_state&) = delete;
    ~db_operation_state() {
        reset();
    }

    db_operation_state(db_operation_state&&) = delete;
    db_operation_state& operator=(db_operation_state&&) = delete;

    [[nodiscard]] bool active() const noexcept {
        const auto* open = std::get_if<open_type>(&state_);
        return open != nullptr && !open->operating_;
    }

    [[nodiscard]] bool finished() const noexcept {
        return !std::holds_alternative<open_type>(state_);
    }
    // Preparation only borrows immutable connection and resource metadata. It
    // never grants the operation right, even while another task holds it.
    [[nodiscard]] const payload& preparation_payload() const {
        if (const auto* open = std::get_if<open_type>(&state_)) {
            return open->payload_;
        }
        throw std::logic_error("database resource is not active");
    }

    void reset() noexcept {
        if (auto* open = releasable()) {
            open->payload_.abort();
            state_.template emplace<closed_type>();
        }
    }

    [[nodiscard]] std::optional<payload> release_active() noexcept {
        if (auto* open = releasable()) {
            std::optional<payload> extracted(std::move(open->payload_));
            state_.template emplace<closed_type>();
            return extracted;
        }
        return std::nullopt;
    }

    void register_cold_borrow() noexcept {
        ++cold_borrows_;
    }

    void release_cold_borrow() noexcept {
        if (cold_borrows_ == 0) {
            std::terminate();
        }
        --cold_borrows_;
    }

private:
    friend class db_operation_guard<payload>;

    [[nodiscard]] open_type* releasable() noexcept {
        auto* open = std::get_if<open_type>(&state_);
        if (cold_borrows_ != 0 || (open != nullptr && open->operating_)) {
            std::terminate();
        }
        return open;
    }

    void start() {
        auto* open = std::get_if<open_type>(&state_);
        if (!open || open->operating_) {
            throw std::logic_error(open ? "database operation is already in progress" : "database resource is not active");
        }
        release_cold_borrow();
        open->operating_ = true;
    }

    [[nodiscard]] open_type& operating() noexcept {
        auto* open = std::get_if<open_type>(&state_);
        if (!open || !open->operating_) {
            std::terminate();
        }
        return *open;
    }

    void finish_active() noexcept {
        operating().operating_ = false;
    }

    void finish_closed() noexcept {
        (void)operating();
        state_.template emplace<closed_type>();
    }

    void finish_failed() noexcept {
        (void)operating();
        state_.template emplace<failed_type>();
    }

    std::variant<closed_type, open_type, failed_type> state_{};
    std::size_t cold_borrows_{0};
};

// One operation on a db_operation_state. Construction only registers a cold
// lifetime borrow. start() acquires the exclusive lease when the coroutine
// actually begins. Dropping a cold guard unregisters only its own borrow;
// destroying a started guard without naming an ending fails the lease.
template <typename payload>
class db_operation_guard final {
public:
    using state_type = db_operation_state<payload>;

    explicit db_operation_guard(state_type& state_value) noexcept :
        state_(&state_value) {
        state_->register_cold_borrow();
    }

    [[nodiscard]] static db_operation_guard adopt_cold_borrow(state_type& state_value) noexcept {
        return db_operation_guard(adopt_tag{}, state_value);
    }

    db_operation_guard(const db_operation_guard&) = delete;
    db_operation_guard& operator=(const db_operation_guard&) = delete;
    db_operation_guard(db_operation_guard&& other) noexcept :
        state_(std::exchange(other.state_, nullptr)),
        started_(std::exchange(other.started_, false)) {}
    db_operation_guard& operator=(db_operation_guard&&) = delete;

    ~db_operation_guard() {
        if (state_ != nullptr) {
            if (started_) {
                state_->finish_failed();
            } else {
                state_->release_cold_borrow();
            }
        }
    }

    void start() {
        state_->start();
        started_ = true;
    }

    [[nodiscard]] bool finished() const noexcept {
        return state_ != nullptr && state_->finished();
    }
    [[nodiscard]] payload& lease() noexcept {
        if (state_ == nullptr || !started_) {
            std::terminate();
        }
        return state_->operating().payload_;
    }

    void finish_active() noexcept {
        state_->finish_active();
        state_ = nullptr;
    }

    void finish_closed() noexcept {
        state_->finish_closed();
        state_ = nullptr;
    }

    void finish_failed() noexcept {
        state_->finish_failed();
        state_ = nullptr;
    }

private:
    struct adopt_tag final {};

    db_operation_guard(adopt_tag, state_type& state_value) noexcept :
        state_(&state_value) {}

    state_type* state_;
    bool started_{false};
};

}  // namespace ruvia::detail
