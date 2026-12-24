#include "ruvia/binary_text_encoding.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>

namespace ruvia {

base64_encoder::base64_encoder(std::string& output, base64_charset charset, base64_padding padding) :
    output_(output),
    charset_(charset),
    padding_(padding) {
    detail::require_base64_options(charset, padding);
}

void base64_encoder::append(byte_view input) {
    if (finished_) {
        throw std::logic_error("cannot append to a finished base64 encoder");
    }
    const auto needed = 3U - tail_size_;
    if (input.size() < needed) {
        std::copy(input.begin(), input.end(), tail_.begin() + tail_size_);
        tail_size_ += static_cast<std::uint8_t>(input.size());
        return;
    }

    const auto prefix = tail_size_ == 0 ? 0U : needed;
    const auto groups = (input.size() - prefix) / 3;
    const auto total = groups + (prefix != 0 ? 1U : 0U);
    const auto start = output_.size();
    if (total > (output_.max_size() - start) / 4) {
        throw std::length_error("base64 output exceeds string capacity");
    }
    input = detail::grow_encoded_output(output_, start + total * 4, input);
    const auto destination = std::span<char>(output_).subspan(start);

    // The first output byte may alias the old terminating NUL. Save the
    // remainder and encode the bulk before publishing a carried group.
    std::array<std::byte, 3> head{tail_[0], tail_[1]};
    std::copy_n(input.data(), prefix, head.data() + tail_size_);
    const auto remainder = input.subspan(prefix + 3 * groups);
    std::copy(remainder.begin(), remainder.end(), tail_.begin());
    tail_size_ = static_cast<std::uint8_t>(remainder.size());
    if (groups != 0) {
        (void)base64_encode(destination.last(groups * 4), input.subspan(prefix, groups * 3), charset_);
    }
    if (prefix != 0) {
        (void)base64_encode(destination.first(4), head, charset_);
    }
}

void base64_encoder::finish() {
    if (finished_) {
        return;
    }
    if (tail_size_ != 0) {
        std::array<char, 4> digits;
        output_.append(base64_encode(digits, byte_view(tail_).first(tail_size_), charset_, padding_));
    }
    finished_ = true;
}

}  // namespace ruvia
