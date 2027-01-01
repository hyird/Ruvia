#pragma once

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "ruvia/app.h"
#include "ruvia/client_transport_config.h"

#ifdef RUVIA_ENABLE_DATABASE
#include "ruvia/db_repository.h"
#include "ruvia/task.h"
#endif
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_config.h"
#endif

namespace example {

// Startup-only lookup shared by the examples. Process variables take precedence
// over an optional application::env() loaded from .env beside the executable. A default
// ruvia::env is empty: it does not import the process environment automatically.
class environment final {
public:
    explicit environment(const ruvia::env* dotenv = nullptr) noexcept :
        dotenv_(dotenv) {}

    [[nodiscard]] std::optional<std::string_view> get(std::string_view name) const {
        const std::string key(name);
        if (const auto* value = std::getenv(key.c_str())) {
            return std::string_view(value);
        }
        return dotenv_ ? dotenv_->get(name) : std::nullopt;
    }

    template <typename value_type>
        requires std::is_arithmetic_v<value_type>
    [[nodiscard]] std::optional<value_type> get(std::string_view name) const {
        const auto text = get(name);
        if (!text) {
            return std::nullopt;
        }
        if constexpr (std::is_same_v<value_type, bool>) {
            if (*text == "true" || *text == "1") {
                return true;
            }
            if (*text == "false" || *text == "0") {
                return false;
            }
        } else {
            value_type value{};
            const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), value);
            if (error == std::errc{} && end == text->data() + text->size()) {
                return value;
            }
        }
        throw std::invalid_argument("invalid example setting: " + std::string(name));
    }

    // Only absence selects the default trust store or disables a file setting.
    [[nodiscard]] std::optional<std::filesystem::path> path(std::string_view name) const {
        const auto text = get(name);
        if (!text) {
            return std::nullopt;
        }
        if (text->empty()) {
            throw std::invalid_argument("empty path: " + std::string(name));
        }
        return std::filesystem::path(*text);
    }

    [[nodiscard]] std::optional<ruvia::tls_identity_config> identity(std::string_view cert_name, std::string_view key_name) const {
        auto cert = path(cert_name);
        auto key = path(key_name);
        if (cert.has_value() != key.has_value()) {
            throw std::invalid_argument("set both " + std::string(cert_name) + " and " + std::string(key_name));
        }
        if (!cert) {
            return std::nullopt;
        }
        return ruvia::tls_identity_config{.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = std::move(*cert), .private_key_file_ = std::move(*key)}};
    }

private:
    const ruvia::env* dotenv_;
};

// Shared startup configuration for SQL and Redis examples. With prefix
// RUVIA_DB (or RUVIA_REDIS), TLS stays verified unless RUVIA_DB_TLS=false is
// explicitly selected for a trusted local server. RUVIA_DB_CA selects a CA;
// RUVIA_DB_CERT/KEY supply a client identity; RUVIA_DB_SERVER_NAME overrides
// the verified name for drivers that support it. An unset CA uses system trust.
[[nodiscard]] inline ruvia::client_tls_config backend_tls(std::string_view prefix, const environment& env = environment{}) {
    const std::string base(prefix);
    ruvia::client_tls_config config{
        .mode_ = env.get<bool>(base + "_TLS").value_or(true) ? ruvia::client_tls_mode::verify_identity : ruvia::client_tls_mode::disabled,
    };
    if (auto ca = env.path(base + "_CA")) {
        config.options_.trust_ = ruvia::tls_ca_file{.path_ = std::move(*ca)};
    }
    config.options_.identity_ = env.identity(base + "_CERT", base + "_KEY");
    if (auto name = env.get(base + "_SERVER_NAME")) {
        config.options_.server_name_.emplace(*name);
    }
    return config;
}

inline void assign_setting(std::string& target, const environment& env, std::string_view name) {
    if (const auto value = env.get(name)) {
        target.assign(*value);
    }
}

#ifdef RUVIA_ENABLE_DATABASE
// Finish every client even if a lookup or an earlier shutdown failed.
template <typename client_type>
ruvia::task<void> shutdown_backend(client_type& client, std::exception_ptr& failure) {
    try {
        co_await client.shutdown();
    } catch (...) {
        if (!failure) {
            failure = std::current_exception();
        }
    }
}

[[nodiscard]] inline ruvia::db_config database_config(const environment& env, ruvia::db_driver driver) {
    ruvia::db_config config{.driver_ = driver};
    assign_setting(config.host_, env, "RUVIA_DB_HOST");
    assign_setting(config.username_, env, "RUVIA_DB_USER");
    assign_setting(config.password_, env, "RUVIA_DB_PASSWORD");
    assign_setting(config.database_, env, "RUVIA_DB_DATABASE");
    config.tls_ = backend_tls("RUVIA_DB", env);
    if (const auto port = env.get<std::uint16_t>("RUVIA_DB_PORT")) {
        config.port_ = *port;
    }
    if (const auto size = env.get<std::size_t>("RUVIA_DB_POOL_SIZE")) {
        config.pool_size_per_worker_ = *size;
    }
    config.connect_timeout_ = std::chrono::seconds(5);
    config.command_timeout_ = std::chrono::seconds(10);
    return config;
}
#endif

#ifdef RUVIA_ENABLE_REDIS
[[nodiscard]] inline ruvia::redis_config redis_config(const environment& env, std::string_view prefix = "RUVIA_REDIS") {
    const std::string base(prefix);
    ruvia::redis_config config;
    assign_setting(config.host_, env, base + "_HOST");
    assign_setting(config.username_, env, base + "_USER");
    assign_setting(config.password_, env, base + "_PASSWORD");
    config.tls_ = backend_tls(prefix, env);
    if (const auto port = env.get<std::uint16_t>(base + "_PORT")) {
        config.port_ = *port;
    }
    if (const auto database = env.get<std::uint32_t>(base + "_DATABASE")) {
        config.database_ = *database;
    }
    if (const auto size = env.get<std::uint32_t>(base + "_POOL_SIZE_PER_WORKER")) {
        config.pool_size_per_worker_ = *size;
    }
    if (const auto size = env.get<std::uint32_t>(base + "_BLOCKING_POOL_SIZE_PER_WORKER")) {
        config.blocking_pool_size_per_worker_ = *size;
    }
    return config;
}
#endif

}  // namespace example
