#include "http_client_multiplexed.h"

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <coroutine>
#include <exception>
#include <memory>
#include <utility>

#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {
namespace {

struct http_client_informational_dispatch_turn final {
    const worker_ref& worker_;

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }
    void await_suspend(std::coroutine_handle<> continuation) const noexcept {
        worker_.defer_resume(continuation);
    }
    void await_resume() const noexcept {}
};

void settle_multiplexed_client_informational(http_client_response_state& response, std::exception_ptr failure, const multiplexed_client_informational_callbacks& callbacks) noexcept {
    if (auto* ex = response.exchange_control()) {
        ex->informational_phase_ = http_client_informational_delivery_phase::idle;
    }
    callbacks.settle_(callbacks.owner_, callbacks.stream_id_, response, failure);
    if (failure) {
        if (auto* ex = response.exchange_control()) {
            ex->informational_phase_ = http_client_informational_delivery_phase::failed;
        }
        response.flags_.informational_failed_ = true;
        response.failure_ = std::move(failure);
    }
    response.head_signal_.notify();
    response.body_signal_.notify();
}

struct informational_borrow_deleter final {
    void* owner_{nullptr};
    void (*release_)(void*) noexcept {nullptr};

    void operator()(http_client_response_state* value) const noexcept {
        value->release_reference();
        release_(owner_);
    }
};

[[nodiscard]] task<void> deliver_multiplexed_client_informational(std::unique_ptr<http_client_response_state, informational_borrow_deleter> borrow, operation_deadline timeout, multiplexed_client_informational_callbacks callbacks) {
    auto response = std::move(borrow);
    co_await http_client_informational_dispatch_turn{response->memory_domain().worker()};
    std::exception_ptr failure;
    try {
        co_await response->dispatch_informational(timeout);
    } catch (...) {
        failure = std::current_exception();
    }
    settle_multiplexed_client_informational(*response, std::move(failure), callbacks);
}

}  // namespace

task<void> run_multiplexed_client_upload(http_client_response_state& response, worker_signal& stream_signal, multiplexed_client_upload_ops ops) {
    auto& output = *response.output();
    output.wake_target_ = ops.context_;
    output.wake_ = ops.wake_;
    struct upload_wake_guard final {
        http_client_output_queue& output_;
        ~upload_wake_guard() {
            output_.wake_ = nullptr;
            output_.wake_target_ = nullptr;
        }
    } wake_guard{output};
    auto* const upload = response.upload();
    const bool& ready = upload ? upload->content_released_ : response.tunnel()->accepted_;
    const auto stopped = [&output, &ops] {
        return output.ended_ || output.stopped_ || ops.stopped_(ops.context_);
    };
    if (!ready) {
        worker_timer_registration continue_timer;
        if (upload) {
            (void)continue_timer.schedule(response.memory_domain().worker(), deadline_after(upload->config_.continue_timeout_.value()), [upload](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired && !upload->output_.stopped_) {
                    upload->content_released_ = true;
                    upload->output_.notify_chunk();
                }
            });
        }
        while (!ready && !stopped()) {
            co_await stream_signal.wait();
        }
    }
    if (stopped() || (upload && !ops.release_content_(ops.context_))) {
        co_return;
    }
    do {
        if (output.chunk_ready()) {
            const http_client_output_queue::chunk_lease chunk(output);
            if (!(co_await ops.send_chunk_(ops.context_, chunk.view()))) {
                co_return;
            }
            output.acknowledge_chunk();
        } else if (output.end_requested_) {
            if (co_await ops.finish_upload_(ops.context_) && !stopped()) {
                output.finish();
            }
            co_return;
        } else {
            co_await stream_signal.wait();
        }
    } while (!stopped());
}

void queue_multiplexed_client_informational(task_group& tasks, http_client_response_state& response, client_exchange_deadline_tracker& deadlines, const operation_deadline& timeout, std::size_t& borrowed_operations, multiplexed_client_informational_callbacks callbacks) {
    if (!response.has_informational_callback() || response.informational_active()) {
        return;
    }
    response.exchange_control()->informational_phase_ = http_client_informational_delivery_phase::active;
    deadlines.suspend_read_inactivity();
    response.retain_reference();
    ++borrowed_operations;
    try {
        tasks.spawn(deliver_multiplexed_client_informational(
            std::unique_ptr<http_client_response_state, informational_borrow_deleter>(&response, informational_borrow_deleter{callbacks.owner_, callbacks.release_}),
            timeout,
            callbacks));
    } catch (...) {
        settle_multiplexed_client_informational(response, std::current_exception(), callbacks);
    }
}

void publish_multiplexed_client_final_head(http_client_response_state& response, http_stream_response_head_event& event, const multiplexed_client_final_head_context& context) {
    const auto request_content_signal = event.request_content_signal();
    const bool stream_ended = event.stream_ended();
    const auto received_status = event.head().received_status();
    const auto semantic_status = received_status.status();
    retain_http_client_binary_response_head(response, std::move(event).take_head());
    if (context.websocket_ != nullptr) {
        accept_extended_connect_websocket_response(*context.websocket_, semantic_status, response.head_.headers_, stream_ended, context.websocket_error_message_);
    }
    publish_http_client_final_head(
        response,
        context.policy_,
        {
            .status_ = received_status,
            .protocol_version_ = context.protocol_version_,
            .request_content_signal_ = request_content_signal,
            .origin_target_ = context.origin_target_,
            .opens_tunnel_ = response.tunnel() != nullptr && semantic_status.is_successful(),
        });
    // Only accepted WebSockets clear the total request timeout; ordinary
    // CONNECT and CONNECT-UDP tunnels preserve request_timeout_ and switch
    // inactivity to tunnel.config_.idle_timeout_.
    context.deadlines_.on_final_head(response.accepted_tunnel() != nullptr, response.read_inactivity_suppressed());
}

http_client_data_receive_status receive_multiplexed_client_data(http_client_response_state& response, client_exchange_deadline_tracker& deadlines, http_stream_data_event& event, http_received_data_credit&& credit, std::size_t max_bytes) {
    if (!response.append_received_data_event(event, max_bytes)) {
        return http_client_data_receive_status::too_large;
    }
    if (!response.retain_data_credit(std::move(credit))) {
        return http_client_data_receive_status::progress;
    }
    if (deadlines.phase() != client_exchange_deadline_phase::ordinary_tunnel) {
        // A consumer must return credit before the peer can make more progress.
        deadlines.suspend_read_inactivity();
    }
    return http_client_data_receive_status::waiting_for_credit;
}

void finish_multiplexed_client_body(http_client_response_state& response, client_exchange_deadline_tracker& deadlines, http_stream_message_end_event& end) {
    response.set_trailers(std::move(end).take_trailers());
    check_response_decode_deadline(response, deadlines.active_deadline());
    deadlines.on_receive_complete();
    response.flags_.complete_ = true;
}

void complete_client_websocket_tunnel(http_client_response_state& response) noexcept {
    response.flags_.complete_ = true;
    auto& output = response.tunnel()->output_;
    output.ended_ = true;
    output.notify_chunk();
    output.space_.notify();
    response.body_signal_.notify();
}

}  // namespace ruvia::detail

#endif
