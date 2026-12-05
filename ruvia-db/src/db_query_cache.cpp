#include "db_query_cache.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/crypto.h"
#include "ruvia/db_executor.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_timer.h"

#ifdef RUVIA_ENABLE_REDIS
#include "redis_codec.h"
#include "redis_pool.h"
#include "ruvia/redis_executor.h"
#endif

namespace ruvia::detail {
namespace {
void number(std::string& out, std::uint64_t value) {
    std::array<char, 8> encoded;
    for (unsigned index = 0; index < encoded.size(); ++index) {
        encoded[index] = static_cast<char>((value >> (index * 8)) & 255);
    }
    out.append(encoded.data(), encoded.size());
}
void number32(std::string& out, std::uint32_t value) {
    std::array<char, 4> encoded;
    for (unsigned index = 0; index < encoded.size(); ++index) {
        encoded[index] = static_cast<char>((value >> (index * 8)) & 255);
    }
    out.append(encoded.data(), encoded.size());
}
void text(std::string& out, std::string_view value) {
    number(out, value.size());
    out.append(value);
}
[[noreturn]] void invalid_cache() {
    throw conversion_error(conversion_error::code_type::invalid_format, "invalid database query cache entry");
}
struct reader {
    std::string_view bytes_;
    std::uint64_t number() {
        if (bytes_.size() < 8) {
            invalid_cache();
        }
        std::uint64_t value = 0;
        for (unsigned index = 0; index < 8; ++index) {
            value |= std::uint64_t(static_cast<unsigned char>(bytes_[index])) << (index * 8);
        }
        bytes_.remove_prefix(8);
        return value;
    }
    std::uint32_t number32() {
        if (bytes_.size() < 4) {
            invalid_cache();
        }
        std::uint32_t value = 0;
        for (unsigned index = 0; index < 4; ++index) {
            value |= std::uint32_t(static_cast<unsigned char>(bytes_[index])) << (index * 8);
        }
        bytes_.remove_prefix(4);
        return value;
    }
    std::string_view text() {
        const auto size = number();
        if (size > bytes_.size()) {
            invalid_cache();
        }
        auto result_value = bytes_.substr(0, static_cast<std::size_t>(size));
        bytes_.remove_prefix(static_cast<std::size_t>(size));
        return result_value;
    }
};

// Leads every entry, so a value another writer put under a cache key is
// refused before it is decoded.
constexpr std::string_view db_cache_entry_magic = "RUVIAQC";
constexpr std::string_view cache_prefix = "ruvia:qc:";
constexpr std::size_t digest_text_bytes = 2 * sha256_digest_size;

[[nodiscard]] std::string make_id_key_from_hex(std::string_view prefix, db_cache_shape shape, std::string_view digest_hex) {
    const auto shape_tag = db_cache_shape_tag(shape);
    std::string result;
    result.reserve(prefix.size() + 3 + shape_tag.size() + 1 + digest_hex.size());
    result.append(prefix).append("id:").append(shape_tag).push_back(':');
    result.append(digest_hex);
    return result;
}

[[nodiscard]] std::string make_id_key(std::string_view prefix, db_cache_shape shape, const sha256_digest& hash) {
    std::array<char, digest_text_bytes> hex{};
    (void)encode_lower_hex(hex, hash);
    return make_id_key_from_hex(prefix, shape, std::string_view(hex.data(), hex.size()));
}

void release_cache_storage(void* storage) noexcept {
    auto* const bytes = static_cast<std::string*>(storage);
    delete bytes;
}

// SQL and parameters can be large, so their byte encoding streams into the
// digest instead of being copied into a temporary string first.
void digest_text(sha256& digest, std::string_view value) {
    digest.update_u64_le(value.size());
    digest.update(value);
}

void digest_bytes(sha256& digest, byte_view value) {
    digest.update_u64_le(value.size());
    digest.update(value);
}

}  // namespace

task<db_rows> db_cache_query::operator()(operation_options options) && {
    return query_db_backend(backend_, std::move(sql_), std::move(params_), options);
}

// Format: the entry magic, row count, column count, the column names once, then for
// every row a row marker followed, for every field, by a presence byte and its
// text when present. All rows of one result share a single schema, so the
// names are not repeated per row. The marker gives every row, including a
// zero-column one, a serialized cost, so a decoder bounds the row count by the
// entry size before it allocates.
constexpr char db_cache_row_marker = '\2';

[[nodiscard]] std::size_t encoded_db_cache_rows_size(const db_rows& rows) {
    const auto names = rows.column_names();
    std::size_t total_bytes = db_cache_entry_magic.size() + 8U + 8U;
    for (const auto& name : names) {
        total_bytes += 8U + name.size();
    }
    for (const auto& row : rows) {
        if (row.size() != names.size()) {
            invalid_cache();
        }
        total_bytes += 1U + row.size();
        for (std::size_t index = 0; index < row.size(); ++index) {
            const auto& field = row[index];
            switch (field.type()) {
                case db_value_type::null:
                    break;
                case db_value_type::string:
                    total_bytes += 8U + field.value()->size();
                    break;
                case db_value_type::signed_value:
                case db_value_type::unsigned_value:
                    total_bytes += 8U;
                    break;
                case db_value_type::double_:
                    total_bytes += db_result_access::is_single_precision_double(field) ? 4U : 8U;
                    break;
                case db_value_type::bool_:
                    total_bytes += 1U;
                    break;
                case db_value_type::bytes:
                    total_bytes += 8U + field.bytes()->size();
                    break;
            }
        }
    }
    return total_bytes;
}

void write_encoded_db_cache_rows(const db_rows& rows, std::size_t total_bytes, std::string& out) {
    const auto names = rows.column_names();
    out.reserve(total_bytes);
    out.append(db_cache_entry_magic);
    number(out, rows.size());
    number(out, names.size());
    for (const auto& name : names) {
        text(out, name);
    }
    for (const auto& row : rows) {
        out.push_back(db_cache_row_marker);
        for (std::size_t index = 0; index < row.size(); ++index) {
            const auto& field = row[index];
            switch (field.type()) {
                case db_value_type::null:
                    out.push_back('\0');
                    break;
                case db_value_type::string:
                    out.push_back('\1');
                    text(out, *field.value());
                    break;
                case db_value_type::signed_value:
                    out.push_back('\2');
                    number(out, static_cast<std::uint64_t>(db_result_access::signed_value(field)));
                    break;
                case db_value_type::unsigned_value:
                    out.push_back('\3');
                    number(out, db_result_access::unsigned_value(field));
                    break;
                case db_value_type::double_:
                    if (db_result_access::is_single_precision_double(field)) {
                        out.push_back('\5');
                        const auto single = static_cast<float>(db_result_access::double_value(field));
                        number32(out, std::bit_cast<std::uint32_t>(single));
                    } else {
                        out.push_back('\4');
                        number(out, std::bit_cast<std::uint64_t>(db_result_access::double_value(field)));
                    }
                    break;
                case db_value_type::bool_:
                    out.push_back('\6');
                    out.push_back(db_result_access::bool_value(field) ? '\1' : '\0');
                    break;
                case db_value_type::bytes:
                    out.push_back('\7');
                    text(out, as_chars(*field.bytes()));
                    break;
            }
        }
    }
}

std::string encode_db_cache_rows(const db_rows& rows) {
    const auto total_bytes = encoded_db_cache_rows_size(rows);
    std::string out;
    write_encoded_db_cache_rows(rows, total_bytes, out);
    return out;
}
template <typename attach_storage_type>
db_rows decode_db_cache_rows_impl(std::string_view raw_bytes, attach_storage_type&& attach_storage) {
    if (!raw_bytes.starts_with(db_cache_entry_magic)) {
        invalid_cache();
    }
    reader reader_value{raw_bytes.substr(db_cache_entry_magic.size())};
    const auto count = reader_value.number();
    const auto columns = reader_value.number();
    if (!std::in_range<std::size_t>(columns) || !std::in_range<std::size_t>(count) || columns > reader_value.bytes_.size() / 8) {
        invalid_cache();
    }
    auto result_value = db_result_access::make_result();
    auto& names = db_result_access::column_names(result_value);
    names.reserve(static_cast<std::size_t>(columns));
    for (std::uint64_t index = 0; index < columns; ++index) {
        names.emplace_back(reader_value.text());
    }
    // Every row takes at least its marker and one presence byte per field,
    // which also bounds count * columns by the remaining entry size.
    if (count > reader_value.bytes_.size() / (columns + 1)) {
        invalid_cache();
    }
    // Only fields can borrow the encoded storage. Empty results and
    // zero-column rows need no backing allocation after decoding.
    if (count != 0 && columns != 0) {
        const auto consumed = raw_bytes.size() - reader_value.bytes_.size();
        reader_value.bytes_ = attach_storage(result_value, consumed);
    }
    auto& fields_value = db_result_access::fields(result_value);
    auto& rows = db_result_access::rows(result_value);
    fields_value.reserve(static_cast<std::size_t>(count * columns));
    rows.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t row_index = 0; row_index < count; ++row_index) {
        if (reader_value.bytes_.empty() || reader_value.bytes_.front() != db_cache_row_marker) {
            invalid_cache();
        }
        reader_value.bytes_.remove_prefix(1);
        const auto row_start = fields_value.size();
        for (std::uint64_t index = 0; index < columns; ++index) {
            if (reader_value.bytes_.empty()) {
                invalid_cache();
            }
            const char present = reader_value.bytes_.front();
            reader_value.bytes_.remove_prefix(1);
            switch (present) {
                case '\0':
                    fields_value.push_back(db_result_access::null_field());
                    break;
                case '\1':
                    fields_value.push_back(db_result_access::borrowed_field(reader_value.text()));
                    break;
                case '\2':
                    fields_value.push_back(db_result_access::signed_field(static_cast<std::int64_t>(reader_value.number())));
                    break;
                case '\3':
                    fields_value.push_back(db_result_access::unsigned_field(reader_value.number()));
                    break;
                case '\4':
                    fields_value.push_back(db_result_access::double_field(std::bit_cast<double>(reader_value.number())));
                    break;
                case '\5':
                    fields_value.push_back(db_result_access::float_field(std::bit_cast<float>(reader_value.number32())));
                    break;
                case '\6': {
                    if (reader_value.bytes_.empty()) {
                        invalid_cache();
                    }
                    const char flag = reader_value.bytes_.front();
                    reader_value.bytes_.remove_prefix(1);
                    if (flag != '\0' && flag != '\1') {
                        invalid_cache();
                    }
                    fields_value.push_back(db_result_access::bool_field(flag == '\1'));
                    break;
                }
                case '\7':
                    fields_value.push_back(db_result_access::bytes_field(as_bytes(reader_value.text())));
                    break;
                default:
                    invalid_cache();
            }
        }
        // The field storage was reserved up front, so borrowed rows stay valid.
        rows.push_back(db_result_access::borrowed_row(fields_value.data() + row_start, static_cast<std::size_t>(columns), names.data(), names.size()));
    }
    if (!reader_value.bytes_.empty()) {
        invalid_cache();
    }
    return result_value;
}

