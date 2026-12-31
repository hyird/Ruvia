#include "transport/dns/dns_resolver.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include <asio/error.hpp>
#include <asio/execution_context.hpp>
#include <asio/ip/tcp.hpp>
#include <tl/expected.hpp>

#include "capability/worker_capabilities.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/decimal_text.h"
#include "ruvia/dns.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {
namespace {

void validate_dns_family(dns_address_family family) {
    switch (family) {
        case dns_address_family::unspec:
        case dns_address_family::ipv4:
        case dns_address_family::ipv6:
            return;
    }
    throw std::invalid_argument("invalid DNS address family");
}

void validate_dns_preference(dns_family_preference preference) {
    switch (preference) {
        case dns_family_preference::system:
        case dns_family_preference::ipv6_first:
        case dns_family_preference::ipv4_first:
            return;
    }
    throw std::invalid_argument("invalid DNS family preference");
}

void validate_dns_mode(dns_resolve_mode mode) {
    switch (mode) {
        case dns_resolve_mode::cached:
        case dns_resolve_mode::refresh:
        case dns_resolve_mode::bypass_cache:
            return;
    }
    throw std::invalid_argument("invalid DNS resolve mode");
}

void validate_dns_resolver_config(const dns_resolver_config& config) {
    validate_dns_family(config.family_);
    validate_dns_preference(config.preference_);
    if (!config.cache_.enabled_) {
        return;
    }
    if (config.cache_.max_entries_ == 0) {
        throw std::invalid_argument("DNS cache max_entries must be greater than zero");
    }
    if (config.cache_.positive_ttl_.value() <= std::chrono::steady_clock::duration::zero()) {
        throw std::invalid_argument("DNS cache positive_ttl must be greater than zero");
    }
    if (config.cache_.negative_ttl_.value() <= std::chrono::steady_clock::duration::zero()) {
        throw std::invalid_argument("DNS cache negative_ttl must be greater than zero");
    }
}

[[nodiscard]] int to_native_family(dns_address_family family) noexcept {
    switch (family) {
        case dns_address_family::unspec:
            return AF_UNSPEC;
        case dns_address_family::ipv4:
            return AF_INET;
        case dns_address_family::ipv6:
            return AF_INET6;
    }
    return AF_UNSPEC;
}

[[nodiscard]] std::error_code translate_addrinfo_error(int error) noexcept {
    switch (error) {
        case 0:
            return {};
        case EAI_AGAIN:
            return asio::error::host_not_found_try_again;
        case EAI_BADFLAGS:
            return asio::error::invalid_argument;
        case EAI_FAIL:
            return asio::error::no_recovery;
        case EAI_FAMILY:
            return asio::error::address_family_not_supported;
        case EAI_MEMORY:
            return asio::error::no_memory;
        case EAI_NONAME:
#if defined(EAI_ADDRFAMILY)
        case EAI_ADDRFAMILY:
#endif
#if defined(EAI_NODATA) && (EAI_NODATA != EAI_NONAME)
        case EAI_NODATA:
#endif
#if defined(_WIN32) && (!defined(EAI_NODATA) || (WSANO_DATA != EAI_NODATA && WSANO_DATA != EAI_NONAME))
        case WSANO_DATA:
#endif
            return asio::error::host_not_found;
        case EAI_SERVICE:
            return asio::error::service_not_found;
        case EAI_SOCKTYPE:
            return asio::error::socket_type_not_supported;
#if !defined(_WIN32) && defined(EAI_OVERFLOW)
        case EAI_OVERFLOW:
            return std::make_error_code(std::errc::value_too_large);
#endif
#if !defined(_WIN32) && defined(EAI_SYSTEM)
        case EAI_SYSTEM:
            return errno != 0 ? std::error_code(errno, std::system_category()) : std::error_code(asio::error::no_recovery);
#endif
        default:
#if defined(_WIN32)
        {
            const int wsa_error = error != 0 ? error : ::WSAGetLastError();
            return wsa_error != 0 ? std::error_code(wsa_error, asio::error::get_system_category()) : std::error_code(asio::error::no_recovery);
        }
#else
            return asio::error::no_recovery;
#endif
    }
}

struct dns_lookup_key_view final {
    std::string_view host_;
    std::uint16_t port_{0};
    dns_address_family family_{dns_address_family::unspec};
    dns_family_preference preference_{dns_family_preference::system};
};

struct dns_lookup_key final {
    std::string host_;
    std::uint16_t port_{0};
    dns_address_family family_{dns_address_family::unspec};
    dns_family_preference preference_{dns_family_preference::system};

