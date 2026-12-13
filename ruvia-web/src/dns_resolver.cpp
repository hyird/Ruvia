#include "ruvia/dns_resolver.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <list>
#include <memory>
#include <optional>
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

#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/decimal_text.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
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
    if (config.cache_.positive_ttl_ <= std::chrono::seconds::zero()) {
        throw std::invalid_argument("DNS cache positive_ttl must be greater than zero");
    }
    if (config.cache_.negative_ttl_ <= std::chrono::seconds::zero()) {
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

[[nodiscard]] std::string canonicalize_dns_host(std::string_view host) {
    std::string out;
    out.reserve(host.size());
    for (const char ch : host) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte >= 'A' && byte <= 'Z') {
            out.push_back(static_cast<char>(byte + ('a' - 'A')));
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

struct dns_lookup_key final {
    std::string host_;
    std::uint16_t port_{0};
    dns_address_family family_{dns_address_family::unspec};
    dns_family_preference preference_{dns_family_preference::system};

    [[nodiscard]] friend bool operator==(const dns_lookup_key&, const dns_lookup_key&) noexcept = default;
};

struct dns_lookup_key_hash final {
    [[nodiscard]] std::size_t operator()(const dns_lookup_key& key) const noexcept {
        std::size_t hash = std::hash<std::string_view>{}(key.host_);
        const auto mix = [&hash](std::size_t value) noexcept {
            hash ^= value + 0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
        };
        mix(key.port_);
        mix(static_cast<std::size_t>(key.family_));
        mix(static_cast<std::size_t>(key.preference_));
        return hash;
    }
};

struct dns_cache_entry final {
    dns_resolve_result result_;
    std::chrono::steady_clock::time_point inserted_at_;
    std::chrono::steady_clock::time_point expires_at_;
    std::list<const dns_lookup_key*>::iterator lru_it_;
};

struct dns_flight_state final {
    explicit dns_flight_state(dns_resolve_mode mode) noexcept :
        mode_(mode) {}

    dns_resolve_mode mode_;
    stop_source done_signal_;
    std::optional<dns_resolve_result> result_;
};

class dns_worker_cache_service final : public asio::execution_context::service {
public:
    static inline asio::execution_context::id id{};

    explicit dns_worker_cache_service(asio::execution_context& owner) :
        asio::execution_context::service(owner),
        alive_(std::make_shared<bool>(true)) {}

    void shutdown() override {
        *alive_ = false;
        for (auto& entry : flights_) {
            entry.second->done_signal_.request_stop();
        }
        clear();
    }

    [[nodiscard]] const std::shared_ptr<bool>& alive_token() const noexcept {
        return alive_;
    }

    [[nodiscard]] std::optional<dns_resolve_result> lookup(const dns_lookup_key& key, const dns_cache_config& options) {
        if (!*alive_) {
            return std::nullopt;
        }
        const auto it = entries_.find(key);
        if (it == entries_.end()) {
            return std::nullopt;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= it->second.expires_at_) {
            lru_.erase(it->second.lru_it_);
            entries_.erase(it);
            return std::nullopt;
        }
        const auto ttl = it->second.result_.error_ ? options.negative_ttl_ : options.positive_ttl_;
        if (now >= deadline_after(it->second.inserted_at_, ttl)) {
            return std::nullopt;
        }
        lru_.splice(lru_.begin(), lru_, it->second.lru_it_);
        return it->second.result_;
    }

    void store(const dns_lookup_key& key, const dns_resolve_result& result, const dns_cache_config& options) {
        const auto ttl = result.error_ ? options.negative_ttl_ : options.positive_ttl_;
        const auto now = std::chrono::steady_clock::now();
        const auto expires_at = deadline_after(now, ttl);
        if (const auto it = entries_.find(key); it != entries_.end()) {
            it->second.result_ = result;
            it->second.inserted_at_ = now;
            it->second.expires_at_ = expires_at;
            lru_.splice(lru_.begin(), lru_, it->second.lru_it_);
            return;
        }
        // Rehash preserves key addresses. Publish both indices before evicting
        // any live entry so an allocation failure leaves the old cache intact.
        const auto entry = entries_.emplace(key, dns_cache_entry{result, now, expires_at, {}}).first;
        try {
            lru_.push_front(&entry->first);
        } catch (...) {
            entries_.erase(entry);
            throw;
        }
        entry->second.lru_it_ = lru_.begin();
        if (entries_.size() > options.max_entries_) {
            purge_expired(now);
        }
        while (entries_.size() > options.max_entries_) {
            const auto* oldest = lru_.back();
            lru_.pop_back();
            entries_.erase(*oldest);
        }
    }

    void invalidate(std::string_view host, std::optional<port_number> port, std::optional<dns_address_family> family) {
        if (!*alive_) {
            return;
        }
        const auto canonical = canonicalize_dns_host(host);
        const auto matches = [&](const dns_lookup_key& key) noexcept {
            return key.host_ == canonical && (!port || key.port_ == port->value()) && (!family || key.family_ == *family);
        };
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (matches(it->first)) {
                lru_.erase(it->second.lru_it_);
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        // Existing callers keep their flight, but it may no longer accept
        // new callers or publish a result under the invalidated key.
        std::erase_if(flights_, [&](const auto& entry) {
            return matches(entry.first);
        });
    }

    void clear() noexcept {
        lru_.clear();
        entries_.clear();
        flights_.clear();
    }

    [[nodiscard]] std::pair<std::shared_ptr<dns_flight_state>, bool> acquire_or_join_flight(const dns_lookup_key& key, dns_resolve_mode mode) {
        const auto it = flights_.find(key);
        if (it != flights_.end() && (mode != dns_resolve_mode::refresh || it->second->mode_ == dns_resolve_mode::refresh)) {
            return {it->second, false};
        }
        // A refresh replaces an ordinary flight without cancelling its waiters.
        auto flight = std::make_shared<dns_flight_state>(mode);
        flights_.insert_or_assign(key, flight);
        return {std::move(flight), true};
    }

    bool retire_flight(const dns_lookup_key& key, const dns_flight_state& flight) noexcept {
        const auto it = flights_.find(key);
        if (it == flights_.end() || it->second.get() != &flight) {
            return false;
        }
        flights_.erase(it);
        return true;
    }

private:
    void purge_expired(std::chrono::steady_clock::time_point now) noexcept {
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (now >= it->second.expires_at_) {
                lru_.erase(it->second.lru_it_);
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
    }

    std::shared_ptr<bool> alive_;
    std::list<const dns_lookup_key*> lru_;
    std::unordered_map<dns_lookup_key, dns_cache_entry, dns_lookup_key_hash> entries_;
    std::unordered_map<dns_lookup_key, std::shared_ptr<dns_flight_state>, dns_lookup_key_hash> flights_;
};

// The leader's coroutine owns the key, the service lifetime flag and a flight
// reference until this guard has unlinked the flight and woken its followers.
class dns_flight_lead_guard final {
public:
    dns_flight_lead_guard(dns_worker_cache_service& service, const bool& alive, const dns_lookup_key& key, dns_flight_state& flight) noexcept :
        service_(service),
        alive_(alive),
        key_(key),
        flight_(flight) {}

    dns_flight_lead_guard(const dns_flight_lead_guard&) = delete;
    dns_flight_lead_guard& operator=(const dns_flight_lead_guard&) = delete;

    ~dns_flight_lead_guard() {
        if (alive_ && !flight_.result_) {
            service_.retire_flight(key_, flight_);
        }
        flight_.done_signal_.request_stop();
    }

    void settle(const dns_resolve_result& result, const dns_cache_config& options) {
        flight_.result_.emplace(result);
        if (alive_ && service_.retire_flight(key_, flight_) && options.enabled_) {
            service_.store(key_, result, options);
        }
    }

private:
    dns_worker_cache_service& service_;
    const bool& alive_;
    const dns_lookup_key& key_;
    dns_flight_state& flight_;
};

}  // namespace

struct dns_resolver::query final {
    std::string host_;
    std::uint16_t port_;
    dns_address_family family_{dns_address_family::unspec};
    dns_family_preference preference_{dns_family_preference::system};

    [[nodiscard]] dns_resolve_result operator()() const {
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
        dns_resolve_result result;
        result.addresses_ = asio::ip::tcp::resolver::results_type::create(endpoints.begin(), endpoints.end(), host_, std::string(service));
        return result;
    }
};

struct dns_resolver::query_state final {
    explicit query_state(worker_ref worker) :
        worker_(std::move(worker)),
        operations_(worker_) {}
    [[nodiscard]] task<dns_resolve_result> resolve(std::string host, std::uint16_t port, dns_address_family family, dns_family_preference preference, dns_resolve_mode mode, dns_cache_config cache_options, operation_deadline timeout, stop_token stop, bool retain_io);
    worker_ref worker_;
    std::optional<stop_source> stop_;
    operation_scope operations_;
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
    const dns_lookup_key key{canonicalize_dns_host(host), port, family, preference};
    return service.lookup(key, config_.cache_);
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

[[nodiscard]] dns_resolve_result finish_dns_offload(blocking_result<dns_resolve_result>&& result) {
    switch (result.status()) {
        case blocking_status::completed:
        case blocking_status::failed:
            return std::move(result).take_value();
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

    if (mode == dns_resolve_mode::bypass_cache) {
        const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = stop}, stop_->token());
        co_return finish_dns_offload(co_await run_blocking(worker_, query{std::move(host), port, family, preference}, linked.options()));
    }

    auto& service = asio::use_service<dns_worker_cache_service>(asio_executor(worker_).context());
    const auto alive = service.alive_token();
    const dns_lookup_key key{canonicalize_dns_host(host), port, family, preference};
    for (;;) {
        if (stop.stop_requested() || stop_->stop_requested() || !*alive) {
            co_return dns_resolve_result{.error_ = asio::error::operation_aborted};
        }
        if (timeout.expired()) {
            co_return dns_resolve_result{.error_ = asio::error::timed_out};
        }
        // A cold lookup may have become a cache hit while waiting to start,
        // or while another leader was retiring without a result.
        if (mode == dns_resolve_mode::cached && cache_options.enabled_) {
            if (auto cached = service.lookup(key, cache_options)) {
                co_return std::move(*cached);
            }
        }
        if (retain_io && !worker_.accepting()) {
            // Normal flights and their follower timers stop at admission
            // close. A retained reconnect has its own finite I/O deadline.
            const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = stop}, stop_->token());
            co_return finish_dns_offload(co_await detail::run_blocking_impl(worker_, query{std::move(host), port, family, preference}, linked.options(), detail::blocking_wait_mode::retained_io));
        }
        auto [flight, leading] = service.acquire_or_join_flight(key, mode);
        if (leading) {
            dns_flight_lead_guard lead_guard(service, *alive, key, *flight);
            const linked_operation_options linked({.timeout_ = timeout.timeout(), .stop_token_ = stop}, stop_->token());
            // Only retained I/O can resubmit after ordinary admission closes.
            auto result = co_await run_blocking(worker_, query{retain_io ? host : std::move(host), port, family, preference}, linked.options());
            if (result.status() == blocking_status::worker_stopping && retain_io && !worker_.accepting()) {
                continue;
            }
            if (result.completed()) {
                lead_guard.settle(result.value(), cache_options);
            }
            co_return finish_dns_offload(std::move(result));
        }
        sleep_status woken{};
        {
            const stop_group wake{stop, stop_->token(), flight->done_signal_.token()};
            woken = co_await sleep_until(worker_, timeout.deadline().value_or((std::chrono::steady_clock::time_point::max)()), wake.token());
        }
        if (stop.stop_requested() || stop_->stop_requested()) {
            co_return dns_resolve_result{.error_ = asio::error::operation_aborted};
        }
        if (timeout.expired()) {
            co_return dns_resolve_result{.error_ = asio::error::timed_out};
        }
        if (flight->result_) {
            co_return *flight->result_;
        }
        if (woken == sleep_status::worker_stopping && (!retain_io || worker_.accepting()) && !flight->done_signal_.stop_requested()) {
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

}  // namespace ruvia