db_rows decode_db_cache_rows(std::string bytes_value) {
    return decode_db_cache_rows_impl(bytes_value, [&](db_rows& result_value, std::size_t consumed) {
        auto storage = std::make_unique<std::string>(std::move(bytes_value));
        const auto remaining = std::string_view(*storage).substr(consumed);
        db_result_access::own_raw_result(result_value, storage.release(), &release_cache_storage);
        return remaining;
    });
}

db_rows decode_db_cache_rows_shared(shared_cache_bytes& shared) {
    return decode_db_cache_rows_impl(shared.bytes_, [&](db_rows& result_value, std::size_t consumed) {
        db_result_access::own_raw_result(result_value, shared.retain(), &shared_cache_bytes::release);
        return std::string_view(shared.bytes_).substr(consumed);
    });
}
std::string db_cache_prefix(std::string_view name_space, std::string_view alias, const db_config_storage& config) {
    const auto server_name = config.tls_.server_name_ ? std::string_view(*config.tls_.server_name_) : std::string_view{};
    sha256 identity;
    digest_text(identity, name_space);
    digest_text(identity, alias);
    identity.update_u64_le(static_cast<std::uint64_t>(config.driver_));
    digest_text(identity, config.host_);
    identity.update_u64_le(config.port_);
    digest_text(identity, config.database_);
    digest_text(identity, config.username_);
    digest_text(identity, server_name);
    std::string result_value;
    result_value.reserve(cache_prefix.size() + digest_text_bytes + 1);
    result_value.append(cache_prefix);
    append_lower_hex(result_value, identity.finish());
    result_value.push_back(':');
    return result_value;
}
void append_db_cache_id_keys(std::vector<std::string>& keys, std::string_view prefix, std::string_view id) {
    const auto hash = sha256_of(id);
    std::array<char, digest_text_bytes> hex{};
    (void)encode_lower_hex(hex, hash);
    const std::string_view hex_view(hex.data(), hex.size());
    for (const auto shape : db_cache_shapes) {
        keys.push_back(make_id_key_from_hex(prefix, shape, hex_view));
    }
}
std::string db_cache_key(std::string_view prefix, std::string_view id, db_cache_shape shape, std::string_view sql, std::span<const db_value> params, db_driver driver) {
    if (!id.empty()) {
        return make_id_key(prefix, shape, sha256_of(id));
    }
    std::string result_value;
    result_value.reserve(prefix.size() + 4 + digest_text_bytes);
    result_value.append(prefix);
    sha256 input;
    input.update_u64_le(static_cast<std::uint64_t>(driver));
    digest_text(input, sql);
    input.update_u64_le(params.size());
    for (const auto& value : params) {
        const auto type = value.type();
        const auto type_byte = static_cast<char>(type);
        input.update({&type_byte, 1});
        switch (type) {
            case db_value_type::null:
                break;
            case db_value_type::string:
                digest_text(input, driver == db_driver::mariadb ? db_value_access::mariadb_text(value) : value.text());
                break;
            case db_value_type::signed_value:
                input.update_u64_le(static_cast<std::uint64_t>(value.signed_value()));
                break;
            case db_value_type::unsigned_value:
                input.update_u64_le(value.unsigned_value());
                break;
            case db_value_type::double_:
                input.update_u64_le(std::bit_cast<std::uint64_t>(value.double_value()));
                break;
            case db_value_type::bool_:
                input.update_u64_le(value.bool_value());
                break;
            case db_value_type::bytes:
                digest_bytes(input, value.bytes());
                break;
        }
    }
    result_value.append("sql:");
    append_lower_hex(result_value, input.finish());
    return result_value;
}

