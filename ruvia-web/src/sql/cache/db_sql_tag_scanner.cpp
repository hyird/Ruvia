#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sql/cache/db_query_cache.h"
#include "sql/cache/db_query_cache_internal.h"
#include "sql/query/db_sql_lexer.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] std::string normalize_sql_table_token(const sql_token& tok) {
    std::string out;
    out.reserve(tok.text_.size());
    for (std::size_t i = 0; i < tok.text_.size(); ++i) {
        const char ch = tok.text_[i];
        if (tok.kind_ == sql_token::kind_type::quoted_identifier && tok.quote_ != '\0' && ch == tok.quote_ && i + 1U < tok.text_.size() && tok.text_[i + 1U] == tok.quote_) {
            out.push_back(sql_ascii_lower(ch));
            ++i;
            continue;
        }
        out.push_back(sql_ascii_lower(ch));
    }
    return out;
}

void push_normalized_table_tag(std::vector<std::string>& out, const sql_token& schema, const sql_token& table) {
    if (table.text_.empty()) {
        return;
    }
    auto lower_table = normalize_sql_table_token(table);
    if (!schema.text_.empty()) {
        std::string qualified = normalize_sql_table_token(schema);
        qualified.push_back('.');
        qualified.append(lower_table);
        out.push_back(std::move(qualified));
    }
    out.push_back(std::move(lower_table));
}

struct cte_binding final {
    sql_token name_;
    std::size_t depth_;
    bool recursive_;
    bool defining_;
};

// Consume only the header, not the body: FROM/JOIN in the body must pass
// through exactly the same dependency scan as the final SELECT.
bool enter_cte(std::string_view& sql, std::vector<cte_binding>& names, std::size_t depth, bool recursive, db_driver dialect) {
    auto probe = sql;
    const auto name = next_sql_token(probe, dialect);
    if (name.kind_ != sql_token::kind_type::word && name.kind_ != sql_token::kind_type::quoted_identifier) {
        return false;
    }
    auto token = next_sql_token(probe, dialect);
    if (token.is_punct("(")) {
        do {
            token = next_sql_token(probe, dialect);
        } while (token.kind_ != sql_token::kind_type::eof && !token.is_punct(")"));
        token = next_sql_token(probe, dialect);
    }
    if (!token.is_word("AS")) {
        return false;
    }
    token = next_sql_token(probe, dialect);
    if (token.is_word("NOT")) {
        token = next_sql_token(probe, dialect);
    }
    if (token.is_word("MATERIALIZED")) {
        token = next_sql_token(probe, dialect);
    }
    if (!token.is_punct("(")) {
        return false;
    }
    names.push_back({name, depth, recursive, true});
    sql = probe;
    return true;
}

[[nodiscard]] bool is_from_clause_terminator(std::string_view word) noexcept {
    constexpr std::array<std::string_view, 16> terminators{
        "WHERE", "GROUP", "HAVING", "WINDOW", "ORDER", "LIMIT", "OFFSET",
        "FETCH", "FOR", "LOCK", "UNION", "INTERSECT", "EXCEPT", "SET",
        "INTO", "RETURNING"
    };
    return std::ranges::any_of(terminators, [word](std::string_view kw) {
        return sql_ascii_iequals(word, kw);
    });
}

[[nodiscard]] bool is_join_keyword(std::string_view word) noexcept {
    constexpr std::array<std::string_view, 8> join_words{
        "JOIN", "STRAIGHT_JOIN", "INNER", "LEFT", "RIGHT", "FULL", "CROSS", "NATURAL"
    };
    return std::ranges::any_of(join_words, [word](std::string_view kw) {
        return sql_ascii_iequals(word, kw);
    });
}

