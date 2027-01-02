#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_config.h"
#include "ruvia/detail/db_sql_literal.h"

namespace ruvia::detail {

[[nodiscard]] constexpr char sql_ascii_lower(char ch) noexcept {
    return static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(ch)));
}

[[nodiscard]] constexpr bool sql_ascii_iequals(std::string_view lhs, std::string_view rhs) noexcept {
    return http_ascii_equals_ignore_case(lhs, rhs);
}

[[nodiscard]] constexpr bool is_sql_space(char ch) noexcept {
    return is_sql_whitespace(ch) || ch == '\f' || ch == '\v';
}

[[nodiscard]] constexpr bool is_sql_ident_start(char ch) noexcept {
    const auto byte = static_cast<unsigned char>(ch);
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || byte == '_' || byte >= 0x80;
}

[[nodiscard]] constexpr bool is_sql_ident_char(char ch) noexcept {
    const auto byte = static_cast<unsigned char>(ch);
    return is_sql_ident_start(ch) || (byte >= '0' && byte <= '9') || byte == '$';
}

[[nodiscard]] constexpr bool is_sql_quoted_run_closed(
    std::string_view sql,
    std::size_t open_index,
    std::size_t next_index,
    char terminator,
    bool backslash_escapes) noexcept {
    if (next_index < sql.size()) {
        return true;
    }
    if (next_index < open_index + 2U || sql[next_index - 1U] != terminator) {
        return false;
    }
    std::size_t quote_count = 0;
    std::size_t cursor = next_index;
    while (cursor > open_index + 1U && sql[cursor - 1U] == terminator) {
        ++quote_count;
        --cursor;
    }
    if (!backslash_escapes) {
        return (quote_count & 1U) != 0U;
    }
    std::size_t backslash_count = 0;
    while (cursor > open_index + 1U && sql[cursor - 1U] == '\\') {
        ++backslash_count;
        --cursor;
    }
    const std::size_t unescaped_quotes = (backslash_count & 1U) != 0U ? (quote_count - 1U) : quote_count;
    return (unescaped_quotes & 1U) != 0U;
}

[[nodiscard]] constexpr bool is_postgresql_block_comment_closed(
    std::string_view sql,
    std::size_t open_index,
    std::size_t next_index) noexcept {
    if (next_index < sql.size()) {
        return true;
    }
    if (next_index < open_index + 4U || sql[next_index - 2U] != '*' || sql[next_index - 1U] != '/') {
        return false;
    }
    std::size_t depth = 1;
    std::size_t cursor = open_index + 2U;
    while (cursor + 1U < next_index) {
        if (sql[cursor] == '/' && sql[cursor + 1U] == '*') {
            ++depth;
            cursor += 2U;
        } else if (sql[cursor] == '*' && sql[cursor + 1U] == '/') {
            cursor += 2U;
            if (--depth == 0U) {
                return true;
            }
        } else {
            ++cursor;
        }
    }
    return false;
}

[[nodiscard]] constexpr bool is_postgresql_dollar_quoted_closed(
    std::string_view sql,
    std::size_t open_index,
    std::size_t next_index) noexcept {
    if (next_index < sql.size()) {
        return true;
    }
    const auto delim_end = sql.find('$', open_index + 1U);
    if (delim_end == std::string_view::npos) {
        return false;
    }
    const auto delim = sql.substr(open_index, delim_end - open_index + 1U);
    return next_index >= delim_end + 1U + delim.size() &&
        sql.substr(next_index - delim.size(), delim.size()) == delim;
}

struct sql_trivia_scan final {
    std::size_t pos_{0};
    bool executable_comment_{false};
    bool unclosed_comment_{false};
    bool ambiguous_comment_{false};
};

