#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>

#include "ruvia/ip_address.h"
#include "ruvia/timeout_duration.h"

namespace ruvia::detail {

inline void ensure_positive_size(std::size_t value, const char* message) {
    if (value == 0) {
        throw std::invalid_argument(message);
    }
}

inline void ensure_positive_optional_size(const std::optional<std::size_t>& value, const char* message) {
    if (value.has_value() && *value == 0) {
        throw std::invalid_argument(message);
    }
}

inline void ensure_non_zero_port(std::uint16_t port, const char* message) {
    if (port == 0) {
        throw std::invalid_argument(message);
    }
}

inline void ensure_non_zero_optional_port(const std::optional<port_number>& port, const char* message) {
    if (port.has_value()) {
        ensure_non_zero_port(port->value(), message);
    }
}

inline void ensure_positive_duration(timeout_duration value, const char* message) {
    if (value.value().count() <= 0) {
        throw std::invalid_argument(message);
    }
}

inline void ensure_positive_optional_duration(const std::optional<timeout_duration>& value, const char* message) {
    if (value.has_value()) {
        ensure_positive_duration(*value, message);
    }
}

template <typename... durations_type>
void ensure_positive_optional_durations(const char* message, const durations_type&... durations) {
    (ensure_positive_optional_duration(durations, message), ...);
}

}  // namespace ruvia::detail
