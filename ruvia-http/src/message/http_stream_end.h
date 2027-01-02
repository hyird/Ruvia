#pragma once

#include <stdexcept>

#include "ruvia/http_protocol.h"

namespace ruvia::detail {

// Check caller-supplied flags before accepting any bytes or changing stream state.
[[nodiscard]] inline bool checked_stream_ends(http_stream_end value) {
    switch (value) {
        case http_stream_end::keep_open:
            return false;
        case http_stream_end::end_stream:
            return true;
    }
    throw std::invalid_argument("invalid HTTP stream end flag");
}

}  // namespace ruvia::detail
