#include "model.h"

namespace website {

void validate(const create_input& m, ruvia::validator& v) {
    v.field<"name">(m).not_empty().max_chars(128);
    v.field<"port">(m).between(1, 65535);
    v.field<"description">(m).max_chars(1024);
}

}  // namespace website
