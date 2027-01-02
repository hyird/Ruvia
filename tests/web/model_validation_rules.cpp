#include "model_validation.h"

namespace model_validation_test {

void validate(const order& model, ruvia::validator& checks) {
    if (model.get<"wholesale">()) {
        checks.field<"quantity">(model).min(10, "minimum ten").custom([](std::int32_t quantity) {
            return quantity % 2 == 0;
        }, "sold in pairs");
    }
}

}  // namespace model_validation_test
