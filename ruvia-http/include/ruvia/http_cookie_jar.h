#pragma once

#include <chrono>
#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"

namespace ruvia {

class http_origin_view;

struct http_cookie_jar_options final {
    std::size_t max_cookies_{256};
    std::size_t max_cookie_bytes_{std::size_t{32} * 1024};
};

// Sans-I/O RFC 6265 client cookie jar for a fixed origin. Validates Domain,
// Path, Secure, SameSite=None, Partitioned, and __Secure-/__Host- prefixes,
// caps Max-Age/Expires at 400 days, evicts expired entries, and enforces
// count and byte budgets.
class http_cookie_jar final {
public:
    // An HTTP(S) scheme and nonempty host without a port are required;
    // an invalid origin throws std::invalid_argument.
    explicit http_cookie_jar(const http_origin_view& origin, http_cookie_jar_options options = {});
    http_cookie_jar(http_scheme scheme, std::string_view host, http_cookie_jar_options options = {});
    template <std::same_as<std::string> string_type>
    http_cookie_jar(http_scheme scheme, string_type&& host, http_cookie_jar_options options = {}) :
        host_(std::move(host)),
        scheme_(scheme),
        max_cookies_(options.max_cookies_),
        max_cookie_bytes_(options.max_cookie_bytes_) {
        normalize_host();
    }

    void set_cookie(std::string_view name, std::string_view value);
    template <std::same_as<std::string> name_type>
    void set_cookie(name_type&& name, std::string_view value) {
        set_cookie_impl(name, value, &name, nullptr);
    }
    template <std::same_as<std::string> value_type>
    void set_cookie(std::string_view name, value_type&& value) {
        set_cookie_impl(name, value, nullptr, &value);
    }
    template <std::same_as<std::string> name_type, std::same_as<std::string> value_type>
    void set_cookie(name_type&& name, value_type&& value) {
        set_cookie_impl(name, value, &name, &value);
    }

    [[nodiscard]] bool apply_set_cookie(std::string_view request_target, std::string_view set_cookie_value, std::chrono::system_clock::time_point now);

    void apply_response_cookies(std::string_view request_target, const http_header_range_view& headers, std::chrono::system_clock::time_point now);

    [[nodiscard]] std::string format_cookie_header(std::string_view request_target, bool include_received, std::chrono::system_clock::time_point now);

    template <typename fn_type>
    void visit_matching_cookies(std::string_view request_target, bool include_received, std::chrono::system_clock::time_point now, fn_type&& fn) {
        if (cookies_.empty()) {
            return;
        }
        if (next_expiry_check_.has_value() && now >= *next_expiry_check_) {
            discard_expired(now);
        }
        if (cookies_.empty()) {
            return;
        }
        const auto path = request_path_only(request_target);
        for (const auto& cookie : cookies_) {
            if (!cookie.configured_ && !include_received) {
                continue;
            }
            if (cookie.secure_ && scheme_ != http_scheme::https) {
                continue;
            }
            if (!cookie_path_matches(path, cookie.path_)) {
                continue;
            }
            fn(std::string_view(cookie.name_), std::string_view(cookie.value_));
        }
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return cookies_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return cookies_.empty();
    }
    [[nodiscard]] std::size_t storage_bytes() const noexcept {
        return cookie_bytes_;
    }
    void clear() noexcept;

    [[nodiscard]] static bool cookie_domain_matches(std::string_view host, std::string_view domain) noexcept;
    [[nodiscard]] static bool cookie_path_matches(std::string_view request_path, std::string_view cookie_path) noexcept;
    // The returned path may borrow target.
    [[nodiscard]] static std::string_view request_path_only(std::string_view target RUVIA_LIFETIMEBOUND) noexcept;
    [[nodiscard]] static std::string_view default_cookie_path(std::string_view target RUVIA_LIFETIMEBOUND) noexcept;
    template <detail::http_temporary_owning_char_string target_type>
    static std::string_view request_path_only(target_type&&) = delete;
    template <detail::http_temporary_owning_char_string target_type>
    static std::string_view default_cookie_path(target_type&&) = delete;
    template <std::same_as<char> element_type>
    static std::string_view request_path_only(std::initializer_list<element_type>) = delete;
    template <std::same_as<char> element_type>
    static std::string_view default_cookie_path(std::initializer_list<element_type>) = delete;

private:
    struct stored_cookie final {
        stored_cookie(std::string name, std::string value) :
            stored_cookie(std::move(name), std::move(value), "/", {}) {}
        stored_cookie(std::string name, std::string value, std::string path, std::string domain) noexcept :
            name_(std::move(name)),
            value_(std::move(value)),
            path_(std::move(path)),
            domain_(std::move(domain)) {}

        std::string name_;
        std::string value_;
        std::string path_;
        std::string domain_;
        std::optional<std::chrono::system_clock::time_point> expires_;
        std::chrono::system_clock::time_point creation_time_{};
        bool secure_{false};
        bool partitioned_{false};
        bool configured_{true};
    };

    struct received_cookie final {
        std::string_view name_;
        std::string_view value_;
        std::string_view path_;
        std::string_view domain_;
        std::optional<std::chrono::system_clock::time_point> expires_;
        bool secure_{false};
        bool partitioned_{false};
        bool expired_{false};
    };

    struct cookie_receipt;

    void normalize_host();
    void set_cookie_impl(std::string_view name, std::string_view value, std::string* owned_name, std::string* owned_value);
    [[nodiscard]] bool receive_set_cookie(cookie_receipt& receipt, std::string_view set_cookie_value);
    [[nodiscard]] std::optional<received_cookie> accept_set_cookie_view(std::string_view set_cookie_value, std::chrono::system_clock::time_point now) const;
    bool store_received_cookie(const received_cookie& cookie, std::chrono::system_clock::time_point now);
    void reserve_cookie_slot();
    void discard_expired(std::chrono::system_clock::time_point now);
    [[nodiscard]] static std::size_t entry_storage_bytes(std::string_view name, std::string_view value, std::string_view path, std::string_view domain) noexcept;
    [[nodiscard]] bool has_capacity(std::size_t replaced_bytes, std::size_t replacement_bytes, bool adding) const noexcept;

    std::string host_;
    http_scheme scheme_{http_scheme::http};
    std::size_t max_cookies_{256};
    std::size_t max_cookie_bytes_{std::size_t{32} * 1024};
    std::vector<stored_cookie> cookies_;
    // Lower bound on the next expiry; deletion and extension may leave an earlier check.
    std::optional<std::chrono::system_clock::time_point> next_expiry_check_{};
    std::size_t cookie_bytes_{0};
};

}  // namespace ruvia
