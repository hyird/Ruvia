#include "model.h"

namespace website {

void validate(const create_input& m, ruvia::validator& v) {
    v.field<"name">(m).not_empty("网站名称不能为空").max_chars(128, "网站名称不能超过128个字符");
    v.field<"port">(m).between(1, 65535, "端口必须在1至65535之间");
    v.field<"description">(m).max_chars(1024, "描述不能超过1024个字符");
}

}  // namespace website
