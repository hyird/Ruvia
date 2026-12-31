#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/data_common.h"
#include "ruvia/function_ref.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_containers.h"
#include "ruvia/redis_entity.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_value.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"

namespace ruvia {
enum class redis_search_mode : std::uint8_t;
struct redis_find_options;
struct redis_write_options;
class redis_write_result;

// One 1-based page returned by redis_repository::page().
template <typename entity_type>
struct redis_page final {
    model_array<entity_type> items_{};
    std::uint64_t total_{0};
    std::uint64_t page_{1};
    std::uint64_t page_size_{20};

    [[nodiscard]] std::uint64_t total_pages() const noexcept {
        return page_size_ == 0 || total_ == 0 ? 0 : 1 + (total_ - 1) / page_size_;
    }
    [[nodiscard]] bool has_next() const noexcept {
        return page_ < total_pages();
    }
    [[nodiscard]] bool has_prev() const noexcept {
        return page_ > 1;
    }
};

// Optional runtime overrides when opening a redis_repository<Entity>.
// When `index_name_` is empty, the compile-time index name from
// RUVIA_REDIS_INDEX(...) or "<prefix>:idx" is used.
struct redis_repository_options final {
    std::string index_name_{};
};

}  // namespace ruvia

namespace ruvia::detail {

[[nodiscard]] const redis_script& redis_orm_write_script();
[[nodiscard]] const redis_script& redis_orm_delete_script();

class redis_orm_write_builder final {
public:
    redis_orm_write_builder(std::string_view storage_prefix, std::string_view id, std::string_view mode, redis_write_options options, std::size_t required_count, std::size_t mutation_arguments);
    void append_arg(std::string_view value);
    void append_field(std::string_view field, std::optional<std::string_view> value, bool numeric_index, bool tag_index);
    [[nodiscard]] redis_encoded_script_call finish() &&;

private:
    redis_encoded_script_call call_;
    std::size_t remaining_args_{0};
};

[[nodiscard]] redis_encoded_script_call make_redis_orm_delete_call(std::string_view storage_prefix, std::string_view id);
[[nodiscard]] redis_write_result redis_orm_exec_result(redis_value&& reply);
[[nodiscard]] redis_write_result redis_orm_delete_result(redis_value&& reply);
void redis_orm_status_result(redis_value&& reply);
[[nodiscard]] std::uint64_t redis_orm_count(const redis_value& reply);
[[nodiscard]] std::uint64_t redis_orm_count_result(redis_value&& reply);
[[nodiscard]] bool redis_orm_exists_result(redis_value&& reply);

[[nodiscard]] std::size_t redis_projection_column(std::span<const redis_column_info> columns, std::string_view name);
void validate_redis_index_override(std::string_view index_name);

// Traverses an FT.SEARCH RESP2 or RESP3 outer envelope, invoking `on_document`
// once per non-expired document with its key, field container pointer (null
// when a RESP3 document omits extra_attributes), and page document count.
using redis_search_document_visitor = function_ref<void(std::string_view key, redis_value* fields, std::size_t document_count)>;
[[nodiscard]] std::uint64_t walk_redis_search_reply(redis_value& reply, redis_search_document_visitor on_document);

struct redis_orm_command_access final {
    [[nodiscard]] static redis_compiled_command compile_find(const redis_entity_runtime_meta& meta, const redis_find_options& options, redis_search_mode mode, std::string_view index_name_override = {});
    [[nodiscard]] static std::vector<std::string> compile_search(const redis_entity_runtime_meta& meta, const redis_find_options& options, redis_search_mode mode, std::span<std::uint8_t> projection, std::string_view index_name_override = {});
    [[nodiscard]] static redis_compiled_command compile_create_index(const redis_entity_runtime_meta& meta, std::string_view index_name_override = {});
    [[nodiscard]] static redis_compiled_command compile_drop_index(const redis_entity_runtime_meta& meta, std::string_view index_name_override = {});
};

template <typename entity_type>
struct redis_map_hmget final {
    static constexpr auto column_count = redis_query_columns<entity_type>.size();
    static constexpr auto primary_key = redis_primary_key_index<entity_type>;