void skip_optional_only(std::string_view& sql, db_driver dialect, bool* saw_ambiguous = nullptr) noexcept {
    std::string_view probe = sql;
    const auto tok = next_sql_token(probe, dialect, saw_ambiguous);
    if (!tok.is_word("ONLY")) {
        return;
    }
    std::string_view after = probe;
    const auto next = next_sql_token(after, dialect);
    if (next.kind_ == sql_token::kind_type::quoted_identifier ||
        next.is_punct("(") ||
        (next.kind_ == sql_token::kind_type::word && !is_from_clause_terminator(next.text_) && !is_join_keyword(next.text_) &&
            !sql_ascii_iequals(next.text_, "AS") && !sql_ascii_iequals(next.text_, "ON") && !sql_ascii_iequals(next.text_, "USING") &&
            !sql_ascii_iequals(next.text_, "RENAME") && !sql_ascii_iequals(next.text_, "ADD") && !sql_ascii_iequals(next.text_, "DROP") &&
            !sql_ascii_iequals(next.text_, "ALTER") && !sql_ascii_iequals(next.text_, "VALUES"))) {
        sql = probe;
    }
}

[[nodiscard]] bool is_subquery_starter(const sql_token& token) noexcept {
    return token.kind_ == sql_token::kind_type::word &&
        (sql_ascii_iequals(token.text_, "SELECT") || sql_ascii_iequals(token.text_, "WITH") ||
            sql_ascii_iequals(token.text_, "VALUES") || sql_ascii_iequals(token.text_, "TABLE"));
}

[[nodiscard]] bool is_non_write_statement_starter(std::string_view word) noexcept {
    constexpr std::array<std::string_view, 32> starters{
        "SELECT", "WITH", "VALUES", "TABLE", "SHOW", "DESCRIBE", "DESC", "EXPLAIN",
        "FETCH", "DECLARE", "CLOSE", "MOVE", "BEGIN", "START", "COMMIT", "END",
        "ROLLBACK", "ABORT", "SAVEPOINT", "RELEASE", "SET", "RESET", "LISTEN",
        "UNLISTEN", "NOTIFY", "PREPARE", "DEALLOCATE", "LOCK", "UNLOCK", "USE",
        "HELP", "CHECKPOINT"
    };
    return std::ranges::any_of(starters, [word](std::string_view kw) {
        return sql_ascii_iequals(word, kw);
    });
}

enum class table_context {
    factor,
    target,
};

[[nodiscard]] bool read_table_reference(
    std::string_view& sql,
    std::vector<std::string>& out_tags,
    db_driver dialect,
    table_context context,
    std::span<const cte_binding> cte_names,
    bool* saw_ambiguous) {
    std::string_view remaining = sql;
    skip_optional_only(remaining, dialect, saw_ambiguous);
    // PostgreSQL also accepts current_database.schema.table. The database
    // is already in the cache namespace; keep the last two components.
    sql_token schema;
    sql_token table;
    for (;;) {
        table = next_sql_token(remaining, dialect, saw_ambiguous);
        if (table.kind_ != sql_token::kind_type::word && table.kind_ != sql_token::kind_type::quoted_identifier) {
            return false;
        }
        auto probe = remaining;
        const auto peek = next_sql_token(probe, dialect, saw_ambiguous);
        if (!peek.is_punct(".")) {
            sql = remaining;
            // FROM fn(...) has unknown dependencies. On an INSERT or CREATE
            // target the same parenthesis introduces a column list.
            if (context == table_context::factor && peek.is_punct("(")) {
                return false;
            }
            break;
        }
        schema = table;
        remaining = probe;
    }
    if (!schema.text_.empty()) {
        push_normalized_table_tag(out_tags, schema, table);
        return true;
    }
    for (const auto& cte : cte_names) {
        // Quoted identifiers may be case-sensitive. A redundant tag is
        // safe; mistaking a real table for a differently cased CTE is not.
        if ((!cte.defining_ || cte.recursive_) && table.kind_ == cte.name_.kind_ &&
            (table.kind_ == sql_token::kind_type::word ? sql_ascii_iequals(table.text_, cte.name_.text_) : table.text_ == cte.name_.text_)) {
            return true;
        }
    }
    push_normalized_table_tag(out_tags, {}, table);
    return true;
}

