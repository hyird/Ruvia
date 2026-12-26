#include "sql/cache/db_query_cache.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_query_result_cache.h"
#include "ruvia/failure_report.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_timer.h"
#include "sql/cache/db_query_cache_internal.h"

namespace ruvia::detail {

task<db_rows> db_cache_query::operator()(operation_options options) && {
    return query_db_backend(backend_, {std::move(sql_), std::move(params_)}, options, nullptr, policy_);
}

namespace {

// External tags (including SQL identifiers) must never alias the namespace
// or id fences. Escape the escape prefix itself to keep this mapping injective.
void escape_external_tag(std::string& text, std::size_t offset = 0) {
    const auto tag = std::string_view(text).substr(offset);
    if (tag == db_cache_global_generation_tag || tag.starts_with(db_cache_id_generation_tag_prefix) || tag.starts_with(':')) {
        text.insert(offset, 1, ':');
    }
}

[[nodiscard]] std::string normalized_generation_key(std::string_view prefix, std::string_view tag) {
    auto key = db_cache_generation_key(prefix, tag);
    const auto offset = key.size() - tag.size();
    http_ascii_lowercase_in_place(key.data() + offset, tag.size());
    escape_external_tag(key, offset);
    return key;
}

// Snapshot borrowed tags as final store keys before creating a cold task.
template <typename text_type>
std::vector<std::string> generation_keys(std::string_view prefix, std::span<const text_type> tags, bool include_global) {
    std::vector<std::string> keys;
    keys.reserve(tags.size() + (include_global ? 1U : 0U));
    if (include_global) {
        keys.push_back(db_cache_generation_key(prefix, db_cache_global_generation_tag));
    }
    for (const auto& tag : tags) {
        if (!tag.empty()) {
            keys.push_back(normalized_generation_key(prefix, tag));
        }
    }
    dedup_sorted_tags(keys);
    return keys;
}

[[nodiscard]] bool is_fatal_cache_error_code(const std::error_code& code) noexcept {
    return code == backend_error_code::cancelled || code == backend_error_code::closing || code == std::errc::operation_canceled;
}

void rethrow_unless_ignorable_cache_store_error(const std::exception_ptr& failure, const operation_deadline& deadline, bool ignore_errors) {
    try {
        std::rethrow_exception(failure);
    } catch (const std::system_error& error) {
        if (is_fatal_cache_error_code(error.code())) {
            throw;
        }
    } catch (const std::runtime_error&) {
    }
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    if (!ignore_errors) {
        std::rethrow_exception(failure);
    }
}

void require_generation_count(const db_cache_snapshot& snapshot, std::size_t count) {
    if (snapshot.generations_.size() != count) {
        throw db_error(backend_error_code::protocol_error, std::nullopt, "database query cache generation count mismatch");
    }
}

}  // namespace

db_query_cache_state::db_query_cache_state(
    const worker_ref& worker_value,
    std::shared_ptr<db_query_cache_store> store,
    const db_cache_config_storage& config,
    std::string prefix,
    bool tracks_redis_io_metrics,
    remove_batch_fn_type remove_batch) :
    worker_(worker_value),
    duration_(config.duration_),
    ignore_errors_(config.ignore_errors_),
    tracks_redis_io_metrics_(tracks_redis_io_metrics),
    prefix_(std::move(prefix)),
    store_(std::move(store)),
    remove_batch_(remove_batch),
    fills_(),
    fills_by_tag_(),
    maintenance_scope_(worker_value) {
    if (!store_) {
        throw std::invalid_argument("database query cache store must not be null");
    }
}

db_query_cache_state::~db_query_cache_state() = default;

class db_query_cache_state::fill_lead final {
public:
    fill_lead(db_query_cache_state& state, fill_pointer listed) :
        state_(state),
        fill_(std::move(listed)) {
        state_.fills_.emplace(std::string_view(fill_->key_), fill_);
        try {
            state_.index_fill_dependencies(*fill_);
        } catch (...) {
            state_.fills_.erase(std::string_view(fill_->key_));
            throw;
        }
    }
    fill_lead(const fill_lead&) = delete;
    fill_lead& operator=(const fill_lead&) = delete;
    ~fill_lead() {
        release_from_tables();
        fill_->done_.request_stop();
    }

    [[nodiscard]] fill& get() const noexcept {
        return *fill_;
    }

