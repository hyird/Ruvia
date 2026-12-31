#include <algorithm>
#include <cstddef>
#include <ctime>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

#include "client/exchange/http_client_request_storage.h"
#include "client/pool/http_client_advertisement_inbox.h"
#include "client/pool/http_client_config_storage.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

class http_client_advertisement_memory final {
public:
    explicit http_client_advertisement_memory(const worker_ref& worker_value) :
        worker_(worker_value) {}

    void retain(std::size_t bytes_value) noexcept {
        require_current();
        if (references_ == (std::numeric_limits<std::size_t>::max)() || bytes_value > (std::numeric_limits<std::size_t>::max)() - retained_bytes_) {
            std::terminate();
        }
        ++references_;
        retained_bytes_ += bytes_value;
        active_ = true;
    }
    void release(std::size_t bytes_value) noexcept {
        if (bytes_value > retained_bytes_) {
            std::terminate();
        }
        retained_bytes_ -= bytes_value;
        release_reference();
    }
    void retire() noexcept {
        if (active_) {
            require_current();
        }
        release_reference();
    }
    [[nodiscard]] std::size_t retained_bytes() const noexcept {
        return retained_bytes_;
    }
    void require_current() const noexcept {
        if (!worker_.is_current()) {
            std::terminate();
        }
    }

private:
    void release_reference() noexcept {
        if (--references_ != 0) {
            return;
        }
        if (retained_bytes_ != 0) {
            std::terminate();
        }
        delete this;
    }
    worker_ref worker_;
    std::size_t references_{1};
    std::size_t retained_bytes_{};
    bool active_{};
};

struct http_client_advertisement_state final {
    http_client_advertisement_state(http_client_advertisement_memory& owner_value, std::size_t slot, http_protocol_version protocol, http_origin_advertisement&& origins, std::size_t bytes_value) :
        memory_(owner_value),
        slot_(slot),
        protocol_(protocol),
        bytes_(bytes_value),
        value_(std::in_place_type<http_origin_advertisement>, std::move(origins)) {
        memory_.retain(bytes_value);
    }
    http_client_advertisement_state(http_client_advertisement_memory& owner_value, std::size_t slot, const http_alternative_service_advertisement& service, std::size_t bytes_value) :
        memory_(owner_value),
        slot_(slot),
        protocol_(http_protocol_version::http2),
        bytes_(bytes_value),
        value_(std::in_place_type<http_alternative_service_advertisement>) {
        auto& retained = std::get<http_alternative_service_advertisement>(value_);
        retained.stream_id_ = service.stream_id_;
        retained.origin_.assign(service.origin_);
        retained.field_value_.assign(service.field_value_);
        memory_.retain(bytes_value);
    }
    http_client_advertisement_memory& memory_;
    std::size_t slot_;
    http_protocol_version protocol_;
    std::size_t bytes_;
    std::variant<http_origin_advertisement, http_alternative_service_advertisement> value_;
};

namespace {
void release_advertisement(http_client_advertisement_state* state_value) noexcept {
    std::unique_ptr<http_client_advertisement_state> state(state_value);
    if (!state) {
        return;
    }
    auto& memory = state->memory_;
    memory.require_current();
    const auto bytes_value = state->bytes_;
    state.reset();
    memory.release(bytes_value);
}
}  // namespace

void http_client_advertisement_queue::retire_memory::operator()(http_client_advertisement_memory* memory) const noexcept {
    memory->retire();
}

