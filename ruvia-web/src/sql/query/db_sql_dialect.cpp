#include "sql/query/db_sql_dialect.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/db_sql_literal.h"
#include "ruvia/model_scalars.h"
#include "ruvia/utf8.h"

namespace ruvia::detail {

std::size_t db_identifier_prefix_bytes(std::string_view name, db_driver driver, std::size_t remaining) noexcept {
    const bool counts_bytes = driver == db_driver::postgresql;
    std::size_t prefix_size = 0;
    while (prefix_size < name.size() && remaining != 0) {
        const auto sequence = ::ruvia::scan_utf8_sequence(name, prefix_size);
        const auto units = counts_bytes ? sequence.length_ : std::size_t{1};
        if (!sequence.well_formed_ || units > remaining) {
            break;
        }
        prefix_size += sequence.length_;
        remaining -= units;
    }
    return prefix_size;
}

bool fits_db_identifier_limit(std::string_view name, db_driver driver) noexcept {
    const auto limit = db_identifier_length_limit(driver);
    return driver == db_driver::postgresql ? name.size() <= limit : db_identifier_prefix_bytes(name, driver, limit) == name.size();
}

void validate_db_identifier(std::string_view name, const db_dialect_policy& policy) {
    if (name.empty() || !fits_db_identifier_limit(name, policy.driver_) || name.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("invalid or overlong database identifier");
    }
}

void append_db_quoted_identifier(std::string& output, std::string_view name, const db_dialect_policy& policy) {
    const char quote = policy.identifier_quote_;
    output.push_back(quote);
    for (auto at = name.find(quote); at != std::string_view::npos; at = name.find(quote)) {
        output.append(name.data(), at + 1);
        output.push_back(quote);
        name.remove_prefix(at + 1);
    }
    output.append(name);
    output.push_back(quote);
}

void append_db_identifier(std::string& output, std::string_view name, const db_dialect_policy& policy) {
    validate_db_identifier(name, policy);
    append_db_quoted_identifier(output, name, policy);
}

void append_db_identifier(std::string& output, std::string_view name, db_driver driver) {
    append_db_identifier(output, name, sql_dialect_policy(driver));
}

void append_db_qualified_identifier(std::string& output, std::string_view name, const db_dialect_policy& policy) {
    while (true) {
        const auto dot = name.find('.');
        append_db_identifier(output, name.substr(0, dot), policy);
        if (dot == std::string_view::npos) {
            return;
        }
        output.push_back('.');
        name.remove_prefix(dot + 1);
    }
}

void append_db_qualified_identifier(std::string& output, std::string_view name, db_driver driver) {
    append_db_qualified_identifier(output, name, sql_dialect_policy(driver));
}

void append_db_string_literal(std::string& output, std::string_view value, const db_dialect_policy& policy) {
    if (value.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("database text cannot contain NUL");
    }
    if (!policy.supports_pg_extensions_) {
        // Hex text is independent of NO_BACKSLASH_ESCAPES and ANSI_QUOTES.
        // It also avoids allowing connection SQL modes to change DDL values.
        output.reserve(output.size() + 26U + value.size() * 2U);
        output += "CONVERT(X'";
        append_lower_hex(output, value);
        output += "' USING utf8mb4)";
        return;
    }
    output.reserve(output.size() + 3U + value.size());
    output += "E'";
    for (auto at = value.find_first_of("'\\"); at != std::string_view::npos; at = value.find_first_of("'\\")) {
        output.append(value.data(), at + 1);
        output.push_back(value[at]);
        value.remove_prefix(at + 1);
    }
    output.append(value);
    output.push_back('\'');
}

void append_db_double_literal(std::string& output, double value, const db_dialect_policy& policy) {
    if (policy.supports_pg_extensions_) {
        output += "CAST('";
        append_db_number(output, value);
        output += "' AS DOUBLE PRECISION)";
        return;
    }
    const auto start = output.size();
    append_db_number(output, value);
    if (output.find_first_of("eE", start) == std::string::npos) {
        output += "e0";
    }
}

void append_db_literal(std::string& output, const db_value& value, const db_dialect_policy& policy) {
    switch (value.type()) {
        case db_value_type::null:
            output += "NULL";
            return;
        case db_value_type::string:
            append_db_string_literal(output, value.text(), policy);
            return;
        case db_value_type::signed_value:
            append_db_number(output, value.signed_value());
            return;
        case db_value_type::unsigned_value:
            append_db_number(output, value.unsigned_value());
            return;
        case db_value_type::double_:
            append_db_double_literal(output, value.double_value(), policy);
            return;
        case db_value_type::bool_:
            output += value.bool_value() ? "TRUE" : "FALSE";
            return;
        case db_value_type::bytes: {
            const auto raw = value.bytes();
            if (!policy.supports_pg_extensions_) {
                output.reserve(output.size() + 3U + raw.size() * 2U);
                output += "X'";
                append_lower_hex(output, raw);
                output.push_back('\'');
            } else {
                // Escape strings preserve the bytea hex introducer regardless
                // of standard_conforming_strings.
                output.reserve(output.size() + 13U + raw.size() * 2U);
                output += "E'\\\\x";
                append_lower_hex(output, raw);
                output += "'::bytea";
            }
            return;
        }
        case db_value_type::civil_date:
            output += "DATE '";
            append_civil_date(output, value.civil_date_value());
            output.push_back('\'');
            return;
        case db_value_type::utc_microseconds: {
            std::array<char, rfc3339_utc_max_size> buf{};
            const auto ts = format_model_timestamp(value.utc_microseconds_value(), buf);
            if (policy.supports_pg_extensions_) {
                output += "TIMESTAMPTZ '";
                output.append(ts);
                output.push_back('\'');
            } else {
                // `ts` is RFC 3339 UTC ending in 'Z' ("YYYY-MM-DDTHH:MM:SS...Z").
                output += "TIMESTAMP '";
                output.append(ts.substr(0, 10));
                output.push_back(' ');
                output.append(ts.substr(11, ts.size() - 12));
                output.push_back('\'');
            }
            return;
        }
        case db_value_type::uuid: {
            std::array<char, uuid::text_size> buf{};
            const auto sv = value.uuid_value().format_to(buf);
            output.push_back('\'');
            output.append(sv);
            output += policy.supports_pg_extensions_ ? "'::uuid" : "'";
            return;
        }
        case db_value_type::decimal: {
            std::array<char, decimal::max_text_size> buf{};
            const auto sv = value.decimal_value().format_to(buf);
            if (policy.supports_pg_extensions_) {
                output += "CAST('";
                output.append(sv);
                output += "' AS NUMERIC)";
            } else {
                const auto dot = sv.find('.');
                const std::uint64_t scale = (dot == std::string_view::npos) ? 0ULL : static_cast<std::uint64_t>(sv.size() - dot - 1U);
                output += "CAST('";
                output.append(sv);
                output += "' AS DECIMAL(28, ";
                append_db_number(output, scale);
                output += "))";
            }
            return;
        }
    }
    std::terminate();
}

void append_db_type_name(std::string& output, db_data_type type, std::string_view custom_name, std::size_t length, unsigned precision, unsigned scale, bool array_value, const db_dialect_policy& policy, db_sql_type_usage usage) {
    if ((array_value || !custom_name.empty()) && !policy.supports_pg_extensions_) {
        throw std::invalid_argument("array and named database types require PostgreSQL");
    }
    if (!custom_name.empty()) {
        if (type != db_data_type::inferred || length != 0 || precision != 0 || scale != 0) {
            throw std::invalid_argument("a named database type cannot also specify scalar type modifiers");
        }
        append_db_qualified_identifier(output, custom_name, policy);
        if (array_value) {
            output += "[]";
        }
        return;
    }
    if (length != 0 && type != db_data_type::char_ && type != db_data_type::varchar) {
        throw std::invalid_argument("length requires CHAR or VARCHAR");
    }
    if ((precision != 0 || scale != 0) && type != db_data_type::numeric) {
        throw std::invalid_argument("precision and scale require NUMERIC");
    }
    const bool maria_schema_column = usage == db_sql_type_usage::schema_column && !policy.supports_pg_extensions_;
    // PostgreSQL 15+ permits a positive scale larger than the precision in any NUMERIC type declaration.
    // MariaDB limits DECIMAL scale separately from its precision limit.
    const auto max_scale = policy.supports_pg_extensions_ && precision != 0 ? policy.max_numeric_precision_ : precision;
    if (precision > policy.max_numeric_precision_ || scale > max_scale || (maria_schema_column && scale > 38U)) {
        throw std::invalid_argument("invalid database numeric precision or scale");
    }
    const bool maria_cast = !policy.supports_pg_extensions_ && usage == db_sql_type_usage::cast;
    if (type == db_data_type::char_) {
        if (length == 0) {
            throw std::invalid_argument("CHAR requires a positive length");
        }
        if (!maria_cast && length > policy.max_char_column_length_) {
            throw std::invalid_argument(policy.supports_pg_extensions_ ? "PostgreSQL CHAR length exceeds the supported maximum" : "MariaDB CHAR length exceeds the supported maximum");
        }
    }
    switch (type) {
        case db_data_type::boolean:
            output += maria_cast ? "UNSIGNED" : "BOOLEAN";
            break;
        case db_data_type::small_int:
            output += maria_cast ? "SIGNED" : "SMALLINT";
            break;
        case db_data_type::integer:
            output += maria_cast ? "SIGNED" : "INTEGER";
            break;
        case db_data_type::big_int:
            output += maria_cast ? "SIGNED" : "BIGINT";
            break;
        case db_data_type::real:
            // MariaDB REAL is DOUBLE unless REAL_AS_FLOAT is enabled.
            output += maria_cast ? "DOUBLE" : (maria_schema_column ? "FLOAT" : "REAL");
            break;
        case db_data_type::double_:
            output += policy.double_type_;
            break;
        case db_data_type::text:
            output += maria_cast ? "CHAR" : "TEXT";
            break;
        case db_data_type::medium_text:
            output += maria_cast ? "CHAR" : (policy.supports_pg_extensions_ ? "TEXT" : "MEDIUMTEXT");
            break;
        case db_data_type::long_text:
            output += maria_cast ? "CHAR" : (policy.supports_pg_extensions_ ? "TEXT" : "LONGTEXT");
            break;
        case db_data_type::char_:
            output += "CHAR(";
            append_db_number(output, static_cast<std::uint64_t>(length));
            output.push_back(')');
            break;
        case db_data_type::varchar:
            if (length == 0) {
                throw std::invalid_argument("VARCHAR requires a positive length");
            }
            output += maria_cast ? "CHAR(" : "VARCHAR(";
            append_db_number(output, static_cast<std::uint64_t>(length));
            output.push_back(')');
            break;
        case db_data_type::numeric:
            output += "DECIMAL";
            if (precision != 0) {
                output.push_back('(');
                append_db_number(output, static_cast<std::uint64_t>(precision));
                output.push_back(',');
                append_db_number(output, static_cast<std::uint64_t>(scale));
                output.push_back(')');
            } else if (!policy.bare_decimal_allowed_) {
                // MariaDB's bare DECIMAL is DECIMAL(10,0) and silently rounds.
                throw std::invalid_argument("MariaDB DECIMAL requires an explicit precision");
            }
            break;
        case db_data_type::date:
            output += "DATE";
            break;
        case db_data_type::timestamp:
            // Match PostgreSQL's microsecond precision; bare DATETIME truncates.
            output += policy.timestamp_type_;
            break;
        case db_data_type::json:
            if (maria_cast) {
                throw std::invalid_argument("MariaDB does not support CAST AS JSON");
            }
            output += "JSON";
            break;
        case db_data_type::bytea:
            output += usage == db_sql_type_usage::cast ? policy.bytea_cast_type_ : policy.bytea_column_type_;
            break;
        case db_data_type::jsonb:
        case db_data_type::uuid:
        case db_data_type::timestamp_tz:
        case db_data_type::interval:
        case db_data_type::inet:
        case db_data_type::cidr:
            if (!policy.supports_pg_extensions_) {
                throw std::invalid_argument("selected database type requires PostgreSQL");
            }
            switch (type) {
                case db_data_type::jsonb:
                    output += "JSONB";
                    break;
                case db_data_type::uuid:
                    output += "UUID";
                    break;
                case db_data_type::timestamp_tz:
                    output += "TIMESTAMPTZ";
                    break;
                case db_data_type::interval:
                    output += "INTERVAL";
                    break;
                case db_data_type::inet:
                    output += "INET";
                    break;
                case db_data_type::cidr:
                    output += "CIDR";
                    break;
                default:
                    std::terminate();
            }
            break;
        case db_data_type::array:
        case db_data_type::inferred:
            throw std::invalid_argument("SQL requires an explicit scalar type; use the array flag for arrays");
    }
    if (array_value) {
        output += "[]";
    }
}

}  // namespace ruvia::detail
