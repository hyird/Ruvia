#pragma once

#include <cstddef>
#include <utility>

#include "ruvia/http_multiplexed_stream.h"

namespace ruvia::detail {

struct http_received_data_target_ops final {
    void (*return_credit_)(http_received_data_target*, http_stream_id, std::size_t) noexcept;
    void (*destroy_)(http_received_data_target*) noexcept;
};

// Where escaped credits return. Intrusively, non-atomically reference-counted
// (credits are worker-affine) so a credit may outlive its connection.
class http_received_data_target {
public:
    constexpr explicit http_received_data_target(const http_received_data_target_ops& ops) noexcept :
        ops_(&ops) {}

    http_received_data_target(const http_received_data_target&) = delete;
    http_received_data_target& operator=(const http_received_data_target&) = delete;

    template <typename derived_type, typename... args_type>
    [[nodiscard]] static derived_type* create(args_type&&... args) {
        return new derived_type(std::forward<args_type>(args)...);
    }

    void retain() noexcept {
        ++references_;
    }

    void release() noexcept;

    void return_credit(http_stream_id stream_id, std::size_t bytes) noexcept {
        ops_->return_credit_(this, stream_id, bytes);
    }

protected:
    ~http_received_data_target() = default;

    template <typename derived_type>
    [[nodiscard]] static const http_received_data_target_ops& ops_for() noexcept {
        static constexpr http_received_data_target_ops table{
            .return_credit_ = [](http_received_data_target* target, http_stream_id stream_id, std::size_t bytes) noexcept {
            static_cast<derived_type*>(target)->return_credit(stream_id, bytes);
        },
            .destroy_ = [](http_received_data_target* target) noexcept {
            delete static_cast<derived_type*>(target);
        },
        };
        return table;
    }

private:
    const http_received_data_target_ops* ops_;
    std::size_t references_{1};
};

}  // namespace ruvia::detail
