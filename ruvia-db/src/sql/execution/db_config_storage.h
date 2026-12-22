#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include "ruvia/client_tls.h"
#include "ruvia/db_config.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_capability.h"

namespace ruvia::detail {

struct db_cache_config_storage final {
    explicit db_cache_config_storage(const db_cache_config& source_value) :
        duration_(ceil_milliseconds(source_value.duration_.value())),
        ignore_errors_(source_value.ignore_errors_),
        key_prefix_(source_value.key_prefix_) {
        if (duration_.count() <= 0 || key_prefix_.empty()) {
            throw std::invalid_argument("database cache requires a positive duration and nonempty namespace");
        }
    }
    std::chrono::milliseconds duration_;
    bool ignore_errors_;
    std::string key_prefix_;
};

// Worker/app-owned copy of the public startup configuration.
struct db_config_storage final {
    explicit db_config_storage(const db_config& config);

    db_driver driver_{db_driver::unspecified};
    std::string host_;
    std::uint16_t port_{0};
    std::string username_;
    std::string password_;
    client_tls_config_storage tls_;
    std::string database_;
    std::size_t pool_size_per_worker_;
    std::optional<timeout_duration> connect_timeout_;
    std::optional<timeout_duration> read_timeout_;
    std::optional<timeout_duration> write_timeout_;
    std::optional<timeout_duration> command_timeout_;
    std::optional<timeout_duration> acquire_timeout_;
    std::optional<timeout_duration> transaction_timeout_;
    // Whether a slot whose connection ended connects again on its next use.
    // Off for a pool bound to the sessions it opened at startup (the
    // migrator's): a statement on a lost session then fails rather than run
    // on a new one that lacks the old one's session-scoped state.
    bool reconnect_{true};
    db_statement_policy statement_policy_{db_statement_policy::cached};
};

struct db_query_cache_registration_storage final {
    explicit db_query_cache_registration_storage(const db_query_cache_registration& source_value) :
        redis_alias_(source_value.redis_alias_),
        policy_(source_value.policy_),
        store_(source_value.store_) {
        if (!store_) {
            validate_capability_alias(redis_alias_, "database query cache Redis alias must not be empty");
        }
    }
    std::string redis_alias_;
    db_cache_config_storage policy_;
    std::shared_ptr<db_query_cache_store> store_;
};

struct db_definition final {
    using config_storage_type = db_config_storage;
    std::string alias_;
    db_config_storage config_;
    std::optional<db_query_cache_registration_storage> query_cache_{};
};

}  // namespace ruvia::detail
