#pragma once

#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>

#include "ruvia/asio_bridge.h"
#include "ruvia/asio_ip_endpoint.h"
#include "ruvia/capability_scope.h"
#include "ruvia/http_authority.h"
#include "ruvia/ip_address.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

namespace detail {

[[nodiscard]] constexpr bool is_ascii_dns_alnum(unsigned char byte) noexcept {
    return (byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
}

[[nodiscard]] constexpr bool is_ascii_dns_digit(unsigned char byte) noexcept {
    return byte >= '0' && byte <= '9';
}

}  // namespace detail

// Validates an ASCII transport hostname with an optional trailing root dot.
// Rejects four-numeric-label forms lexically (IPv4 literals are not DNS names).
[[nodiscard]] constexpr bool is_valid_dns_host(std::string_view host) noexcept {
    if (host.ends_with('.')) {
        host.remove_suffix(1);
    }
    if (host.empty() || host.ends_with('.') || host.size() > 253) {
        return false;
    }

    std::size_t labels = 0;
    bool saw_dot = false;
    bool all_labels_numeric = true;
    std::size_t label_start = 0;
    while (label_start < host.size()) {
        const auto label_end = host.find('.', label_start);
        const auto end = label_end == std::string_view::npos ? host.size() : label_end;
        const auto label_length = end - label_start;
        if (label_length == 0 || label_length > 63) {
            return false;
        }
        const auto first = static_cast<unsigned char>(host[label_start]);
        const auto last = static_cast<unsigned char>(host[end - 1]);
        if (!detail::is_ascii_dns_alnum(first) || !detail::is_ascii_dns_alnum(last)) {
            return false;
        }

        bool label_numeric = true;
        for (std::size_t i = label_start; i < end; ++i) {
            const auto byte = static_cast<unsigned char>(host[i]);
            if (!detail::is_ascii_dns_alnum(byte) && byte != '-') {
                return false;
            }
            label_numeric = label_numeric && detail::is_ascii_dns_digit(byte);
        }
        all_labels_numeric = all_labels_numeric && label_numeric;
        ++labels;
        if (label_end == std::string_view::npos) {
            break;
        }
        saw_dot = true;
        label_start = end + 1;
    }
    return !(saw_dot && labels == 4 && all_labels_numeric);
}

[[nodiscard]] inline bool is_client_ip_address(std::string_view host) noexcept {
    return is_valid_http_ipv4_literal(host) || is_valid_http_ipv6_literal(host);
}

[[nodiscard]] bool client_host_needs_lookup(std::string_view host);
void require_client_host_lookup(std::string_view host, const worker_ref& worker);

inline void validate_client_origin_host(std::string_view host, const char* empty_message, const char* invalid_message) {
    if (host.empty()) {
        throw std::invalid_argument(empty_message);
    }
    std::size_t colon_count = 0;
    for (const auto ch : host) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20 || byte == 0x7F || byte == '/' || byte == '\\' || byte == '[' || byte == ']') {
            throw std::invalid_argument(invalid_message);
        }
        colon_count += byte == ':' ? 1 : 0;
    }
    if (colon_count == 1) {
        throw std::invalid_argument(invalid_message);
    }
    if (!is_client_ip_address(host) && !is_valid_dns_host(host)) {
        throw std::invalid_argument(invalid_message);
    }
}

enum class dns_address_family : std::uint8_t {
    unspec,
    ipv4,
    ipv6,
};

enum class dns_family_preference : std::uint8_t {
    system,
    ipv6_first,
    ipv4_first,
};

enum class dns_resolve_mode : std::uint8_t {
    cached,
    refresh,
    bypass_cache,
};

struct dns_cache_config final {
    bool enabled_{true};
    std::size_t max_entries_{256};
    std::chrono::seconds positive_ttl_{std::chrono::seconds(60)};
    std::chrono::seconds negative_ttl_{std::chrono::seconds(5)};
};

struct dns_resolver_config final {
    dns_address_family family_{dns_address_family::unspec};
    dns_family_preference preference_{dns_family_preference::system};
    dns_cache_config cache_{};
};

struct dns_resolve_options final {
    std::optional<dns_address_family> family_{};
    std::optional<dns_family_preference> preference_{};
    dns_resolve_mode mode_{dns_resolve_mode::cached};
};

struct dns_resolve_result final {
    asio::ip::tcp::resolver::results_type addresses_{};
    // Numeric IP literals resolve inline without allocating a resolver list.
    std::optional<asio::ip::tcp::endpoint> literal_{};
    std::error_code error_{};
};

using dns_resolve_operation = std::variant<dns_resolve_result, task<dns_resolve_result>>;

