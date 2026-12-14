#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <errmsg.h>
#include <mysql.h>
#include <mysqld_error.h>

#include "mariadb_driver.h"
#include "ruvia/db_executor.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"

namespace ruvia::detail {

namespace {

constexpr unsigned int mariadb_unsigned_type_flag = 0x8000U;
constexpr std::size_t mariadb_column_bytes_kept = 64 * 1024;

static_assert(std::is_same_v<my_bool, char>);
static_assert(sizeof(MYSQL_TIME) <= sizeof(mariadb_param_value::buffer_));
static_assert(alignof(MYSQL_TIME) <= alignof(mariadb_param_value));
static_assert(sizeof(MYSQL_TIME) <= mariadb_column::inline_capacity);
static_assert(alignof(MYSQL_TIME) <= alignof(mariadb_column));

struct sql_token final {
    enum class kind : std::uint8_t {
        end,
        word,
        open,
        hidden,
        other,
    };

    kind kind_{kind::end};
    std::string_view text_{};
};

[[nodiscard]] constexpr bool sql_word_byte(char character) noexcept {
    const auto byte = static_cast<unsigned char>(character);
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') || byte == '_' || byte == '$' || byte >= 0x80;
}

[[nodiscard]] bool sql_keyword(std::string_view word, std::string_view keyword) noexcept {
    return http_ascii_equals_ignore_case(word, keyword);
}

[[nodiscard]] sql_token leading_sql_token(std::string_view sql) noexcept {
    using kind = sql_token::kind;
    std::size_t index = 0;
    while (index < sql.size()) {
        const auto start = index;
        const char character = sql[index];
        if (is_sql_whitespace(character) || character == '(') {
            ++index;
            continue;
        }
        const bool block_comment = character == '/' && sql.substr(index, 2) == "/*";
        if (block_comment || character == '#' || is_mariadb_double_dash_comment(sql, index)) {
            index = skip_mariadb_sql_atom(sql, index, true);
            if (block_comment && (sql.substr(start, 3) == "/*!" || sql.substr(start, 4) == "/*M!")) {
                return {kind::hidden, sql.substr(start, index - start)};
            }
            continue;
        }
        if (character == '\'' || character == '"' || character == '`') {
            index = skip_mariadb_sql_atom(sql, index, true);
            return {kind::other, sql.substr(start, index - start)};
        }
        if (sql_word_byte(character)) {
            while (index < sql.size() && sql_word_byte(sql[index])) {
                ++index;
            }
            const bool number = character >= '0' && character <= '9';
            return {number ? kind::other : kind::word, sql.substr(start, index - start)};
        }
        return {kind::other, sql.substr(start, 1)};
    }
    return {};
}

struct mariadb_temporal final {
    unsigned int year_{0};
    unsigned int month_{0};
    unsigned int day_{0};
    unsigned int hour_{0};
    unsigned int minute_{0};
    unsigned int second_{0};
    unsigned long microsecond_{0};
    bool negative_{false};
};

enum class mariadb_temporal_kind : std::uint8_t {
    date,
    datetime,
    time,
};

[[nodiscard]] std::size_t format_mariadb_temporal(std::span<char, 32> buffer, const mariadb_temporal& value, mariadb_temporal_kind kind, unsigned int decimals) noexcept {
    if (decimals > 6) {
        decimals = value.microsecond_ != 0 ? 6 : 0;
    }
    char* out = buffer.data();
    const auto put_number = [&out](std::uint64_t number, unsigned width) noexcept {
        write_padded_decimal(std::span(out, width), number);
        out += width;
    };
    if (kind != mariadb_temporal_kind::time) {
        put_number(value.year_, 4);
        *out++ = '-';
        put_number(value.month_, 2);
        *out++ = '-';
        put_number(value.day_, 2);
        if (kind == mariadb_temporal_kind::date) {
            return static_cast<std::size_t>(out - buffer.data());
        }
        *out++ = ' ';
        put_number(value.hour_, 2);
    } else {
        if (value.negative_) {
            *out++ = '-';
        }
        const auto total_hours = static_cast<std::uint64_t>(value.day_) * 24ULL + value.hour_;
        put_number(total_hours, (std::max)(2U, static_cast<unsigned>(decimal_size(total_hours))));
    }
    *out++ = ':';
    put_number(value.minute_, 2);
    *out++ = ':';
    put_number(value.second_, 2);
    if (decimals > 0) {
        *out++ = '.';
        unsigned long fraction = value.microsecond_;
        for (unsigned int drop = 6; drop > decimals; --drop) {
            fraction /= 10;
        }
        put_number(fraction, decimals);
    }
    return static_cast<std::size_t>(out - buffer.data());
}

template <typename integer_type>
void append_zerofill_integer_field(db_rows_storage& storage, integer_type value, std::size_t zerofill_width) {
    std::array<char, 24> digits{};
    const auto converted = std::to_chars(digits.data(), digits.data() + digits.size(), value);
    const auto length = static_cast<std::size_t>(converted.ptr - digits.data());
    if (zerofill_width <= length) {
        db_result_access::append_text(storage, std::string_view(digits.data(), length));
        return;
    }
    const auto pad = (std::min<std::size_t>)(zerofill_width - length, 255U);
    std::array<char, 255U + 24U> formatted{};
    std::fill_n(formatted.data(), pad, '0');
    std::memcpy(formatted.data() + pad, digits.data(), length);
    db_result_access::append_text(storage, std::string_view(formatted.data(), pad + length));
}

[[nodiscard]] bool is_binary_column(const MYSQL_FIELD& field) noexcept {
    switch (field.type) {
        case MYSQL_TYPE_BIT:
            return true;
        case MYSQL_TYPE_TINY_BLOB:
        case MYSQL_TYPE_MEDIUM_BLOB:
        case MYSQL_TYPE_LONG_BLOB:
        case MYSQL_TYPE_BLOB:
        case MYSQL_TYPE_STRING:
        case MYSQL_TYPE_VAR_STRING:
        case MYSQL_TYPE_VARCHAR:
            return (field.flags & BINARY_FLAG) != 0 && field.charsetnr == 63;
        default:
            return false;
    }
}

[[nodiscard]] MYSQL_BIND* reset_binds(std::vector<MYSQL_BIND>& storage, std::size_t count) {
    storage.assign(count, MYSQL_BIND{});
    return storage.data();
}

[[noreturn]] void throw_connection_failure(MYSQL& connection, MYSQL_STMT& statement, std::string_view operation) {
    if (mysql_errno(&connection) != 0) {
        throw mysql_error(connection, operation, backend_error_code::io_error);
    }
    throw mariadb_stmt_error(statement, operation, backend_error_code::io_error);
}

[[nodiscard]] bool connection_failure(MYSQL_STMT& statement) noexcept {
    return mariadb_connection_failure(mysql_stmt_errno(&statement));
}

[[nodiscard]] unsigned int parameter_key_type(const db_value& param) noexcept {
    switch (param.type()) {
        case db_value_type::null:
            return MYSQL_TYPE_NULL;
        case db_value_type::string:
            return MYSQL_TYPE_STRING;
        case db_value_type::signed_value:
            return MYSQL_TYPE_LONGLONG;
        case db_value_type::unsigned_value:
            return static_cast<unsigned int>(MYSQL_TYPE_LONGLONG) | mariadb_unsigned_type_flag;
        case db_value_type::double_:
            return MYSQL_TYPE_DOUBLE;
        case db_value_type::bool_:
            return MYSQL_TYPE_TINY;
        case db_value_type::bytes:
            return MYSQL_TYPE_BLOB;
        case db_value_type::civil_date:
            return MYSQL_TYPE_DATE;
        case db_value_type::utc_microseconds:
            return MYSQL_TYPE_DATETIME;
        case db_value_type::uuid:
            return static_cast<unsigned int>(MYSQL_TYPE_STRING) | 0x10000U;
        case db_value_type::decimal:
            return MYSQL_TYPE_NEWDECIMAL;
    }
    return MYSQL_TYPE_NULL;
}

[[nodiscard]] std::string_view session_text(const MARIADB_CONST_STRING* text) noexcept {
    return text == nullptr || text->str == nullptr ? std::string_view{} : std::string_view(text->str, text->length);
}

[[nodiscard]] std::string_view next_item(std::string_view& list) noexcept {
    const auto comma = list.find(',');
    auto item = list.substr(0, comma);
    list.remove_prefix(comma == std::string_view::npos ? list.size() : comma + 1);
    while (!item.empty() && item.front() == ' ') {
        item.remove_prefix(1);
    }
    while (!item.empty() && item.back() == ' ') {
        item.remove_suffix(1);
    }
    return item;
}

[[nodiscard]] bool lists(std::string_view list, std::string_view name) noexcept {
    while (!list.empty()) {
        if (http_ascii_equals_ignore_case(next_item(list), name)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool tracks_all(std::string_view value) noexcept {
    if (lists(value, "*")) {
        return true;
    }
    for (auto wanted = mariadb_tracked_variables; !wanted.empty();) {
        if (!lists(value, next_item(wanted))) {
            return false;
        }
    }
    return true;
}

constexpr std::string_view tracking_query = "SELECT @@session_track_system_variables";

using status_type = std::underlying_type_t<enum_mariadb_status_info>;
void hear_session_status(void* data, status_type type, ...) noexcept {
    if (type != static_cast<status_type>(SESSION_TRACK_TYPE)) {
        return;
    }
    auto& cache = *static_cast<mariadb_statement_cache*>(data);
    std::va_list arguments;
    va_start(arguments, type);
    const auto track = static_cast<enum_session_state_type>(va_arg(arguments, int));
    if (track == SESSION_TRACK_SCHEMA) {
        cache.changed_ = true;
    } else if (track == SESSION_TRACK_SYSTEM_VARIABLES) {
        const auto name = session_text(va_arg(arguments, MARIADB_CONST_STRING*));
        const auto value = session_text(va_arg(arguments, MARIADB_CONST_STRING*));
        if (name == "session_track_system_variables") {
            cache.all_variables_ = tracks_all(value);
        } else if (name == "session_track_schema") {
            cache.schema_tracked_ = value == "ON";
        } else if (name == "character_set_client") {
            cache.client_utf8mb4_ = value == "utf8mb4";
        } else if (name == "character_set_connection") {
            cache.connection_utf8mb4_ = value == "utf8mb4";
        }
        if (name == "collation_connection" || lists(mariadb_tracked_variables, name)) {
            cache.changed_ = true;
        }
    }
    va_end(arguments);
}

}  // namespace

void validate_mariadb_parameters(std::span<const db_value> params) {
    for (const auto& param : params) {
        switch (param.type()) {
            case db_value_type::string:
                if (param.text().size() > static_cast<std::size_t>((std::numeric_limits<unsigned long>::max)())) {
                    throw std::length_error("MariaDB string parameter is too large");
                }
                break;
            case db_value_type::bytes:
                if (param.bytes().size() > static_cast<std::size_t>((std::numeric_limits<unsigned long>::max)())) {
                    throw std::length_error("MariaDB binary parameter is too large");
                }
                break;
            case db_value_type::double_:
                if (!std::isfinite(param.double_value())) {
                    throw std::invalid_argument("database floating-point value must be finite");
                }
                break;
            default:
                break;
        }
    }
}

mariadb_statement_classification classify_mariadb_statement(std::string_view sql) noexcept {
    mariadb_statement_classification result{};
    const auto leading = leading_sql_token(sql);
    if (leading.kind_ == sql_token::kind::hidden) {
        result.exclusive_ = true;
        result.calls_routine_ = true;
        result.preparable_ = false;
    } else if (leading.kind_ == sql_token::kind::word) {
        result.exclusive_ = sql_keyword(leading.text_, "load");
        result.calls_routine_ = sql_keyword(leading.text_, "call");
        if (result.exclusive_ || result.calls_routine_ || sql_keyword(leading.text_, "set") || sql_keyword(leading.text_, "use")) {
            result.preparable_ = false;
        }
    }
    constexpr std::string_view tracking_name = "session_track";
    for (std::size_t i = 0; i < sql.size(); ++i) {
        if (sql[i] == '_' && i >= 7 && sql.size() - (i - 7) >= tracking_name.size() && http_ascii_equals_ignore_case(sql.substr(i - 7, tracking_name.size()), tracking_name)) {
            result.names_session_tracking_ = true;
            break;
        }
    }
    return result;
}

mariadb_statement_cache::mariadb_statement_cache() :
    retired_(),
    transient_sql_(),
    types_(),
    binds_(),
    values_(),
    columns_() {}

mariadb_statement_cache::~mariadb_statement_cache() {
    clear();
}

mariadb_statement& mariadb_statement_cache::entry(entry_ref statement) {
    auto* found = statements_.payload(statement);
    if (found == nullptr) {
        throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB statement left the cache",
            db_error_info{.kind_ = db_error_kind::protocol_mismatch});
    }
    return *found;
}

void mariadb_statement_cache::reserve_retired(std::size_t count) {
    retired_.reserve(retired_.size() + count);
}

void mariadb_statement_cache::retire(MYSQL_STMT* statement) noexcept {
    if (statement != nullptr) {
        if (retired_.size() >= retired_.capacity()) {
            std::terminate();
        }
        retired_.push_back(statement);
    }
}

void mariadb_statement_cache::refuse(std::size_t hash) noexcept {
    refused_[next_refused_] = hash;
    next_refused_ = (next_refused_ + 1) % refused_.size();
}

void mariadb_statement_cache::refuse(entry_ref statement, std::size_t hash) noexcept {
    (void)statements_.forget(statement, false);
    refuse(hash);
}

bool mariadb_statement_cache::refused(std::size_t hash) const noexcept {
    return std::ranges::find(refused_, hash) != refused_.end();
}

void mariadb_statement_cache::invalidate() {
    std::size_t handles = 0;
    statements_.for_each([&handles](mariadb_statement& statement) {
        handles += statement.statement_ != nullptr ? 1 : 0;
    });
    reserve_retired(handles);
    statements_.for_each([this](mariadb_statement& statement) {
        retire(std::exchange(statement.statement_, nullptr));
    });
    statements_.clear();
    refused_.fill(0);
    changed_ = false;
}

bool mariadb_statement_cache::usable() const noexcept {
    return tracked_ && all_variables_ && schema_tracked_ && !untracked_ && client_utf8mb4_ && connection_utf8mb4_;
}

void mariadb_statement_cache::lose_tracking() noexcept {
    untracked_ = true;
    changed_ = true;
}

void mariadb_statement_cache::release_wide_column_buffers() noexcept {
    http_clear_string_retaining_small(column_scratch_, mariadb_column_bytes_kept);
    if (columns_.capacity() * sizeof(mariadb_column) > mariadb_column_bytes_kept) {
        std::vector<mariadb_column>{}.swap(columns_);
    }
}

void mariadb_statement_cache::clear() noexcept {
    const auto release = [](MYSQL_STMT* statement) {
        statement->mysql = nullptr;
        (void)mysql_stmt_close(statement);
    };
    statements_.for_each([&release](mariadb_statement& statement) {
        if (statement.statement_ != nullptr) {
            release(std::exchange(statement.statement_, nullptr));
        }
    });
    if (transient_stmt_ != nullptr) {
        release(std::exchange(transient_stmt_, nullptr));
    }
    for (auto* retired : retired_) {
        if (retired != nullptr) {
            release(retired);
        }
    }
    retired_.clear();
    transient_sql_.clear();
    statements_.clear();
    refused_.fill(0);
    release_wide_column_buffers();
    tracked_ = false;
    all_variables_ = false;
    schema_tracked_ = false;
    untracked_ = false;
    client_utf8mb4_ = true;
    connection_utf8mb4_ = true;
    changed_ = false;
    verify_ = false;
}

bool mariadb_statement_cache::observe(MYSQL& connection) {
    return mysql_optionsv(&connection, MARIADB_OPT_STATUS_CALLBACK, reinterpret_cast<void*>(&hear_session_status), static_cast<void*>(this)) == 0;
}

void mariadb_statement_cache::connected(bool tracked) noexcept {
    tracked_ = tracked;
    all_variables_ = tracked;
    schema_tracked_ = tracked;
    changed_ = true;
}

void mariadb_statement_cache::untrack() noexcept {
    lose_tracking();
}

void mariadb_statement_cache::routine_called() noexcept {
    verify_ = true;
}

std::optional<mariadb_statement_cache::entry_ref> mariadb_statement_cache::find(std::string_view sql, std::span<const db_value> params, bool may_prepare) {
    auto& cache = *this;
    if (cache.changed_) {
        cache.invalidate();
    }
    if (!cache.usable()) {
        return std::nullopt;
    }
    auto& types = cache.types_;
    types.clear();
    types.reserve(params.size());
    for (const auto& param : params) {
        types.push_back(parameter_key_type(param));
    }
    const auto make = [&cache](std::string_view candidate_sql, std::span<const unsigned int>, std::size_t hash) -> std::optional<mariadb_statement> {
        if (cache.refused(hash)) {
            return std::nullopt;
        }
        if (!classify_mariadb_statement(candidate_sql).preparable_) {
            cache.refuse(hash);
            return std::nullopt;
        }
        cache.reserve_retired();
        return mariadb_statement{nullptr, hash};
    };
    const bool prepare_immediately = !params.empty();
    auto found = cache.statements_.find(sql, types, may_prepare, make, prepare_immediately);
    if (found.evicted_.has_value()) {
        cache.retire(found.evicted_->statement_);
    }
    if (!found.statement_.has_value() || (!may_prepare && cache.entry(*found.statement_).statement_ == nullptr)) {
        return std::nullopt;
    }
    return found.statement_;
}

mariadb_prepared_run start_mariadb_prepared(mariadb_statement_cache& cache, mariadb_statement_cache::entry_ref statement, std::span<const db_value> params) noexcept {
    mariadb_prepared_run run;
    run.cache_ = &cache;
    run.cached_entry_ = statement;
    run.params_ = params;
    run.step_ = mariadb_prepared_run::step::close;
    return run;
}

mariadb_prepared_run start_mariadb_transient_prepared(mariadb_statement_cache& cache, std::string_view sql, std::span<const db_value> params) {
    if (cache.changed_) {
        cache.invalidate();
    }
    cache.reserve_retired();
    cache.transient_sql_.assign(sql);
    mariadb_prepared_run run;
    run.cache_ = &cache;
    run.cached_entry_ = std::nullopt;
    run.params_ = params;
    run.step_ = mariadb_prepared_run::step::close;
    return run;
}

void abandon_mariadb_prepared(mariadb_prepared_run& run) noexcept {
    if (run.cache_ != nullptr) {
        if (run.cache_->transient_stmt_ != nullptr) {
            run.cache_->retire(std::exchange(run.cache_->transient_stmt_, nullptr));
        }
        http_clear_string_retaining_small(run.cache_->transient_sql_, mariadb_pipeline_send_budget);
    }
    run.step_ = mariadb_prepared_run::step::done;
}

db_error mariadb_stmt_error(MYSQL_STMT& statement, std::string_view operation, backend_error_code code) {
    return mariadb_error(operation, mysql_stmt_errno(&statement), mysql_stmt_sqlstate(&statement), mysql_stmt_error(&statement), code);
}

std::exception_ptr bind_mariadb_stmt_params(mariadb_statement_cache& cache, MYSQL_STMT& statement, std::span<const db_value> params) {
    if (mysql_stmt_param_count(&statement) != params.size()) {
        return std::make_exception_ptr(std::invalid_argument("SQL parameter count does not match placeholders"));
    }
    auto* binds = reset_binds(cache.binds_, params.size());
    cache.values_.resize(params.size());
    void* const empty_parameter = &cache.empty_parameter_;
    for (std::size_t index = 0; index < params.size(); ++index) {
        auto& bind = binds[index];
        auto& value = cache.values_[index];
        const auto& param = params[index];
        switch (param.type()) {
            case db_value_type::null:
                bind.buffer_type = MYSQL_TYPE_NULL;
                break;
            case db_value_type::string: {
                const auto text = param.text();
                bind.buffer_type = MYSQL_TYPE_STRING;
                bind.buffer = text.empty() ? empty_parameter : const_cast<char*>(text.data());
                bind.buffer_length = static_cast<unsigned long>(text.size());
                break;
            }
            case db_value_type::signed_value:
                value.signed_integer_ = param.signed_value();
                bind.buffer_type = MYSQL_TYPE_LONGLONG;
                bind.is_unsigned = 0;
                bind.buffer = &value.signed_integer_;
                break;
            case db_value_type::unsigned_value:
                value.unsigned_integer_ = param.unsigned_value();
                bind.buffer_type = MYSQL_TYPE_LONGLONG;
                bind.is_unsigned = 1;
                bind.buffer = &value.unsigned_integer_;
                break;
            case db_value_type::double_:
                value.real_ = param.double_value();
                bind.buffer_type = MYSQL_TYPE_DOUBLE;
                bind.buffer = &value.real_;
                break;
            case db_value_type::bool_:
                value.flag_ = param.bool_value() ? 1 : 0;
                bind.buffer_type = MYSQL_TYPE_TINY;
                bind.buffer = &value.flag_;
                break;
            case db_value_type::bytes: {
                const auto raw = param.bytes();
                bind.buffer_type = MYSQL_TYPE_BLOB;
                bind.buffer = raw.empty() ? empty_parameter : const_cast<std::byte*>(raw.data());
                bind.buffer_length = static_cast<unsigned long>(raw.size());
                break;
            }
            case db_value_type::civil_date: {
                const auto ymd = param.civil_date_value();
                const int year = static_cast<int>(ymd.year());
                if (year < 0 || year > 9999) {
                    return std::make_exception_ptr(std::out_of_range("MariaDB DATE year must be in 0..9999"));
                }
                MYSQL_TIME tm{};
                tm.year = static_cast<unsigned int>(year);
                tm.month = static_cast<unsigned int>(ymd.month());
                tm.day = static_cast<unsigned int>(ymd.day());
                tm.time_type = MYSQL_TIMESTAMP_DATE;
                std::memcpy(value.buffer_.data(), &tm, sizeof(tm));
                bind.buffer_type = MYSQL_TYPE_DATE;
                bind.buffer = value.buffer_.data();
                bind.buffer_length = sizeof(MYSQL_TIME);
                break;
            }
            case db_value_type::utc_microseconds: {
                constexpr std::chrono::sys_days min_mysql_sys_days{std::chrono::year{0} / std::chrono::January / std::chrono::day{1}};
                constexpr std::chrono::sys_days max_mysql_sys_days{std::chrono::year{9999} / std::chrono::December / std::chrono::day{31}};
                const auto tp = param.utc_microseconds_value();
                const auto days_tp = std::chrono::floor<std::chrono::days>(tp);
                if (days_tp < min_mysql_sys_days || days_tp > max_mysql_sys_days) {
                    return std::make_exception_ptr(std::out_of_range("MariaDB DATETIME year must be in 0..9999"));
                }
                const std::chrono::year_month_day ymd{days_tp};
                const int year = static_cast<int>(ymd.year());
                const std::chrono::hh_mm_ss hms{tp - days_tp};
                MYSQL_TIME tm{};
                tm.year = static_cast<unsigned int>(year);
                tm.month = static_cast<unsigned int>(ymd.month());
                tm.day = static_cast<unsigned int>(ymd.day());
                tm.hour = static_cast<unsigned int>(hms.hours().count());
                tm.minute = static_cast<unsigned int>(hms.minutes().count());
                tm.second = static_cast<unsigned int>(hms.seconds().count());
                tm.second_part = static_cast<unsigned long>(hms.subseconds().count());
                tm.time_type = MYSQL_TIMESTAMP_DATETIME;
                std::memcpy(value.buffer_.data(), &tm, sizeof(tm));
                bind.buffer_type = MYSQL_TYPE_DATETIME;
                bind.buffer = value.buffer_.data();
                bind.buffer_length = sizeof(MYSQL_TIME);
                break;
            }
            case db_value_type::uuid: {
                const auto u = param.uuid_value();
                std::span<char, uuid::text_size> out(value.buffer_.data(), uuid::text_size);
                const auto sv = u.format_to(out);
                bind.buffer_type = MYSQL_TYPE_STRING;
                bind.buffer = value.buffer_.data();
                bind.buffer_length = static_cast<unsigned long>(sv.size());
                break;
            }
            case db_value_type::decimal: {
                const auto d = param.decimal_value();
                std::array<char, decimal::max_text_size> scratch{};
                const auto sv = d.format_to(scratch);
                std::memcpy(value.buffer_.data(), sv.data(), sv.size());
                bind.buffer_type = MYSQL_TYPE_STRING;
                bind.buffer = value.buffer_.data();
                bind.buffer_length = static_cast<unsigned long>(sv.size());
                break;
            }
        }
    }
    if (!params.empty() && mysql_stmt_bind_param(&statement, binds) != 0) {
        return std::make_exception_ptr(mariadb_stmt_error(statement, "mysql_stmt_bind_param"));
    }
    return nullptr;
}

MYSQL_BIND* bind_mariadb_stmt_results(mariadb_statement_cache& cache, const MYSQL_FIELD* fields, std::size_t count) {
    auto* binds = reset_binds(cache.binds_, count);
    if (cache.columns_.size() < count) {
        cache.columns_.resize(count);
    }
    for (std::size_t index = 0; index < count; ++index) {
        auto& bind = binds[index];
        auto& column = cache.columns_[index];
        const auto& field = fields[index];
        std::size_t size = 0;
        switch (field.type) {
            case MYSQL_TYPE_TINY:
            case MYSQL_TYPE_SHORT:
            case MYSQL_TYPE_INT24:
            case MYSQL_TYPE_LONG:
            case MYSQL_TYPE_LONGLONG:
            case MYSQL_TYPE_YEAR:
                bind.buffer_type = MYSQL_TYPE_LONGLONG;
                bind.is_unsigned = (field.flags & UNSIGNED_FLAG) != 0 ? 1 : 0;
                size = sizeof(long long);
                break;
            case MYSQL_TYPE_FLOAT:
            case MYSQL_TYPE_DOUBLE:
                if ((field.flags & ZEROFILL_FLAG) == 0) {
                    bind.buffer_type = field.type;
                    size = field.type == MYSQL_TYPE_FLOAT ? sizeof(float) : sizeof(double);
                    break;
                }
                [[fallthrough]];
            default:
                bind.buffer_type = MYSQL_TYPE_BLOB;
                size = mariadb_column::inline_capacity;
                break;
            case MYSQL_TYPE_DATE:
            case MYSQL_TYPE_DATETIME:
            case MYSQL_TYPE_TIMESTAMP:
            case MYSQL_TYPE_TIME:
                bind.buffer_type = field.type;
                size = sizeof(MYSQL_TIME);
                break;
        }
        bind.buffer = column.inline_buffer_.data();
        bind.buffer_length = static_cast<unsigned long>(size);
        bind.length = &column.length_;
        bind.is_null = &column.null_;
        bind.error = &column.error_;
    }
    return binds;
}

void append_mariadb_stmt_field(mariadb_statement_cache& cache, db_rows_storage& storage, MYSQL_STMT& statement, std::size_t index, const MYSQL_FIELD& field, const MYSQL_BIND& bind, const mariadb_column& column) {
    if (column.null_ != 0) {
        db_result_access::append_null(storage);
        return;
    }
    const auto zerofill = (field.flags & ZEROFILL_FLAG) != 0 ? static_cast<std::size_t>(field.length) : 0;
    switch (bind.buffer_type) {
        case MYSQL_TYPE_LONGLONG: {
            long long raw = 0;
            std::memcpy(&raw, bind.buffer, sizeof(raw));
            if (zerofill != 0) {
                if (bind.is_unsigned != 0) {
                    append_zerofill_integer_field(storage, static_cast<unsigned long long>(raw), zerofill);
                } else {
                    append_zerofill_integer_field(storage, raw, zerofill);
                }
                return;
            }
            if (bind.is_unsigned != 0) {
                db_result_access::append_unsigned(storage, static_cast<std::uint64_t>(static_cast<unsigned long long>(raw)));
            } else {
                db_result_access::append_signed(storage, static_cast<std::int64_t>(raw));
            }
            return;
        }
        case MYSQL_TYPE_FLOAT: {
            float single = 0;
            std::memcpy(&single, bind.buffer, sizeof(single));
            db_result_access::append_float(storage, single);
            return;
        }
        case MYSQL_TYPE_DOUBLE: {
            double value = 0;
            std::memcpy(&value, bind.buffer, sizeof(value));
            db_result_access::append_double(storage, value);
            return;
        }
        case MYSQL_TYPE_DATE: {
            MYSQL_TIME value{};
            std::memcpy(&value, bind.buffer, sizeof(value));
            if (value.neg == 0 && value.year <= 9999 && value.month >= 1 && value.month <= 12 && value.day >= 1 && value.day <= 31) {
                const civil_date ymd{std::chrono::year{static_cast<int>(value.year)}, std::chrono::month{value.month}, std::chrono::day{value.day}};
                if (ymd.ok()) {
                    db_result_access::append_date(storage, ymd);
                    return;
                }
            }
            const mariadb_temporal parts{value.year, value.month, value.day, value.hour, value.minute, value.second, value.second_part, value.neg != 0};
            std::array<char, 32> buffer{};
            const auto length = format_mariadb_temporal(buffer, parts, mariadb_temporal_kind::date, field.decimals);
            db_result_access::append_text(storage, std::string_view(buffer.data(), length));
            return;
        }
        case MYSQL_TYPE_DATETIME:
        case MYSQL_TYPE_TIMESTAMP: {
            MYSQL_TIME value{};
            std::memcpy(&value, bind.buffer, sizeof(value));
            if (value.neg == 0 && value.year >= 1 && value.year <= 9999 && value.month >= 1 && value.month <= 12 &&
                value.day >= 1 && value.day <= 31 && value.hour <= 23 && value.minute <= 59 && value.second <= 59 && value.second_part < 1'000'000UL) {
                const std::chrono::year_month_day ymd{std::chrono::year{static_cast<int>(value.year)}, std::chrono::month{value.month}, std::chrono::day{value.day}};
                if (ymd.ok()) {
                    const auto tp = std::chrono::sys_days{ymd} +
                        std::chrono::hours{value.hour} +
                        std::chrono::minutes{value.minute} +
                        std::chrono::seconds{value.second} +
                        std::chrono::microseconds{value.second_part};
                    // TIMESTAMP carries its declared fractional precision; DATETIME is rendered as canonical microseconds.
                    const unsigned digits = field.type == MYSQL_TYPE_TIMESTAMP && field.decimals <= 6 ? field.decimals : 6;
                    db_result_access::append_timestamp(storage, utc_microseconds{tp}, digits);
                    return;
                }
            }
            const mariadb_temporal parts{value.year, value.month, value.day, value.hour, value.minute, value.second, value.second_part, value.neg != 0};
            std::array<char, 32> buffer{};
            const auto length = format_mariadb_temporal(buffer, parts, mariadb_temporal_kind::datetime, field.decimals);
            db_result_access::append_text(storage, std::string_view(buffer.data(), length));
            return;
        }
        case MYSQL_TYPE_TIME: {
            MYSQL_TIME value{};
            std::memcpy(&value, bind.buffer, sizeof(value));
            const mariadb_temporal parts{value.year, value.month, value.day, value.hour, value.minute, value.second, value.second_part, value.neg != 0};
            std::array<char, 32> buffer{};
            const auto length = format_mariadb_temporal(buffer, parts, mariadb_temporal_kind::time, field.decimals);
            db_result_access::append_text(storage, std::string_view(buffer.data(), length));
            return;
        }
        default: {
            const bool is_decimal_column = (field.type == MYSQL_TYPE_NEWDECIMAL || field.type == MYSQL_TYPE_DECIMAL) && (field.flags & ZEROFILL_FLAG) == 0;
            const auto append_nonbinary_text = [&](std::string_view text) {
                if (is_decimal_column) {
                    if (const auto parsed = decimal::try_parse(text); parsed.has_value()) {
                        db_result_access::append_decimal(storage, *parsed);
                        return;
                    }
                }
                db_result_access::append_text(storage, text);
            };
            if (column.length_ <= bind.buffer_length) {
                const auto* ptr = static_cast<const char*>(bind.buffer);
                if (is_binary_column(field)) {
                    db_result_access::append_bytes(storage, byte_view(reinterpret_cast<const std::byte*>(ptr), column.length_));
                } else {
                    append_nonbinary_text(std::string_view(ptr, column.length_));
                }
                return;
            }
            const auto byte_length = static_cast<std::size_t>(column.length_);
            if (is_binary_column(field)) {
                if (!std::in_range<std::uint32_t>(byte_length)) {
                    throw std::length_error("database binary field exceeds supported slice size");
                }
                const auto prior_size = storage.byte_arena_.size();
                storage.byte_arena_.resize(prior_size + byte_length);
                try {
                    MYSQL_BIND fetch_bind{};
                    fetch_bind.buffer_type = MYSQL_TYPE_BLOB;
                    fetch_bind.buffer = storage.byte_arena_.data() + prior_size;
                    fetch_bind.buffer_length = column.length_;
                    if (mysql_stmt_fetch_column(&statement, &fetch_bind, static_cast<unsigned int>(index), 0) != 0) {
                        throw mariadb_stmt_error(statement, "mysql_stmt_fetch_column");
                    }
                    storage.cells_.push_back({static_cast<std::uint64_t>(prior_size), static_cast<std::uint32_t>(byte_length), db_cell_kind::wire_bytes});
                } catch (...) {
                    storage.byte_arena_.resize(prior_size);
                    throw;
                }
                return;
            }
            if (!is_decimal_column) {
                if (!std::in_range<std::uint32_t>(byte_length)) {
                    throw std::length_error("database text field exceeds supported slice size");
                }
                const auto prior_size = storage.text_arena_.size();
                storage.text_arena_.resize(prior_size + byte_length);
                try {
                    MYSQL_BIND fetch_bind{};
                    fetch_bind.buffer_type = MYSQL_TYPE_BLOB;
                    fetch_bind.buffer = storage.text_arena_.data() + prior_size;
                    fetch_bind.buffer_length = column.length_;
                    if (mysql_stmt_fetch_column(&statement, &fetch_bind, static_cast<unsigned int>(index), 0) != 0) {
                        throw mariadb_stmt_error(statement, "mysql_stmt_fetch_column");
                    }
                    storage.cells_.push_back({static_cast<std::uint64_t>(prior_size), static_cast<std::uint32_t>(byte_length), db_cell_kind::wire_text});
                } catch (...) {
                    storage.text_arena_.resize(prior_size);
                    throw;
                }
                return;
            }
            cache.column_scratch_.resize(byte_length);
            MYSQL_BIND fetch_bind{};
            fetch_bind.buffer_type = MYSQL_TYPE_BLOB;
            fetch_bind.buffer = cache.column_scratch_.data();
            fetch_bind.buffer_length = column.length_;
            if (mysql_stmt_fetch_column(&statement, &fetch_bind, static_cast<unsigned int>(index), 0) != 0) {
                throw mariadb_stmt_error(statement, "mysql_stmt_fetch_column");
            }
            append_nonbinary_text(cache.column_scratch_);
            return;
        }
    }
}

namespace {

using run_step = mariadb_prepared_run::step;
using cache_state = mariadb_statement_cache;

[[nodiscard]] MYSQL_STMT*& current_statement(cache_state& cache, const mariadb_prepared_run& run) {
    if (run.cached_entry_.has_value()) {
        return cache.entry(*run.cached_entry_).statement_;
    }
    return cache.transient_stmt_;
}

[[nodiscard]] run_step finish_run_step(cache_state& cache, const mariadb_prepared_run& run) {
    if (run.names_changed_) {
        cache.reserve_retired();
        cache.retire(std::exchange(current_statement(cache, run), nullptr));
        (void)cache.statements_.forget(*run.cached_entry_, true);
    }
    if (cache.transient_stmt_ != nullptr) {
        cache.retire(std::exchange(cache.transient_stmt_, nullptr));
        return run_step::close_transient;
    }
    return run_step::done;
}

[[nodiscard]] std::string_view column_name(const MYSQL_FIELD& field) noexcept {
    return {field.name, static_cast<std::size_t>(field.name_length)};
}

void validate_result_metadata(MYSQL& connection, const MYSQL_STMT& statement, unsigned int count, mariadb_prepared_run& run) {
    if (statement.fields == nullptr || connection.fields == nullptr || mysql_field_count(&connection) != count) {
        throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB statement field metadata does not match the result",
            db_error_info{.kind_ = db_error_kind::protocol_mismatch});
    }
    for (unsigned int i = 0; i < count; ++i) {
        if (statement.fields[i].name == nullptr || connection.fields[i].name == nullptr) {
            throw db_error(backend_error_code::protocol_error, db_driver::mariadb, "MariaDB statement result has an unnamed field",
                db_error_info{.kind_ = db_error_kind::protocol_mismatch});
        }
        if (run.cached_entry_.has_value() && !run.names_changed_) {
            run.names_changed_ = column_name(statement.fields[i]) != column_name(connection.fields[i]);
        }
    }
}

void start_draining(cache_state& cache, mariadb_prepared_run& run) {
    cache.reserve_retired();
    auto* statement = std::exchange(current_statement(cache, run), nullptr);
    if (run.cached_entry_.has_value()) {
        (void)cache.statements_.forget(*run.cached_entry_, true);
    }
    cache.retire(statement);
    run.closing_ = statement;
    run.step_ = run_step::draining;
}

bool prepare_result_set_fetch(MYSQL& connection, cache_state& cache, MYSQL_STMT& statement, std::size_t field_count, mariadb_prepared_run& run, db_rows* output) {
    const auto shape = run.result_.record_row_set();
    auto* binds = bind_mariadb_stmt_results(cache, statement.fields, field_count);
    if (mysql_stmt_bind_result(&statement, binds) != 0) {
        if (run.result_.command_failure_ == nullptr) {
            run.result_.command_failure_ = std::make_exception_ptr(mariadb_stmt_error(statement, "mysql_stmt_bind_result"));
        }
        if (output != nullptr) {
            db_result_access::clear(*output);
        }
        cache.release_wide_column_buffers();
        start_draining(cache, run);
        return false;
    }
    if (output != nullptr) {
        if (shape == mariadb_row_set_shape::single && run.result_.output_failure_ == nullptr && run.result_.command_failure_ == nullptr) {
            try {
                auto& storage = db_result_access::storage(*output);
                storage.column_names_.reserve(field_count);
                for (std::size_t index = 0; index < field_count; ++index) {
                    storage.column_names_.emplace_back(column_name(connection.fields[index]));
                }
                db_result_access::finalize_columns(storage);
            } catch (...) {
                db_result_access::clear(*output);
                run.result_.output_failure_ = std::current_exception();
            }
        } else if (shape == mariadb_row_set_shape::extra) {
            db_result_access::clear(*output);
        }
    }
    run.step_ = run_step::fetching;
    return true;
}

void downgrade_to_transient_or_text(cache_state& cache, mariadb_prepared_run& run) {
    cache.lose_tracking();
    if (run.params_.empty() || !run.cached_entry_.has_value()) {
        run.text_ = true;
        run.step_ = run_step::done;
        return;
    }
    cache.transient_sql_.assign(cache.statements_.sql(*run.cached_entry_));
    cache.invalidate();
    cache.reserve_retired();
    run.cached_entry_.reset();
    run.step_ = run_step::close;
}

}  // namespace

int resume_mariadb_prepared(MYSQL& connection, mariadb_prepared_run& run, int ready, db_rows* output, db_statement_commit* commit) {
    auto& cache = *run.cache_;
    for (;;) {
        switch (run.step_) {
            case run_step::verifying: {
                int failed = 0;
                const int status = run.started_ ? mysql_real_query_cont(&failed, &connection, ready) : mysql_real_query_start(&failed, &connection, tracking_query.data(), static_cast<unsigned long>(tracking_query.size()));
                run.started_ = true;
                if (status != 0) {
                    return status;
                }
                run.started_ = false;
                ready = 0;
                if (failed != 0) {
                    if (mariadb_connection_failure(mysql_errno(&connection))) {
                        throw mysql_error(connection, "reading MariaDB session tracking", backend_error_code::io_error);
                    }
                    downgrade_to_transient_or_text(cache, run);
                    if (run.step_ == run_step::done) {
                        return 0;
                    }
                    continue;
                }
                run.step_ = run_step::verified;
                continue;
            }
            case run_step::verified: {
                MYSQL_RES* result = nullptr;
                const int status = run.started_ ? mysql_store_result_cont(&result, &connection, ready) : mysql_store_result_start(&result, &connection);
                run.started_ = true;
                if (status != 0) {
                    return status;
                }
                run.started_ = false;
                ready = 0;
                if (result == nullptr && (mysql_field_count(&connection) != 0 || mysql_errno(&connection) != 0) && mariadb_connection_failure(mysql_errno(&connection))) {
                    throw mysql_error(connection, "reading MariaDB session tracking", backend_error_code::io_error);
                }
                const std::unique_ptr<MYSQL_RES, decltype(&mysql_free_result)> owned(result, &mysql_free_result);
                auto* row = result == nullptr || mysql_num_fields(result) != 1 ? nullptr : mysql_fetch_row(result);
                const auto* lengths = row == nullptr ? nullptr : mysql_fetch_lengths(result);
                if (lengths == nullptr || row[0] == nullptr || !tracks_all(std::string_view(row[0], lengths[0]))) {
                    downgrade_to_transient_or_text(cache, run);
                    if (run.step_ == run_step::done) {
                        return 0;
                    }
                    continue;
                }
                cache.verify_ = false;
                run.step_ = run_step::close;
                continue;
            }
            case run_step::close:
            case run_step::close_transient: {
                if (!run.started_) {
                    if (run.step_ == run_step::close_transient) {
                        if (cache.retired_.empty()) {
                            run.step_ = run_step::done;
                            return 0;
                        }
                    } else {
                        if (cache.verify_ && run.cached_entry_.has_value()) {
                            run.step_ = run_step::verifying;
                            continue;
                        }
                        if (cache.retired_.empty()) {
                            run.step_ = current_statement(cache, run) == nullptr ? run_step::prepare : run_step::execute;
                            if (run.step_ == run_step::execute) {
                                return 0;
                            }
                            continue;
                        }
                    }
                    run.closing_ = cache.retired_.back();
                }
                my_bool failed = 0;
                const int status = run.started_ ? mysql_stmt_close_cont(&failed, run.closing_, ready) : mysql_stmt_close_start(&failed, run.closing_);
                run.started_ = true;
                if (status != 0) {
                    return status;
                }
                run.started_ = false;
                ready = 0;
                cache.retired_.pop_back();
                run.closing_ = nullptr;
                if (failed != 0) {
                    throw mysql_error(connection, "mysql_stmt_close", backend_error_code::io_error);
                }
                continue;
            }
            case run_step::prepare: {
                auto& stmt_slot = current_statement(cache, run);
                if (!run.started_) {
                    cache.reserve_retired();
                    auto* created = mysql_stmt_init(&connection);
                    if (created == nullptr) {
                        throw std::bad_alloc();
                    }
                    stmt_slot = created;
                }
                const auto sql = run.cached_entry_.has_value() ? cache.statements_.sql(*run.cached_entry_) : std::string_view(cache.transient_sql_);
                int failed = 0;
                const int status = run.started_ ? mysql_stmt_prepare_cont(&failed, stmt_slot, ready) : mysql_stmt_prepare_start(&failed, stmt_slot, sql.data(), static_cast<unsigned long>(sql.size()));
                run.started_ = true;
                if (status != 0) {
                    return status;
                }
                run.started_ = false;
                ready = 0;
                if (!run.cached_entry_.has_value()) {
                    http_clear_string_retaining_small(cache.transient_sql_, mariadb_pipeline_send_budget);
                }
                auto& statement = *stmt_slot;
                if (failed != 0) {
                    if (connection_failure(statement)) {
                        throw_connection_failure(connection, statement, "mysql_stmt_prepare");
                    }
                    if (run.params_.empty() && run.cached_entry_.has_value()) {
                        const auto hash = cache.entry(*run.cached_entry_).key_hash_;
                        (void)mysql_stmt_close(std::exchange(stmt_slot, nullptr));
                        cache.refuse(*run.cached_entry_, hash);
                        run.text_ = true;
                        run.step_ = run_step::done;
                        return 0;
                    }
                    run.result_.command_failure_ = std::make_exception_ptr(mariadb_stmt_error(statement, "mysql_stmt_prepare"));
                    (void)mysql_stmt_close(std::exchange(stmt_slot, nullptr));
                    if (run.cached_entry_.has_value()) {
                        (void)cache.statements_.forget(*run.cached_entry_, false);
                    }
                    run.step_ = run_step::done;
                    return 0;
                }
                run.step_ = run_step::execute;
                return 0;
            }
            case run_step::execute:
            case run_step::executing: {
                auto& stmt_slot = current_statement(cache, run);
                auto& statement = *stmt_slot;
                if (run.step_ == run_step::execute) {
                    if (auto failure = bind_mariadb_stmt_params(cache, statement, run.params_); failure != nullptr) {
                        run.result_.command_failure_ = std::move(failure);
                        run.step_ = finish_run_step(cache, run);
                        if (run.step_ == run_step::done) {
                            return 0;
                        }
                        continue;
                    }
                    run.step_ = run_step::executing;
                    if (commit != nullptr) {
                        *commit = db_statement_commit::possible;
                    }
                }
                int failed = 0;
                const int status = run.started_ ? mysql_stmt_execute_cont(&failed, &statement, ready) : mysql_stmt_execute_start(&failed, &statement);
                run.started_ = true;
                if (status != 0) {
                    return status;
                }
                run.started_ = false;
                ready = 0;
                if (failed != 0) {
                    const auto code = mysql_stmt_errno(&statement);
                    if (commit != nullptr && (code == ER_NEED_REPREPARE || code == ER_UNKNOWN_STMT_HANDLER)) {
                        *commit = db_statement_commit::none;
                    } else {
                        reject_mariadb_statement(commit, code, run.may_commit_on_error_);
                    }
                    if (code == CR_NEW_STMT_METADATA) {
                        run.result_.command_failure_ = std::make_exception_ptr(mariadb_error("mysql_stmt_execute", code, mysql_stmt_sqlstate(&statement),
                            "the statement's result changed shape since it was prepared; it is prepared anew on its next use",
                            backend_error_code::command_failed));
                        start_draining(cache, run);
                        continue;
                    }
                    if (connection_failure(statement)) {
                        throw_connection_failure(connection, statement, "mysql_stmt_execute");
                    }
                    run.result_.command_failure_ = std::make_exception_ptr(mariadb_stmt_error(statement, "mysql_stmt_execute"));
                    if (run.cached_entry_.has_value() && (code == ER_NEED_REPREPARE || code == ER_UNKNOWN_STMT_HANDLER)) {
                        cache.reserve_retired();
                        cache.retire(std::exchange(stmt_slot, nullptr));
                        (void)cache.statements_.forget(*run.cached_entry_, true);
                        run.stale_ = true;
                    }
                    run.step_ = finish_run_step(cache, run);
                    if (run.step_ == run_step::done) {
                        return 0;
                    }
                    continue;
                }
                run.result_.execution_ = {
                    .affected_rows_ = mysql_stmt_affected_rows(&statement),
                    .insert_id_ = mysql_stmt_insert_id(&statement),
                };
                if (const auto count = mysql_stmt_field_count(&statement); count != 0) {
                    validate_result_metadata(connection, statement, count, run);
                    (void)prepare_result_set_fetch(connection, cache, statement, static_cast<std::size_t>(count), run, output);
                    continue;
                }
                if (mysql_stmt_more_results(&statement) != 0) {
                    run.step_ = run_step::next_result;
                    continue;
                }
                finish_mariadb_statement(connection, commit);
                run.step_ = finish_run_step(cache, run);
                if (run.step_ == run_step::done) {
                    return 0;
                }
                continue;
            }
            case run_step::fetching: {
                auto& statement = *current_statement(cache, run);
                const int status = run.started_ ? mysql_stmt_fetch_cont(&run.fetched_, &statement, ready) : mysql_stmt_fetch_start(&run.fetched_, &statement);
                run.started_ = true;
                if (status != 0) {
                    return status;
                }
                run.started_ = false;
                ready = 0;
                const int fetched = run.fetched_;
                if (fetched == 0 || fetched == MYSQL_DATA_TRUNCATED) {
                    if (run.result_.row_sets_ == mariadb_row_set_shape::single && output != nullptr && run.result_.output_failure_ == nullptr && run.result_.command_failure_ == nullptr) {
                        try {
                            auto& storage = db_result_access::storage(*output);
                            const auto field_count = static_cast<std::size_t>(statement.field_count);
                            for (std::size_t index = 0; index < field_count; ++index) {
                                append_mariadb_stmt_field(cache, storage, statement, index, statement.fields[index], cache.binds_[index], cache.columns_[index]);
                            }
                            db_result_access::finish_row(storage);
                        } catch (...) {
                            db_result_access::clear(*output);
                            run.result_.output_failure_ = std::current_exception();
                        }
                    }
                    continue;
                }
                cache.release_wide_column_buffers();
                if (fetched != MYSQL_NO_DATA) {
                    if (output != nullptr) {
                        db_result_access::clear(*output);
                    }
                    const unsigned int stmt_code = mysql_stmt_errno(&statement);
                    const unsigned int conn_code = mysql_errno(&connection);
                    const unsigned int effective_code = stmt_code != 0 ? stmt_code : conn_code;
                    if (mariadb_connection_failure(effective_code)) {
                        throw_connection_failure(connection, statement, "mysql_stmt_fetch");
                    }
                    if (run.result_.command_failure_ == nullptr) {
                        run.result_.command_failure_ = std::make_exception_ptr(stmt_code != 0
                                ? mariadb_stmt_error(statement, "mysql_stmt_fetch")
                                : mariadb_error("mysql_stmt_fetch", conn_code, mysql_sqlstate(&connection), mysql_error(&connection), backend_error_code::command_failed));
                    }
                    if (stmt_code == 0 && conn_code != 0) {
                        connection.net.last_errno = 0;
                        connection.net.last_error[0] = '\0';
                        std::memcpy(connection.net.sqlstate, "00000", 6);
                    }
                    // A server ERR_Packet already terminated the row stream on
                    // the wire, whereas Connector/C leaves an unbuffered stmt in
                    // USER_FETCHING and would attempt a synchronous drain read.
                    statement.state = MYSQL_STMT_FETCH_DONE;
                    (void)mysql_stmt_free_result(&statement);
                    run.step_ = run_step::resetting;
                    continue;
                }
                (void)mysql_stmt_free_result(&statement);
                if (mysql_stmt_more_results(&statement) != 0) {
                    run.step_ = run_step::next_result;
                    continue;
                }
                finish_mariadb_statement(connection, commit);
                run.step_ = finish_run_step(cache, run);
                if (run.step_ == run_step::done) {
                    return 0;
                }
                continue;
            }
            case run_step::next_result: {
                auto& statement = *current_statement(cache, run);
                int result = 0;
                const int status = run.started_ ? mysql_stmt_next_result_cont(&result, &statement, ready) : mysql_stmt_next_result_start(&result, &statement);
                run.started_ = true;
                if (status != 0) {
                    return status;
                }
                run.started_ = false;
                ready = 0;
                if (result > 0) {
                    if (connection_failure(statement)) {
                        throw_connection_failure(connection, statement, "mysql_stmt_next_result");
                    }
                    if (run.result_.command_failure_ == nullptr) {
                        run.result_.command_failure_ = std::make_exception_ptr(mariadb_stmt_error(statement, "mysql_stmt_next_result"));
                    }
                    run.step_ = finish_run_step(cache, run);
                    if (run.step_ == run_step::done) {
                        return 0;
                    }
                    continue;
                }
                if (result < 0) {
                    finish_mariadb_statement(connection, commit);
                    run.step_ = finish_run_step(cache, run);
                    if (run.step_ == run_step::done) {
                        return 0;
                    }
                    continue;
                }
                if (const auto count = mysql_stmt_field_count(&statement); count != 0) {
                    validate_result_metadata(connection, statement, count, run);
                    (void)prepare_result_set_fetch(connection, cache, statement, static_cast<std::size_t>(count), run, output);
                    continue;
                }
                if (mysql_stmt_more_results(&statement) == 0) {
                    finish_mariadb_statement(connection, commit);
                    run.step_ = finish_run_step(cache, run);
                    if (run.step_ == run_step::done) {
                        return 0;
                    }
                }
                continue;
            }
            case run_step::resetting: {
                auto& stmt_slot = current_statement(cache, run);
                auto& statement = *stmt_slot;
                my_bool failed = 0;
                const int status = run.started_ ? mysql_stmt_reset_cont(&failed, &statement, ready) : mysql_stmt_reset_start(&failed, &statement);
                run.started_ = true;
                if (status != 0) {
                    return status;
                }
                run.started_ = false;
                ready = 0;
                if (failed != 0) {
                    if (connection_failure(statement)) {
                        throw_connection_failure(connection, statement, "mysql_stmt_reset");
                    }
                    cache.reserve_retired();
                    cache.retire(std::exchange(stmt_slot, nullptr));
                    if (run.cached_entry_.has_value()) {
                        (void)cache.statements_.forget(*run.cached_entry_, true);
                    }
                    run.names_changed_ = false;
                }
                run.step_ = finish_run_step(cache, run);
                if (run.step_ == run_step::done) {
                    return 0;
                }
                continue;
            }
            case run_step::draining: {
                auto& statement = *run.closing_;
                my_bool failed = 0;
                const int status = run.started_ ? mysql_stmt_free_result_cont(&failed, &statement, ready) : mysql_stmt_free_result_start(&failed, &statement);
                run.started_ = true;
                if (status != 0) {
                    return status;
                }
                run.started_ = false;
                ready = 0;
                run.closing_ = nullptr;
                if (failed != 0) {
                    throw_connection_failure(connection, statement, "mysql_stmt_free_result");
                }
                // A new result width is a delivery error after execution,
                // not a server rejection. The final status is known after drain.
                if (mysql_stmt_more_results(&statement) == 0) {
                    finish_mariadb_statement(connection, commit);
                }
                run.step_ = !run.cached_entry_.has_value() && !cache.retired_.empty() ? run_step::close_transient : run_step::done;
                if (run.step_ == run_step::done) {
                    return 0;
                }
                continue;
            }
            case run_step::done:
                return 0;
        }
    }
}

}  // namespace ruvia::detail
