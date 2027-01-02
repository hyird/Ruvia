#include "ruvia/http_cookie_jar.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fields/http_field_text.h"
#include "message/http_wire_writer.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request.h"
#include "ruvia/http_uri.h"
#include "uri/http_uri_syntax.h"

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

[[nodiscard]] bool satisfies_cookie_name_prefix(const http_set_cookie_view& cookie, std::string_view path) noexcept {
    // RFC 10025 §5.7 steps 20–22. Nameless values are sent without '='.
    if (cookie.name().empty()) {
        return !cookie_name_prefix(cookie.value());
    }
    const auto prefix = cookie_name_prefix(cookie.name());
    return !prefix || cookie_prefix_requirements_met(*prefix, cookie.secure(), cookie.has(http_set_cookie_attribute::path) ? path : std::string_view{}, cookie.domain());
}

[[nodiscard]] std::optional<std::chrono::system_clock::time_point> cookie_expiry(const http_set_cookie_view& cookie, std::chrono::system_clock::time_point now) noexcept {
    if (const auto age = cookie.max_age_seconds()) {
        return *age <= 0 ? now : compute_cookie_expiration(now, *age);
    }
    if (const auto expires = cookie.expires()) {
        return (std::min)(*expires, compute_cookie_expiration(now, max_cookie_age_seconds));
    }
    return std::nullopt;
}

[[nodiscard]] std::size_t entry_storage_bytes(std::string_view name, std::string_view value, std::string_view path, std::size_t domain_bytes) noexcept {
    return saturating_add(saturating_add(name.size(), value.size()), saturating_add(path.size(), domain_bytes));
}