namespace {

[[noreturn]] void throw_db_cache_timeout() {
    throw db_error(backend_error_code::timeout, std::nullopt, "database query cache operation timed out");
}

// The options of one store operation under the deadline it shares with the
// query it caches.
[[nodiscard]] operation_options remaining_cache_options(const operation_options& base, const operation_deadline& timeout) {
    if (timeout.expired()) {
        throw_db_cache_timeout();
    }
    return db_remaining_options(base, timeout);
}

[[nodiscard]] bool is_fatal_cache_error_code(const std::error_code& code) noexcept {
    return code == backend_error_code::cancelled || code == backend_error_code::closing || code == std::errc::operation_canceled;
}

void rethrow_unless_ignorable_cache_store_error(std::exception_ptr failure, const operation_deadline& deadline, bool ignore_errors) {
    try {
        std::rethrow_exception(failure);
    }
#ifdef RUVIA_ENABLE_REDIS
    catch (const redis_error& error) {
        if (is_fatal_cache_error_code(error.code())) {
            throw;
        }
        if (deadline.expired()) {
            throw_db_cache_timeout();
        }
        if (!ignore_errors) {
            throw;
        }
    }
#endif
    catch (const db_error& error) {
        if (is_fatal_cache_error_code(error.code())) {
            throw;
        }
        if (deadline.expired()) {
            throw_db_cache_timeout();
        }
        if (!ignore_errors) {
            throw;
        }
    } catch (const std::system_error& error) {
        if (is_fatal_cache_error_code(error.code())) {
            throw;
        }
        if (deadline.expired()) {
            throw_db_cache_timeout();
        }
        if (!ignore_errors) {
            throw;
        }
    } catch (const std::runtime_error&) {
        if (deadline.expired()) {
            throw_db_cache_timeout();
        }
        if (!ignore_errors) {
            throw;
        }
    }
}

// Rows of a cached entry, or nullopt for a corrupt entry the cache ignores.
// The bytes are released before the caller goes on to the database.
template <typename source_type>
[[nodiscard]] std::optional<db_rows> decode_cached_rows(source_type&& source_value, const operation_deadline& deadline, bool ignore_errors) {
    std::optional<db_rows> rows;
    try {
        if constexpr (std::is_same_v<std::remove_cvref_t<source_type>, shared_cache_bytes>) {
            rows.emplace(decode_db_cache_rows_shared(source_value));
        } else {
            rows.emplace(decode_db_cache_rows(std::forward<source_type>(source_value)));
        }
    } catch (const conversion_error&) {
        if (deadline.expired()) {
            throw_db_cache_timeout();
        }
        if (!ignore_errors) {
            throw;
        }
        return std::nullopt;
    }
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    return rows;
}

#ifdef RUVIA_ENABLE_REDIS
task<void> completed_void_task() {
    co_return;
}

template <typename result_type>
task<void> discard_redis_result(task<result_type> op) {
    (void)co_await std::move(op);
}

[[nodiscard]] task<std::int64_t> start_redis_delete_batch(const redis_executor& redis, std::span<const std::string> keys, const operation_options& options, const operation_deadline& deadline_value) {
    static constexpr std::size_t inline_capacity = 64;
    if (keys.size() <= inline_capacity) {
        std::array<std::string_view, inline_capacity> inline_views;
        for (std::size_t i = 0; i < keys.size(); ++i) {
            inline_views[i] = keys[i];
        }
        // DEL owns its arguments before returning its cold operation.
        return redis.with_options(remaining_cache_options(options, deadline_value)).del(std::span<const std::string_view>(inline_views.data(), keys.size()));
    }
    std::vector<std::string_view> heap_views;
    heap_views.reserve(keys.size());
    for (const auto& key : keys) {
        heap_views.emplace_back(key);
    }
    return redis.with_options(remaining_cache_options(options, deadline_value)).del(heap_views);
}

task<void> clear_redis_pattern(redis_executor redis, std::string pattern, operation_options options) {
    const operation_deadline deadline_value(options.timeout_);
    std::optional<redis_scan_cursor> cursor;
    do {
        std::optional<redis_scan_result> result;
        result.emplace(co_await redis.with_options(remaining_cache_options(options, deadline_value)).scan({.cursor_ = cursor, .match_ = std::string_view(pattern), .count_ = 256}));
        if (deadline_value.expired()) {
            throw_db_cache_timeout();
        }
        cursor = result->next_cursor();
        if (!result->entries().empty()) {
            auto deletion = start_redis_delete_batch(redis, result->entries(), options, deadline_value);
            // Preserve only the cursor while the owned DEL waits for its reply.
            result.reset();
            (void)co_await std::move(deletion);
            if (deadline_value.expired()) {
                throw_db_cache_timeout();
            }
        }
    } while (cursor);
}

[[nodiscard]] std::string redis_prefix_pattern(std::string prefix) {
    constexpr std::string_view metacharacters = "*?[]\\";
    const auto first = prefix.find_first_of(metacharacters);
    if (first == std::string::npos) {
        prefix.push_back('*');
        return prefix;
    }
    std::string pattern;
    pattern.reserve(prefix.size() + 2);
    pattern.append(prefix, 0, first);
    for (const char ch : std::string_view(prefix).substr(first)) {
        if (metacharacters.find(ch) != std::string_view::npos) {
            pattern.push_back('\\');
        }
        pattern.push_back(ch);
    }
    pattern.push_back('*');
    return pattern;
}

class redis_query_cache_store final : public db_query_cache_store {
public:
    explicit redis_query_cache_store(const redis_executor& redis) :
        max_entry_reply_bytes_(redis_client_runtime::executor_config(redis).max_reply_bytes_),
        redis_(redis.with_options({})) {}