    [[nodiscard]] operator dns_lookup_key_view() const noexcept {
        return {host_, port_, family_, preference_};
    }
};

struct dns_lookup_key_hash final {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(dns_lookup_key_view key) const noexcept {
        std::size_t hash = 0;
        const auto mix = [&hash](std::size_t value) noexcept {
            hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
        };
        // A DNS name fits in one block. Hash longer resolver inputs in
        // bounded pieces too, without keeping scratch space across suspension.
        std::array<char, 256> folded;
        while (!key.host_.empty()) {
            const auto count = (std::min)(folded.size(), key.host_.size());
            for (std::size_t i = 0; i < count; ++i) {
                folded[i] = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(key.host_[i])));
            }
            mix(std::hash<std::string_view>{}({folded.data(), count}));
            key.host_.remove_prefix(count);
        }
        mix(key.port_);
        mix(static_cast<std::size_t>(key.family_));
        mix(static_cast<std::size_t>(key.preference_));
        return hash;
    }
};

struct dns_lookup_key_equal final {
    using is_transparent = void;

    [[nodiscard]] bool operator()(dns_lookup_key_view left, dns_lookup_key_view right) const noexcept {
        return left.port_ == right.port_ && left.family_ == right.family_ && left.preference_ == right.preference_ && http_ascii_equals_ignore_case(left.host_, right.host_);
    }
};

struct dns_lru_node final {
    dns_lru_node* prev_{nullptr};
    dns_lru_node* next_{nullptr};
    const dns_lookup_key* key_{nullptr};
};

// Numeric literals never enter the blocking pool, a flight or the cache.
struct dns_answer final {
    asio::ip::tcp::resolver::results_type addresses_{};
    std::error_code error_{};
};

[[nodiscard]] dns_resolve_result resolved_host(dns_answer answer) {
    return {.addresses_ = std::move(answer.addresses_), .error_ = answer.error_};
}

struct dns_cache_entry final {
    dns_answer result_;
    std::chrono::steady_clock::time_point inserted_at_;
    std::chrono::steady_clock::time_point expires_at_;
    dns_lru_node lru_{};
};

struct dns_flight_waiters final {
    stop_source done_signal_;
    std::optional<dns_answer> result_;
};

class dns_worker_cache_service final : public asio::execution_context::service {
public:
    // The registry borrows a nonmoving leader in its coroutine frame. Only
    // followers need to keep the answer alive after that frame has retired.
    class flight final {
        friend class dns_worker_cache_service;

    public:
        flight(dns_worker_cache_service& service, dns_lookup_key_view key, dns_resolve_mode mode) :
            service_(service),
            mode_(mode) {
            auto& flights = service_.flights_;
            auto it = flights.find(key);
            if (it != flights.end() && (mode != dns_resolve_mode::refresh || it->second->mode_ == dns_resolve_mode::refresh)) {
                auto& group = it->second->waiters_;
                if (!group) {
                    group = std::make_shared<dns_flight_waiters>();
                }
                waiters_ = group;
                return;
            }
            if (it == flights.end()) {
                it = flights.emplace(dns_lookup_key{std::string(key.host_), key.port_, key.family_, key.preference_}, this).first;
            } else {
                it->second->key_ = nullptr;
                it->second = this;
            }
            key_ = &it->first;
            leader_ = true;
        }

        flight(const flight&) = delete;
        flight& operator=(const flight&) = delete;

        ~flight() {
            if (key_) {
                service_.flights_.erase(*key_);
            }
            if (leader_ && waiters_) {
                waiters_->done_signal_.request_stop();
            }
        }

        [[nodiscard]] dns_flight_waiters* joined() & noexcept RUVIA_LIFETIMEBOUND {
            return leader_ ? nullptr : waiters_.get();
        }

