#pragma once

#include "client/response/http_client_response_state.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia::detail {

// The exchange awaits this task inline. An output stop must also break a
// transport flush/window wait, not just a wait for the next application chunk.
template <typename stream_type>
[[nodiscard]] task<void> run_multiplexed_client_upload(stream_type& stream, worker_signal& write_signal) {
    auto& response = stream.response_;
    auto& output = *response.output();
    output.stream_signal_ = &stream.signal_;
    output.write_signal_ = &write_signal;
    struct upload_wake_guard final {
        http_client_output_queue& output_;
        ~upload_wake_guard() {
            output_.stream_signal_ = nullptr;
            output_.write_signal_ = nullptr;
        }
    } wake_guard{output};
    auto* const upload = response.upload();
    const bool& ready = upload ? upload->content_released_ : response.tunnel()->accepted_;
    const auto stopped = [&output, &stream] {
        return output.ended_ || output.stopped_ || stream.failed() || stream.retry_;
    };
    if (!ready) {
        worker_timer_registration continue_timer;
        if (upload) {
            (void)continue_timer.schedule(stream.signal_.worker(), deadline_after(upload->config_.continue_timeout_.value()), [upload](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired && !upload->output_.stopped_) {
                    upload->content_released_ = true;
                    upload->output_.notify_chunk();
                }
            });
        }
        while (!ready && !stopped()) {
            co_await stream.signal_.wait();
        }
    }
    if (stopped() || (upload && !stream.release_content())) {
        co_return;
    }
    do {
        if (output.chunk_ready()) {
            const http_client_output_queue::chunk_lease chunk(output);
            if (!(co_await stream.send_body(chunk.view()))) {
                co_return;
            }
            output.acknowledge_chunk();
        } else if (output.end_requested_) {
            if (co_await stream.finish_upload() && !stopped()) {
                output.finish();
            }
            co_return;
        } else {
            co_await stream.signal_.wait();
        }
    } while (!stopped());
}

}  // namespace ruvia::detail
