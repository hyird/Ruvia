#include <cstdint>

#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
#include "ruvia/routes.h"

namespace controller_model_signature_test {

RUVIA_MODEL(create_request, RUVIA_REQUIRED_FIELD(id, std::uint32_t));
RUVIA_MODEL(update_request, RUVIA_REQUIRED_FIELD(id, std::uint32_t));

class items_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.post("/items", &items_controller::create, ruvia::json_body<create_request>{});
    }

private:
#ifdef RUVIA_TEST_MISMATCHED_MODEL
    using input_type = update_request;
#else
    using input_type = create_request;
#endif
    ruvia::task<ruvia::http_response> create(ruvia::buffered_context&, const input_type& input) {
        co_return ruvia::response::json(input);
    }
};

}  // namespace controller_model_signature_test