    task<std::optional<std::string>> get(std::string key, operation_options options) override {
        return redis_.with_options(std::move(options)).get(key);
    }

    task<void> set(std::string key, std::string value, std::chrono::milliseconds ttl, operation_options options) override {
        auto op = redis_.with_options(std::move(options)).set(key, value, {.expiration_ = redis_set_expiration::expires_after(ttl)});
        return discard_redis_result(std::move(op));
    }

    task<void> remove(std::vector<std::string> keys, operation_options options) override {
        if (keys.empty()) {
            return completed_void_task();
        }
        const operation_deadline deadline_value(options.timeout_);
        return discard_redis_result(start_redis_delete_batch(redis_, keys, options, deadline_value));
    }

    task<void> clear_prefix(std::string prefix, operation_options options) override {
        return clear_redis_pattern(redis_, redis_prefix_pattern(std::move(prefix)), std::move(options));
    }

    bool accepts_entry_size(std::size_t encoded_bytes) const noexcept override {
        if (!max_entry_reply_bytes_.has_value()) {
            return true;
        }
        const auto reply_bytes = try_resp_bulk_serialized_size(encoded_bytes);
        return reply_bytes.has_value() && *reply_bytes <= *max_entry_reply_bytes_;
    }

private:
    std::optional<std::size_t> max_entry_reply_bytes_;
    redis_executor redis_;
};
#endif

}  // namespace