template <typename stop_pred_type>
[[nodiscard]] sql_token parse_write_table_list(
    std::string_view& cursor,
    std::vector<std::string>& out_tags,
    bool& out_wildcard,
    db_driver dialect,
    stop_pred_type is_stop_word) {
    std::size_t depth = 0;
    std::vector<std::size_t> table_groups;
    bool found_any = false;
    auto read_factor = [&]() {
        for (;;) {
            skip_optional_only(cursor, dialect, &out_wildcard);
            std::string_view probe = cursor;
            const auto next = next_sql_token(probe, dialect, &out_wildcard);
            if (next.is_punct("(")) {
                cursor = probe;
                ++depth;
                std::string_view inside = cursor;
                if (is_subquery_starter(next_sql_token(inside, dialect))) {
                    return;
                }
                // MariaDB allows a comma-separated table list inside a join
                // factor. Commas in ON expressions are not table separators.
                table_groups.push_back(depth);
                continue;
            }
            if (read_table_reference(cursor, out_tags, dialect, table_context::factor, {}, &out_wildcard)) {
                found_any = true;
            } else {
                out_wildcard = true;
            }
            return;
        }
    };
    read_factor();
    bool after_dot = false;
    for (;;) {
        auto probe = cursor;
        const auto tok = next_sql_token(probe, dialect, &out_wildcard);
        // MariaDB permits unquoted keywords after a qualifier. An ON
        // expression such as a.set = b.id cannot end the target list.
        const bool qualified = std::exchange(after_dot, tok.is_punct("."));
        const bool stop = !qualified && depth == 0 && tok.kind_ == sql_token::kind_type::word && is_stop_word(tok.text_);
        if (stop || tok.ends_statement() || (depth == 0 && tok.is_punct(")"))) {
            // Leave statement and enclosing expression delimiters to the outer scan.
            if (stop || tok.kind_ == sql_token::kind_type::eof) {
                cursor = probe;
            }
            if (!found_any) {
                out_wildcard = true;
            }
            return tok;
        }
        cursor = probe;
        if (tok.is_punct("(")) {
            ++depth;
        } else if (tok.is_punct(")")) {
            if (!table_groups.empty() && table_groups.back() == depth) {
                table_groups.pop_back();
            }
            --depth;
        } else if ((tok.is_punct(",") && (depth == 0 || (!table_groups.empty() && table_groups.back() == depth))) || (!qualified && (tok.is_word("JOIN") || tok.is_word("STRAIGHT_JOIN")))) {
            read_factor();
        }
    }
}

}  // namespace

