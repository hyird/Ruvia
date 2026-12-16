#pragma once

#include <cstdint>
#include <string_view>

#include "ruvia/http_response_headers.h"

namespace ruvia {

template <typename predicate_type>
bool http_response_headers::erase_headers_if(iterator first, predicate_type matches) noexcept {
    auto* const last = mutable_end();
    auto* write = first;
    for (auto* read = first; read != last; ++read) {
        if (matches(*read)) {
            release_header(*read);
            continue;
        }
        if (write != read) {
            *write = *read;
        }
        ++write;
    }
    if (write == last) {
        return false;
    }
    truncate(write);
    rebuild_known_header_index();
    return true;
}

template <typename mutation_type>
http_response_header& http_response_headers::upsert_header(std::string_view key, std::uint32_t known_bit, mutation_type&& mutate) {
    if (const auto index = find_header_index(key, known_bit)) {
        auto* const existing = data() + *index;
        const bool was_appended = existing->append_;
        auto& header_value = mutate(existing);
        return was_appended ? collapse_response_headers(header_value, known_bit) : header_value;
    }
    const auto index = size();
    auto& header_value = mutate(nullptr);
    record_known_header_index(known_bit, index);
    return header_value;
}

}  // namespace ruvia
