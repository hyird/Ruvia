#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifdef RUVIA_ENABLE_DATABASE
#include "ruvia/db_config.h"
#endif

namespace ruvia::test {

// Connection startup, scripted PostgreSQL/MariaDB results and an optional
// transport failure are enough to exercise public backend operations without
// injecting a backend object or private storage.
class backend_startup_peer final {
public:
    enum class protocol : std::uint8_t {
        postgresql,
        mariadb,
        redis,
    };

    enum class after_startup : std::uint8_t {
        idle,
        drop_mid_result,
        reaccept,
    };

    enum class postgres_copy_direction : std::uint8_t {
        none,
        input,
        output,
    };

    struct postgres_reply final {
        std::string column_{"v"};
        std::uint32_t type_{25};
        std::vector<std::string> rows_{};
        std::vector<bool> null_rows_{};
        std::string command_{"SELECT 1"};
        char status_{'I'};
        bool deferred_{false};
        std::string error_{};
        std::string sql_state_{"42601"};
        std::string routine_{};
        postgres_copy_direction copy_{postgres_copy_direction::none};
        std::size_t batch_{1};
        bool drop_{false};
        bool close_after_{false};
        bool parse_fails_{false};
        std::size_t hold_{0};
        std::vector<std::string> columns_{};
        std::vector<std::vector<std::string>> values_{};
        bool first_row_before_hold_{false};
        bool sync_fails_{false};
        bool disconnect_before_ready_{false};
        bool ready_after_hold_{false};
    };

    struct postgres_parse final {
        std::string sql_;
        std::vector<std::uint32_t> parameter_types_;
        std::vector<std::optional<std::string>> parameter_values_;
    };

    struct maria_column final {
        std::string name_{"v"};
        std::uint8_t type_{0xfd};
        std::uint16_t flags_{0};
        std::uint8_t decimals_{0};
        std::uint32_t length_{1024};
    };

    struct maria_reply final {
        std::string column_{"v"};
        std::vector<std::string> rows_{};
        std::vector<bool> null_rows_{};
        std::uint64_t affected_rows_{0};
        std::uint64_t insert_id_{0};
        std::uint16_t status_{2};
        std::string error_{};
        std::uint16_t code_{1064};
        std::string sql_state_{"42000"};
        bool procedure_{false};
        bool deferred_{false};
        std::size_t batch_{1};
        bool drop_{false};
        bool close_after_{false};
        std::size_t hold_{0};
        std::vector<maria_column> columns_{};
        std::vector<std::vector<std::optional<std::string>>> binary_rows_{};
        bool prepare_fails_{false};
        std::size_t read_hold_{0};
        std::string local_infile_{};
        bool error_after_rows_{false};
        std::vector<std::pair<std::string, std::string>> tracked_{};
        std::vector<maria_column> prepare_columns_{};
        std::size_t row_end_hold_{0};
        std::size_t procedure_status_hold_{0};
    };

    explicit backend_startup_peer(protocol selected = protocol::postgresql, bool defer_authentication = true, after_startup behavior = after_startup::idle, std::vector<postgres_reply> replies = {}, std::size_t connections = 1);
    explicit backend_startup_peer(std::vector<std::vector<postgres_reply>> connection_replies);
    backend_startup_peer(std::vector<maria_reply> replies, after_startup behavior, std::size_t connections = 1, bool session_tracking = true);
    ~backend_startup_peer() noexcept;

    backend_startup_peer(const backend_startup_peer&) = delete;
    backend_startup_peer& operator=(const backend_startup_peer&) = delete;

    [[nodiscard]] std::uint16_t port() const;
    void wait_for_startup();
    void wait_for_idle_close();
    void authenticate();
    void release_replies();
    void release_hold(std::size_t hold);
    [[nodiscard]] std::vector<postgres_parse> postgres_parses();
    [[nodiscard]] std::vector<std::string> maria_queries();
    [[nodiscard]] std::vector<std::string> maria_commands();
    [[nodiscard]] std::size_t startups();
    [[nodiscard]] std::size_t maria_session_setups();
    void wait_for_disconnects();

#ifdef RUVIA_ENABLE_DATABASE
    [[nodiscard]] db_config config(db_driver driver = db_driver::postgresql) const;
#endif

private:
    struct impl;
    std::unique_ptr<impl> impl_;
};

}  // namespace ruvia::test