[[nodiscard]] constexpr sql_trivia_scan skip_sql_trivia(
    std::string_view sql,
    std::size_t pos,
    db_driver dialect,
    bool stop_at_executable) noexcept {
    sql_trivia_scan result{.pos_ = pos};
    while (pos < sql.size()) {
        const char ch = sql[pos];
        if (is_sql_space(ch)) {
            ++pos;
            continue;
        }
        if (ch == '-' && pos + 1U < sql.size() && sql[pos + 1U] == '-') {
            if (dialect == db_driver::mariadb) {
                if (!is_mariadb_double_dash_comment(sql, pos)) {
                    break;
                }
                pos = skip_mariadb_sql_atom(sql, pos, true);
                continue;
            }
            if (dialect == db_driver::postgresql) {
                pos = skip_postgresql_sql_atom(sql, pos);
                continue;
            }
            if (!is_mariadb_double_dash_comment(sql, pos)) {
                result.ambiguous_comment_ = true;
            }
            pos = skip_sql_line_comment(sql, pos + 2U, false);
            continue;
        }
        if (ch == '#') {
            if (dialect == db_driver::mariadb) {
                pos = skip_mariadb_sql_atom(sql, pos, true);
                continue;
            }
            if (dialect == db_driver::postgresql) {
                break;
            }
            if (pos + 1U == sql.size() || (sql[pos + 1U] != '>' && sql[pos + 1U] != '-')) {
                pos = skip_mariadb_sql_atom(sql, pos, true);
                continue;
            }
            break;
        }
        if (ch == '/' && pos + 1U < sql.size() && sql[pos + 1U] == '*') {
            const auto tail = sql.substr(pos);
            const bool executable = dialect != db_driver::postgresql &&
                (tail.starts_with("/*!") || tail.starts_with("/*M!"));
            if (executable) {
                result.executable_comment_ = true;
                if (stop_at_executable) {
                    result.pos_ = pos;
                    return result;
                }
            }
            if (dialect == db_driver::mariadb) {
                const auto next = skip_mariadb_sql_atom(sql, pos, true);
                const bool closed = next < sql.size() ||
                    (next >= pos + 4U && sql[next - 2U] == '*' && sql[next - 1U] == '/');
                if (!closed) {
                    result.unclosed_comment_ = true;
                    result.pos_ = sql.size();
                    return result;
                }
                pos = next;
                continue;
            }
            if (dialect == db_driver::postgresql) {
                const auto next = skip_postgresql_sql_atom(sql, pos);
                if (!is_postgresql_block_comment_closed(sql, pos, next)) {
                    result.unclosed_comment_ = true;
                    result.pos_ = sql.size();
                    return result;
                }
                pos = next;
                continue;
            }
            const auto next_pg = skip_postgresql_sql_atom(sql, pos);
            const auto next_maria = skip_mariadb_sql_atom(sql, pos, true);
            if (next_pg != next_maria) {
                result.ambiguous_comment_ = true;
            }
            if (!is_postgresql_block_comment_closed(sql, pos, next_pg)) {
                result.unclosed_comment_ = true;
                result.pos_ = sql.size();
                return result;
            }
            pos = next_pg;
            continue;
        }
        break;
    }
    result.pos_ = pos;
    return result;
}

struct sql_token final {
    enum class kind_type : std::uint8_t {
        eof,
        word,
        quoted_identifier,
        punct,
    };

    kind_type kind_{kind_type::eof};
    std::string_view text_{};
    char quote_{'\0'};

    [[nodiscard]] constexpr bool is_word(std::string_view word) const noexcept {
        return kind_ == kind_type::word && sql_ascii_iequals(text_, word);
    }
    [[nodiscard]] constexpr bool is_punct(std::string_view symbol) const noexcept {
        return kind_ == kind_type::punct && text_ == symbol;
    }
    [[nodiscard]] constexpr bool ends_statement() const noexcept {
        return kind_ == kind_type::eof || is_punct(";");
    }
};

