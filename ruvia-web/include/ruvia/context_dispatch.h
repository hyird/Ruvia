#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/http_header.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"

namespace ruvia {

class context;
class test_app;

// Inputs are copied before dispatch() returns its lazy scoped operation.
// Only origin-form targets and buffered request/response bodies are accepted.
// Cancellation combines `stop_token_` with the calling context's stop token;
// subrequest handlers have no total execution timeout.
struct dispatch_options final {
    std::string_view method_{};
    std::string_view target_{};
    borrowed_http_headers headers_{};
    outbound_bytes body_{};
    stop_token stop_token_{};
};

// Owns its response metadata and body independently of the child subrequest.
class dispatch_response final {
public:
    dispatch_response(dispatch_response&&) noexcept = default;

    [[nodiscard]] http_status_code status() const noexcept {
        return status_;
    }
    [[nodiscard]] std::string_view body() const& noexcept RUVIA_LIFETIMEBOUND {
        return body_;
    }
    std::string_view body() const&& = delete;
    // Transfers the owned bytes and leaves the body empty; metadata is unchanged.
    [[nodiscard]] std::string take_body() && noexcept {
        return std::exchange(body_, {});
    }
    [[nodiscard]] const http_response_headers& headers() const& noexcept RUVIA_LIFETIMEBOUND {
        return headers_;
    }
    const http_response_headers& headers() const&& = delete;
    [[nodiscard]] http_response_headers take_headers() && noexcept {
        return std::move(headers_);
    }
    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> header(std::string_view) const&& = delete;

private:
    friend class context;
    friend class test_app;
    explicit dispatch_response(http_response&& response) noexcept;
    http_status_code status_;
    http_response_headers headers_;
    std::string body_;
};

}  // namespace ruvia