bool extract_sql_read_tags(std::string_view cursor, std::vector<std::string>& out_tags, db_driver dialect) {
    bool ambiguous = false;
    std::vector<cte_binding> cte_names;
    std::vector<std::size_t> from_depths;
    std::size_t paren_depth = 0;
    bool at_query_start = true;
    bool after_dot = false;

    auto consume_table_factor = [&]() {
        for (;;) {
            std::string_view probe = cursor;
            auto next = next_sql_token(probe, dialect, &ambiguous);
            if (next.is_word("LATERAL")) {
                cursor = probe;
                continue;
            }
            skip_optional_only(cursor, dialect, &ambiguous);
            probe = cursor;
            next = next_sql_token(probe, dialect, &ambiguous);
            if (next.is_punct("(")) {
                cursor = probe;
                ++paren_depth;
                std::string_view inside = cursor;
                if (is_subquery_starter(next_sql_token(inside, dialect, &ambiguous))) {
                    // This factor consumed the opening parenthesis before the
                    // main scan could mark TABLE as a query starter.
                    at_query_start = true;
                    return;
                }
                if (from_depths.empty() || from_depths.back() != paren_depth) {
                    from_depths.push_back(paren_depth);
                }
                continue;
            }
            if (!read_table_reference(cursor, out_tags, dialect, table_context::factor, cte_names, &ambiguous)) {
                ambiguous = true;
            }
            return;
        }
    };

    sql_token token = next_sql_token(cursor, dialect, &ambiguous);
    while (token.kind_ != sql_token::kind_type::eof) {
        if (token.kind_ == sql_token::kind_type::punct) {
            if (token.text_ == "(") {
                ++paren_depth;
                at_query_start = true;
            } else if (token.text_ == ")" && paren_depth > 0) {
                --paren_depth;
                at_query_start = false;
                while (!from_depths.empty() && from_depths.back() > paren_depth) {
                    from_depths.pop_back();
                }
                while (!cte_names.empty() && cte_names.back().depth_ > paren_depth) {
                    cte_names.pop_back();
                }
                if (!cte_names.empty() && cte_names.back().depth_ == paren_depth && cte_names.back().defining_) {
                    auto& binding = cte_names.back();
                    binding.defining_ = false;
                    auto probe = cursor;
                    const auto sep = next_sql_token(probe, dialect);
                    if (sep.is_punct(",") && enter_cte(probe, cte_names, paren_depth, binding.recursive_, dialect)) {
                        cursor = probe;
                        ++paren_depth;
                    }
                    at_query_start = true;
                }
            } else if (token.text_ == ";") {
                if (paren_depth == 0) {
                    from_depths.clear();
                    at_query_start = true;
                }
            } else if (token.text_ == "," && !from_depths.empty() && from_depths.back() == paren_depth) {
                at_query_start = false;
                consume_table_factor();
            } else {
                at_query_start = false;
            }
        } else if (token.kind_ == sql_token::kind_type::word && !after_dot) {
            const bool query_start = std::exchange(at_query_start, false);
            // A raw subquery can acquire locks independently of the outer
            // builder. A cache hit must never skip that operation.
            if (token.is_word("FOR")) {
                auto probe = cursor;
                const auto mode = next_sql_token(probe, dialect);
                if (mode.is_word("UPDATE") || mode.is_word("SHARE") ||
                    (mode.is_word("KEY") && next_sql_token(probe, dialect).is_word("SHARE")) ||
                    (mode.is_word("NO") && next_sql_token(probe, dialect).is_word("KEY") && next_sql_token(probe, dialect).is_word("UPDATE"))) {
                    return false;
                }
                // MariaDB FOR SYSTEM_TIME belongs to the table factor;
                // a following comma can still introduce another dependency.
            } else if (token.is_word("LOCK")) {
                auto probe = cursor;
                if (dialect == db_driver::mariadb && next_sql_token(probe, dialect).is_word("IN") && next_sql_token(probe, dialect).is_word("SHARE") && next_sql_token(probe, dialect).is_word("MODE")) {
                    return false;
                }
            } else if (sql_ascii_iequals(token.text_, "WITH")) {
                auto probe = cursor;
                const auto modifier = next_sql_token(probe, dialect);
                const bool recursive = modifier.is_word("RECURSIVE");
                if (!recursive) {
                    probe = cursor;
                }
                if (enter_cte(probe, cte_names, paren_depth, recursive, dialect)) {
                    cursor = probe;
                    ++paren_depth;
                    at_query_start = true;
                }
            } else if (query_start && sql_ascii_iequals(token.text_, "TABLE")) {
                consume_table_factor();
            } else if (sql_ascii_iequals(token.text_, "UNION") || sql_ascii_iequals(token.text_, "INTERSECT") || sql_ascii_iequals(token.text_, "EXCEPT")) {
                if (!from_depths.empty() && from_depths.back() == paren_depth) {
                    from_depths.pop_back();
                }
                at_query_start = true;
            } else if (query_start && (sql_ascii_iequals(token.text_, "ALL") || sql_ascii_iequals(token.text_, "DISTINCT"))) {
                at_query_start = true;
            } else if (sql_ascii_iequals(token.text_, "FROM")) {
                if (from_depths.empty() || from_depths.back() != paren_depth) {
                    from_depths.push_back(paren_depth);
                }
                consume_table_factor();
            } else if (sql_ascii_iequals(token.text_, "JOIN") || sql_ascii_iequals(token.text_, "STRAIGHT_JOIN")) {
                consume_table_factor();
            } else if (!from_depths.empty() && from_depths.back() == paren_depth && is_from_clause_terminator(token.text_)) {
                from_depths.pop_back();
            }
        } else {
            at_query_start = false;
        }
        // A qualified column such as a.order in a JOIN condition is not
        // a clause boundary, even when its name is an unquoted keyword.
        after_dot = token.is_punct(".");
        token = next_sql_token(cursor, dialect, &ambiguous);
    }
    dedup_sorted_tags(out_tags);
    return !ambiguous;
}