        void settle(const dns_answer& result, const dns_cache_config& options) {
            if (waiters_) {
                waiters_->result_.emplace(result);
            }
            if (key_ && options.enabled_) {
                auto registration = service_.flights_.extract(*std::exchange(key_, nullptr));
                service_.store(std::move(registration.key()), result, options);
            }
        }

    private:
        dns_worker_cache_service& service_;
        // Losing the registry key revokes publication, not leadership:
        // superseded lookups must still deliver to their original waiters.
        const dns_lookup_key* key_{nullptr};
        std::shared_ptr<dns_flight_waiters> waiters_;
        dns_resolve_mode mode_;
        bool leader_{false};
    };

    static inline asio::execution_context::id id{};

    explicit dns_worker_cache_service(asio::execution_context& owner) :
        asio::execution_context::service(owner),
        alive_(std::make_shared<bool>(true)) {
        lru_head_.prev_ = &lru_head_;
        lru_head_.next_ = &lru_head_;
    }

    void shutdown() override {
        *alive_ = false;
        while (!flights_.empty()) {
            auto registration = flights_.extract(flights_.begin());
            auto& leader = *registration.mapped();
            leader.key_ = nullptr;
            if (leader.waiters_) {
                leader.waiters_->done_signal_.request_stop();
            }
        }
        clear();
    }

    [[nodiscard]] const std::shared_ptr<bool>& alive_token() const noexcept {
        return alive_;
    }

    [[nodiscard]] std::optional<dns_resolve_result> lookup(dns_lookup_key_view key, const dns_cache_config& options) {
        if (!*alive_) {
            return std::nullopt;
        }
        const auto it = entries_.find(key);
        if (it == entries_.end()) {
            return std::nullopt;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= it->second.expires_at_) {
            unlink_node(it->second.lru_);
            entries_.erase(it);
            return std::nullopt;
        }
        const auto ttl = it->second.result_.error_ ? options.negative_ttl_.value() : options.positive_ttl_.value();
        if (now >= deadline_after(it->second.inserted_at_, ttl)) {
            return std::nullopt;
        }
        move_to_front(it->second.lru_);
        return resolved_host(it->second.result_);
    }

    void store(dns_lookup_key&& key, const dns_answer& result, const dns_cache_config& options) {
        const auto ttl = result.error_ ? options.negative_ttl_.value() : options.positive_ttl_.value();
        const auto now = std::chrono::steady_clock::now();
        const auto expires_at = deadline_after(now, ttl);
        const auto [entry, inserted] = entries_.try_emplace(std::move(key), result, now, expires_at);
        earliest_expiry_ = (std::min)(earliest_expiry_, expires_at);
        auto& cached = entry->second;
        if (!inserted) {
            cached.result_ = result;
            cached.inserted_at_ = now;
            cached.expires_at_ = expires_at;
            move_to_front(cached.lru_);
            return;
        }
        cached.lru_.key_ = &entry->first;
        link_front(cached.lru_);
        max_entries_ = (std::max)(max_entries_, options.max_entries_);
        if (entries_.size() > max_entries_ && now >= earliest_expiry_) {
            purge_expired(now);
        }
        while (entries_.size() > max_entries_) {
            auto* oldest = lru_head_.prev_;
            unlink_node(*oldest);
            entries_.erase(*oldest->key_);
        }
    }