    std::string expected_id_;
    std::size_t reply_count_{0};
    // An unselected key is appended for identity only. The schema bounds
    // every reply position, including the sentinel for an unselected column.
    using position_type = std::conditional_t<std::in_range<std::uint8_t>(column_count), std::uint8_t, std::size_t>;
    std::array<position_type, column_count> positions_{};

    std::optional<entity_type> operator()(redis_value&& reply) const {
        const auto values = redis_value_array(reply);
        if (values.size() != reply_count_) {
            throw redis_error(backend_error_code::protocol_error, "invalid HMGET reply count for entity");
        }
        const bool hidden_key = positions_[primary_key] == column_count;
        const auto& pk = hidden_key ? values.back() : values[positions_[primary_key]];
        if (pk.is_null()) {
            return std::nullopt;
        }
        if (hidden_key && redis_value_string(pk) != expected_id_) {
            throw redis_error(backend_error_code::protocol_error, "entity ID does not match its Redis key");
        }

        std::optional<entity_type> result(std::in_place);
        for_each_descriptor<redis_model_columns_t<entity_type>>([&]<typename field_type, std::size_t index> {
            if (positions_[index] != column_count) {
                decode_redis_entity_field<field_type>(*result, &values[positions_[index]], expected_id_);
            }
        });
        result->clear_dirty();
        return result;
    }
};

template <typename entity_type>
struct redis_map_search final {
    std::string_view storage_prefix_{redis_entity_meta<entity_type>.storage_prefix_};
    std::optional<redis_projection_mask<entity_type>> projected_mask_{};

    std::pair<model_array<entity_type>, std::uint64_t> operator()(redis_value&& reply) const {
        model_array<entity_type> rows;
        auto accept = [&](std::string_view key, redis_value* fields, std::size_t document_count) {
            if (rows.empty()) {
                rows.reserve(document_count);
            }
            if (fields == nullptr) {
                rows.push_back(decode_redis_entity<entity_type>(std::span<redis_value>{}, key, storage_prefix_, projected_mask_));
                return;
            }
            rows.push_back(decode_redis_entity<entity_type>(*fields, key, storage_prefix_, projected_mask_));
        };
        const auto total = walk_redis_search_reply(reply, accept);
        return {std::move(rows), total};
    }
};

template <typename entity_type>
struct redis_map_many final {
    redis_map_search<entity_type> search_;
    model_array<entity_type> operator()(redis_value&& reply) const {
        return std::move(search_(std::move(reply)).first);
    }
};

template <typename entity_type>
struct redis_map_first final {
    redis_map_search<entity_type> search_;
    std::optional<entity_type> operator()(redis_value&& reply) const {
        auto result_value = search_(std::move(reply));
        if (result_value.first.empty()) {
            return std::nullopt;
        }
        if (result_value.first.size() != 1) {
            throw redis_error(backend_error_code::protocol_error, "multiple entities in find_first reply");
        }
        return std::move(result_value.first[0]);
    }
};

template <typename entity_type>
struct redis_map_page final {
    redis_map_search<entity_type> search_;
    std::uint64_t page_{1};
    std::uint64_t page_size_{20};

    redis_page<entity_type> operator()(redis_value&& reply) const {
        auto [items, total] = search_(std::move(reply));
        return redis_page<entity_type>{
            .items_ = std::move(items),
            .total_ = total,
            .page_ = page_,
            .page_size_ = page_size_,
        };
    }
};

}  // namespace ruvia::detail

