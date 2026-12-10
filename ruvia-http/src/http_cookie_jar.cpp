#include "ruvia/http_cookie_jar.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "http_uri_syntax.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_uri.h"

namespace ruvia {

namespace {

[[nodiscard]] auto parse_cookie_ipv6(std::string_view text) noexcept {
    if (text.size() >= 2 && text.front() == '[' && text.back() == ']') {
        text = text.substr(1, text.size() - 2);
    }
    return detail::parse_ipv6_address(text);
}

[[nodiscard]] bool cookie_domains_equal(std::string_view left, std::string_view right) noexcept {
    if (http_ascii_equals_ignore_case(left, right)) {
        return true;
    }
    if (left.find(':') == std::string_view::npos || right.find(':') == std::string_view::npos) {
        return false;
    }
    const auto address = parse_cookie_ipv6(left);
    return address && address == parse_cookie_ipv6(right);
}

[[nodiscard]] std::chrono::system_clock::time_point compute_cookie_expiration(std::chrono::system_clock::time_point now, std::int64_t max_age_seconds) noexcept {
    using clock_type = std::chrono::system_clock;
    const auto age = std::chrono::ceil<clock_type::duration>(std::chrono::seconds(max_age_seconds));
    const auto maximum = (clock_type::time_point::max)();
    return now > maximum - age ? maximum : now + age;
}

[[nodiscard]] bool satisfies_cookie_name_prefix(const http_set_cookie_view& cookie, bool secure) noexcept {
    const auto prefix = cookie_name_prefix(cookie.name());
    return !prefix || cookie_prefix_requirements_met(*prefix, secure, cookie.path(), cookie.domain());
}

}  // namespace

http_cookie_jar::http_cookie_jar(const http_origin_view& origin, http_cookie_jar_options options) :
    http_cookie_jar(origin.scheme(), origin.host(), options) {}

http_cookie_jar::http_cookie_jar(http_scheme scheme, std::string_view host, http_cookie_jar_options options) :
    host_(host),
    scheme_(scheme),
    max_cookies_(options.max_cookies_),
    max_cookie_bytes_(options.max_cookie_bytes_) {
    normalize_host();
}

void http_cookie_jar::normalize_host() {
    if (max_cookies_ == 0 || max_cookie_bytes_ == 0) {
        throw std::invalid_argument("HTTP cookie jar budgets must be positive");
    }
    if (scheme_ != http_scheme::http && scheme_ != http_scheme::https) {
        throw std::invalid_argument("invalid HTTP cookie jar scheme");
    }
    if (!detail::is_valid_http_host(host_) && !is_valid_http_ipv6_literal(host_)) {
        throw std::invalid_argument("invalid HTTP cookie jar host");
    }
    // Normalize bracketed IPv6, but keep IPvFuture marked as an IP literal
    // so that its contents are never treated as a DNS name.
    if (host_.front() == '[' && host_[1] != 'v' && host_[1] != 'V') {
        host_.erase(host_.size() - 1, 1);
        host_.erase(0, 1);
    }
}

bool http_cookie_jar::cookie_domain_matches(std::string_view host, std::string_view domain) noexcept {
    if (domain.empty() || cookie_domains_equal(host, domain)) {
        return true;
    }
    if (host.starts_with('[') || host.find(':') != std::string_view::npos || detail::parse_ipv4_address(host)) {
        return false;
    }
    return is_dns_subdomain_of(host, domain);
}

bool http_cookie_jar::cookie_path_matches(std::string_view request_path, std::string_view cookie_path) noexcept {
    if (cookie_path.empty() || cookie_path == "/") {
        return !request_path.empty() && request_path.front() == '/';
    }
    if (!request_path.starts_with(cookie_path)) {
        return false;
    }
    return request_path.size() == cookie_path.size() || cookie_path.back() == '/' || request_path[cookie_path.size()] == '/';
}

std::string_view http_cookie_jar::request_path_only(std::string_view target) noexcept {
    const auto path_or_absolute_uri = target.substr(0, target.find_first_of("?#"));
    if (!path_or_absolute_uri.empty() && path_or_absolute_uri.front() != '/') {
        // RFC 6265 section 5.1.4: absolute-form contributes only its URI path.
        http_request_target_view parsed;
        if (detail::parse_request_target(http_known_method::get, path_or_absolute_uri, parsed, http_request_target_policy::proxy_preserve_utf8)) {
            return parsed.path_;
        }
    }
    return path_or_absolute_uri;
}

std::string_view http_cookie_jar::default_cookie_path(std::string_view target) noexcept {
    const auto path = request_path_only(target);
    if (path.empty() || path.front() != '/') {
        return "/";
    }
    const auto slash = path.rfind('/');
    return slash == 0 || slash == std::string_view::npos ? std::string_view("/") : path.substr(0, slash);
}

std::size_t http_cookie_jar::entry_storage_bytes(std::string_view name, std::string_view value, std::string_view path, std::string_view domain) noexcept {
    std::size_t total = 0;
    for (const auto field : {name, value, path, domain}) {
        total = saturating_add(total, field.size());
    }
    return total;
}

bool http_cookie_jar::has_capacity(std::size_t replaced_bytes, std::size_t replacement_bytes, bool adding) const noexcept {
    if (adding && cookies_.size() >= max_cookies_) {
        return false;
    }
    const auto retained_bytes = cookie_bytes_ - replaced_bytes;
    return replacement_bytes <= max_cookie_bytes_ - (std::min)(retained_bytes, max_cookie_bytes_);
}

void http_cookie_jar::reserve_cookie_slot() {
    if (cookies_.size() < cookies_.capacity()) {
        return;
    }
    const auto remaining = max_cookies_ - cookies_.size();
    const auto growth = (std::min)(remaining, (std::max)(std::size_t{4}, cookies_.size()));
    cookies_.reserve(cookies_.size() + growth);
}

void http_cookie_jar::discard_expired(std::chrono::system_clock::time_point now) {
    std::optional<std::chrono::system_clock::time_point> earliest_expiry;
    std::erase_if(cookies_, [this, now, &earliest_expiry](const stored_cookie& cookie) {
        if (!cookie.expires_.has_value()) {
            return false;
        }
        if (*cookie.expires_ > now) {
            if (!earliest_expiry.has_value() || *cookie.expires_ < *earliest_expiry) {
                earliest_expiry = *cookie.expires_;
            }
            return false;
        }
        cookie_bytes_ -= entry_storage_bytes(cookie.name_, cookie.value_, cookie.path_, cookie.domain_);
        return true;
    });
    next_expiry_check_ = earliest_expiry;
}

void http_cookie_jar::clear() noexcept {
    cookies_.clear();
    next_expiry_check_.reset();
    cookie_bytes_ = 0;
}

void http_cookie_jar::set_cookie(std::string_view name, std::string_view value) {
    set_cookie_impl(name, value, nullptr, nullptr);
}

void http_cookie_jar::set_cookie_impl(std::string_view name, std::string_view value, std::string* owned_name, std::string* owned_value) {
    if (!is_valid_http_header_name(name) || !is_valid_cookie_value(value)) {
        throw std::invalid_argument("configured cookie requires valid name and value");
    }
    const auto replacement_bytes = entry_storage_bytes(name, value, "/", {});
    std::size_t configured_count = 0;
    std::size_t configured_bytes = 0;
    std::optional<std::size_t> match_index;
    std::size_t replaced_bytes = 0;
    for (std::size_t i = 0; i < cookies_.size(); ++i) {
        const auto& stored = cookies_[i];
        if (!stored.configured_) {
            continue;
        }
        ++configured_count;
        const auto bytes = entry_storage_bytes(stored.name_, stored.value_, stored.path_, stored.domain_);
        configured_bytes += bytes;
        if (!match_index.has_value() && stored.name_ == name) {
            match_index = i;
            replaced_bytes = bytes;
        }
    }
    const bool adding = !match_index.has_value();
    const auto retained_configured_bytes = configured_bytes - replaced_bytes;
    if ((adding && configured_count >= max_cookies_) || replacement_bytes > max_cookie_bytes_ - retained_configured_bytes) {
        throw std::invalid_argument("configured cookie exceeds HTTP cookie jar budget");
    }

    std::optional<std::string> staged_name;
    std::optional<std::string> staged_value;
    if (adding) {
        if (owned_name == nullptr) {
            staged_name.emplace(name);
        }
        if (owned_value == nullptr || owned_value == owned_name) {
            staged_value.emplace(value);
        }
        if (cookies_.size() < max_cookies_) {
            reserve_cookie_slot();
        }
    } else if (owned_value == nullptr) {
        const auto current_capacity = cookies_[*match_index].value_.capacity();
        if (value.size() > current_capacity || (value.size() <= current_capacity / 2 && current_capacity > std::string{}.capacity())) {
            staged_value.emplace(value);
        }
    }

    bool evicted_received = false;
    while (!has_capacity(replaced_bytes, replacement_bytes, adding)) {
        std::optional<std::size_t> victim;
        for (std::size_t i = 0; i < cookies_.size(); ++i) {
            if (cookies_[i].configured_) {
                continue;
            }
            if (!victim.has_value() || cookies_[i].creation_time_ < cookies_[*victim].creation_time_) {
                victim = i;
            }
        }
        const auto victim_bytes = entry_storage_bytes(cookies_[*victim].name_, cookies_[*victim].value_, cookies_[*victim].path_, cookies_[*victim].domain_);
        cookie_bytes_ -= victim_bytes;
        cookies_.erase(cookies_.begin() + static_cast<std::ptrdiff_t>(*victim));
        evicted_received = true;
        if (match_index.has_value() && *victim < *match_index) {
            --(*match_index);
        }
    }
    if (evicted_received) {
        std::optional<std::chrono::system_clock::time_point> earliest_expiry;
        for (const auto& cookie : cookies_) {
            if (cookie.expires_.has_value() && (!earliest_expiry.has_value() || *cookie.expires_ < *earliest_expiry)) {
                earliest_expiry = *cookie.expires_;
            }
        }
        next_expiry_check_ = earliest_expiry;
    }

    if (!adding) {
        auto& target = cookies_[*match_index];
        if (owned_value != nullptr) {
            target.value_ = std::move(*owned_value);
        } else if (staged_value.has_value()) {
            target.value_.swap(*staged_value);
        } else if (target.value_ != value) {
            target.value_.assign(value);
        }
        cookie_bytes_ = cookie_bytes_ - replaced_bytes + replacement_bytes;
        return;
    }

    std::string final_name = owned_name != nullptr ? std::move(*owned_name) : std::move(*staged_name);
    std::string final_value = staged_value.has_value() ? std::move(*staged_value) : std::move(*owned_value);
    cookies_.emplace_back(std::move(final_name), std::move(final_value));
    cookie_bytes_ += replacement_bytes;
}

std::optional<http_cookie_jar::received_cookie> http_cookie_jar::accept_set_cookie_view(std::string_view set_cookie_value, std::chrono::system_clock::time_point now) const {
    const auto parsed = parse_set_cookie(set_cookie_value);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    const bool secure = parsed->has(http_set_cookie_attribute::secure);
    const bool partitioned = parsed->has(http_set_cookie_attribute::partitioned);
    if ((secure && scheme_ != http_scheme::https) || !cookie_domain_matches(host_, parsed->domain()) || (parsed->same_site_none() && !secure) || (partitioned && !secure) || !satisfies_cookie_name_prefix(*parsed, secure)) {
        return std::nullopt;
    }

    received_cookie cookie{
        .name_ = parsed->name(),
        .value_ = parsed->value(),
        .path_ = parsed->path(),
        .domain_ = parsed->domain(),
        .expires_ = std::nullopt,
        .secure_ = secure,
        .partitioned_ = partitioned,
    };
    if (const auto max_age_seconds = parsed->max_age_seconds()) {
        cookie.expired_ = *max_age_seconds <= 0;
        if (!cookie.expired_) {
            cookie.expires_ = compute_cookie_expiration(now, *max_age_seconds);
        }
    } else if (const auto expires_at = parsed->expires()) {
        using namespace std::chrono;
        const auto expiration = sys_seconds{seconds{*expires_at}};
        cookie.expired_ = expiration <= floor<seconds>(now);
        if (!cookie.expired_) {
            const auto limit = compute_cookie_expiration(now, max_cookie_age_seconds);
            // Compare in seconds before narrowing a potentially distant date to clock ticks.
            cookie.expires_ = expiration > floor<seconds>(limit) ? limit : time_point_cast<system_clock::duration>(expiration);
        }
    }
    return cookie;
}

bool http_cookie_jar::store_received_cookie(const received_cookie& cookie, std::chrono::system_clock::time_point now) {
    const auto identity_domain = [this](std::string_view domain) {
        return domain.empty() ? std::string_view(host_) : domain;
    };
    const auto cookie_domain = identity_domain(cookie.domain_);
    // Paths are ordered longest first; configured cookies append at "/" length.
    // Within one length, resolve the identity and the receipt-order position
    // together. Configured entries never participate in either comparison.
    const auto path_size = cookie.path_.size();
    const auto end = cookies_.end();
    auto current = std::ranges::lower_bound(cookies_, path_size, std::ranges::greater{}, [](const stored_cookie& stored) noexcept {
        return stored.path_.size();
    });
    auto match = end;
    auto insertion = end;
    for (; current != end && current->path_.size() == path_size; ++current) {
        if (current->configured_) {
            continue;
        }
        if (current->name_ == cookie.name_ && current->path_ == cookie.path_ && current->partitioned_ == cookie.partitioned_ && cookie_domains_equal(identity_domain(current->domain_), cookie_domain)) {
            match = current;
            break;
        }
        if (insertion == end && now < current->creation_time_) {
            insertion = current;
        }
    }
    const auto replaced_bytes = match == cookies_.end() ? 0 : entry_storage_bytes(match->name_, match->value_, match->path_, match->domain_);
    // A saturated future deadline can already be due at the clock maximum.
    if (cookie.expired_ || (cookie.expires_.has_value() && *cookie.expires_ <= now)) {
        if (match != cookies_.end()) {
            cookie_bytes_ -= replaced_bytes;
            cookies_.erase(match);
            if (cookies_.empty()) {
                next_expiry_check_.reset();
            }
        }
        return true;
    }
    const auto replacement_bytes = entry_storage_bytes(cookie.name_, cookie.value_, cookie.path_, cookie.domain_);
    if (!has_capacity(replaced_bytes, replacement_bytes, match == cookies_.end())) {
        return false;
    }

    if (match == cookies_.end()) {
        stored_cookie replacement(std::string(cookie.name_), std::string(cookie.value_), std::string(cookie.path_), std::string(cookie.domain_));
        replacement.expires_ = cookie.expires_;
        replacement.creation_time_ = now;
        replacement.secure_ = cookie.secure_;
        replacement.partitioned_ = cookie.partitioned_;
        replacement.configured_ = false;
        const auto insertion_index = (insertion == end ? current : insertion) - cookies_.begin();
        reserve_cookie_slot();
        cookies_.emplace(cookies_.begin() + insertion_index, std::move(replacement));
    } else {
        // Stage both changes before touching the stored cookie. Large reductions
        // return obsolete capacity instead of keeping it outside the byte budget.
        const auto prepare_text = [](const std::string& stored, std::string_view incoming) -> std::optional<std::string> {
            const auto capacity = stored.capacity();
            if (incoming.size() > capacity || (incoming.size() <= capacity / 2 && capacity > std::string{}.capacity())) {
                return std::string(incoming);
            }
            return std::nullopt;
        };
        auto replacement_value = prepare_text(match->value_, cookie.value_);
        auto replacement_domain = prepare_text(match->domain_, cookie.domain_);
        if (replacement_value.has_value()) {
            match->value_.swap(*replacement_value);
        } else if (match->value_ != cookie.value_) {
            match->value_.assign(cookie.value_);
        }
        if (replacement_domain.has_value()) {
            match->domain_.swap(*replacement_domain);
        } else if (match->domain_ != cookie.domain_) {
            match->domain_.assign(cookie.domain_);
        }
        match->expires_ = cookie.expires_;
        match->secure_ = cookie.secure_;
        match->partitioned_ = cookie.partitioned_;
    }
    if (cookie.expires_.has_value() && (!next_expiry_check_.has_value() || *cookie.expires_ < *next_expiry_check_)) {
        next_expiry_check_ = *cookie.expires_;
    }
    cookie_bytes_ = cookie_bytes_ - replaced_bytes + replacement_bytes;
    return true;
}

struct http_cookie_jar::cookie_receipt final {
    std::string_view request_target_;
    std::chrono::system_clock::time_point now_;
    std::string_view default_path_{};
    bool expiry_checked_{false};
};

bool http_cookie_jar::receive_set_cookie(cookie_receipt& receipt, std::string_view set_cookie_value) {
    if (!receipt.expiry_checked_) {
        receipt.expiry_checked_ = true;
        if (!cookies_.empty() && next_expiry_check_.has_value() && receipt.now_ >= *next_expiry_check_) {
            discard_expired(receipt.now_);
        }
    }
    auto accepted = accept_set_cookie_view(set_cookie_value, receipt.now_);
    if (!accepted.has_value()) {
        return false;
    }
    if (accepted->path_.empty()) {
        if (receipt.default_path_.empty()) {
            receipt.default_path_ = default_cookie_path(receipt.request_target_);
        }
        accepted->path_ = receipt.default_path_;
    }
    return store_received_cookie(*accepted, receipt.now_);
}

bool http_cookie_jar::apply_set_cookie(std::string_view request_target, std::string_view set_cookie_value, std::chrono::system_clock::time_point now) {
    cookie_receipt receipt{request_target, now};
    return receive_set_cookie(receipt, set_cookie_value);
}

void http_cookie_jar::apply_response_cookies(std::string_view request_target, const http_header_range_view& headers, std::chrono::system_clock::time_point now) {
    cookie_receipt receipt{request_target, now};
    for (const auto header : headers) {
        if (http_ascii_equals_ignore_case(header.name(), "set-cookie")) {
            (void)receive_set_cookie(receipt, header.value());
        }
    }
}

std::string http_cookie_jar::format_cookie_header(std::string_view request_target, bool include_received, std::chrono::system_clock::time_point now) {
    std::string output;
    visit_matching_cookies(request_target, include_received, now, [&output](std::string_view name, std::string_view value) {
        append_cookie_request_pair(output, name, value);
    });
    return output;
}

}  // namespace ruvia