    void invalidate(std::string_view host, std::optional<port_number> port, std::optional<dns_address_family> family) {
        if (!*alive_) {
            return;
        }
        const auto matches = [&](const dns_lookup_key& key) noexcept {
            return (!port || key.port_ == port->value()) && (!family || key.family_ == *family) && http_ascii_equals_ignore_case(key.host_, host);
        };
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (matches(it->first)) {
                unlink_node(it->second.lru_);
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        // Existing callers keep their flight, but it may no longer accept
        // new callers or publish a result under the invalidated key.
        std::erase_if(flights_, [&](const auto& entry) {
            if (!matches(entry.first)) {
                return false;
            }
            entry.second->key_ = nullptr;
            return true;
        });
    }

    void clear() noexcept {
        entries_.clear();
        earliest_expiry_ = (std::chrono::steady_clock::time_point::max)();
        for (const auto& entry : flights_) {
            entry.second->key_ = nullptr;
        }
        flights_.clear();
        lru_head_.prev_ = &lru_head_;
        lru_head_.next_ = &lru_head_;
    }

private:
    void link_front(dns_lru_node& node) noexcept {
        node.next_ = lru_head_.next_;
        node.prev_ = &lru_head_;
        lru_head_.next_->prev_ = &node;
        lru_head_.next_ = &node;
    }

    static void unlink_node(dns_lru_node& node) noexcept {
        node.prev_->next_ = node.next_;
        node.next_->prev_ = node.prev_;
        node.prev_ = nullptr;
        node.next_ = nullptr;
    }

    void move_to_front(dns_lru_node& node) noexcept {
        if (lru_head_.next_ != &node) {
            unlink_node(node);
            link_front(node);
        }
    }

    void purge_expired(std::chrono::steady_clock::time_point now) noexcept {
        earliest_expiry_ = (std::chrono::steady_clock::time_point::max)();
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (now >= it->second.expires_at_) {
                unlink_node(it->second.lru_);
                it = entries_.erase(it);
            } else {
                earliest_expiry_ = (std::min)(earliest_expiry_, it->second.expires_at_);
                ++it;
            }
        }
    }

    std::shared_ptr<bool> alive_;
    dns_lru_node lru_head_{};
    std::size_t max_entries_{0};
    // A lower bound: erasing or refreshing the earliest entry can cause an
    // early sweep under pressure, never eviction ahead of an expired entry.
    std::chrono::steady_clock::time_point earliest_expiry_{(std::chrono::steady_clock::time_point::max)()};
    std::unordered_map<dns_lookup_key, dns_cache_entry, dns_lookup_key_hash, dns_lookup_key_equal> entries_;
    std::unordered_map<dns_lookup_key, flight*, dns_lookup_key_hash, dns_lookup_key_equal> flights_;
};

}  // namespace

struct dns_resolver::query final {
    std::string host_;
    std::uint16_t port_;
    dns_address_family family_{dns_address_family::unspec};
    dns_family_preference preference_{dns_family_preference::system};

    [[nodiscard]] dns_answer operator()() const {
        if (host_.empty() || host_.find('\0') != std::string::npos) {
            return {.error_ = asio::error::invalid_argument};
        }
        std::array<char, max_decimal_size + 1> digits;
        const auto service = format_decimal(std::span<char, max_decimal_size>(digits.data(), max_decimal_size), port_);
        digits[service.size()] = '\0';

        addrinfo hints{};
        hints.ai_family = to_native_family(family_);
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;
        hints.ai_flags = AI_NUMERICSERV;

#if defined(_WIN32)
        WSASetLastError(0);
#else
        errno = 0;
#endif
        addrinfo* raw = nullptr;
        const int rc = ::getaddrinfo(host_.c_str(), digits.data(), &hints, &raw);
        if (rc != 0) {
            return {.error_ = translate_addrinfo_error(rc)};
        }
        const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> owned(raw, &::freeaddrinfo);

        std::vector<asio::ip::tcp::endpoint> endpoints;
        for (const addrinfo* entry = owned.get(); entry != nullptr; entry = entry->ai_next) {
            if (entry->ai_addr == nullptr) {
                continue;
            }
            if (entry->ai_family == AF_INET && entry->ai_addrlen >= sizeof(sockaddr_in)) {
                sockaddr_in addr4{};
                std::memcpy(&addr4, entry->ai_addr, sizeof(addr4));
                asio::ip::address_v4::bytes_type bytes{};
                std::memcpy(bytes.data(), &addr4.sin_addr, bytes.size());
                asio::ip::tcp::endpoint ep(asio::ip::make_address_v4(bytes), port_);
                if (std::ranges::find(endpoints, ep) == endpoints.end()) {
                    endpoints.push_back(std::move(ep));
                }
            } else if (entry->ai_family == AF_INET6 && entry->ai_addrlen >= sizeof(sockaddr_in6)) {
                sockaddr_in6 addr6{};
                std::memcpy(&addr6, entry->ai_addr, sizeof(addr6));
                asio::ip::address_v6::bytes_type bytes{};
                std::memcpy(bytes.data(), &addr6.sin6_addr, bytes.size());
                asio::ip::tcp::endpoint ep(asio::ip::make_address_v6(bytes, static_cast<asio::ip::scope_id_type>(addr6.sin6_scope_id)), port_);
                if (std::ranges::find(endpoints, ep) == endpoints.end()) {
                    endpoints.push_back(std::move(ep));
                }
            }
        }
        if (endpoints.empty()) {
            return {.error_ = asio::error::host_not_found};
        }
        if (preference_ == dns_family_preference::ipv6_first) {
            std::ranges::stable_partition(endpoints, [](const auto& ep) noexcept {
                return ep.address().is_v6();
            });
        } else if (preference_ == dns_family_preference::ipv4_first) {
            std::ranges::stable_partition(endpoints, [](const auto& ep) noexcept {
                return ep.address().is_v4();
            });
        }
        return {.addresses_ = asio::ip::tcp::resolver::results_type::create(endpoints.begin(), endpoints.end(), host_, std::string(service))};
    }
};

