#include "ruvia/request_headers.h"

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "context/request_query.h"
#include "ruvia/url_encoding.h"

namespace ruvia {

void detail::append_request_query(std::string& target, std::string_view name, std::string_view value) {
    if (target == "*") {
        throw std::invalid_argument("asterisk target cannot contain query parameters");
    }
    const auto append_component = [&target](std::string_view text) {
        for (const unsigned char byte : text) {
            if (is_uri_unreserved_byte(byte)) {
                target.push_back(static_cast<char>(byte));
            } else {
                append_percent_byte(target, byte);
            }
        }
    };
    const auto old_size = target.size();
    try {
        target.push_back(target.find('?') == std::string_view::npos ? '?' : '&');
        append_component(name);
        target.push_back('=');
        append_component(value);
    } catch (...) {
        target.resize(old_size);
        throw;
    }
}

request_headers::request_headers(std::initializer_list<http_header_view> fields) {
    append(fields);
}

void request_headers::set(std::string_view name, std::string_view value) {
    editable_http_headers(fields_).set(name, value);
}

void request_headers::append(std::string_view name, std::string_view value) {
    fields_.emplace_back(name, value);
}

void request_headers::append(http_header_view field) {
    fields_.emplace_back(field);
}

void request_headers::append(const http_header_range_view& fields) {
    const auto old_size = fields_.size();
    const auto available = fields_.max_size() - old_size;
    if (fields.size() > available) {
        throw std::length_error("HTTP request header table is too large");
    }
    if (fields.size() > fields_.capacity() - old_size) {
        // The input may borrow any subrange of this table. Read it before
        // relocating existing rows; their owned bytes need not be copied.
        std::vector<http_header> next;
        next.reserve(old_size + (std::min)(available, (std::max)(old_size, fields.size())));
        for (const auto field : fields) {
            next.emplace_back(field);
        }
        next.insert(next.begin(), std::make_move_iterator(fields_.begin()), std::make_move_iterator(fields_.end()));
        fields_ = std::move(next);
        return;
    }
    try {
        for (const auto field : fields) {
            append(field);
        }
    } catch (...) {
        while (fields_.size() > old_size) {
            fields_.pop_back();
        }
        throw;
    }
}

}  // namespace ruvia