http_client_advertisement_queue::http_client_advertisement_queue(const worker_ref& worker_value, http_client_advertisement_config config) :
    worker_(worker_value),
    config_(config),
    pending_() {
    if (!worker_value.valid()) {
        throw std::invalid_argument("HTTP advertisement queue requires worker and positive bounds");
    }
    if (config.receive_origins_ || config.receive_alternative_services_) {
        memory_.reset(std::make_unique<http_client_advertisement_memory>(worker_value).release());
    }
}
http_client_advertisement_queue::~http_client_advertisement_queue() = default;
void http_client_advertisement_queue::require_current() const noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
}
bool http_client_advertisement_queue::admit(std::size_t bytes_value) noexcept {
    const auto max_retained = config_.max_retained_bytes_.value();
    if (memory_ == nullptr || pending_.size() >= config_.max_queued_advertisements_.value() || bytes_value > max_retained - (std::min)(max_retained, memory_->retained_bytes())) {
        ++dropped_;
        return false;
    }
    return true;
}
void http_client_advertisement_queue::retain(std::size_t slot, http_protocol_version protocol, http_origin_advertisement&& origins) {
    require_current();
    if (!config_.receive_origins_) {
        return;
    }
    const auto max_retained = config_.max_retained_bytes_.value();
    if (origins.origins_.size() > (max_retained / sizeof(std::string))) {
        ++dropped_;
        return;
    }
    auto bytes_value = sizeof(http_client_advertisement_state) + origins.origins_.size() * sizeof(std::string);
    for (const auto& origin : origins.origins_) {
        if (origin.size() > max_retained - (std::min)(bytes_value, max_retained)) {
            ++dropped_;
            return;
        }
        bytes_value += origin.size();
    }
    if (!admit(bytes_value)) {
        return;
    }
    auto owned = std::make_unique<http_client_advertisement_state>(*memory_, slot, protocol, std::move(origins), bytes_value);
    http_client_advertisement advertisement(owned.release());
    pending_.push_back(std::move(advertisement));
}
void http_client_advertisement_queue::retain(std::size_t slot, const http_alternative_service_advertisement& service) {
    require_current();
    if (!config_.receive_alternative_services_) {
        return;
    }
    const auto max_retained = config_.max_retained_bytes_.value();
    auto bytes_value = sizeof(http_client_advertisement_state);
    for (const auto size : {service.origin_.size(), service.field_value_.size()}) {
        if (size > max_retained - (std::min)(bytes_value, max_retained)) {
            ++dropped_;
            return;
        }
        bytes_value += size;
    }
    if (!admit(bytes_value)) {
        return;
    }
    auto owned = std::make_unique<http_client_advertisement_state>(*memory_, slot, service, bytes_value);
    http_client_advertisement advertisement(owned.release());
    pending_.push_back(std::move(advertisement));
}
std::optional<http_client_advertisement> http_client_advertisement_queue::next() {
    require_current();
    if (pending_.empty()) {
        return std::nullopt;
    }
    std::optional<http_client_advertisement> advertisement(std::in_place, std::move(pending_.front()));
    pending_.pop_front();
    return advertisement;
}
void http_client_advertisement_queue::retire() noexcept {
    require_current();
    pending_.clear();
    memory_.reset();
}

#ifdef RUVIA_ENABLE_HTTP3
bool client_advertisement_inbox::can_observe_alt_svc(const http_client_config_storage& config, const http_client_route& route) const noexcept {
    return authenticated_https(config.scheme_, config.tls_) && (config.versions_.http3_ || route.versions_.http3_) && (route.versions_.http1_ || route.versions_.http2_);
}
#endif

void client_advertisement_inbox::observe_alt_svc(const http_client_config_storage& config, const http_client_route& route, const http_header_range_view& fields, std::optional<std::time_t> request_time) {
#ifdef RUVIA_ENABLE_HTTP3
    if (!can_observe_alt_svc(config, route)) {
        return;
    }
    alt_svc_cache_.observe(route, fields, config.http3_.max_alt_svc_entries_.value(), request_time);
#else
    (void)config;
    (void)route;
    (void)fields;
    (void)request_time;
#endif
}

}  // namespace ruvia::detail

namespace ruvia {
http_client_advertisement::http_client_advertisement(http_client_advertisement&& other) noexcept :
    state_(std::exchange(other.state_, nullptr)) {}
http_client_advertisement& http_client_advertisement::operator=(http_client_advertisement&& other) noexcept {
    if (this != &other) {
        auto* const replacement = std::exchange(other.state_, nullptr);
        detail::release_advertisement(std::exchange(state_, replacement));
    }
    return *this;
}
http_client_advertisement::~http_client_advertisement() {
    detail::release_advertisement(std::exchange(state_, nullptr));
}
http_protocol_version http_client_advertisement::protocol_version() const noexcept {
    return state_ == nullptr ? http_protocol_version::http11 : state_->protocol_;
}
std::size_t http_client_advertisement::connection_slot() const noexcept {
    return state_ == nullptr ? 0 : state_->slot_;
}
const http_origin_advertisement* http_client_advertisement::origins() const& noexcept {
    return state_ == nullptr ? nullptr : std::get_if<http_origin_advertisement>(&state_->value_);
}
const http_alternative_service_advertisement* http_client_advertisement::alternative_service() const& noexcept {
    return state_ == nullptr ? nullptr : std::get_if<http_alternative_service_advertisement>(&state_->value_);
}
}  // namespace ruvia
