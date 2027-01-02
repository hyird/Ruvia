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
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"

namespace ruvia {

class http_origin_view;

struct http_cookie_jar_options final {
    std::size_t max_cookies_{256};
    std::size_t max_cookie_bytes_{std::size_t{32} * 1024};
};

// Sans-I/O RFC 10025 client cookie jar for a fixed origin. Validates Domain,
// Path, Secure, SameSite=None, Partitioned, and __Secure-/__Host- prefixes,
// caps Max-Age/Expires at 400 days, evicts expired entries, and enforces
// count and byte budgets. An absolute request target must match the fixed
// scheme and host (not the port) to send or receive cookies.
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

    http_cookie_jar(const http_cookie_jar&) = default;
    http_cookie_jar(http_cookie_jar&& other) noexcept;
    http_cookie_jar& operator=(const http_cookie_jar& other);
    http_cookie_jar& operator=(http_cookie_jar&& other) noexcept;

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

    // Invokes fn synchronously in send order. Do not mutate the jar from fn;
    // the borrowed name and value remain valid until the next mutation.
    template <typename fn_type>
    void visit_matching_cookies(std::string_view request_target, bool include_received, std::chrono::system_clock::time_point now, fn_type&& fn) {
        visit_matching_entries(request_target, include_received, now, [&fn](const stored_cookie& cookie) {
            fn(std::string_view(cookie.name_), std::string_view(cookie.value_));
        });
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
    using receipt_key = std::pair<std::chrono::system_clock::time_point, std::size_t>;
    using eviction_key = std::pair<std::chrono::system_clock::time_point, receipt_key>;

    struct stored_cookie final {
        std::string name_;
        std::string value_;
        std::string path_{"/"};
        // At a fixed origin each accepted DNS suffix length identifies one
        // domain. Zero denotes host-only; keep explicit IP lengths for accounting.
        std::size_t domain_bytes_{0};
        std::optional<std::chrono::system_clock::time_point> expires_{};
        receipt_key receipt_{};
        std::chrono::system_clock::time_point last_access_{};
        bool partitioned_{false};
        bool configured_{true};

        [[nodiscard]] eviction_key eviction_order() const noexcept {
            return {last_access_, receipt_};
        }

        [[nodiscard]] std::size_t storage_bytes() const noexcept;
    };

    struct cookie_receipt;

    template <typename fn_type>
    void visit_matching_entries(std::string_view request_target, bool include_received, std::chrono::system_clock::time_point now, fn_type&& fn) {
        if (cookies_.empty()) {
            return;
        }
        auto path = resolve_request_target(request_target) ? request_path_only(request_target) : std::string_view{};
        std::optional<std::string> saved_path;
        if (next_expiry_check_ && now >= *next_expiry_check_) {
            if (borrows_cookie_text(path)) {
                path = saved_path.emplace(path);
            }
            discard_expired(now);
        }
        if (!path.starts_with('/')) {
            return;
        }
        // The fixed origin already satisfied Secure on receipt. Every stored
        // path starts with '/', so a one-byte path always matches here.
        const auto end = cookies_.end();
        for (auto it = first_path_at_most(include_received ? path.size() : std::size_t{1}); it != end; ++it) {
            if ((include_received || it->configured_) && (it->path_.size() == 1 || cookie_path_matches(path, it->path_))) {
                if (!it->configured_) {
                    it->last_access_ = now;
                }
                fn(*it);
            }
        }
    }

    void normalize_host();
    [[nodiscard]] bool resolve_request_target(std::string_view& target) const noexcept;
    void set_cookie_impl(std::string_view name, std::string_view value, std::string* owned_name, std::string* owned_value);
    [[nodiscard]] bool receive_set_cookie(cookie_receipt& receipt, std::string_view field);
    [[nodiscard]] bool borrows_cookie_text(std::string_view text) const noexcept;
    [[nodiscard]] std::vector<stored_cookie>::iterator first_path_at_most(std::size_t length) noexcept;
    void reserve_cookie_slot();
    void discard_expired(std::chrono::system_clock::time_point now);

    std::string host_;
    http_scheme scheme_{http_scheme::http};
    bool ipv6_host_{false};
    std::size_t max_cookies_{256};
    std::size_t max_cookie_bytes_{std::size_t{32} * 1024};
    std::vector<stored_cookie> cookies_;
    std::size_t next_receipt_{0};
    // Lower bound on the next expiry; deletion and extension may leave an earlier check.
    std::optional<std::chrono::system_clock::time_point> next_expiry_check_{};
    std::size_t cookie_bytes_{0};
};

}  // namespace ruvia
