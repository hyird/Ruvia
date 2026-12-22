#include "client/exchange/http_client_deadlines.h"

#include <exception>
#include <optional>

namespace ruvia::detail {

client_exchange_deadline_tracker::client_exchange_deadline_tracker(operation_deadline total_deadline, client_exchange_timeouts timeouts) noexcept :
    total_deadline_(total_deadline),
    acquire_deadline_(total_deadline.constrained_by(timeouts.acquire_)),
    connect_deadline_(total_deadline.constrained_by(timeouts.connect_)),
    timeouts_(timeouts) {}

const operation_deadline& client_exchange_deadline_tracker::active_deadline() const noexcept {
    switch (phase_) {
        case client_exchange_deadline_phase::acquiring:
            return acquire_deadline_;
        case client_exchange_deadline_phase::connecting:
            return connect_deadline_;
        case client_exchange_deadline_phase::exchanging:
        case client_exchange_deadline_phase::reading_body:
        case client_exchange_deadline_phase::ordinary_tunnel:
        case client_exchange_deadline_phase::websocket_tunnel:
            break;
    }
    return total_deadline_;
}

operation_deadline client_exchange_deadline_tracker::single_write_deadline() const noexcept {
    return active_deadline().constrained_by(timeouts_.write_);
}

operation_deadline client_exchange_deadline_tracker::single_read_deadline(bool apply_inactivity) const noexcept {
    return apply_inactivity ? active_deadline().constrained_by(active_inactivity_duration()) : active_deadline();
}

std::optional<timeout_duration> client_exchange_deadline_tracker::active_inactivity_duration() const noexcept {
    if (receive_complete_) {
        return std::nullopt;
    }
    switch (phase_) {
        case client_exchange_deadline_phase::exchanging:
        case client_exchange_deadline_phase::reading_body:
            return timeouts_.read_;
        case client_exchange_deadline_phase::ordinary_tunnel:
            return timeouts_.tunnel_idle_;
        case client_exchange_deadline_phase::acquiring:
        case client_exchange_deadline_phase::connecting:
        case client_exchange_deadline_phase::websocket_tunnel:
            break;
    }
    return std::nullopt;
}

const operation_deadline& client_exchange_deadline_tracker::begin_acquire() noexcept {
    phase_ = client_exchange_deadline_phase::acquiring;
    receive_complete_ = false;
    read_deadline_.reset();
    write_deadline_.reset();
    acquire_deadline_ = total_deadline_.constrained_by(timeouts_.acquire_);
    return acquire_deadline_;
}

const operation_deadline& client_exchange_deadline_tracker::begin_acquire(operation_deadline existing_acquire) noexcept {
    phase_ = client_exchange_deadline_phase::acquiring;
    receive_complete_ = false;
    read_deadline_.reset();
    write_deadline_.reset();
    acquire_deadline_ = existing_acquire;
    return acquire_deadline_;
}

const operation_deadline& client_exchange_deadline_tracker::begin_connect() noexcept {
    phase_ = client_exchange_deadline_phase::connecting;
    read_deadline_.reset();
    write_deadline_.reset();
    connect_deadline_ = total_deadline_.constrained_by(timeouts_.connect_);
    return connect_deadline_;
}

void client_exchange_deadline_tracker::begin_exchange(bool arm_read_inactivity, time_point now) noexcept {
    phase_ = client_exchange_deadline_phase::exchanging;
    receive_complete_ = false;
    write_deadline_.reset();
    if (arm_read_inactivity) {
        arm_inactivity(now);
    } else {
        read_deadline_.reset();
    }
}

void client_exchange_deadline_tracker::on_final_head(bool accepted_tunnel, bool suppress_read_inactivity, time_point now) noexcept {
    if (timeouts_.websocket_ && accepted_tunnel) {
        phase_ = client_exchange_deadline_phase::websocket_tunnel;
        total_deadline_ = operation_deadline{};
        read_deadline_.reset();
        return;
    }
    phase_ = accepted_tunnel ? client_exchange_deadline_phase::ordinary_tunnel : client_exchange_deadline_phase::reading_body;
    if (suppress_read_inactivity) {
        read_deadline_.reset();
    } else {
        arm_inactivity(now);
    }
}

void client_exchange_deadline_tracker::on_receive_complete() noexcept {
    receive_complete_ = true;
    read_deadline_.reset();
}

void client_exchange_deadline_tracker::on_read_progress(bool suppress_inactivity, time_point now) noexcept {
    if (suppress_inactivity || receive_complete_) {
        read_deadline_.reset();
        return;
    }
    arm_inactivity(now);
}

void client_exchange_deadline_tracker::on_send_progress(bool suppress_inactivity, time_point now) noexcept {
    if (suppress_inactivity || receive_complete_) {
        return;
    }
    if ((phase_ == client_exchange_deadline_phase::exchanging || phase_ == client_exchange_deadline_phase::ordinary_tunnel) && read_deadline_.has_value()) {
        arm_inactivity(now);
    }
}

void client_exchange_deadline_tracker::suspend_read_inactivity() noexcept {
    read_deadline_.reset();
}

void client_exchange_deadline_tracker::begin_write(time_point now) noexcept {
    write_deadline_ = timeouts_.write_ ? std::optional(deadline_after(now, timeouts_.write_->value())) : std::nullopt;
}

void client_exchange_deadline_tracker::on_write_progress(time_point now) noexcept {
    begin_write(now);
}

void client_exchange_deadline_tracker::end_write() noexcept {
    write_deadline_.reset();
}

std::optional<client_exchange_deadline_tracker::time_point> client_exchange_deadline_tracker::earliest_deadline() const noexcept {
    auto deadline = active_deadline().deadline();
    for (const auto bound : {read_deadline_, write_deadline_}) {
        if (bound && (!deadline || *bound < *deadline)) {
            deadline = bound;
        }
    }
    return deadline;
}

bool client_exchange_deadline_tracker::expired(time_point now) const noexcept {
    const auto outer = active_deadline().deadline();
    return (outer && *outer <= now) || (read_deadline_ && *read_deadline_ <= now) || (write_deadline_ && *write_deadline_ <= now);
}

void client_exchange_deadline_tracker::arm_inactivity(time_point now) noexcept {
    if (const auto duration = active_inactivity_duration()) {
        read_deadline_ = deadline_after(now, duration->value());
    } else {
        read_deadline_.reset();
    }
}

void http_client_stream_timer::cancel() noexcept {
    timer_.cancel();
    timer_at_.reset();
}

void http_client_stream_timer::schedule_with_retry(const worker_ref& worker, const client_exchange_deadline_tracker& deadlines, void* context, expired_callback on_expired, error_callback on_error) {
    worker_ = &worker;
    deadlines_ = &deadlines;
    context_ = context;
    on_expired_ = on_expired;
    on_error_ = on_error;
    arm();
}

void http_client_stream_timer::arm() {
    const auto deadline = deadlines_->earliest_deadline();
    if (!deadline) {
        cancel();
        return;
    }
    if (timer_at_ && *timer_at_ <= *deadline) {
        return;
    }
    timer_.cancel();
    timer_at_.reset();
    if (timer_.schedule(*worker_, *deadline, [this](worker_timer_status outcome) noexcept {
        on_timer(outcome);
    })) {
        timer_at_ = deadline;
    }
}

void http_client_stream_timer::on_timer(worker_timer_status outcome) noexcept {
    if (outcome != worker_timer_status::expired) {
        return;
    }
    timer_at_.reset();
    if (deadlines_->expired()) {
        on_expired_(context_);
        return;
    }
    try {
        arm();
    } catch (...) {
        on_error_(context_, std::current_exception());
    }
}

}  // namespace ruvia::detail