void replace_cookie_value(std::string& stored, std::string_view incoming) {
    const auto capacity = stored.capacity();
    if (incoming.size() > capacity || (incoming.size() <= capacity / 2 && capacity > std::string{}.capacity())) {
        std::string(incoming).swap(stored);
    } else if (stored != incoming) {
        stored.assign(incoming);
    }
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

http_cookie_jar::http_cookie_jar(http_cookie_jar&& other) noexcept {
    *this = std::move(other);
}

http_cookie_jar& http_cookie_jar::operator=(http_cookie_jar&& other) noexcept {
    if (this != &other) {
        host_ = std::move(other.host_);
        scheme_ = other.scheme_;
        ipv6_host_ = other.ipv6_host_;
        max_cookies_ = other.max_cookies_;
        max_cookie_bytes_ = other.max_cookie_bytes_;
        cookies_ = std::move(other.cookies_);
        next_receipt_ = other.next_receipt_;
        next_expiry_check_ = other.next_expiry_check_;
        cookie_bytes_ = other.cookie_bytes_;
        other.clear();
    }
    return *this;
}

http_cookie_jar& http_cookie_jar::operator=(const http_cookie_jar& other) {
    // Publish the origin, cookies and accounting together, even on allocation failure.
    if (this != &other) {
        *this = http_cookie_jar(other);
    }
    return *this;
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
    // RFC 10025 §§5.7–5.8 compare the canonical request host. Decode URI
    // escapes before testing DNS suffixes and computing the host-only key,
    // never in a Set-Cookie Domain attribute. In-place decoding only shrinks.
    if (const auto first = host_.find('%'); first != std::string::npos) {
        const auto suffix = std::string_view(host_).substr(first);
        host_.resize(first + *detail::decode_uri_host_unreserved(suffix, std::span<char>(host_).subspan(first)));
    }
    // Normalize bracketed IPv6, but keep IPvFuture marked as an IP literal
    // so that its contents are never treated as a DNS name.
    if (host_.front() == '[' && host_[1] != 'v' && host_[1] != 'V') {
        host_.erase(host_.size() - 1, 1);
        host_.erase(0, 1);
    }
    ipv6_host_ = host_.find(':') != std::string::npos;
}

bool http_cookie_jar::cookie_domain_matches(std::string_view host, std::string_view domain) noexcept {
    if (domain.empty() || cookie_domains_equal(host, domain)) {
        return true;
    }
    // RFC 10025 §5.1.3 permits suffix matching only for host names, not
    // arbitrary URI reg-names. Keep a root dot significant on both sides.
    if (host.ends_with('.') && domain.ends_with('.')) {
        host.remove_suffix(1);
        domain.remove_suffix(1);
    }
    return detail::is_dns_host_name(host) && is_dns_subdomain_of(host, domain);
}

bool http_cookie_jar::cookie_path_matches(std::string_view request_path, std::string_view cookie_path) noexcept {
    // RFC 10025 §5.1.4 compares the paths verbatim, including two empty paths.
    return request_path.starts_with(cookie_path) &&
        (request_path.size() == cookie_path.size() || cookie_path.ends_with('/') || request_path[cookie_path.size()] == '/');
}

bool http_cookie_jar::resolve_request_target(std::string_view& target) const noexcept {
    if (target.empty() || target.starts_with('/') || target == "*") {
        return true;
    }
    // RFC 10025 §§5.7–5.8 use the request URI's host and scheme.
    // Only reduce an absolute URI to a path once it belongs to this jar.
    const auto url = parse_http_url(target, http_url_parse_options{.request_target_policy_ = http_request_target_policy::proxy_preserve_utf8});
    const auto scheme = scheme_ == http_scheme::https ? "https" : "http";
    if (!url || !http_ascii_equals_ignore_case(url->scheme(), scheme)) {
        return false;
    }
    const auto host = url->authority().host();
    if (!(ipv6_host_ ? cookie_domains_equal(host_, host) : http_uri_host_equals(host_, host))) {
        return false;
    }
    target = url->path();
    return true;
}

std::string_view http_cookie_jar::request_path_only(std::string_view target) noexcept {
    const auto path_or_absolute_uri = target.substr(0, target.find_first_of("?#"));
    if (!path_or_absolute_uri.empty() && path_or_absolute_uri.front() != '/') {
        // RFC 10025 §5.1.4: absolute-form contributes only its URI path.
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
    return slash == 0 ? std::string_view("/") : path.substr(0, slash);
}

std::size_t http_cookie_jar::stored_cookie::storage_bytes() const noexcept {
    return entry_storage_bytes(name_, value_, path_, domain_bytes_);
}

bool http_cookie_jar::borrows_cookie_text(std::string_view text) const noexcept {
    return !text.empty() && std::ranges::any_of(cookies_, [text](const stored_cookie& cookie) noexcept {
        return detail::http_text_aliases_string(text, cookie.name_) || detail::http_text_aliases_string(text, cookie.value_);
    });
}

std::vector<http_cookie_jar::stored_cookie>::iterator http_cookie_jar::first_path_at_most(std::size_t length) noexcept {
    if (cookies_.empty() || cookies_.front().path_.size() <= length) {
        return cookies_.begin();
    }
    return std::ranges::lower_bound(cookies_, length, std::ranges::greater{}, [](const stored_cookie& stored) noexcept {
        return stored.path_.size();
    });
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
        cookie_bytes_ -= cookie.storage_bytes();
        return true;
    });
    next_expiry_check_ = earliest_expiry;
}

