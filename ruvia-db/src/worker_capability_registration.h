#pragma once

#include <algorithm>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "ruvia/worker_capability.h"

// Startup registration shared by the database and Redis worker capabilities:
// each keeps its named definitions in one extension found by its key.

namespace ruvia::detail {

// Upserts `replacement` into the definitions of the extension under
// `extension.key_`, adding `extension` on first registration. A replaced
// definition is destroyed after the host releases its configuration lock.
template <typename definition_type, typename host_type>
host_type& register_capability_definition(host_type& host, worker_capability_extension extension, definition_type replacement, const char* running_message) {
    std::optional<definition_type> retired;
    return host.edit_capability_extension(
        [&](std::vector<worker_capability_extension>& extensions) {
        const auto existing = std::ranges::find(extensions, extension.key_, &worker_capability_extension::key_);
        if (existing == extensions.end()) {
            auto definitions = std::make_shared<std::vector<definition_type>>();
            definitions->push_back(std::move(replacement));
            extension.app_config_ = std::move(definitions);
            extensions.push_back(std::move(extension));
            return;
        }
        auto& definitions = *static_cast<std::vector<definition_type>*>(existing->app_config_.get());
        upsert_named_capability_definition(definitions, std::move(replacement), retired);
    },
        running_message);
}

// Removes the extension under `key`; its definitions are destroyed after the
// host releases its configuration lock.
template <typename host_type>
host_type& clear_capability_extension(host_type& host, const void* key, const char* running_message) {
    std::shared_ptr<void> retired;
    return host.edit_capability_extension(
        [&](std::vector<worker_capability_extension>& extensions) {
        const auto existing = std::ranges::find(extensions, key, &worker_capability_extension::key_);
        if (existing != extensions.end()) {
            retired = std::move(existing->app_config_);
            extensions.erase(existing);
        }
    },
        running_message);
}

}  // namespace ruvia::detail
