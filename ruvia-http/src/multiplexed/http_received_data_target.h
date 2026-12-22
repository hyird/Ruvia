#pragma once

#include <cstddef>
#include <memory>

#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

// The connection owns the initial reference. Escaped credits keep only the
// worker-affine counter alive, never the callback or its borrowed context.
class http_received_data_target final {
    using sink_type = void (*)(void*, http_stream_id, std::size_t) noexcept;

    struct detach_and_release final {
        void operator()(http_received_data_target* target) const noexcept {
            target->sink_ = nullptr;
            target->context_ = nullptr;
            target->release();
        }
    };

public:
    using owner = std::unique_ptr<http_received_data_target, detach_and_release>;

    [[nodiscard]] static owner create(sink_type sink, void* context) {
        return owner(new http_received_data_target(sink, context));
    }

    http_received_data_target(const http_received_data_target&) = delete;
    http_received_data_target& operator=(const http_received_data_target&) = delete;

    void retain() noexcept {
        ++references_;
    }
    void release() noexcept;

    void return_credit(http_stream_id stream_id, std::size_t bytes) noexcept {
        if (sink_ != nullptr && bytes != 0) {
            sink_(context_, stream_id, bytes);
        }
    }

private:
    http_received_data_target(sink_type sink, void* context) noexcept :
        sink_(sink),
        context_(context) {}
    ~http_received_data_target() = default;

    sink_type sink_;
    void* context_;
    std::size_t references_{1};
};

}  // namespace ruvia::detail
