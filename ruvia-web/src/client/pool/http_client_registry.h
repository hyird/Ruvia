#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <asio/io_context.hpp>

#include "client/pool/http_client_config_storage.h"
#include "client/pool/http_client_pool.h"
#include "ruvia/capability_scope.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_redirect.h"
#include "ruvia/http_client_types.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "transport/tls/tls.h"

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
    [[nodiscard]] http_executor get(std::string_view alias, capability_scope& scope, stop_token host_stop = {}) const;
    [[nodiscard]] http_executor get_single_or_default(capability_scope& scope, stop_token host_stop = {}) const;
    [[nodiscard]] std::shared_ptr<http_client_pool> find_origin(const http_client_resolved_redirect& target, std::uint64_t preferred_tls_profile_id) const;

private:
    using pool_owner_type = std::shared_ptr<http_client_pool>;
    struct alias_binding final {
        std::string alias_;
        pool_owner_type pool_;
        std::size_t order_;
    };
    struct origin_slot final {
        std::uint64_t hash_;
        std::size_t alias_index_;
    };
    [[nodiscard]] http_executor bind(const alias_binding& binding, capability_scope& scope, stop_token host_stop) const;
    void insert_origin(origin_slot slot) noexcept;
    struct origin_preparation;
    [[nodiscard]] http_client_config_storage startup_config(const http_client_definition_type& definition);
    [[nodiscard]] http_client_config_storage startup_config(const http_client_config& config);
    using preparation_owner_type = std::unique_ptr<origin_preparation>;

    [[nodiscard]] task<void> prepare_origin(preparation_owner_type input, operation_options options);
    void require_prepared(stop_token stop, const operation_deadline& timeout) const;
    void publish(std::string alias, pool_owner_type replacement);

    void require_mutable() const;
    [[nodiscard]] task<void> retire_origin(std::size_t index, pool_owner_type replacement, std::optional<origin_slot> next, task<void> joining);

    template <typename config_type>
    void initialize(std::span<const config_type> configs);
    asio::io_context& io_context_;
    const worker_ref& worker_;
    http_client_worker_services services_;
    std::vector<alias_binding> aliases_;
    // Sorted by origin hash. Only aliases_ owns pools; insertion and removal
    // rebase the affected indices before any user callback can run.
    std::vector<origin_slot> origins_;
    task_group retirements_;
    stop_source preparation_stop_;
    std::size_t next_origin_order_{};
    bool closing_{false};
    capability_scope preparations_;
};

}  // namespace ruvia::detail