db_query_cache_state::db_query_cache_state(const worker_ref& worker_value, std::shared_ptr<db_query_cache_store> store, const db_cache_config_storage& config, std::string prefix, bool tracks_redis_io_metrics) :
    worker_(worker_value),
    duration_(config.duration_),
    always_enabled_(config.always_enabled_),
    ignore_errors_(config.ignore_errors_),
    tracks_redis_io_metrics_(tracks_redis_io_metrics),
    prefix_(std::move(prefix)),
    store_(std::move(store)),
    fills_() {
    if (!store_) {
        throw std::invalid_argument("database query cache store must not be null");
    }
}

db_query_cache_state::~db_query_cache_state() = default;

// The leader's hold on the fill it listed. Every exit -- a result, a failure,
// a cancellation or a timeout -- unlists the fill and ends it, so its waiters
// never outlive the leader's attempt.
class db_query_cache_state::fill_lead final {
public:
    fill_lead(db_query_cache_state& state, fill_pointer listed) noexcept :
        state_(state),
        fill_(std::move(listed)) {}
    fill_lead(const fill_lead&) = delete;
    fill_lead& operator=(const fill_lead&) = delete;
    ~fill_lead() {
        state_.unlist_fill(*fill_);
        fill_->done_.request_stop();
        if (fill_->write_done_) {
            fill_->write_done_->request_stop();
        }
    }