[[nodiscard]] inline sql_token next_sql_token(
    std::string_view& sql,
    db_driver dialect = db_driver::unspecified,
    bool* saw_ambiguous = nullptr) noexcept {
    while (!sql.empty()) {
        const auto trivia = skip_sql_trivia(sql, 0, dialect, false);
        if (trivia.unclosed_comment_) {
            sql = {};
            if (saw_ambiguous != nullptr) {
                *saw_ambiguous = true;
            }
            return {sql_token::kind_type::eof, {}};
        }
        if ((trivia.executable_comment_ || trivia.ambiguous_comment_) && saw_ambiguous != nullptr) {
            *saw_ambiguous = true;
        }
        if (trivia.pos_ != 0U) {
            sql.remove_prefix(trivia.pos_);
            continue;
        }

        const char ch = sql.front();
        if (dialect != db_driver::mariadb && has_postgresql_escape_string_prefix(sql, 0)) {
            const auto next = skip_postgresql_sql_atom(sql, 0);
            if (!is_sql_quoted_run_closed(sql, 1U, next, '\'', true) && saw_ambiguous != nullptr) {
                *saw_ambiguous = true;
            }
            sql.remove_prefix(next);
            continue;
        }
        if (dialect != db_driver::mariadb && (ch == 'U' || ch == 'u') && sql.size() >= 3U && sql[1] == '&' && (sql[2] == '\'' || sql[2] == '"')) {
            const char quote = sql[2];
            const auto next = skip_sql_quoted_run(sql, 2U, quote, false);
            sql.remove_prefix(next);
            std::string_view probe = sql;
            const auto u_trivia = skip_sql_trivia(probe, 0, dialect, false);
            probe.remove_prefix(u_trivia.pos_);
            if (probe.size() >= 8U && sql_ascii_iequals(probe.substr(0, 7U), "UESCAPE") && !is_sql_ident_char(probe[7])) {
                probe.remove_prefix(7U);
                const auto e_trivia = skip_sql_trivia(probe, 0, dialect, false);
                probe.remove_prefix(e_trivia.pos_);
                if (!probe.empty() && probe.front() == '\'') {
                    const auto esc_next = skip_sql_quoted_run(probe, 0, '\'', false);
                    probe.remove_prefix(esc_next);
                    sql = probe;
                }
            }
            if (saw_ambiguous != nullptr) {
                *saw_ambiguous = true;
            }
            if (quote == '\'') {
                continue;
            }
            return {sql_token::kind_type::punct, "&", '\0'};
        }
        if (ch == '\'') {
            if (dialect == db_driver::postgresql) {
                const auto next = skip_postgresql_sql_atom(sql, 0);
                if (!is_sql_quoted_run_closed(sql, 0, next, '\'', false) && saw_ambiguous != nullptr) {
                    *saw_ambiguous = true;
                }
                sql.remove_prefix(next);
                continue;
            }
            const auto next_plain = skip_mariadb_sql_atom(sql, 0, false);
            const auto next_bs = skip_mariadb_sql_atom(sql, 0, true);
            const bool closed_plain = is_sql_quoted_run_closed(sql, 0, next_plain, '\'', false);
            const bool closed_bs = is_sql_quoted_run_closed(sql, 0, next_bs, '\'', true);
            if (saw_ambiguous != nullptr && (next_plain != next_bs || !closed_plain || !closed_bs)) {
                *saw_ambiguous = true;
            }
            sql.remove_prefix(dialect == db_driver::mariadb ? next_bs : next_plain);
            continue;
        }
        if (dialect != db_driver::mariadb && ch == '$') {
            const auto next = skip_postgresql_dollar_quoted_atom(sql, 0);
            if (next != 1U) {
                if (!is_postgresql_dollar_quoted_closed(sql, 0, next)) {
                    sql = {};
                    if (saw_ambiguous != nullptr) {
                        *saw_ambiguous = true;
                    }
                    return {sql_token::kind_type::eof, {}};
                }
                sql.remove_prefix(next);
                continue;
            }
        }
        if (ch == '"' || (ch == '`' && dialect != db_driver::postgresql)) {
            const char quote = ch;
            const auto next = (dialect == db_driver::postgresql)
                ? skip_postgresql_sql_atom(sql, 0)
                : skip_mariadb_sql_atom(sql, 0, false);
            const bool closed = is_sql_quoted_run_closed(sql, 0, next, quote, false);
            if (quote == '"' && dialect != db_driver::postgresql && saw_ambiguous != nullptr) {
                const auto next_bs = skip_mariadb_sql_atom(sql, 0, true);
                if (next_bs != next || !is_sql_quoted_run_closed(sql, 0, next_bs, '"', true)) {
                    *saw_ambiguous = true;
                }
            }
            if (!closed && saw_ambiguous != nullptr) {
                *saw_ambiguous = true;
            }
            const std::size_t inner_len = closed ? (next - 2U) : (next - 1U);
            const auto inner = sql.substr(1U, inner_len);
            sql.remove_prefix(next);
            return {sql_token::kind_type::quoted_identifier, inner, quote};
        }
        if (is_sql_ident_char(ch)) {
            std::size_t len = 1U;
            while (len < sql.size() && is_sql_ident_char(sql[len])) {
                ++len;
            }
            const auto word = sql.substr(0, len);
            sql.remove_prefix(len);
            return {sql_token::kind_type::word, word};
        }
        const auto punct = sql.substr(0, 1U);
        sql.remove_prefix(1U);
        return {sql_token::kind_type::punct, punct};
    }
    return {sql_token::kind_type::eof, {}};
}