// Offloads blocking system `getaddrinfo` queries onto the worker's bounded
// blocking pool with worker-local singleflight coalescing and bounded
// positive/negative TTL caching, while resolving numeric IP literals and fresh
// cache hits synchronously without pool submission. Cancellation or shutdown
// wakes the caller immediately and drops the late result safely.
class dns_resolver final {
public:
    explicit dns_resolver(worker_ref worker, dns_resolver_config config = {});
    ~dns_resolver();
    dns_resolver(const dns_resolver&) = delete;
    dns_resolver& operator=(const dns_resolver&) = delete;
    dns_resolver(dns_resolver&& other) noexcept;
    dns_resolver& operator=(dns_resolver&& other) noexcept;

    template <typename host_type>
        requires(std::constructible_from<std::string_view, const std::remove_reference_t<host_type>&> && std::constructible_from<std::string, host_type&&>)
    [[nodiscard]] dns_resolve_operation resolve(host_type&& host, port_number port, const operation_deadline& timeout, stop_token stop = {}) & RUVIA_LIFETIMEBOUND {
        return resolve(std::forward<host_type>(host), port, timeout, dns_resolve_options{}, std::move(stop));
    }
    template <typename host_type>
        requires(std::constructible_from<std::string_view, const std::remove_reference_t<host_type>&> && std::constructible_from<std::string, host_type&&>)
    [[nodiscard]] dns_resolve_operation resolve(host_type&& host, port_number port, const operation_deadline& timeout, dns_resolve_options resolve_options, stop_token stop = {}) & RUVIA_LIFETIMEBOUND {
        return resolve_impl(std::forward<host_type>(host), port, timeout, resolve_options, std::move(stop), false);
    }
    template <typename host_type>
    dns_resolve_operation resolve(host_type&&, port_number, const operation_deadline&, stop_token = {}) && = delete;
    template <typename host_type>
    dns_resolve_operation resolve(host_type&&, port_number, const operation_deadline&, dns_resolve_options, stop_token = {}) && = delete;

    void invalidate_cache(std::string_view host, std::optional<port_number> port = std::nullopt, std::optional<dns_address_family> family = std::nullopt);
    void clear_cache();
    void cancel() noexcept;

private:
    friend class client_tcp_transport;

    template <typename host_type>
    [[nodiscard]] dns_resolve_operation resolve_impl(host_type&& host, port_number port, const operation_deadline& timeout, dns_resolve_options resolve_options, stop_token stop, bool retain_io) {
        require_valid_resolve_call(resolve_options);
        if (stop.stop_requested()) {
            return dns_resolve_result{.error_ = asio::error::operation_aborted};
        }
        if (timeout.expired()) {
            return dns_resolve_result{.error_ = asio::error::timed_out};
        }
        const auto family = resolve_options.family_.value_or(config_.family_);
        const auto preference = resolve_options.preference_.value_or(config_.preference_);
        const auto port_val = port.value();
        if (const auto address = try_parse_asio_ip_address(std::string_view(host))) {
            if ((family == dns_address_family::ipv4 && !address->is_v4()) || (family == dns_address_family::ipv6 && !address->is_v6())) {
                return dns_resolve_result{.error_ = asio::error::address_family_not_supported};
            }
            return dns_resolve_result{.literal_ = asio::ip::tcp::endpoint(*address, port_val)};
        }
        if (resolve_options.mode_ == dns_resolve_mode::cached && config_.cache_.enabled_) {
            if (auto cached = try_cached_resolve(std::string_view(host), port_val, family, preference)) {
                return std::move(*cached);
            }
        }
        return resolve_query(std::string(std::forward<host_type>(host)), port_val, family, preference, resolve_options.mode_, timeout, std::move(stop), retain_io);
    }

    struct query;
    struct query_state;
    void require_valid_resolve_call(const dns_resolve_options& resolve_options) const;
    [[nodiscard]] std::optional<dns_resolve_result> try_cached_resolve(std::string_view host, std::uint16_t port, dns_address_family family, dns_family_preference preference) const;
    [[nodiscard]] task<dns_resolve_result> resolve_query(std::string host, std::uint16_t port, dns_address_family family, dns_family_preference preference, dns_resolve_mode mode, operation_deadline timeout, stop_token stop, bool retain_io);

    worker_ref worker_;
    dns_resolver_config config_;
    std::unique_ptr<query_state> state_;
};

inline constexpr std::chrono::milliseconds happy_eyeballs_attempt_delay{250};

