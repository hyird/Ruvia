#include <cstdint>

#include "ruvia/model_json.h"

namespace model_validation_negative {

RUVIA_MODEL(request, ruvia::validated, RUVIA_REQUIRED_FIELD(quantity, std::int32_t));

#if defined(RUVIA_TEST_WRONG_RETURN)
bool validate(const request&, ruvia::validator&);
#elif defined(RUVIA_TEST_WRONG_PARAMETER)
void validate(request&, ruvia::validator&);
#elif defined(RUVIA_TEST_COPIED_VALIDATOR)
void validate(const request&, ruvia::validator);
#elif defined(RUVIA_TEST_UNKNOWN_FIELD)
void validate(const request& model, ruvia::validator& checks) {
    checks.field<"missing">(model).min(1);
}
#elif defined(RUVIA_TEST_INVALID_RULE)
void validate(const request& model, ruvia::validator& checks) {
    checks.field<"quantity">(model).email();
}
#elif !defined(RUVIA_TEST_MISSING_DECLARATION)
void validate(const request&, ruvia::validator&);
#endif

bool check(const request& model) {
    return ruvia::validate_model(model).ok();
}

}  // namespace model_validation_negative