void http_cookie_jar::clear() noexcept {
    cookies_.clear();
    next_receipt_ = 0;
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
    const auto replacement_bytes = entry_storage_bytes(name, value, "/", 0);
    if (replacement_bytes > max_cookie_bytes_) {
        throw std::invalid_argument("configured cookie exceeds HTTP cookie jar budget");
    }
    const auto match = std::ranges::find_if(first_path_at_most(1), cookies_.end(), [name](const stored_cookie& cookie) noexcept {
        return cookie.configured_ && cookie.name_.size() == name.size() && cookie.name_ == name;
    });
    const bool adding = match == cookies_.end();
    auto retained = cookie_bytes_ - (adding ? 0 : match->storage_bytes());
    const auto limit = max_cookie_bytes_ - replacement_bytes;
    std::optional<eviction_key> evict_through;
    if ((adding && cookies_.size() == max_cookies_) || retained > limit) {
        // RFC 10025 §§5.7–5.8: eviction follows last access, not send order.
        // A single eviction needs no sorted scratch array.
        const stored_cookie* oldest = nullptr;
        std::size_t received_count = 0;
        for (const auto& cookie : cookies_) {
            if (cookie.configured_) {
                continue;
            }
            ++received_count;
            if (!oldest || cookie.eviction_order() < oldest->eviction_order()) {
                oldest = &cookie;
            }
        }
        const auto retire = [&](const stored_cookie& cookie) noexcept {
            retained -= cookie.storage_bytes();
            if (retained <= limit) {
                evict_through = cookie.eviction_order();
            }
            return evict_through.has_value();
        };
        if (oldest && !retire(*oldest)) {
            detail::http_header_descriptor_storage<const stored_cookie*, 256> remaining_received;
            remaining_received.reserve(received_count - 1);
            for (const auto& cookie : cookies_) {
                if (!cookie.configured_ && &cookie != oldest) {
                    remaining_received.append(&cookie);
                }
            }
            auto ordered = remaining_received.mutable_view();
            std::ranges::sort(ordered, {}, &stored_cookie::eviction_order);
            for (const auto* cookie : ordered) {
                if (retire(*cookie)) {
                    break;
                }
            }
        }
        if (!evict_through) {
            throw std::invalid_argument("configured cookie exceeds HTTP cookie jar budget");
        }
    }

    // Consume all borrowed text before compaction can move or retire its owner.
    std::optional<stored_cookie> addition;
    if (adding) {
        std::optional<std::string> staged_name;
        std::optional<std::string> staged_value;
        if (owned_name == nullptr) {
            staged_name.emplace(name);
        }
        if (owned_value == nullptr || owned_value == owned_name) {
            staged_value.emplace(value);
        }
        if (!evict_through) {
            reserve_cookie_slot();
        }
        addition.emplace(stored_cookie{
            .name_ = owned_name != nullptr ? std::move(*owned_name) : std::move(*staged_name),
            .value_ = staged_value ? std::move(*staged_value) : std::move(*owned_value),
        });
    } else if (owned_value != nullptr) {
        match->value_ = std::move(*owned_value);
    } else {
        replace_cookie_value(match->value_, value);
    }

    if (evict_through) {
        std::erase_if(cookies_, [cutoff = *evict_through](const stored_cookie& cookie) noexcept {
            return !cookie.configured_ && cookie.eviction_order() <= cutoff;
        });
    }
    if (addition) {
        cookies_.push_back(std::move(*addition));
    }
    cookie_bytes_ = retained + replacement_bytes;
}

struct http_cookie_jar::cookie_receipt final {
    std::string_view request_target_;
    std::chrono::system_clock::time_point now_;
    std::string_view default_path_{};
};