struct dns_resolver::query_state final {
    explicit query_state(worker_ref worker) :
        worker_(std::move(worker)),
        operations_(worker_) {}
    [[nodiscard]] task<dns_resolve_result> resolve(std::string host, std::uint16_t port, dns_address_family family, dns_family_preference preference, dns_resolve_mode mode, dns_cache_config cache_options, operation_deadline timeout, stop_token stop, bool retain_io);
    worker_ref worker_;
    std::optional<stop_source> stop_;
    capability_scope operations_;
};

dns_resolver::dns_resolver(worker_ref worker, dns_resolver_config config) :
    worker_(std::move(worker)),
    config_(config) {
    if (!worker_.valid()) {
        throw std::invalid_argument("DNS resolver requires a valid worker");
    }
    validate_dns_resolver_config(config_);
}

dns_resolver::~dns_resolver() = default;

dns_resolver::dns_resolver(dns_resolver&& other) noexcept :
    worker_(std::exchange(other.worker_, worker_ref{})),
    config_(other.config_) {
    if (other.state_ && other.state_->stop_) {
        std::terminate();
    }
    state_ = std::move(other.state_);
}

dns_resolver& dns_resolver::operator=(dns_resolver&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    if ((state_ && state_->stop_) || (other.state_ && other.state_->stop_)) {
        std::terminate();
    }
    worker_ = std::exchange(other.worker_, worker_ref{});
    config_ = other.config_;
    state_ = std::move(other.state_);
    return *this;
}

void dns_resolver::require_valid_resolve_call(const dns_resolve_options& resolve_options) const {
    if (!worker_.valid()) {
        throw std::logic_error("DNS resolver was moved from");
    }
    if (resolve_options.family_.has_value()) {
        validate_dns_family(*resolve_options.family_);
    }
    if (resolve_options.preference_.has_value()) {
        validate_dns_preference(*resolve_options.preference_);
    }
    validate_dns_mode(resolve_options.mode_);
}

std::optional<dns_resolve_result> dns_resolver::try_cached_resolve(std::string_view host, std::uint16_t port, dns_address_family family, dns_family_preference preference) const {
    if (!worker_.valid() || !worker_.is_current()) {
        return std::nullopt;
    }
    auto& service = asio::use_service<dns_worker_cache_service>(asio_executor(worker_).context());
    return service.lookup({host, port, family, preference}, config_.cache_);
}

void dns_resolver::invalidate_cache(std::string_view host, std::optional<port_number> port, std::optional<dns_address_family> family) {
    if (!worker_.valid()) {
        throw std::logic_error("DNS resolver was moved from");
    }
    if (family.has_value()) {
        validate_dns_family(*family);
    }
    if (!worker_.is_current()) {
        throw std::logic_error("DNS resolver cache operations must run on its bound worker");
    }
    auto& service = asio::use_service<dns_worker_cache_service>(asio_executor(worker_).context());
    service.invalidate(host, port, family);
}

void dns_resolver::clear_cache() {
    if (!worker_.valid()) {
        throw std::logic_error("DNS resolver was moved from");
    }
    if (!worker_.is_current()) {
        throw std::logic_error("DNS resolver cache operations must run on its bound worker");
    }
    auto& service = asio::use_service<dns_worker_cache_service>(asio_executor(worker_).context());
    service.clear();
}