void extract_sql_write_tags(std::string_view cursor, std::vector<std::string>& out_tags, bool& out_wildcard, db_driver dialect) {
    out_wildcard = false;
    const auto consume_word = [&](std::string_view word) {
        auto probe = cursor;
        if (!next_sql_token(probe, dialect, &out_wildcard).is_word(word)) {
            return false;
        }
        cursor = probe;
        return true;
    };
    const auto read_target = [&] {
        if (read_table_reference(cursor, out_tags, dialect, table_context::target, {}, &out_wildcard)) {
            return true;
        }
        out_wildcard = true;
        return false;
    };
    std::size_t paren_depth = 0;
    bool at_statement_start = true;
    sql_token prev_token{};
    for (auto token = next_sql_token(cursor, dialect, &out_wildcard); token.kind_ != sql_token::kind_type::eof; token = next_sql_token(cursor, dialect, &out_wildcard)) {
        if (token.kind_ == sql_token::kind_type::punct) {
            if (token.text_ == "(") {
                ++paren_depth;
            } else if (token.text_ == ")" && paren_depth > 0) {
                --paren_depth;
            } else if (token.text_ == ";" && paren_depth == 0) {
                at_statement_start = true;
            } else if (at_statement_start) {
                out_wildcard = true;
                at_statement_start = false;
            }
        } else if (token.kind_ == sql_token::kind_type::word) {
            const bool stmt_start = std::exchange(at_statement_start, false);
            const bool after_dml_modifier = prev_token.kind_ == sql_token::kind_type::word &&
                (sql_ascii_iequals(prev_token.text_, "FOR") || sql_ascii_iequals(prev_token.text_, "KEY") ||
                    sql_ascii_iequals(prev_token.text_, "DO") || sql_ascii_iequals(prev_token.text_, "ON") ||
                    sql_ascii_iequals(prev_token.text_, "BEFORE") || sql_ascii_iequals(prev_token.text_, "AFTER") ||
                    sql_ascii_iequals(prev_token.text_, "INSTEAD"));

            if (sql_ascii_iequals(token.text_, "INSERT") || sql_ascii_iequals(token.text_, "REPLACE")) {
                if (!after_dml_modifier) {
                    std::string_view probe = cursor;
                    auto next_tok = next_sql_token(probe, dialect, &out_wildcard);
                    while (dialect != db_driver::postgresql && (next_tok.is_word("IGNORE") || next_tok.is_word("LOW_PRIORITY") || next_tok.is_word("HIGH_PRIORITY") || next_tok.is_word("DELAYED"))) {
                        cursor = probe;
                        next_tok = next_sql_token(probe, dialect, &out_wildcard);
                    }
                    if (next_tok.is_word("INTO")) {
                        cursor = probe;
                    }
                    read_target();
                }
            } else if (sql_ascii_iequals(token.text_, "UPDATE")) {
                if (!after_dml_modifier) {
                    std::string_view probe = cursor;
                    auto next_tok = next_sql_token(probe, dialect, &out_wildcard);
                    while (dialect != db_driver::postgresql && (next_tok.is_word("LOW_PRIORITY") || next_tok.is_word("IGNORE"))) {
                        cursor = probe;
                        next_tok = next_sql_token(probe, dialect, &out_wildcard);
                    }
                    const auto stopped = parse_write_table_list(cursor, out_tags, out_wildcard, dialect, [](std::string_view word) noexcept {
                        return sql_ascii_iequals(word, "SET");
                    });
                    if (!stopped.is_word("SET")) {
                        out_wildcard = true;
                    }
                }
            } else if (sql_ascii_iequals(token.text_, "DELETE")) {
                if (!after_dml_modifier) {
                    std::string_view probe = cursor;
                    auto next_tok = next_sql_token(probe, dialect, &out_wildcard);
                    while (!next_tok.ends_statement() && !next_tok.is_word("FROM")) {
                        cursor = probe;
                        next_tok = next_sql_token(probe, dialect, &out_wildcard);
                    }
                    if (next_tok.is_word("FROM")) {
                        cursor = probe;
                        const auto stopped = parse_write_table_list(cursor, out_tags, out_wildcard, dialect, [](std::string_view word) noexcept {
                            return sql_ascii_iequals(word, "WHERE") || sql_ascii_iequals(word, "USING") || sql_ascii_iequals(word, "ORDER") || sql_ascii_iequals(word, "LIMIT") || sql_ascii_iequals(word, "RETURNING");
                        });
                        // PostgreSQL USING lists only sources; MariaDB may
                        // resolve a target alias through its USING clause.
                        if (stopped.is_word("USING") && dialect != db_driver::postgresql) {
                            (void)parse_write_table_list(cursor, out_tags, out_wildcard, dialect, [](std::string_view word) noexcept {
                                return sql_ascii_iequals(word, "WHERE") || sql_ascii_iequals(word, "ORDER") || sql_ascii_iequals(word, "LIMIT") || sql_ascii_iequals(word, "RETURNING");
                            });
                        }
                    } else {
                        out_wildcard = true;
                    }
                }
            } else if (sql_ascii_iequals(token.text_, "MERGE")) {
                if (!after_dml_modifier) {
                    consume_word("INTO");
                    read_target();
                }
            } else if (stmt_start && sql_ascii_iequals(token.text_, "TRUNCATE")) {
                consume_word("TABLE");
                while (read_target()) {
                    auto probe = cursor;
                    auto sep = next_sql_token(probe, dialect, &out_wildcard);
                    if (sep.is_punct("*")) {
                        // Inheritance can truncate unnamed descendants.
                        out_wildcard = true;
                        cursor = probe;
                        sep = next_sql_token(probe, dialect, &out_wildcard);
                    }
                    if (!sep.is_punct(",")) {
                        // CASCADE and dialect-specific tails can affect other tables.
                        out_wildcard |= !sep.ends_statement();
                        break;
                    }
                    cursor = probe;
                }
            } else if (stmt_start && sql_ascii_iequals(token.text_, "RENAME")) {
                if (!consume_word("TABLE")) {
                    out_wildcard = true;
                } else {
                    while (read_target()) {
                        if (!next_sql_token(cursor, dialect, &out_wildcard).is_word("TO")) {
                            out_wildcard = true;
                            break;
                        }
                        if (!read_target()) {
                            break;
                        }
                        auto probe = cursor;
                        if (!next_sql_token(probe, dialect, &out_wildcard).is_punct(",")) {
                            break;
                        }
                        cursor = probe;
                    }
                }
            } else if (stmt_start && sql_ascii_iequals(token.text_, "ALTER")) {
                if (!consume_word("TABLE")) {
                    out_wildcard = true;
                } else {
                    if (consume_word("IF")) {
                        (void)next_sql_token(cursor, dialect, &out_wildcard);
                    }
                    read_target();
                    // RENAME [TO|AS] adds a target; SET SCHEMA can change its qualified name.
                    for (;;) {
                        auto probe = cursor;
                        const auto tail = next_sql_token(probe, dialect, &out_wildcard);
                        if (tail.ends_statement()) {
                            break;
                        }
                        cursor = probe;
                        if (tail.is_word("RENAME")) {
                            const auto target = next_sql_token(probe, dialect, &out_wildcard);
                            if (target.is_word("TO") || target.is_word("AS")) {
                                cursor = probe;
                                read_target();
                            } else if (dialect == db_driver::mariadb && !target.is_word("COLUMN") && !target.is_word("INDEX") && !target.is_word("KEY")) {
                                // MariaDB permits ALTER TABLE old RENAME new.
                                read_target();
                            }
                        } else if (dialect == db_driver::postgresql && tail.is_word("INHERIT")) {
                            // Both INHERIT and NO INHERIT change the rows
                            // visible through reads of the parent.
                            read_target();
                        } else if (dialect == db_driver::mariadb && tail.is_word("TABLE")) {
                            // EXCHANGE PARTITION ... WITH TABLE and CONVERT
                            // TABLE ... TO PARTITION also change the other table.
                            read_target();
                        } else if (tail.is_word("SET") && next_sql_token(probe, dialect, &out_wildcard).is_word("SCHEMA")) {
                            out_wildcard = true;
                        }
                    }
                }
            } else if (stmt_start && (sql_ascii_iequals(token.text_, "DROP") || sql_ascii_iequals(token.text_, "CREATE"))) {
                const bool create = sql_ascii_iequals(token.text_, "CREATE");
                auto probe = cursor;
                auto next = next_sql_token(probe, dialect, &out_wildcard);
                while (next.is_word("TEMP") || next.is_word("TEMPORARY") || (create && (next.is_word("OR") || next.is_word("REPLACE") || next.is_word("UNLOGGED")))) {
                    cursor = probe;
                    next = next_sql_token(probe, dialect, &out_wildcard);
                }
                if (!next.is_word("TABLE")) {
                    out_wildcard = true;
                } else {
                    cursor = probe;
                    if (consume_word("IF")) {
                        // CREATE TABLE IF NOT EXISTS; DROP TABLE IF EXISTS.
                        if (create) {
                            (void)next_sql_token(cursor, dialect, &out_wildcard);
                        }
                        (void)next_sql_token(cursor, dialect, &out_wildcard);
                    }
                    if (create) {
                        read_target();
                    } else {
                        while (read_target()) {
                            probe = cursor;
                            const auto sep = next_sql_token(probe, dialect, &out_wildcard);
                            if (sep.is_word("RESTRICT")) {
                                cursor = probe;
                                break;
                            }
                            if (!sep.is_punct(",")) {
                                out_wildcard |= !sep.ends_statement();
                                break;
                            }
                            cursor = probe;
                        }
                    }
                }
            } else if (stmt_start && sql_ascii_iequals(token.text_, "COMMIT")) {
                auto probe = cursor;
                const auto next = next_sql_token(probe, dialect, &out_wildcard);
                if (next.is_word("PREPARED")) {
                    // The writes were prepared on a potentially different connection.
                    out_wildcard = true;
                }
            } else if (stmt_start && !is_non_write_statement_starter(token.text_)) {
                out_wildcard = true;
            } else if (!stmt_start && dialect != db_driver::mariadb && paren_depth == 0 && !prev_token.is_punct(".") && sql_ascii_iequals(token.text_, "INTO")) {
                // PostgreSQL `SELECT ... INTO [LOCAL|GLOBAL] [TEMPORARY|TEMP|UNLOGGED] [TABLE] target`
                // creates and populates `target`.
                auto probe = cursor;
                auto next = next_sql_token(probe, dialect, &out_wildcard);
                if (next.is_word("LOCAL") || next.is_word("GLOBAL")) {
                    auto after_scope = probe;
                    const auto scope_next = next_sql_token(after_scope, dialect, &out_wildcard);
                    if (scope_next.is_word("TEMP") || scope_next.is_word("TEMPORARY")) {
                        cursor = probe;
                        next = next_sql_token(probe, dialect, &out_wildcard);
                    }
                }
                if (next.is_word("TEMP") || next.is_word("TEMPORARY") || next.is_word("UNLOGGED")) {
                    auto after_mod = probe;
                    const auto mod_next = next_sql_token(after_mod, dialect, &out_wildcard);
                    const bool is_modifier = mod_next.is_word("TABLE") ||
                        mod_next.kind_ == sql_token::kind_type::quoted_identifier ||
                        (mod_next.kind_ == sql_token::kind_type::word && !mod_next.is_word("FROM") && !is_from_clause_terminator(mod_next.text_));
                    if (is_modifier) {
                        cursor = probe;
                    }
                }
                consume_word("TABLE");
                read_target();
            } else if (!stmt_start && (sql_ascii_iequals(token.text_, "CALL") || sql_ascii_iequals(token.text_, "EXECUTE"))) {
                out_wildcard = true;
            }
        } else if (at_statement_start) {
            out_wildcard = true;
            at_statement_start = false;
        }
        prev_token = token;
    }
    dedup_sorted_tags(out_tags);
}

}  // namespace ruvia::detail