// Always returns a subview anchored inside `sql` so callers advancing past
// trivia and the leading keyword can safely compute offsets from `sql.data()`.
[[nodiscard]] constexpr std::string_view leading_sql_keyword(std::string_view sql, db_driver dialect) noexcept {
    const auto trivia = skip_sql_trivia(sql, 0, dialect, true);
    if (trivia.executable_comment_ || trivia.pos_ >= sql.size()) {
        return sql.substr(trivia.pos_, 0);
    }
    const std::size_t start = trivia.pos_;
    std::size_t pos = start;
    if (!is_sql_ident_start(sql[pos])) {
        return sql.substr(start, 0);
    }
    while (pos < sql.size() && is_sql_ident_char(sql[pos])) {
        ++pos;
    }
    return sql.substr(start, pos - start);
}

// After MariaDB SET, skip STATEMENT var=value [, ...] FOR. The enclosed
// statement determines table dependencies, transaction boundaries and DDL.
[[nodiscard]] inline bool consume_mariadb_statement_options(std::string_view& tail, bool& ambiguous) noexcept {
    auto probe = tail;
    if (!next_sql_token(probe, db_driver::mariadb, &ambiguous).is_word("STATEMENT")) {
        return false;
    }
    // An option expression can itself contain FOR, e.g. SUBSTRING(... FOR ...).
    std::size_t depth = 0;
    for (;;) {
        const auto token = next_sql_token(probe, db_driver::mariadb, &ambiguous);
        if (token.ends_statement() || (depth == 0 && token.is_punct(")"))) {
            ambiguous = true;
            return false;
        }
        if (token.is_punct("(")) {
            ++depth;
        } else if (token.is_punct(")")) {
            --depth;
        } else if (depth == 0 && token.is_word("FOR")) {
            tail = probe;
            return true;
        }
    }
}

[[nodiscard]] inline std::string_view effective_sql_keyword(std::string_view sql, db_driver dialect, bool& ambiguous) noexcept {
    for (;;) {
        const auto word = leading_sql_keyword(sql, dialect);
        if (word.empty()) {
            ambiguous |= skip_sql_trivia(sql, 0, dialect, true).executable_comment_;
            return word;
        }
        if (dialect != db_driver::mariadb || !sql_ascii_iequals(word, "SET")) {
            return word;
        }
        sql.remove_prefix(static_cast<std::size_t>(word.data() - sql.data()) + word.size());
        if (!consume_mariadb_statement_options(sql, ambiguous)) {
            return word;
        }
    }
}

// Identifies statements likely to alter server catalog / prepared statement
// result shapes so cached prepared statements re-verify metadata via Describe.
[[nodiscard]] inline bool is_ddl_sql(std::string_view sql, db_driver dialect) noexcept {
    bool ambiguous = false;
    const auto keyword = effective_sql_keyword(sql, dialect, ambiguous);
    return ambiguous || sql_ascii_iequals(keyword, "CREATE") || sql_ascii_iequals(keyword, "ALTER") ||
        sql_ascii_iequals(keyword, "DROP") || sql_ascii_iequals(keyword, "TRUNCATE") ||
        sql_ascii_iequals(keyword, "RENAME") || sql_ascii_iequals(keyword, "COMMENT") ||
        sql_ascii_iequals(keyword, "GRANT") || sql_ascii_iequals(keyword, "REVOKE");
}

}  // namespace ruvia::detail