namespace {

[[nodiscard]] dns_resolve_result finish_dns_offload(blocking_result<dns_answer>&& result) {
    switch (result.status()) {
        case blocking_status::completed:
        case blocking_status::failed:
            return resolved_host(std::move(result).take_value());
        case blocking_status::timed_out:
            return {.error_ = asio::error::timed_out};
        case blocking_status::queue_full:
            return {.error_ = asio::error::no_buffer_space};
        default:
            return {.error_ = asio::error::operation_aborted};
    }
}

}  // namespace

task<dns_resolve_result> dns_resolver::resolve_query(std::string host, std::uint16_t port, dns_address_family family, dns_family_preference preference, dns_resolve_mode mode, operation_deadline timeout, stop_token stop, bool retain_io) {
    // Only a hostname needs address-stable cancellation and cold task state.
    if (!state_) {
        state_ = std::make_unique<query_state>(worker_);
    }
    return state_->operations_.attach(state_->resolve(std::move(host), port, family, preference, mode, config_.cache_, timeout, std::move(stop), retain_io));
}

task<dns_resolve_result> dns_resolver::query_state::resolve(std::string host, std::uint16_t port, dns_address_family family, dns_family_preference preference, dns_resolve_mode mode, dns_cache_config cache_options, operation_deadline timeout, stop_token stop, bool retain_io) {
    if (!worker_.is_current()) {
        throw std::logic_error("DNS resolver must be awaited on its bound worker");
    }
    if (stop_) {
        throw std::logic_error("host resolver already has a pending query");
    }
    stop_.emplace();
    struct reset_stop final {
        std::optional<stop_source>& stop_;
        ~reset_stop() {
            stop_.reset();
        }
    } guard{stop_};

    if (stop.stop_requested()) {
        co_return dns_resolve_result{.error_ = asio::error::operation_aborted};
    }
    if (timeout.expired()) {
        co_return dns_resolve_result{.error_ = asio::error::timed_out};
    }

    auto& context = asio_executor(worker_).context();
    if (mode == dns_resolve_mode::bypass_cache) {
        const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = stop}, stop_->token());
        if (retain_io && !worker_.accepting()) {
            const auto retained_io = detail::active_retained_io_token(context, worker_);
            co_return finish_dns_offload(co_await detail::run_blocking_impl(worker_, query{std::move(host), port, family, preference}, linked.options(), retained_io));
        }
        co_return finish_dns_offload(co_await run_blocking(worker_, query{std::move(host), port, family, preference}, linked.options()));
    }

    auto& service = asio::use_service<dns_worker_cache_service>(context);
    const auto alive = service.alive_token();
    for (;;) {
        if (stop.stop_requested() || stop_->stop_requested() || !*alive) {
            co_return dns_resolve_result{.error_ = asio::error::operation_aborted};
        }
        if (timeout.expired()) {
            co_return dns_resolve_result{.error_ = asio::error::timed_out};
        }
        // A cold lookup may have become a cache hit while waiting to start,
        // or while another leader was retiring without a result.
        const dns_lookup_key_view key{host, port, family, preference};
        if (mode == dns_resolve_mode::cached && cache_options.enabled_) {
            if (auto cached = service.lookup(key, cache_options)) {
                co_return std::move(*cached);
            }
        }
        if (retain_io && !worker_.accepting()) {
            // Normal flights and their follower timers stop at admission
            // close. A retained reconnect has its own finite I/O deadline.
            const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = stop}, stop_->token());
            const auto retained_io = detail::active_retained_io_token(context, worker_);
            co_return finish_dns_offload(co_await detail::run_blocking_impl(worker_, query{std::move(host), port, family, preference}, linked.options(), retained_io));
        }
        dns_worker_cache_service::flight flight(service, key, mode);
        auto* const joined = flight.joined();
        if (!joined) {
            const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = stop}, stop_->token());
            // Only retained I/O can resubmit after ordinary admission closes.
            auto result = co_await run_blocking(worker_, query{retain_io ? host : std::move(host), port, family, preference}, linked.options());
            if (result.status() == blocking_status::worker_stopping && retain_io && !worker_.accepting()) {
                continue;
            }
            if (result.completed()) {
                flight.settle(result.value(), cache_options);
            }
            co_return finish_dns_offload(std::move(result));
        }
        sleep_status woken{};
        {
            const stop_group wake{stop, stop_->token(), joined->done_signal_.token()};
            woken = co_await sleep_until(worker_, timeout.deadline().value_or((std::chrono::steady_clock::time_point::max)()), wake.token());
        }
        if (stop.stop_requested() || stop_->stop_requested()) {
            co_return dns_resolve_result{.error_ = asio::error::operation_aborted};
        }
        if (timeout.expired()) {
            co_return dns_resolve_result{.error_ = asio::error::timed_out};
        }
        if (joined->result_) {
            co_return resolved_host(*joined->result_);
        }
        if (woken == sleep_status::worker_stopping && (!retain_io || worker_.accepting()) && !joined->done_signal_.stop_requested()) {
            co_return dns_resolve_result{.error_ = asio::error::operation_aborted};
        }
    }
}