    [[nodiscard]] fill& get() const noexcept {
        return *fill_;
    }

private:
    db_query_cache_state& state_;
    fill_pointer fill_;
};

void db_query_cache_state::close_now() noexcept {
    closed_ = true;
    stop_.request_stop();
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
    // Cut short before the fill signalled: the worker is stopping.
    if (status == sleep_status::stop_requested && !signal.stop_requested()) {
        throw db_error(backend_error_code::closing, std::nullopt, "database query cache is closing");
    }
}

void db_query_cache_state::unlist_fill(const fill& ended) noexcept {
    const auto it = fills_.find(ended.key_);
    if (it != fills_.end() && it->second.get() == &ended) {
        fills_.erase(it);
    }
}

std::optional<std::string> db_query_cache_state::key(const db_query& query, const db_statement& statement, db_driver driver) {
    if (!query.cache_enabled().value_or(always_enabled_) || !query.cacheable()) {
        return std::nullopt;
    }
    return db_cache_key(prefix_, query.cache_id(), query.cache_shape(), statement.sql(), statement.params(), driver);
}

task<db_rows> db_query_cache_state::wrap(std::optional<std::chrono::milliseconds> duration, std::string key, db_cache_query database, operation_options options, operation_deadline deadline) {
    require_open();
    return query(std::move(key), duration.value_or(duration_), std::move(database), std::move(options), deadline);
}

