#pragma once

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <cstddef>
#include <cstdint>
#include <exception>
#include <string_view>

#include "http_client_deadlines.h"
#include "http_client_response_state.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_signal.h"

namespace ruvia::detail {

struct multiplexed_client_upload_ops final {
    void* context_{nullptr};
    void (*wake_)(void*) noexcept {nullptr};
    bool (*stopped_)(void*){nullptr};
    bool (*release_content_)(void*) noexcept {nullptr};
    task<bool> (*send_chunk_)(void*, std::string_view){nullptr};
    task<bool> (*finish_upload_)(void*){nullptr};
};

[[nodiscard]] task<void> run_multiplexed_client_upload(http_client_response_state& response, worker_signal& stream_signal, multiplexed_client_upload_ops ops);

struct multiplexed_client_informational_callbacks final {
    void* owner_{nullptr};
    http_stream_id stream_id_{0};
    void (*release_)(void*) noexcept {nullptr};
    void (*settle_)(void*, http_stream_id, http_client_response_state&, std::exception_ptr&) noexcept {nullptr};
};

void queue_multiplexed_client_informational(task_group& tasks, http_client_response_state& response, client_exchange_deadline_tracker& deadlines, const operation_deadline& timeout, std::size_t& borrowed_operations, multiplexed_client_informational_callbacks callbacks);

enum class http_client_data_receive_status : std::uint8_t {
    progress,
    waiting_for_credit,
    too_large,
};

[[nodiscard]] http_client_data_receive_status receive_multiplexed_client_data(http_client_response_state& response, client_exchange_deadline_tracker& deadlines, http_stream_data_event& event, http_received_data_credit&& credit, std::size_t max_bytes);

void finish_multiplexed_client_body(http_client_response_state& response, client_exchange_deadline_tracker& deadlines, http_stream_message_end_event& end);

}  // namespace ruvia::detail

#endif
