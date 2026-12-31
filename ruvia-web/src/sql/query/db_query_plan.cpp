#include "sql/query/db_query_plan.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/db_query.h"
#include "ruvia/db_result.h"
#include "ruvia/timeout_duration.h"
#include "sql/cache/db_query_cache.h"
#include "sql/execution/db_pool.h"
#include "sql/query/db_compiled_plan.h"
#include "sql/query/db_query_storage.h"
#include "sql/query/db_sql_lexer.h"

namespace ruvia::detail {

prepared_db_statement prepare_compiled_statement(db_compiled_plan&& compiled) {
    prepared_db_statement statement{std::move(compiled.statement_).take_sql(), std::move(compiled.statement_).take_params()};
    if (!compiled.has_opaque_sql_) {
        const bool wildcard = compiled.effect_ == db_statement_effect::ddl || compiled.effect_ == db_statement_effect::transaction_control;
        statement.precomputed_writes_ = db_write_set{std::move(compiled.write_tables_), wildcard};
    }
    return statement;
}

void prepared_db_statement::collect_writes(db_write_set& writes, db_driver dialect) {
    if (precomputed_writes_) {
        writes.merge_from(std::move(*precomputed_writes_));
    } else {
        writes.collect(sql_, dialect);
    }
}

void db_write_set::collect(std::string_view sql, db_driver dialect) {
    const auto has_word_hint = [](std::string_view text, std::string_view word) noexcept {
        if (text.size() < word.size()) {
            return false;
        }
        for (std::size_t i = 0; i + word.size() <= text.size(); ++i) {
            if ((i == 0 || !is_sql_ident_char(text[i - 1])) &&
                (i + word.size() == text.size() || !is_sql_ident_char(text[i + word.size()])) &&
                sql_ascii_iequals(text.substr(i, word.size()), word)) {
                return true;
            }
        }
        return false;
    };
    if (sql_ascii_iequals(leading_sql_keyword(sql, dialect), "SELECT") && sql.find(';') == sql.npos && sql.find("/*!") == sql.npos && sql.find("/*M!") == sql.npos &&
        (dialect == db_driver::mariadb || !has_word_hint(sql, "INTO"))) {
        return;
    }
    bool wildcard = false;
    extract_sql_write_tags(sql, tables_, wildcard, dialect);
    wildcard_ |= wildcard;
}

void db_write_set::merge_from(db_write_set&& other) {
    if (empty()) {
        *this = std::exchange(other, {});
        return;
    }
    wildcard_ |= other.wildcard_;
    for (auto& tag : other.tables_) {
        if (std::ranges::find(tables_, tag) == tables_.end()) {
            tables_.push_back(std::move(tag));
        }
    }
    other.tables_.clear();
    other.wildcard_ = false;
}

void validate_db_sql_text(std::string_view sql) {
    if (std::ranges::all_of(sql, is_sql_whitespace)) {
        throw std::invalid_argument("SQL must not be empty");
    }
    if (sql.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("SQL must not contain NUL bytes");
    }
}

prepared_db_statement prepare_db_statement(std::string_view sql, std::span<const db_value> params) {
    validate_db_sql_text(sql);
    return prepared_db_statement{std::string(sql), clone_db_values(params)};
}

prepared_db_statement prepare_db_statement(std::string_view sql, std::span<db_value> params) {
    validate_db_sql_text(sql);
    std::vector<db_value> owned;
    owned.reserve(params.size());
    for (auto& value : params) {
        owned.push_back(db_value_access::own(std::move(value)));
    }
    return prepared_db_statement{std::string(sql), std::move(owned)};
}

prepared_db_statement prepare_db_notify(std::string_view channel, std::string_view payload) {
    if (channel.empty()) {
        throw std::invalid_argument("database notify channel must not be empty");
    }
    const std::array<db_value, 2> params{db_value(channel), db_value(payload)};
    return prepared_db_statement{"SELECT \"pg_notify\"($1::text, $2::text)", clone_db_values(params)};
}

db_cache_policy::db_cache_policy(db_cache_options options) :
    id_(options.id_.view()) {
    if (options.duration_) {
        if (options.duration_->value() <= timeout_duration::duration_type::zero()) {
            throw std::invalid_argument("database query cache duration must be greater than zero");
        }
        duration_.emplace(ceil_milliseconds(options.duration_->value()));
    }
    tags_.reserve(options.tags_.size());
    for (auto tag : options.tags_) {
        tags_.emplace_back(tag);
    }
}

db_query_plan db_query_plan::prepare(const db_query& query, const db_query* count, const db_query_backend& backend, const db_cache_policy* cache, db_cache_shape shape) {
    const auto driver = db_pool_driver(backend.pool_);
    const auto prepare_step = [&](const db_query& input, db_cache_shape result_shape) {
        auto compiled = compile_db_query_plan(input, driver);
        if (!compiled.statement_.returns_rows()) {
            throw std::invalid_argument(count ? "query and count require statements that return rows" : "query requires a statement that returns rows");
        }
        db_query_step step;
        if (cache) {
            if (compiled.effect_ != db_statement_effect::pure_read) {
                throw std::invalid_argument("with_cache() requires a read-only query");
            }
            if (compiled.locks_rows_) {
                throw std::invalid_argument("with_cache() does not support row-locking queries");
            }
            step.cache_key_ = backend.cache_->key(cache->id_, result_shape, compiled.statement_, driver);
            step.cache_duration_ = cache->duration_;
            step.cache_tags_ = cache->tags_;
            if (!compiled.has_opaque_sql_) {
                step.precomputed_read_tags_.emplace(std::move(compiled.read_tables_));
            }
        }
        step.statement_ = prepare_compiled_statement(std::move(compiled));
        return step;
    };
    db_query_plan plan{prepare_step(query, shape), std::nullopt};
    if (count != nullptr) {
        plan.second_.emplace(prepare_step(*count, db_cache_shape::count));
    }
    return plan;
}

}  // namespace ruvia::detail