namespace ruvia {

// FT.SEARCH always returns one page (`LIMIT offset num`, default `0 10`):
// https://redis.io/docs/latest/commands/ft.search/
// With `limit_` unset, find() and find_and_count() return the first
// redis_find_default_limit matches after `offset_`; page with offset_ / limit_
// or redis_repository::page().
inline constexpr std::uint64_t redis_find_default_limit = 100;

// Redis filters, projection and pagination.
struct redis_find_options final {
    borrowed_span<borrowed_text> select_{};
    redis_predicate where_{};
    std::optional<redis_order_term> order_{};
    std::optional<query_row_count> offset_{};
    std::optional<query_row_count> limit_{};
};

enum class redis_search_mode : std::uint8_t {
    rows,
    first,
    count,
};

// Offline RediSearch command compilers derived directly from compile-time
// RUVIA_MODEL metadata (RUVIA_REDIS_PREFIX, RUVIA_REDIS_INDEX,
// RUVIA_REDIS_TAG/TEXT/NUMERIC/SORTABLE/FIELD). No connection is required.
template <redis_entity entity_type>
[[nodiscard]] redis_compiled_command compile_redis_find(const redis_find_options& options = {}, redis_search_mode mode = redis_search_mode::rows, std::string_view index_name_override = {}) {
    return detail::redis_orm_command_access::compile_find(detail::redis_entity_meta<entity_type>, options, mode, index_name_override);
}

template <redis_entity entity_type>
[[nodiscard]] redis_compiled_command compile_redis_create_index(std::string_view index_name_override = {}) {
    return detail::redis_orm_command_access::compile_create_index(detail::redis_entity_meta<entity_type>, index_name_override);
}

template <redis_entity entity_type>
[[nodiscard]] redis_compiled_command compile_redis_drop_index(std::string_view index_name_override = {}) {
    return detail::redis_orm_command_access::compile_drop_index(detail::redis_entity_meta<entity_type>, index_name_override);
}

// Omitted expiration preserves an existing TTL; new entities are persistent.
struct redis_write_options final {
    std::optional<timeout_duration> ttl_{};
    bool persist_{false};
};

class redis_write_result final {
public:
    explicit constexpr redis_write_result(std::uint64_t affected_entities) noexcept :
        affected_entities_(affected_entities) {}
    [[nodiscard]] constexpr std::uint64_t affected_entities() const noexcept {
        return affected_entities_;
    }

private:
    std::uint64_t affected_entities_{};
};

namespace detail {

template <typename entity_type>
using redis_primary_key_value_t = std::remove_cvref_t<typename redis_primary_key_column<entity_type>::value_type>;

}  // namespace detail

template <typename id_type, typename pk_value_type>
concept redis_primary_key_id =
    (detail::redis_column_value_kind<pk_value_type>() == detail::redis_column_kind::text &&
        ((std::convertible_to<const id_type&, std::string_view> && !std::same_as<std::remove_cvref_t<id_type>, std::nullptr_t>) ||
            std::same_as<std::remove_cvref_t<id_type>, pk_value_type>)) ||
    (detail::is_redis_entity_native_integer<pk_value_type> && detail::is_model_integer<std::remove_cvref_t<id_type>>);

namespace detail {
using ::ruvia::redis_primary_key_id;

template <typename pk_value_type, typename id_type>
    requires redis_primary_key_id<id_type, pk_value_type>
[[nodiscard]] std::string_view encode_redis_primary_key_id(const id_type& id, std::span<char, redis_scalar_scratch_size> scratch) {
    if constexpr (redis_column_value_kind<pk_value_type>() == redis_column_kind::text) {
        if constexpr (std::same_as<std::remove_cvref_t<id_type>, pk_value_type> && !std::convertible_to<const id_type&, std::string_view>) {
            const auto view = encode_redis_scalar(id, scratch);
            if (view.empty()) {
                throw std::invalid_argument("Redis entity ID must not be empty");
            }
            return view;
        } else {
            (void)scratch;
            if constexpr (std::is_pointer_v<std::remove_cvref_t<id_type>>) {
                if (id == nullptr) {
                    throw std::invalid_argument("Redis entity ID must not be null");
                }
            }
            const std::string_view view(id);
            if (view.empty()) {
                throw std::invalid_argument("Redis entity ID must not be empty");
            }
            return view;
        }
    } else {
        if (!std::in_range<pk_value_type>(id)) {
            throw std::invalid_argument("Redis primary key is out of range");
        }
        return encode_redis_scalar(static_cast<pk_value_type>(id), scratch);
    }
}

}  // namespace detail

// Copyable Redis entity repository aligned with `db_repository<entity_type>`.
// All hash prefix, field mapping, and RediSearch index metadata are generated
// at compile time from `entity_type`'s `RUVIA_MODEL` declaration.
template <typename entity_type>
class redis_repository final {
    static_assert(redis_entity<entity_type>, "Redis repositories require a RUVIA_MODEL with RUVIA_REDIS_PREFIX(...)");
    using pk_value_type = detail::redis_primary_key_value_t<entity_type>;

public:
    explicit redis_repository(const redis_executor& executor, redis_repository_options options = {}) :
        executor_(executor),
        index_name_override_(std::move(options.index_name_)) {
        executor_.registration_.require_active();
        if (!index_name_override_.empty()) {
            detail::validate_redis_index_override(index_name_override_);
        }
    }

