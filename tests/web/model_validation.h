#pragma once

#include <cstdint>

#include "ruvia/model_json.h"

namespace model_validation_test {

RUVIA_MODEL(order, ruvia::validated, RUVIA_REQUIRED_FIELD(wholesale, bool), RUVIA_REQUIRED_FIELD(quantity, std::int32_t));
void validate(const order& model, ruvia::validator& checks);

RUVIA_MODEL(batch, RUVIA_REQUIRED_FIELD(groups, ruvia::model_map<ruvia::model_array<order>>));

}  // namespace model_validation_test