bool http_cookie_jar::receive_set_cookie(cookie_receipt& receipt, std::string_view field) {
    const auto parsed = parse_set_cookie(field);
    if (!parsed) {
        return false;
    }
    const bool secure = parsed->has(http_set_cookie_attribute::secure);
    const bool partitioned = parsed->has(http_set_cookie_attribute::partitioned);
    if ((secure && scheme_ != http_scheme::https) || (!secure && (parsed->same_site_none() || partitioned)) || !cookie_domain_matches(host_, parsed->domain())) {
        return false;
    }
    auto path = parsed->path();
    if (path.empty()) {
        if (receipt.default_path_.empty()) {
            receipt.default_path_ = default_cookie_path(receipt.request_target_);
        }
        path = receipt.default_path_;
    }
    if (!satisfies_cookie_name_prefix(*parsed, path)) {
        return false;
    }

    const auto now = receipt.now_;
    const auto domain_bytes = parsed->domain().size();
    // RFC 10025 §5.7: host-only is part of the key. Explicit IPv6
    // spellings may have unequal lengths but already matched this origin.
    const auto same_domain = [this, domain_bytes](std::size_t stored) noexcept {
        return stored == domain_bytes || (ipv6_host_ && stored != 0 && domain_bytes != 0);
    };
    const auto parsed_name = parsed->name();
    const auto path_size = path.size();
    const auto end = cookies_.end();
    auto current = first_path_at_most(path_size);
    auto match = end;
    auto insertion = end;
    for (; current != end && current->path_.size() == path_size; ++current) {
        if (current->configured_) {
            continue;
        }
        if (current->partitioned_ == partitioned && current->name_.size() == parsed_name.size() && same_domain(current->domain_bytes_) && current->name_ == parsed_name && current->path_ == path) {
            match = current;
            break;
        }
        if (insertion == end && now < current->receipt_.first) {
            insertion = current;
        }
    }
    const auto replaced_bytes = match == end ? 0 : match->storage_bytes();
    const auto expires = cookie_expiry(*parsed, now);
    // A saturated future deadline can already be due at the clock maximum.
    if (expires && *expires <= now) {
        if (match != end) {
            cookie_bytes_ -= replaced_bytes;
            cookies_.erase(match);
            if (cookies_.empty()) {
                next_expiry_check_.reset();
            }
        }
        return true;
    }
    const auto replacement_bytes = entry_storage_bytes(parsed->name(), parsed->value(), path, domain_bytes);
    if ((match == end && cookies_.size() == max_cookies_) || replacement_bytes > max_cookie_bytes_ - (cookie_bytes_ - replaced_bytes)) {
        return false;
    }

    if (match == end) {
        if (next_receipt_ == (std::numeric_limits<std::size_t>::max)()) {
            detail::http_header_descriptor_storage<stored_cookie*, 256> received;
            received.reserve(cookies_.size());
            for (auto& cookie : cookies_) {
                if (!cookie.configured_) {
                    received.append(&cookie);
                }
            }
            auto order = received.mutable_view();
            std::ranges::sort(order, {}, &stored_cookie::receipt_);
            next_receipt_ = 0;
            for (auto* entry : order) {
                entry->receipt_.second = next_receipt_++;
            }
        }
        stored_cookie replacement{
            .name_ = std::string(parsed->name()),
            .value_ = std::string(parsed->value()),
            .path_ = std::string(path),
            .domain_bytes_ = domain_bytes,
            .expires_ = expires,
            .receipt_ = {now, next_receipt_},
            .last_access_ = now,
            .partitioned_ = partitioned,
            .configured_ = false,
        };
        const auto insertion_index = (insertion == end ? current : insertion) - cookies_.begin();
        reserve_cookie_slot();
        cookies_.emplace(cookies_.begin() + insertion_index, std::move(replacement));
        ++next_receipt_;
    } else {
        replace_cookie_value(match->value_, parsed->value());
        match->domain_bytes_ = domain_bytes;
        match->expires_ = expires;
        match->last_access_ = now;
    }
    if (expires && (!next_expiry_check_ || *expires < *next_expiry_check_)) {
        next_expiry_check_ = expires;
    }
    cookie_bytes_ = cookie_bytes_ - replaced_bytes + replacement_bytes;
    return true;
}

bool http_cookie_jar::apply_set_cookie(std::string_view request_target, std::string_view set_cookie_value, std::chrono::system_clock::time_point now) {
    const bool expires = next_expiry_check_ && now >= *next_expiry_check_;
    if (!resolve_request_target(request_target)) {
        if (expires) {
            discard_expired(now);
        }
        return false;
    }
    cookie_receipt receipt{request_target, now};
    if (!expires) {
        return receive_set_cookie(receipt, set_cookie_value);
    }
    std::optional<std::string> saved_field;
    std::optional<std::string> saved_target;
    if (borrows_cookie_text(set_cookie_value)) {
        set_cookie_value = saved_field.emplace(set_cookie_value);
    }
    if (borrows_cookie_text(request_target)) {
        receipt.request_target_ = saved_target.emplace(request_target);
    }
    discard_expired(now);
    return receive_set_cookie(receipt, set_cookie_value);
}