// Key, deferred database statement and options belong to this cold frame. On
// a hit the statement is destroyed without starting. Decoded rows own their
// fields independently of the cache reply and later cache operations.
//
// A miss joins the fill already running for the same key on this worker, if
// any (Pingora read_through), and waits for it within the caller's own
// deadline and stop token: the leader's published result answers it like a
// hit, and a leader that ended without one sends it back to the cache, where
// the first to miss again leads the next fill. Each worker fills a key at most
// once at a time; other workers and processes fill it independently.
task<db_rows> db_query_cache_state::query(std::string key, std::chrono::milliseconds duration, db_cache_query database, operation_options caller_options, operation_deadline deadline) {
    const linked_operation_options linked(caller_options, stop_.token());
    const operation_options& options = linked.options();
    require_running(options.stop_token_);
    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        std::optional<std::string> bytes_value;
        try {
            bytes_value = co_await store_->get(key, remaining_cache_options(options, deadline));
        } catch (...) {
            rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
        }
        require_running(options.stop_token_);
        if (bytes_value.has_value()) {
            if (auto rows = decode_cached_rows(std::move(*bytes_value), deadline, ignore_errors_)) {
                co_return std::move(*rows);
            }
        }
        const auto running = fills_.find(key);
        if (running == fills_.end()) {
            break;
        }
        const auto joined = running->second;
        joined->awaited_ = true;
        const auto& signal = joined->invalidated_ ? joined->completion() : joined->done_;
        const stop_group wake{options.stop_token_, signal.token()};
        const auto woken = co_await sleep_until(worker_, deadline.deadline().value_or(std::chrono::steady_clock::time_point::max()), wake.token());
        check_wait(woken, signal, options.stop_token_, deadline);
        if (!joined->invalidated_ && joined->result_ != nullptr) {
            if (auto rows = decode_cached_rows(*joined->result_, deadline, ignore_errors_)) {
                co_return std::move(*rows);
            }
        }
    }

    auto listed = std::make_shared<fill>(key);
    fills_.emplace(std::string_view(listed->key_), listed);
    fill_lead lead(*this, std::move(listed));
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    auto rows = co_await std::move(database)(db_remaining_options(options, deadline));
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    // Subtract whole elapsed milliseconds so a positive fractional remaining
    // lifetime rounds up to the store's millisecond precision, not down to zero.
    const auto elapsed = std::chrono::floor<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    auto& filled = lead.get();
    const bool store = !filled.invalidated_ && elapsed < duration;
    const bool publish_waiters = !filled.invalidated_ && filled.awaited_;
    if (!store && !publish_waiters) {
        co_return rows;
    }
    const auto total_bytes = encoded_db_cache_rows_size(rows);
    // An entry whose reply would exceed the store's limit would fail every hit;
    // like Pingora's ResponseTooLarge, the result stays valid but is not cached.
    const bool write_to_store = store && store_->accepts_entry_size(total_bytes);
    if (!write_to_store && !publish_waiters) {
        co_return rows;
    }
    std::string encoded_bytes;
    write_encoded_db_cache_rows(rows, total_bytes, encoded_bytes);
    std::string waiter_bytes;
    if (publish_waiters && write_to_store) {
        waiter_bytes = encoded_bytes;
    }
    std::optional<task<void>> write;
    if (write_to_store) {
        try {
            // The store task owns key and value before returning the cold operation.
            write.emplace(store_->set(std::move(key), std::move(encoded_bytes), duration - elapsed, remaining_cache_options(options, deadline)));
        } catch (...) {
            rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
        }
    }
    // Waiters can read the result without waiting for the cache write.
    if (publish_waiters) {
        filled.result_.reset(new shared_cache_bytes(write_to_store ? std::move(waiter_bytes) : std::move(encoded_bytes)));
    }
    std::string().swap(waiter_bytes);
    std::string().swap(encoded_bytes);
    std::string().swap(key);
    if (write.has_value()) {
        filled.writing_ = true;
        if (filled.result_) {
            filled.write_done_.emplace();
            filled.done_.request_stop();
        }
        try {
            co_await std::move(*write);
        } catch (...) {
            rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, ignore_errors_);
        }
        require_running(options.stop_token_);
        if (deadline.expired()) {
            throw_db_cache_timeout();
        }
    }
    co_return rows;
}