    void publish_result(const db_rows& rows) {
        release_from_tables();
        if (fill_->awaited_ && !fill_->invalidated_ && fill_.use_count() > 1) {
            fill_->shared_rows_.emplace(clone_db_rows(rows));
        }
    }

private:
    void release_from_tables() noexcept {
        if (!unlisted_) {
            unlisted_ = true;
            state_.unlist_fill(*fill_);
        }
    }

    db_query_cache_state& state_;
    fill_pointer fill_;
    bool unlisted_{false};
};

void db_query_cache_state::close_now() noexcept {
    // Write retirement outlives ordinary cache admission and cancellation.
    closed_ = true;
    stop_.request_stop();
}

task<void> db_query_cache_state::join() {
    co_await maintenance_scope_.join();
    // A Redis store owns a worker-bound executor. The last client reference
    // may drop on another thread once shutdown completes.
    store_.reset();
}

namespace {

task<void> invalidate_after_failure(task<void> cleanup, std::exception_ptr failure, const char* context) {
    try {
        co_await std::move(cleanup);
    } catch (...) {
        report_unhandled_failure(context, std::current_exception());
    }
    std::rethrow_exception(failure);
}

}  // namespace

std::optional<task<void>> settle_db_writes(db_query_cache_state* cache, const db_write_set& writes, request_io_metrics* io_metrics, std::exception_ptr failure, const char* context) {
    if (cache && !writes.empty()) {
        if (!failure) {
            return cache->invalidate_committed_writes(writes, io_metrics);
        }
        try {
            return invalidate_after_failure(cache->invalidate_committed_writes(writes, io_metrics), failure, context);
        } catch (...) {
            report_unhandled_failure(context, std::current_exception());
        }
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    return std::nullopt;
}

task<void> db_query_cache_state::run_scheduled_write_invalidation(db_query_cache_state& self, db_write_set owned_writes) {
    try {
        co_await self.invalidate_committed_writes(owned_writes, nullptr);
    } catch (...) {
        report_unhandled_failure("invalidating cache after dropped transaction implicit commit", std::current_exception());
    }
}

void db_query_cache_state::schedule_invalidate_writes(db_write_set writes) noexcept {
    if (writes.empty()) {
        return;
    }
    try {
        maintenance_scope_.spawn(run_scheduled_write_invalidation(*this, std::move(writes)));
    } catch (...) {
        report_unhandled_failure("scheduling cache invalidation after dropped transaction implicit commit", std::current_exception());
    }
}

void db_query_cache_state::require_open() const {
    if (closed_) {
        throw db_error(backend_error_code::closing, std::nullopt, "database query cache is closing");
    }
}

void db_query_cache_state::require_running(const stop_token& stop) const {
    if (stop.stop_requested()) {
        require_open();
        throw db_error(backend_error_code::cancelled, std::nullopt, "database query cache operation cancelled");
    }
}

void db_query_cache_state::check_wait(sleep_status status, const stop_source& signal, const stop_token& stop, const operation_deadline& deadline) const {
    require_running(stop);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    if (status == sleep_status::worker_stopping && !signal.stop_requested()) {
        throw db_error(backend_error_code::closing, std::nullopt, "database query cache is closing");
    }
}

void db_query_cache_state::index_fill_dependencies(fill& listed) {
    const auto tag_offset = prefix_.size() + db_cache_generation_prefix.size();
    std::size_t indexed_count = 0;
    try {
        for (const auto& gk : listed.gen_keys_) {
            const auto tag = std::string_view(gk).substr(tag_offset);
            if (tag == db_cache_global_generation_tag) {
                ++indexed_count;
                continue;
            }
            auto it = fills_by_tag_.find(tag);
            if (it == fills_by_tag_.end()) {
                it = fills_by_tag_.emplace(std::string(tag), std::vector<fill*>{}).first;
            }
            it->second.push_back(&listed);
            ++indexed_count;
        }
    } catch (...) {
        for (std::size_t index = 0; index < indexed_count; ++index) {
            const auto tag = std::string_view(listed.gen_keys_[index]).substr(tag_offset);
            if (tag == db_cache_global_generation_tag) {
                continue;
            }
            if (const auto it = fills_by_tag_.find(tag); it != fills_by_tag_.end()) {
                std::erase(it->second, &listed);
                if (it->second.empty()) {
                    fills_by_tag_.erase(it);
                }
            }
        }
        throw;
    }
}

void db_query_cache_state::unindex_fill_dependencies(const fill& ended) noexcept {
    const auto tag_offset = prefix_.size() + db_cache_generation_prefix.size();
    for (const auto& gk : ended.gen_keys_) {
        const auto tag = std::string_view(gk).substr(tag_offset);
        if (tag == db_cache_global_generation_tag) {
            continue;
        }
        const auto it = fills_by_tag_.find(tag);
        if (it == fills_by_tag_.end()) {
            continue;
        }
        auto& bucket = it->second;
        for (std::size_t index = 0; index < bucket.size(); ++index) {
            if (bucket[index] == &ended) {
                bucket[index] = bucket.back();
                bucket.pop_back();
                break;
            }
        }
        if (bucket.empty()) {
            fills_by_tag_.erase(it);
        }
    }
}

void db_query_cache_state::unlist_fill(const fill& ended) noexcept {
    unindex_fill_dependencies(ended);
    const auto it = fills_.find(ended.key_);
    if (it != fills_.end() && it->second.get() == &ended) {
        fills_.erase(it);
    }
}

void db_query_cache_state::invalidate_fills_by_generation_keys(std::span<const std::string> gen_keys) noexcept {
    if (fills_.empty()) {
        return;
    }
    const auto tag_offset = prefix_.size() + db_cache_generation_prefix.size();
    for (const auto& gk : gen_keys) {
        if (gk.size() >= tag_offset && std::string_view(gk).substr(tag_offset) == db_cache_global_generation_tag) {
            for (auto& [key_view, listed] : fills_) {
                (void)key_view;
                listed->invalidated_ = true;
            }
            return;
        }
    }
    for (const auto& gk : gen_keys) {
        if (gk.size() < tag_offset) {
            continue;
        }
        const auto tag = std::string_view(gk).substr(tag_offset);
        if (const auto it = fills_by_tag_.find(tag); it != fills_by_tag_.end()) {
            for (fill* const listed : it->second) {
                listed->invalidated_ = true;
            }
        }
    }
}

std::string db_query_cache_state::key(std::string_view id, db_cache_shape shape, const db_statement& statement, db_driver driver) const {
    return db_cache_key(prefix_, id, shape, statement.sql(), statement.params(), driver);
}

std::optional<db_table_generation> db_query_cache_state::table_generation(std::string_view table) const {
    require_open();
    if (table.empty()) {
        throw std::invalid_argument("database query cache table must not be empty");
    }
    const auto global = db_cache_generation_key(prefix_, db_cache_global_generation_tag);
    const auto key = normalized_generation_key(prefix_, table);
    const std::string_view keys[]{global, key};
    const auto snapshot = store_->get_shared(std::nullopt, keys);
    if (!snapshot) {
        return std::nullopt;
    }
    require_generation_count(*snapshot, std::size(keys));
    return db_table_generation{snapshot->generations_[0], snapshot->generations_[1]};
}

std::optional<db_rows> db_query_cache_state::consume_snapshot(lookup& read, db_cache_snapshot snapshot, std::span<const std::string> tags, const operation_options& options, const operation_deadline& deadline) const {
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    require_generation_count(snapshot, tags.size());
    // A miss or stale entry still fences the fill with this very same read.
    read.generations_.emplace(std::move(snapshot.generations_));
    if (!snapshot.value_) {
        return std::nullopt;
    }
    const auto frame = validate_db_cache_frame(*snapshot.value_, tags, *read.generations_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    if (!frame) {
        if (!ignore_errors_) {
            throw conversion_error(conversion_error::code_type::invalid_format, "invalid database query cache entry");
        }
        return std::nullopt;
    }
    if (!frame->tags_match_) {
        return std::nullopt;
    }
    return materialize_cached_rows(*frame, std::move(snapshot.value_));
}

std::optional<db_rows> db_query_cache_state::read_shared(lookup& read, std::string_view key, std::span<const std::string> tags, const operation_options& options, const operation_deadline& deadline) const {
    read.generations_.reset();
    try {
        if (auto snapshot = store_->get_shared(key, read.gen_key_views_)) {
            return consume_snapshot(read, std::move(*snapshot), tags, options, deadline);
        }
    } catch (...) {
        rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
        // An ignored failure is not a request for a second, asynchronous read.
        read.generations_.emplace();
    }
    return std::nullopt;
}

std::variant<db_rows, task<db_rows>> db_query_cache_state::wrap(
    std::optional<std::chrono::milliseconds> duration,
    std::string key,
    std::vector<std::string> entry_tags,
    db_cache_query database,
    operation_options options,
    operation_deadline deadline,
    std::optional<std::vector<std::string>> precomputed_read_tags) {
    require_open();
    require_running(options.stop_token_);
    lookup read;

    std::erase_if(entry_tags, [](const std::string& tag) {
        return tag.empty();
    });
    for (auto& tag : entry_tags) {
        http_ascii_lowercase_in_place(tag.data(), tag.size());
    }
    if (precomputed_read_tags.has_value()) {
        entry_tags.insert(
            entry_tags.end(),
            std::make_move_iterator(precomputed_read_tags->begin()),
            std::make_move_iterator(precomputed_read_tags->end()));
        dedup_sorted_tags(entry_tags);
    } else if (!extract_sql_read_tags(database.sql(), entry_tags, database.driver())) {
        // Explicit tags add dependencies; they cannot make ambiguous SQL cacheable.
        return query(std::move(key), duration.value_or(duration_), {}, std::move(read), std::move(database), std::move(options), deadline);
    }

    for (auto& tag : entry_tags) {
        escape_external_tag(tag);
    }
    entry_tags.emplace_back(db_cache_global_generation_tag);
    if (auto id_tag = try_extract_id_generation_tag(prefix_, key)) {
        entry_tags.push_back(std::move(*id_tag));
    }
    read.gen_keys_.reserve(entry_tags.size());
    read.gen_key_views_.reserve(entry_tags.size());
    for (const auto& tag : entry_tags) {
        read.gen_keys_.push_back(db_cache_generation_key(prefix_, tag));
        read.gen_key_views_.emplace_back(read.gen_keys_.back());
    }
    if (auto rows = read_shared(read, key, entry_tags, options, deadline)) {
        return std::move(*rows);
    }
    return query(std::move(key), duration.value_or(duration_), std::move(entry_tags), std::move(read), std::move(database), std::move(options), deadline);
}

task<db_rows> db_query_cache_state::query(
    std::string key,
    std::chrono::milliseconds duration,
    std::vector<std::string> entry_tags,
    lookup read,
    db_cache_query database,
    operation_options caller_options,
    operation_deadline deadline) {
    const linked_operation_options linked(caller_options, stop_.token());
    const operation_options& options = linked.options();
    require_running(options.stop_token_);
    if (entry_tags.empty()) {
        co_return co_await std::move(database)(options);
    }
    auto& gen_keys = read.gen_keys_;
    const auto& gen_key_views = read.gen_key_views_;
    for (;;) {
        if (!read.generations_) {
            try {
                auto snapshot = co_await store_->get(key, gen_key_views, remaining_cache_options(options, deadline));
                if (auto rows = consume_snapshot(read, std::move(snapshot), entry_tags, options, deadline)) {
                    co_return std::move(*rows);
                }
            } catch (...) {
                rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
                read.generations_.emplace();
            }
        }
        require_running(options.stop_token_);
        const auto running = fills_.find(key);
        if (running == fills_.end()) {
            break;
        }
        const auto joined = running->second;
        // A store operation can already have validated remotely while its
        // reply is in flight. Only earlier waiters can share that validation.
        const bool may_share = joined->phase_ == fill::phase::reading && !joined->invalidated_;
        if (may_share) {
            joined->awaited_ = true;
        }
        const auto& signal = joined->done_;
        const stop_group wake{options.stop_token_, signal.token()};
        const auto woken = co_await sleep_until(worker_, deadline.deadline().value_or((std::chrono::steady_clock::time_point::max)()), wake.token());
        check_wait(woken, signal, options.stop_token_, deadline);
        if (may_share && !joined->invalidated_ && joined->shared_rows_.has_value() && joined->gen_keys_ == gen_keys) {
            if (joined.use_count() == 1) {
                co_return std::move(*joined->shared_rows_);
            }
            co_return clone_db_rows(*joined->shared_rows_);
        }
        if (auto rows = read_shared(read, key, entry_tags, options, deadline)) {
            co_return std::move(*rows);
        }
    }

    // Moving the vector into the fill preserves its elements and gen_key_views.
    fill_lead lead(*this, std::make_shared<fill>(std::move(key), std::move(gen_keys)));
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }

    const auto& read_gens = *read.generations_;
    auto rows = co_await std::move(database)(db_remaining_options(options, deadline));
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }

    const auto elapsed = std::chrono::floor<std::chrono::milliseconds>(std::chrono::steady_clock::now() - read.started_);
    auto& filled = lead.get();
    if (filled.invalidated_ || read_gens.size() != filled.gen_keys_.size() || (elapsed >= duration && !filled.awaited_)) {
        co_return rows;
    }

    const std::size_t exact_entry_size = compute_db_cache_entry_size(entry_tags, rows);
    const bool write_to_store = elapsed < duration && store_->accepts_entry_size(exact_entry_size, read_gens.size());
    if (!write_to_store) {
        if (!filled.awaited_) {
            co_return rows;
        }
        // No CAS will check the snapshot. Validate it once for the readers
        // already waiting; without a match they must run a fresh lookup.
        filled.phase_ = fill::phase::checking;
        bool current = false;
        try {
            auto snapshot = store_->get_shared(std::nullopt, gen_key_views);
            if (!snapshot) {
                snapshot = co_await store_->get(std::nullopt, gen_key_views, remaining_cache_options(options, deadline));
            }
            require_generation_count(*snapshot, read_gens.size());
            current = snapshot->generations_ == read_gens;
        } catch (...) {
            rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
        }
        require_running(options.stop_token_);
        if (deadline.expired()) {
            throw_db_cache_timeout();
        }
        if (!current || filled.invalidated_) {
            co_return rows;
        }
        lead.publish_result(rows);
        co_return rows;
    }

    auto encoded_bytes = encode_db_cache_entry(entry_tags, read_gens, rows, exact_entry_size);
    std::vector<db_cache_generation_expectation> expectations;
    expectations.reserve(filled.gen_keys_.size());
    for (std::size_t index = 0; index < filled.gen_keys_.size(); ++index) {
        expectations.push_back({filled.gen_keys_[index], read_gens[index]});
    }
    filled.phase_ = fill::phase::writing;
    bool stored = false;
    try {
        stored = co_await store_->compare_and_set(filled.key_, std::move(encoded_bytes), duration - elapsed, expectations, remaining_cache_options(options, deadline));
    } catch (...) {
        rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
    }
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    if (stored) {
        lead.publish_result(rows);
    }
    co_return rows;
}

task<void> db_query_cache_state::invalidate(
    std::optional<std::vector<std::string>> keys,
    std::vector<std::string> id_gen_keys,
    request_io_metrics* io_metrics,
    operation_options caller_options,
    stop_token request_stop) {
    const linked_operation_options linked(caller_options, stop_.token(), request_stop);
    const operation_options& options = linked.options();
    scoped_request_io_timer timer(tracks_redis_io_metrics_ ? io_metrics : nullptr, "redis");
    const operation_deadline deadline(options.timeout_);
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    if (keys && keys->empty()) {
        co_return;
    }
    {
        std::vector<fill_pointer> writes;
        const auto invalidate_fill = [this, &writes](const fill_pointer& listed) {
            if (listed->phase_ == fill::phase::writing) {
                writes.push_back(listed);
            }
            listed->invalidated_ = true;
            if (listed->phase_ != fill::phase::writing) {
                unindex_fill_dependencies(*listed);
                return true;
            }
            return false;
        };
        if (keys) {
            for (const auto& key : *keys) {
                const auto it = fills_.find(key);
                if (it != fills_.end() && invalidate_fill(it->second)) {
                    fills_.erase(it);
                }
            }
        } else {
            std::erase_if(fills_, [&](const auto& item) {
                return invalidate_fill(item.second);
            });
        }
        for (const auto& writer : writes) {
            const auto& signal = writer->done_;
            if (!signal.stop_requested()) {
                const stop_group wake{options.stop_token_, signal.token()};
                const auto woken = co_await sleep_until(worker_, deadline.deadline().value_or((std::chrono::steady_clock::time_point::max)()), wake.token());
                check_wait(woken, signal, options.stop_token_, deadline);
            }
        }
    }
    require_running(options.stop_token_);
    try {
        if (keys) {
            const std::vector<std::string_view> id_gen_views(id_gen_keys.begin(), id_gen_keys.end());
            co_await store_->advance_generations(id_gen_views, remaining_cache_options(options, deadline));
            require_running(options.stop_token_);
            if (remove_batch_ != nullptr) {
                co_await remove_batch_(*store_, *keys, options, deadline);
            } else {
                for (const auto& key : *keys) {
                    co_await store_->remove(key, remaining_cache_options(options, deadline));
                }
            }
        } else {
            const auto global_key = db_cache_generation_key(prefix_, db_cache_global_generation_tag);
            const std::string_view global_view[]{global_key};
            co_await store_->advance_generations(std::span<const std::string_view>(global_view), remaining_cache_options(options, deadline));
            // Generation keys are permanent: deleting even the global counter
            // would let a remote fill that observed zero pass its CAS again.
            std::string entry_prefix;
            entry_prefix.reserve(prefix_.size() + (std::max)(db_cache_id_entry_prefix.size(), db_cache_sql_entry_prefix.size()));
            entry_prefix.append(prefix_);
            for (const auto kind : {db_cache_id_entry_prefix, db_cache_sql_entry_prefix}) {
                entry_prefix.resize(prefix_.size());
                entry_prefix.append(kind);
                co_await store_->clear_prefix(entry_prefix, remaining_cache_options(options, deadline));
            }
        }
    } catch (...) {
        rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, false);
    }
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
}

