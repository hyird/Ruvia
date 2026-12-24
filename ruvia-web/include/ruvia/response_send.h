#pragma once

#include <cstdint>
#include <optional>

#include "ruvia/http_status.h"

namespace ruvia {

// 本地传输写出的最终响应。正文计数含编码、multipart 边界，不含首部和协议帧。
struct response_send_result final {
    http_status_code status_;
    std::uint64_t body_bytes_;
};

enum class response_send_state : std::uint8_t { idle,
    preparing,
    sending,
    completed,
    failed };

// 当前请求的一次输出快照。失败仍保留已完成写入的前缀，不推算在途数据或对端接收量。
// file_io 和 backpressure 是分项耗时，已包含在准备或发送时间内。流式发送含生产者等待。
struct response_send_progress final {
    response_send_state state_{response_send_state::idle};
    std::optional<std::uint64_t> expected_body_bytes_;
    std::uint64_t body_bytes_{};
    std::uint64_t prepare_micros_{};
    std::uint64_t send_micros_{};
    std::optional<std::uint64_t> first_body_micros_;
    std::uint64_t file_io_micros_{};
    std::uint64_t backpressure_micros_{};
};

}  // namespace ruvia