    redis_repository(const redis_repository&) = default;
    redis_repository& operator=(const redis_repository&) = delete;
    redis_repository(redis_repository&&) noexcept = default;
    redis_repository& operator=(redis_repository&&) = delete;
    ~redis_repository() = default;

    [[nodiscard]] task<redis_write_result> insert(const entity_type& entity, redis_write_options options = {}) const {
        detail::redis_scalar_scratch_type id_scratch;
        return write(write_mode::insert, detail::redis_entity_id(entity, id_scratch), entity, options);
    }

    [[nodiscard]] task<redis_write_result> upsert(const entity_type& entity, redis_write_options options = {}) const {
        detail::redis_scalar_scratch_type id_scratch;
        return write(write_mode::upsert, detail::redis_entity_id(entity, id_scratch), entity, options);
    }

    [[nodiscard]] task<redis_write_result> update(const entity_type& entity, redis_write_options options = {}) const {
        detail::redis_scalar_scratch_type id_scratch;
        return write(write_mode::update, detail::redis_entity_id(entity, id_scratch), entity, options);
    }

    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<redis_write_result> update_by_id(const id_type& id, const entity_type& changes, redis_write_options options = {}) const {
        detail::redis_scalar_scratch_type id_scratch;
        return write(write_mode::update, detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch), changes, options);
    }