task<void> db_query_cache_state::invalidate_tags(std::span<const std::string_view> tags, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    return advance_generations(generation_keys(prefix_, tags, false), false, io_metrics, std::move(options), std::move(request_stop));
}

task<void> db_query_cache_state::advance_generations(std::vector<std::string> gen_keys, bool ignore_errors, request_io_metrics* io_metrics, operation_options caller_options, stop_token request_stop, invalidation_context context) {
    const bool ordinary = context == invalidation_context::ordinary;
    if (ordinary) {
        require_open();
    }
    if (gen_keys.empty()) {
        co_return;
    }
    const linked_operation_options linked(caller_options, ordinary ? stop_.token() : stop_token{}, request_stop);
    const operation_options& options = linked.options();
    scoped_request_io_timer timer(tracks_redis_io_metrics_ ? io_metrics : nullptr, "redis");
    const operation_deadline deadline(options.timeout_);
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }

    invalidate_fills_by_generation_keys(gen_keys);

    const std::vector<std::string_view> key_views(gen_keys.begin(), gen_keys.end());

    try {
        co_await store_->advance_generations(key_views, remaining_cache_options(options, deadline));
    } catch (...) {
        rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors);
    }
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
}

task<void> db_query_cache_state::invalidate_committed_writes(const db_write_set& writes, request_io_metrics* io_metrics) {
    // Neither a caller deadline nor cache shutdown can undo database durability.
    return advance_generations(generation_keys(prefix_, std::span<const std::string>(writes.tables_), writes.wildcard_),
        ignore_errors_, io_metrics, {.timeout_ = std::chrono::seconds(5)}, {}, invalidation_context::committed_write);
}

