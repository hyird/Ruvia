#include "service.h"

#include <utility>

#include "entity.h"
#include "ruvia/db_repository.h"
#include "ruvia/model_json.h"

namespace website::service {

ruvia::task<create_output> create(ruvia::db_executor db, const create_input& input) {
    site record;
    record.set<"name">(input.get<"name">()).set<"port">(input.get<"port">());
    if (const auto* description = input.try_get<"description">()) {
        record.set<"description">(*description);
    } else {
        record.set_null<"description">();
    }

    auto repo = db.repository<site>();
    (void)co_await repo.insert(record);
    co_return ruvia::project_fields<create_output>(std::move(record));
}

}  // namespace website::service