task<void> db_query_cache_state::invalidate(std::optional<std::vector<std::string>> keys, request_io_metrics* io_metrics, operation_options caller_options, stop_token request_stop) {
    const linked_operation_options linked(caller_options, stop_.token(), request_stop);
    const operation_options& options = linked.options();
    scoped_request_io_timer timer(tracks_redis_io_metrics_ ? io_metrics : nullptr, "redis");
    const operation_deadline deadline(options.timeout_);
    if (keys && keys->empty()) {
        co_return;
    }
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
    {
        std::vector<fill_pointer> writes;
        const auto invalidate_fill = [&writes](const fill_pointer& listed) {
            if (listed->writing_) {
                writes.push_back(listed);
            }
            listed->invalidated_ = true;
            return !listed->writing_;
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
        // Database reads still in flight cannot start writing. Writes already
        // in flight must settle before deletion or they could recreate a key.
        for (const auto& writer : writes) {
            const auto& signal = writer->completion();
            if (!signal.stop_requested()) {
                const stop_group wake{options.stop_token_, signal.token()};
                const auto woken = co_await sleep_until(worker_, deadline.deadline().value_or(std::chrono::steady_clock::time_point::max()), wake.token());
                check_wait(woken, signal, options.stop_token_, deadline);
            }
        }
    }
    require_running(options.stop_token_);
    try {
        auto remaining = remaining_cache_options(options, deadline);
        if (keys) {
            co_await store_->remove(std::move(*keys), std::move(remaining));
        } else {
            co_await store_->clear_prefix(prefix_, std::move(remaining));
        }
    } catch (...) {
        rethrow_unless_ignorable_cache_store_error(std::current_exception(), deadline, false);
    }
    require_running(options.stop_token_);
    if (deadline.expired()) {
        throw_db_cache_timeout();
    }
}

// A cache id names every result shape a repository builder derived from it.
task<void> db_query_cache_state::remove(std::span<const std::string_view> ids, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    require_open();
    for (const auto id : ids) {
        if (id.empty()) {
            throw std::invalid_argument("cache identifier must not be empty");
        }
    }
    std::vector<std::string> keys;
    keys.reserve(ids.size() * db_cache_shapes.size());
    for (const auto id : ids) {
        append_db_cache_id_keys(keys, prefix_, id);
    }
    return invalidate(std::move(keys), io_metrics, std::move(options), std::move(request_stop));
}

task<void> db_query_cache_state::clear(request_io_metrics* io_metrics, operation_options options, stop_token request_stop) {
    require_open();
    return invalidate(std::nullopt, io_metrics, std::move(options), std::move(request_stop));
}
}  // namespace ruvia::detail

namespace ruvia {

#ifdef RUVIA_ENABLE_REDIS
std::shared_ptr<db_query_cache_store> make_redis_query_cache_store(const redis_executor& redis) {
    return std::make_shared<detail::redis_query_cache_store>(redis);
}
#endif

db_query_result_cache::db_query_result_cache(detail::db_query_cache_state& state_value, ::ruvia::operation_scope& scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) noexcept :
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
task<void> db_query_result_cache::remove(std::span<const std::string_view> ids) const {
    registration_.require_active();
    return registration_.attach(state_->remove(ids, io_metrics_, options_, request_stop_));
}
task<void> db_query_result_cache::clear() const {
    registration_.require_active();
    return registration_.attach(state_->clear(io_metrics_, options_, request_stop_));
}
}  // namespace ruvia
