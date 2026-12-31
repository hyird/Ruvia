#pragma once

#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string_view>
#include <system_error>

#include <mysql.h>

#include "mariadb/mariadb_driver.h"
#include "sql/execution/db_pool.h"
#include "sql/execution/db_slot_socket.h"

namespace ruvia::detail {

using mariadb_pool = db_pool<mariadb_driver>;

enum class mariadb_statement_intent : std::uint8_t {
    query,
    execute,
};

[[nodiscard]] constexpr std::optional<std::uint64_t> mysql_insert_id_if_present(const mariadb_exec_summary& execution) noexcept {
    return execution.insert_id_ == 0 ? std::nullopt : std::optional<std::uint64_t>(execution.insert_id_);
}

[[nodiscard]] constexpr db_exec_result make_mysql_exec_result(const mariadb_exec_summary& execution) noexcept {
    return db_result_access::make_exec_result(execution.affected_rows_, mysql_insert_id_if_present(execution));
}

[[nodiscard]] db_error mysql_socket_error(std::string_view operation, std::error_code error);
[[nodiscard]] db_slot_socket::native_socket_type mysql_native_socket(MYSQL& connection) noexcept;
[[nodiscard]] bool mysql_local_infile_refused(MYSQL& connection, bool exclusive) noexcept;
void discard_unbuffered_result(void* result_value) noexcept;
[[nodiscard]] db_socket_readiness mysql_status_readiness(int status) noexcept;

struct mysql_wait final {
    db_driver_socket_wait<mariadb_driver> wait_;

    [[nodiscard]] bool await_ready() {
        return wait_.await_ready();
    }
    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept {
        return wait_.await_suspend(continuation);
    }
    void operator&() const = delete;
    [[nodiscard]] int await_resume() {
        const auto wait_result = wait_.resume_raw();
        if (wait_result.expired_) {
            return MYSQL_WAIT_TIMEOUT;
        }
        if (wait_result.error_) {
            throw mysql_socket_error("waiting for MariaDB socket", wait_result.error_);
        }
        switch (wait_result.ready_) {
            case db_socket_readiness::read:
                return MYSQL_WAIT_READ;
            case db_socket_readiness::write:
                return MYSQL_WAIT_WRITE;
            case db_socket_readiness::error:
                return MYSQL_WAIT_EXCEPT;
            default:
                return MYSQL_WAIT_TIMEOUT;
        }
    }
};

[[nodiscard]] mysql_wait wait_for_mysql(mariadb_pool& pool, std::size_t index, int status, const operation_deadline& deadline_value);
[[nodiscard]] mariadb_exec_summary mysql_text_execution(MYSQL& connection) noexcept;
void store_mysql_text_columns(db_rows& output, const MYSQL_FIELD* fields, std::size_t count, std::exception_ptr& failure);
void store_mysql_text_row(db_rows& output, const MYSQL_FIELD* fields, std::size_t count, MYSQL_ROW row, const unsigned long* lengths, std::exception_ptr& failure);
task<bool> stream_mysql_text_result(mariadb_pool& pool, std::size_t index, db_rows* output, std::exception_ptr& output_failure, const operation_deadline& deadline_value, bool close_on_command_error = true);
task<bool> finish_mysql_results(mariadb_pool& pool, std::size_t index, const operation_deadline& deadline_value);
[[nodiscard]] std::exception_ptr take_mariadb_statement_failure(mariadb_statement_result& result, mariadb_statement_intent intent);

}  // namespace ruvia::detail