task<void> db_query_cache_state::remove(std::span<const std::string_view> ids, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    require_open();
    auto keys = build_db_cache_id_invalidation_keys(prefix_, ids);
    return invalidate(std::move(keys.shape_keys_), std::move(keys.id_gen_keys_), io_metrics, std::move(options), std::move(request_stop));
}

task<void> db_query_cache_state::clear(request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    require_open();
    return invalidate(std::nullopt, {}, io_metrics, std::move(options), std::move(request_stop));
}

}  // namespace ruvia::detail

namespace ruvia {

db_query_result_cache::db_query_result_cache(detail::db_query_cache_state& state_value, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) noexcept :
    state_(&state_value),
    io_metrics_(io_metrics),
    options_(std::move(options)),
    request_stop_(std::move(request_stop)),
    registration_(scope, *this) {}

db_query_result_cache::db_query_result_cache(const db_query_result_cache& other) noexcept :
    state_(other.state_),
    io_metrics_(other.io_metrics_),
    options_(other.options_),
    request_stop_(other.request_stop_),
    registration_(other.registration_, *this) {}

void db_query_result_cache::expire_capability() noexcept {
    state_ = nullptr;
    io_metrics_ = nullptr;
    options_ = {};
    request_stop_ = {};
}

std::optional<db_table_generation> db_query_result_cache::table_generation(std::string_view table) const {
    registration_.require_active();
    return state_->table_generation(table);
}

task<void> db_query_result_cache::remove(std::span<const std::string_view> ids) const {
    registration_.require_active();
    return registration_.attach(state_->remove(ids, io_metrics_, options_, request_stop_));
}

task<void> db_query_result_cache::invalidate_tags(std::span<const std::string_view> tags) const {
    registration_.require_active();
    return registration_.attach(state_->invalidate_tags(tags, io_metrics_, options_, request_stop_));
}

task<void> db_query_result_cache::clear() const {
    registration_.require_active();
    return registration_.attach(state_->clear(io_metrics_, options_, request_stop_));
}

}  // namespace ruvia