void dns_resolver::cancel() noexcept {
    if (state_ && state_->stop_) {
        state_->stop_->request_stop();
    }
}

bool client_host_needs_lookup(std::string_view host) {
    if (try_parse_asio_ip_address(host)) {
        return false;
    }
    if (!is_valid_dns_host(host)) {
        throw std::invalid_argument("invalid DNS host");
    }
    return true;
}

void require_client_host_lookup(std::string_view host, const worker_ref& worker) {
    if (client_host_needs_lookup(host) && worker.blocking_pool() == nullptr) {
        throw std::invalid_argument("a DNS host requires an event loop with a blocking pool");
    }
}

namespace {

[[nodiscard]] task<tl::expected<std::vector<ip_address>, std::error_code>> resolve_dns_standalone(worker_ref worker, std::string host, operation_options options) {
    if (!worker.is_current()) {
        throw std::logic_error("DNS resolution must run on its bound worker");
    }
    const auto& stop = options.stop_token_;
    const operation_deadline timeout(options.timeout_);
    if (stop.stop_requested()) {
        co_return tl::unexpected(std::make_error_code(std::errc::operation_canceled));
    }
    if (timeout.expired()) {
        co_return tl::unexpected(std::make_error_code(std::errc::timed_out));
    }
    dns_resolver resolver(worker);
    auto pending = resolver.resolve(std::move(host), port_number(80), timeout, stop);
    dns_resolve_result result;
    if (auto* immediate = std::get_if<dns_resolve_result>(&pending)) {
        result = std::move(*immediate);
    } else {
        result = co_await std::move(std::get<task<dns_resolve_result>>(pending));
    }
    if (stop.stop_requested() || result.error_ == asio::error::operation_aborted) {
        co_return tl::unexpected(std::make_error_code(std::errc::operation_canceled));
    }
    if (timeout.expired() || result.error_ == asio::error::timed_out) {
        co_return tl::unexpected(std::make_error_code(std::errc::timed_out));
    }
    if (result.error_ == asio::error::no_buffer_space) {
        co_return tl::unexpected(std::make_error_code(std::errc::no_buffer_space));
    }
    if (result.error_) {
        co_return tl::unexpected(result.error_);
    }
    if (!result.literal_ && result.addresses_.empty()) {
        co_return tl::unexpected(asio::error::host_not_found);
    }
    std::vector<ip_address> addresses;
    const auto append_endpoint = [&](const asio::ip::tcp::endpoint& endpoint) {
        addresses.push_back(to_ip_address(endpoint.address()).normalized_ipv4());
    };
    if (result.literal_) {
        append_endpoint(*result.literal_);
    } else {
        addresses.reserve(result.addresses_.size());
        for (const auto& entry : result.addresses_) {
            append_endpoint(entry.endpoint());
        }
    }
    std::ranges::sort(addresses);
    const auto unique_range = std::ranges::unique(addresses);
    addresses.erase(unique_range.begin(), unique_range.end());
    co_return addresses;
}

}  // namespace

task<tl::expected<std::vector<ip_address>, std::error_code>> resolve_dns(const worker_ref& worker, std::string_view host, operation_options options) {
    if (!worker.valid()) {
        throw std::invalid_argument("DNS resolution requires a valid worker handle");
    }
    require_client_host_lookup(host, worker);
    return resolve_dns_standalone(worker, std::string(host), std::move(options));
}

}  // namespace ruvia
