#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace ruvia::detail {

// Both formats use the first byte after ':' except that HTTP/3 distinguishes
// :protocol (pr) from :path (p). Observers can see unvalidated field names.
[[nodiscard]] inline bool append_fingerprint_field(const auto& field, std::size_t remaining, std::string_view protocol_token, std::string& order, bool& saw_regular) {
    const auto name = field.name_;
    if (name.size() > remaining || field.value_.size() > remaining - name.size()) {
        return false;
    }
    if (!name.starts_with(':')) {
        saw_regular = true;
        return true;
    }
    if (saw_regular) {
        return false;
    }
    if (name.size() > 1) {
        if (!order.empty()) {
            order.push_back(',');
        }
        order.append(name == ":protocol" ? protocol_token : name.substr(1, 1));
    }
    return true;
}

}  // namespace ruvia::detail
