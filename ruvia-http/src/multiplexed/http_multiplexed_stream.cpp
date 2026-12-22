#include "ruvia/http_multiplexed_stream.h"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <stdexcept>
#include <utility>

#include "multiplexed/http_received_data_target.h"

namespace ruvia {

namespace detail {

void http_received_data_target::release() noexcept {
    if (references_ == 0) {
        std::terminate();
    }
    if (--references_ == 0) {
        delete this;
    }
}

}  // namespace detail

http_received_data_credit::http_received_data_credit(detail::http_received_data_target& target, http_stream_id stream_id, std::size_t bytes) noexcept :
    target_(&target),
    stream_id_(stream_id),
    bytes_(bytes) {
    target_->retain();
}

http_received_data_credit::~http_received_data_credit() {
    if (target_ == nullptr) {
        return;
    }
    target_->return_credit(stream_id_, bytes_);
    target_->release();
}

http_received_data_credit::http_received_data_credit(http_received_data_credit&& other) noexcept :
    target_(std::exchange(other.target_, nullptr)),
    stream_id_(other.stream_id_),
    bytes_(other.bytes_) {}

void http_received_data_credit::swap(http_received_data_credit& other) noexcept {
    std::swap(target_, other.target_);
    std::swap(stream_id_, other.stream_id_);
    std::swap(bytes_, other.bytes_);
}

void http_received_data_credit::merge(http_received_data_credit&& other) {
    if (this == &other || !valid() || !other.valid()) {
        throw std::logic_error("invalid HTTP received data credit");
    }
    if (target_ != other.target_ || stream_id_ != other.stream_id_) {
        throw std::logic_error("HTTP received data credits belong to different streams");
    }
    if (bytes_ > (std::numeric_limits<std::size_t>::max)() - other.bytes_) {
        throw std::overflow_error("HTTP received data credit overflow");
    }
    bytes_ += other.bytes_;
    std::exchange(other.target_, nullptr)->release();
}

}  // namespace ruvia
