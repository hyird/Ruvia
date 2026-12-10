#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <asio/io_context.hpp>

#include "http_client_config_storage.h"
#include "http_client_pool.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_message.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_ref.h"
#include "tls.h"

namespace ruvia::detail {

// Every pool of one owner shares the owner's worker services (result budget
// and worker limits): one per standalone client, one per application worker. Process-lifetime storage
// backs the pools and their retained responses.
class http_client_registry final {
public:
    http_client_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const http_client_definition_type> definitions, const http_client_worker_services& services);
    http_client_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const http_client_config> configs, const http_client_worker_services& services);
    http_client_registry(asio::io_context&, worker_ref&&, std::span<const http_client_definition_type>, const http_client_worker_services&) = delete;
    http_client_registry(asio::io_context&, worker_ref&&, std::span<const http_client_config>, const http_client_worker_services&) = delete;
    ~http_client_registry();
    http_client_registry(const http_client_registry&) = delete;
    http_client_registry& operator=(const http_client_registry&) = delete;

    // Owns inputs immediately; TLS files are prepared off-worker before the
    // atomic publication. Shutdown joins started preparation, and discarded
    // cold operations cannot publish. Removed pools retain only live borrows.
    [[nodiscard]] task<void> upsert(const http_client_config& config, operation_options options = {});
    [[nodiscard]] bool remove(std::string_view alias);

    void close_now() noexcept;
    [[nodiscard]] task<void> join();
    [[nodiscard]] http_client_ref get(operation_scope& scope, stop_token host_stop = {}) const;
    [[nodiscard]] http_client_ref get(std::string_view alias, operation_scope& scope, stop_token host_stop = {}) const;
    [[nodiscard]] http_client_ref get_single_or_default(operation_scope& scope, stop_token host_stop = {}) const;
    [[nodiscard]] std::shared_ptr<http_client_pool> find_origin(http_scheme scheme, std::string_view authority, std::uint64_t preferred_tls_profile_id = 0) const;

private:
    using pool_owner_type = std::shared_ptr<http_client_pool>;
    struct alias_binding final {
        std::string alias_;
        pool_owner_type pool_;
        std::size_t order_;
    };
    using alias_map_type = std::vector<alias_binding>;
    struct origin_pool_entry final {
        std::size_t order_{0};
        pool_owner_type pool_;
    };
    using origin_pool_map_type = std::unordered_map<http_origin_pool_key, origin_pool_entry, http_origin_pool_key_hash, http_origin_pool_key_equal>;
    struct origin_index final {
        origin_pool_map_type pools_;
        origin_pool_map_type fallback_pools_;
    };
    [[nodiscard]] origin_index build_origin_index(const alias_binding* replaced = nullptr, const pool_owner_type* replacement = nullptr, const alias_binding* added = nullptr) const;
    void commit_origin_index(origin_index&& next) noexcept;
    struct origin_preparation;
    [[nodiscard]] http_client_config_storage startup_config(const http_client_definition_type& definition);
    [[nodiscard]] http_client_config_storage startup_config(const http_client_config& config);
    using preparation_owner_type = std::unique_ptr<origin_preparation>;

    [[nodiscard]] task<void> prepare_origin(preparation_owner_type input, operation_options options);
    void require_prepared(stop_token stop, const operation_deadline& timeout) const;
    void publish(std::string alias, pool_owner_type replacement);

    void require_mutable() const;
    [[nodiscard]] task<void> retire_origin(alias_map_type::iterator position, pool_owner_type replacement, origin_index next_index, task<void> joining);

    template <typename config_type>
    void initialize(std::span<const config_type> configs);
    asio::io_context& io_context_;
    const worker_ref& worker_;
    http_client_worker_services services_;
    alias_map_type aliases_;
    origin_pool_map_type origin_pools_;
    origin_pool_map_type origin_fallback_pools_;
    task_scope retirements_;
    stop_source preparation_stop_;
    std::size_t next_origin_order_{};
    bool closing_{false};
    operation_scope preparations_;
};

}  // namespace ruvia::detail