void http_cookie_jar::apply_response_cookies(std::string_view request_target, const http_header_range_view& headers, std::chrono::system_clock::time_point now) {
    const auto is_set_cookie = [](http_header_view field) noexcept {
        return http_ascii_equals_ignore_case(field.name(), "set-cookie");
    };
    const auto first = std::ranges::find_if(headers, is_set_cookie);
    const auto end = headers.end();
    auto rest = first;
    if (first != end) {
        rest = std::ranges::find_if(++rest, end, is_set_cookie);
        if (rest == end) {
            (void)apply_set_cookie(request_target, (*first).value(), now);
            return;
        }
    }
    const bool expires = next_expiry_check_ && now >= *next_expiry_check_;
    if (first == end || !resolve_request_target(request_target)) {
        if (expires) {
            discard_expired(now);
        }
        return;
    }
    auto first_value = (*first).value();

    // An earlier update may invalidate later field names as well as values.
    // Reject disjoint address ranges before looking for individual aliases.
    cookie_receipt receipt{request_target, now};
    std::optional<std::string> saved_target;
    std::optional<std::string> saved_first;
    struct saved_field final {
        std::size_t index_;
        std::string_view value_;
        std::string owned_;
    };
    std::vector<saved_field> saved;
    if (!cookies_.empty()) {
        const auto less = std::less<const char*>{};
        const auto* begin_text = cookies_.front().name_.data();
        const auto* end_text = begin_text;
        for (const auto& cookie : cookies_) {
            for (const auto text : {std::string_view(cookie.name_), std::string_view(cookie.value_)}) {
                begin_text = (std::min)(begin_text, text.data(), less);
                end_text = (std::max)(end_text, text.data() + text.size(), less);
            }
        }
        const auto borrowed = [&](std::string_view text) noexcept {
            return !text.empty() && !less(text.data(), begin_text) && !less(end_text, text.data()) && borrows_cookie_text(text);
        };
        if (borrowed(request_target)) {
            receipt.request_target_ = saved_target.emplace(request_target);
        }
        if (expires && borrowed(first_value)) {
            first_value = saved_first.emplace(first_value);
        }
        std::size_t index = 0;
        for (auto it = rest; it != end; ++it, ++index) {
            const auto header = *it;
            const bool selected = is_set_cookie(header);
            if (selected && borrowed(header.value())) {
                saved.push_back({index, {}, std::string(header.value())});
            } else if (borrowed(header.name())) {
                saved.push_back({index, selected ? header.value() : std::string_view{}, {}});
            }
        }
    }
    if (expires) {
        discard_expired(now);
    }
    (void)receive_set_cookie(receipt, first_value);
    auto snapshot = saved.begin();
    std::size_t index = 0;
    for (; rest != end; ++rest, ++index) {
        std::string_view value;
        if (snapshot != saved.end() && snapshot->index_ == index) {
            const auto& field = *snapshot++;
            value = field.owned_.empty() ? field.value_ : std::string_view(field.owned_);
        } else {
            const auto header = *rest;
            if (!is_set_cookie(header)) {
                continue;
            }
            value = header.value();
        }
        if (!value.empty()) {
            (void)receive_set_cookie(receipt, value);
        }
    }
}

std::string http_cookie_jar::format_cookie_header(std::string_view request_target, bool include_received, std::chrono::system_clock::time_point now) {
    // Expiration compacts the jar before the first visit. The selected entries
    // stay put until emission, so only their addresses need staging.
    detail::http_header_descriptor_storage<const stored_cookie*, 256> matched;
    std::size_t total_bytes = 0;
    visit_matching_entries(request_target, include_received, now, [&matched, &total_bytes](const stored_cookie& cookie) {
        const std::size_t separator_bytes = matched.size() == 0 ? 0 : 2;
        const auto remaining = std::string{}.max_size() - total_bytes;
        const auto pair_bytes = cookie_request_pair_size(cookie.name_, cookie.value_);
        if (remaining < separator_bytes || pair_bytes > remaining - separator_bytes) {
            throw std::length_error("cookie request header length is not representable");
        }
        total_bytes += separator_bytes + pair_bytes;
        matched.append(&cookie);
    });
    std::string output(total_bytes, '\0');
    detail::http_raw_wire_sink sink(output.data());
    for (const auto* cookie : matched.view()) {
        if (sink.position() != output.data()) {
            sink.append("; ");
        }
        if (!cookie->name_.empty()) {
            sink.append(cookie->name_);
            sink.append('=');
        }
        sink.append(cookie->value_);
    }
    detail::check_http_wire_end(sink.position(), output.data() + total_bytes);
    return output;
}

}  // namespace ruvia