    // Direct primary-key lookup via HMGET across all declared entity columns.
    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<std::optional<entity_type>> find_by_id(const id_type& id) const {
        detail::redis_scalar_scratch_type id_scratch;
        return fetch_by_encoded_id(detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch));
    }

    // Projected primary-key lookup via HMGET.
    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<std::optional<entity_type>> find_by_id(const id_type& id, argument_list<std::string_view> select_fields) const {
        detail::redis_scalar_scratch_type id_scratch;
        return fetch_by_encoded_id(detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch), select_fields.span());
    }

    [[nodiscard]] task<model_array<entity_type>> find(const redis_find_options& options = {}) const {
        detail::redis_map_many<entity_type> mapper;
        auto args = search_args(options, redis_search_mode::rows, mapper.search_);
        return executor_.template command_mapped<model_array<entity_type>>(std::move(args), std::move(mapper));
    }

    [[nodiscard]] task<std::optional<entity_type>> find_first(const redis_find_options& options = {}) const {
        const bool plain = !options.order_.has_value() && !options.offset_ && !options.limit_;
        if (plain) {
            detail::redis_scalar_scratch_type id_scratch;
            if (const auto id = detail::redis_primary_key(meta(), options.where_, id_scratch)) {
                return fetch_by_encoded_id(*id, options.select_.view());
            }
        }
        detail::redis_map_first<entity_type> mapper;
        auto args = search_args(options, redis_search_mode::first, mapper.search_);
        return executor_.template command_mapped<std::optional<entity_type>>(std::move(args), std::move(mapper));
    }

    [[nodiscard]] task<std::pair<model_array<entity_type>, std::uint64_t>> find_and_count(const redis_find_options& options = {}) const {
        detail::redis_map_search<entity_type> mapper;
        auto args = search_args(options, redis_search_mode::rows, mapper);
        return executor_.template command_mapped<std::pair<model_array<entity_type>, std::uint64_t>>(std::move(args), std::move(mapper));
    }

    // 1-based pagination helper over FT.SEARCH (matching db_repository::page()).
    // Throws std::invalid_argument if page_number == 0, page_size == 0, or offset overflows.
    [[nodiscard]] task<redis_page<entity_type>> page(std::uint64_t page_number, std::uint64_t page_size, redis_find_options options = {}) const {
        if (page_number == 0 || page_size == 0) {
            throw std::invalid_argument("repository page() requires page_number >= 1 and page_size >= 1");
        }
        if (page_number - 1 > (std::numeric_limits<std::uint64_t>::max)() / page_size) {
            throw std::invalid_argument("repository page() offset overflows");
        }
        options.offset_ = query_row_count((page_number - 1) * page_size);
        options.limit_ = query_row_count(page_size);
        detail::redis_map_page<entity_type> mapper{
            .search_ = {},
            .page_ = page_number,
            .page_size_ = page_size,
        };
        auto args = search_args(options, redis_search_mode::rows, mapper.search_);
        return executor_.template command_mapped<redis_page<entity_type>>(std::move(args), std::move(mapper));
    }

    [[nodiscard]] task<std::uint64_t> count(const redis_find_options& options = {}) const {
        return executor_.template command_mapped<std::uint64_t>(compile_find(options, redis_search_mode::count).take_arguments(), detail::redis_orm_count_result);
    }

    [[nodiscard]] task<bool> exists(const redis_find_options& options = {}) const {
        if (!options.order_.has_value() && !options.offset_ && !options.limit_) {
            detail::redis_scalar_scratch_type id_scratch;
            if (const auto id = detail::redis_primary_key(meta(), options.where_, id_scratch)) {
                const auto key = detail::redis_entity_key(meta().storage_prefix_, *id);
                return executor_.exists(key);
            }
        }
        return executor_.template command_mapped<bool>(compile_find(options, redis_search_mode::count).take_arguments(), detail::redis_orm_exists_result);
    }

    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<redis_write_result> delete_by_id(const id_type& id) const {
        detail::redis_scalar_scratch_type id_scratch;
        return delete_encoded_id(detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch));
    }

    [[nodiscard]] task<redis_write_result> remove(const entity_type& entity) const {
        detail::redis_scalar_scratch_type id_scratch;
        return delete_encoded_id(detail::redis_entity_id(entity, id_scratch));
    }

    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<bool> expire_by_id(const id_type& id, timeout_duration ttl) const {
        detail::redis_scalar_scratch_type id_scratch;
        const auto key = detail::redis_entity_key(meta().storage_prefix_, detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch));
        return executor_.expire(key, ttl);
    }

    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<redis_ttl> ttl_by_id(const id_type& id) const {
        detail::redis_scalar_scratch_type id_scratch;
        const auto key = detail::redis_entity_key(meta().storage_prefix_, detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch));
        return executor_.pttl(key);
    }

    // Physical Redis storage key prefix (e.g. "users:"), effective RediSearch
    // index name, and exact physical key for an entity ID.
    [[nodiscard]] std::string_view key_prefix() const& RUVIA_LIFETIMEBOUND {
        executor_.registration_.require_active();
        return meta().storage_prefix_;
    }
    std::string_view key_prefix() const&& = delete;

    [[nodiscard]] std::string_view index_name() const& RUVIA_LIFETIMEBOUND {
        executor_.registration_.require_active();
        return index_name_override_.empty() ? meta().default_index_name_ : std::string_view(index_name_override_);
    }
    std::string_view index_name() const&& = delete;

    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] std::string entity_key(const id_type& id) const {
        executor_.registration_.require_active();
        detail::redis_scalar_scratch_type id_scratch;
        return detail::redis_entity_key(meta().storage_prefix_, detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch));
    }

    [[nodiscard]] redis_compiled_command compile_find(const redis_find_options& options = {}, redis_search_mode mode = redis_search_mode::rows) const {
        return detail::redis_orm_command_access::compile_find(meta(), options, mode, index_name_override_);
    }

    [[nodiscard]] redis_compiled_command compile_create_index() const {
        return detail::redis_orm_command_access::compile_create_index(meta(), index_name_override_);
    }

    [[nodiscard]] redis_compiled_command compile_drop_index() const {
        return detail::redis_orm_command_access::compile_drop_index(meta(), index_name_override_);
    }

    // Explicit schema management. Repository acquisition never creates an
    // index, and an existing index is reported by Redis.
    [[nodiscard]] task<void> create_index() const {
        return executor_.template command_mapped<void>(compile_create_index().take_arguments(), detail::redis_orm_status_result);
    }

    [[nodiscard]] task<void> drop_index() const {
        return executor_.template command_mapped<void>(compile_drop_index().take_arguments(), detail::redis_orm_status_result);
    }