// Traverses RFC 6724 resolver order while alternating address families (RFC 8305 §4)
// and suppressing duplicates without heap allocation.
template <typename results_type>
class address_family_interleaver final {
public:
    using endpoint_type = std::remove_cvref_t<decltype(std::declval<const results_type&>().begin()->endpoint())>;

    explicit address_family_interleaver(const results_type& addresses RUVIA_LIFETIMEBOUND) :
        addresses_(addresses),
        first_(addresses.begin()),
        other_(addresses.begin()),
        first_is_v6_(!addresses.empty() && addresses.begin()->endpoint().address().is_v6()),
        pending_(advance()) {}
    address_family_interleaver(results_type&&) = delete;
    address_family_interleaver(const results_type&&) = delete;

    [[nodiscard]] bool has_next() const noexcept {
        return pending_.has_value();
    }

    [[nodiscard]] std::optional<endpoint_type> next() {
        auto result = std::move(pending_);
        if (result.has_value()) {
            pending_ = advance();
        }
        return result;
    }

private:
    [[nodiscard]] std::optional<endpoint_type> advance() {
        for (unsigned family = 0; family != 2; ++family) {
            auto& iterator = next_first_ ? first_ : other_;
            const bool is_v6 = next_first_ ? first_is_v6_ : !first_is_v6_;
            next_first_ = !next_first_;
            while (iterator != addresses_.end()) {
                const auto current = iterator++;
                const auto endpoint = current->endpoint();
                if (endpoint.address().is_v6() != is_v6) {
                    continue;
                }
                bool repeated = false;
                for (auto previous = addresses_.begin(); previous != current; ++previous) {
                    if (previous->endpoint() == endpoint) {
                        repeated = true;
                        break;
                    }
                }
                if (!repeated) {
                    return endpoint;
                }
            }
        }
        return std::nullopt;
    }

    const results_type& addresses_;
    decltype(std::declval<const results_type&>().begin()) first_;
    decltype(std::declval<const results_type&>().begin()) other_;
    bool first_is_v6_;
    bool next_first_{true};
    std::optional<endpoint_type> pending_;
};

struct happy_eyeballs_result final {
    std::optional<asio::ip::tcp::socket> socket_;
    std::error_code error_;
};

// RFC 8305 §§4–5: interleaves IPv6/IPv4 attempts, normally 250 ms apart.
// Fast failures shorten the delay, but attempts are at least 10 ms apart.
// Closes and joins losing attempts after the first success or on cancellation.
class happy_eyeballs_dialer final {
public:
    happy_eyeballs_dialer(const worker_ref& worker RUVIA_LIFETIMEBOUND, const asio::ip::tcp::socket::executor_type& executor, const asio::ip::tcp::resolver::results_type& addresses);
    happy_eyeballs_dialer(worker_ref&&, const asio::ip::tcp::socket::executor_type&, const asio::ip::tcp::resolver::results_type&) = delete;
    happy_eyeballs_dialer(const worker_ref&&, const asio::ip::tcp::socket::executor_type&, const asio::ip::tcp::resolver::results_type&) = delete;
    ~happy_eyeballs_dialer();
    happy_eyeballs_dialer(const happy_eyeballs_dialer&) = delete;
    happy_eyeballs_dialer& operator=(const happy_eyeballs_dialer&) = delete;

    [[nodiscard]] task<happy_eyeballs_result> connect() & RUVIA_LIFETIMEBOUND;
    task<happy_eyeballs_result> connect() && = delete;
    void cancel() noexcept;

private:
    struct attempt final {
        explicit attempt(asio::ip::tcp::endpoint endpoint) noexcept :
            endpoint_(std::move(endpoint)) {}
        attempt(const attempt&) = delete;
        attempt& operator=(const attempt&) = delete;
        attempt(attempt&&) noexcept = default;
        attempt& operator=(attempt&&) noexcept = default;

        asio::ip::tcp::endpoint endpoint_;
        std::optional<asio::ip::tcp::socket> socket_{};
        bool active_{false};
    };

    [[nodiscard]] task<happy_eyeballs_result> run_race();
    void on_connect(std::size_t index, const std::error_code& error) noexcept;
    void close_active() noexcept;

    const worker_ref& worker_;
    asio::ip::tcp::socket::executor_type executor_;
    worker_signal changed_;
    std::vector<attempt> attempts_;
    std::size_t next_{0};
    std::size_t active_{0};
    std::optional<std::size_t> winner_;
    std::exception_ptr failure_;
    std::error_code last_error_;
    bool launch_ready_{false};
    bool cancelled_{false};
    bool started_{false};
    worker_timer_registration delay_;
    capability_scope operations_;
};

}  // namespace ruvia
