#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <utility>

#include "backend_harness_common.h"
#ifdef RUVIA_ENABLE_DATABASE
#include "db_mock_peer.h"
#include "ruvia/db_client.h"
#endif

namespace ruvia::test {

#ifdef RUVIA_ENABLE_DATABASE
[[nodiscard]] inline std::optional<db_config> live_db_config(const char* variable, db_driver driver, std::size_t pool_size = 1) {
    const auto port = backend_port(variable);
    if (!port) {
        return std::nullopt;
    }
    return db_config{.driver_ = driver, .port_ = port_number(*port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = pool_size};
}

template <typename callback_type>
inline void run_db_client(const db_config& config, event_loop_attachment_options options, callback_type&& callback) {
    decltype(auto) io = new_test_io_context();
    event_loop_attachment attachment(io, std::move(options));
    db_client client(attachment.loop(), config);
    drive_backend_client(attachment, client, std::forward<callback_type>(callback));
}

inline constexpr std::array database_drivers{
#ifdef RUVIA_ENABLE_POSTGRESQL
    db_driver::postgresql,
#endif
#ifdef RUVIA_ENABLE_MARIADB
    db_driver::mariadb,
#endif
};

inline constexpr auto database_driver_name = [](const auto& info) {
    return info.param == db_driver::postgresql ? "PostgreSQL" : "MariaDB";
};

template <typename callback_type>
inline void with_connected_db_client(db_driver driver, callback_type&& callback, backend_startup_peer::after_startup behavior = backend_startup_peer::after_startup::idle) {
    backend_startup_peer peer(driver == db_driver::postgresql ? backend_startup_peer::protocol::postgresql : backend_startup_peer::protocol::mariadb, false, behavior);
    run_db_client({.driver_ = driver, .port_ = peer.port(), .username_ = "test", .tls_ = {.mode_ = client_tls_mode::disabled}}, {.queue_capacity_ = 8}, std::forward<callback_type>(callback));
}
#endif

}  // namespace ruvia::test