private:
    friend class redis_executor;

    [[nodiscard]] static constexpr const detail::redis_entity_runtime_meta& meta() noexcept {
        return detail::redis_entity_meta<entity_type>;
    }

    [[nodiscard]] std::vector<std::string> search_args(const redis_find_options& options, redis_search_mode mode, detail::redis_map_search<entity_type>& mapper) const {
        std::span<std::uint8_t> projection;
        if (!options.select_.empty()) {
            projection = mapper.projected_mask_.emplace();
        }
        return detail::redis_orm_command_access::compile_search(meta(), options, mode, projection, index_name_override_);
    }

    template <typename field_name_type = std::string_view>
    [[nodiscard]] task<std::optional<entity_type>> fetch_by_encoded_id(std::string_view id, std::span<const field_name_type> select_fields = {}) const {
        auto key = detail::redis_entity_key(meta().storage_prefix_, id);
        using mapper_type = detail::redis_map_hmget<entity_type>;
        constexpr auto& columns = detail::redis_query_columns<entity_type>;
        mapper_type mapper{std::string(id)};
        if (select_fields.empty()) {
            std::vector<std::string> args;
            args.reserve(2 + columns.size());
            args.emplace_back("HMGET");
            args.push_back(std::move(key));
            for (std::size_t index = 0; index < columns.size(); ++index) {
                mapper.positions_[index] = static_cast<typename mapper_type::position_type>(index);
                args.emplace_back(columns[index].name_);
            }
            mapper.reply_count_ = columns.size();
            return executor_.template command_mapped<std::optional<entity_type>>(std::move(args), std::move(mapper));
        }

        mapper.positions_.fill(static_cast<typename mapper_type::position_type>(mapper_type::column_count));
        std::vector<std::string> args;
        args.reserve(2 + (std::min)(select_fields.size() + 1, columns.size()));
        args.emplace_back("HMGET");
        args.push_back(std::move(key));
        for (const std::string_view field : select_fields) {
            const auto index = detail::redis_projection_column(columns, field);
            if (mapper.positions_[index] != mapper_type::column_count) {
                throw std::invalid_argument("duplicate Redis projection field");
            }
            mapper.positions_[index] = static_cast<typename mapper_type::position_type>(mapper.reply_count_);
            args.emplace_back(columns[index].name_);
            ++mapper.reply_count_;
        }
        if (mapper.positions_[mapper_type::primary_key] == mapper_type::column_count) {
            args.emplace_back(columns[mapper_type::primary_key].name_);
            ++mapper.reply_count_;
        }
        return executor_.template command_mapped<std::optional<entity_type>>(std::move(args), std::move(mapper));
    }

    [[nodiscard]] task<redis_write_result> delete_encoded_id(std::string_view id) const {
        return executor_.template script_mapped<redis_write_result>(detail::redis_orm_delete_script(), detail::make_redis_orm_delete_call(meta().storage_prefix_, id), detail::redis_orm_delete_result);
    }

    enum class write_mode : std::uint8_t {
        insert,
        upsert,
        update,
    };

    // The write script's ARGV mode token.
    [[nodiscard]] static constexpr std::string_view write_mode_token(write_mode mode) {
        switch (mode) {
            case write_mode::insert:
                return "insert";
            case write_mode::upsert:
                return "upsert";
            case write_mode::update:
                return "update";
        }
        throw std::logic_error("invalid Redis write mode");
    }

    [[nodiscard]] task<redis_write_result> write(write_mode mode, std::string_view id, const entity_type& entity, redis_write_options options) const {
        executor_.registration_.require_active();
        const auto should_write_column = [&](auto tag) {
            using column_type = decltype(tag);
            if constexpr (column_type::options.primary_key_) {
                return true;
            } else if (mode == write_mode::update) {
                return entity.template is_dirty<column_type::name>() && (entity.template has_value<column_type::name>() || entity.template is_null<column_type::name>());
            } else {
                return entity.template has_value<column_type::name>() || entity.template is_null<column_type::name>();
            }
        };

        static constexpr std::size_t required = [] {
            std::size_t count = 0;
            detail::for_each_descriptor<detail::redis_model_columns_t<entity_type>>([&]<typename column_type, std::size_t> {
                if constexpr (!column_type::options.nullable_) {
                    ++count;
                }
            });
            return count;
        }();

        std::size_t mutation_arguments = 0;
        detail::for_each_descriptor<detail::redis_model_columns_t<entity_type>>([&]<typename column_type, std::size_t> {
            if (should_write_column(column_type{})) {
                constexpr bool tag_index = column_type::options.index_kind_ == redis_index_kind::tag;
                mutation_arguments += tag_index ? 6U : 3U;
            }
        });

        detail::redis_orm_write_builder builder(meta().storage_prefix_, id, write_mode_token(mode), options, required, mutation_arguments);
        detail::redis_scalar_scratch_type scalar_scratch;
        builder.append_arg(detail::encode_redis_scalar(required, scalar_scratch));
        detail::for_each_descriptor<detail::redis_model_columns_t<entity_type>>([&]<typename column_type, std::size_t> {
            if constexpr (!column_type::options.nullable_) {
                builder.append_arg(column_type::redis_name.view());
            }
        });

        detail::for_each_descriptor<detail::redis_model_columns_t<entity_type>>([&]<typename column_type, std::size_t> {
            constexpr auto value_kind = detail::redis_column_value_kind<typename column_type::value_type>();
            const auto field = column_type::redis_name.view();
            constexpr bool numeric_index = column_type::options.index_kind_ == redis_index_kind::numeric;
            constexpr bool tag_index = column_type::options.index_kind_ == redis_index_kind::tag;
            if constexpr (column_type::options.primary_key_) {
                if (mode == write_mode::update && entity.template has_value<column_type::name>() && detail::encode_redis_scalar(detail::redis_field_direct_value<column_type::name>(entity), scalar_scratch) != id) {
                    throw std::invalid_argument("an entity update cannot change its ID");
                }
                builder.append_field(field, id, numeric_index, tag_index);
            } else if (should_write_column(column_type{})) {
                if (entity.template is_null<column_type::name>()) {
                    builder.append_field(field, std::nullopt, numeric_index, tag_index);
                } else {
                    const auto& scalar = detail::redis_field_direct_value<column_type::name>(entity);
                    std::string_view value;
                    if constexpr (value_kind == detail::redis_column_kind::float32) {
                        // Search parses NUMERIC hash fields as doubles.
                        value = numeric_index ? detail::encode_redis_number(static_cast<double>(scalar), scalar_scratch) : detail::encode_redis_scalar(scalar, scalar_scratch);
                    } else {
                        value = detail::encode_redis_scalar(scalar, scalar_scratch);
                    }
                    builder.append_field(field, value, numeric_index, tag_index);
                }
            }
        });

        return executor_.template script_mapped<redis_write_result>(detail::redis_orm_write_script(), std::move(builder).finish(), detail::redis_orm_exec_result);
    }

    redis_executor executor_;
    std::string index_name_override_{};
};

template <typename entity_type>
redis_repository<entity_type> redis_executor::repository() const {
    return redis_repository<entity_type>(*this);
}

template <typename entity_type>
redis_repository<entity_type> redis_executor::repository(redis_repository_options options) const {
    return redis_repository<entity_type>(*this, std::move(options));
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
