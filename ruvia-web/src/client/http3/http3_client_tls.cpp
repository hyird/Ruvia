#include "client/http3/http3_client_internal.h"

#ifdef RUVIA_ENABLE_HTTP3

#include <algorithm>
#include <cstddef>
#include <stdexcept>

#include <asio/ssl/context.hpp>
#include <openssl/ssl.h>

#include "client/pool/http_client_pool.h"
#include "ruvia/http_client_types.h"
#include "transport/tls/client_tls.h"

namespace ruvia::detail {

void free_http3_tls_ticket::operator()(SSL_SESSION* value) const noexcept {
    SSL_SESSION_free(value);
}

http3_client_tls::http3_client_tls(http_client_pool& pool) :
    context_(asio::ssl::context::tls_client),
    tickets_(),
    capacity_((std::max)(pool.config().connection_limits_.max_idle_multiplexed_, std::size_t{1})) {
    try {
        configure_http3_client_tls_context(*context_.native_handle(), pool.config().tls_);
    } catch (const std::runtime_error& error) {
        throw client_failure_exception(make_error_code(http_client_errc::tls_failed), error.what());
    }
    SSL_CTX_set_session_cache_mode(context_.native_handle(), SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
}

http3_client_tls::~http3_client_tls() = default;

http3_client_tls::ticket* http3_client_tls::find(const http3_client_route& route) noexcept {
    for (auto& entry : tickets_) {
        if (entry.names(route)) {
            entry.last_used_ = ++clock_;
            return &entry;
        }
    }
    return nullptr;
}

http3_client_tls::ticket& http3_client_tls::store(const http3_client_route& route) {
    if (auto* existing = find(route)) {
        return *existing;
    }
    if (tickets_.size() < capacity_) {
        auto& entry = tickets_.emplace_back(route);
        entry.last_used_ = ++clock_;
        return entry;
    }
    auto& oldest = *std::ranges::min_element(tickets_, {}, &ticket::last_used_);
    ticket replacement(route);
    oldest.host_.swap(replacement.host_);
    oldest.server_name_.swap(replacement.server_name_);
    oldest.port_ = route.port_;
    oldest.params_size_ = 0;
    oldest.settings_valid_ = false;
    oldest.session_.reset();
    oldest.endpoint_.reset();
    oldest.last_used_ = ++clock_;
    return oldest;
}

void http3_client_tls::forget_endpoints() noexcept {
    for (auto& entry : tickets_) {
        entry.endpoint_.reset();
    }
}

}  // namespace ruvia::detail

#endif
