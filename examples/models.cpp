// Typed models, validation rules, route binding, and standalone JSON/form codecs.
// Run with no arguments to execute the offline codec/traversal/validator demo and exit.
// Run with --serve to start an HTTP server on 127.0.0.1:8081:
//   curl "http://127.0.0.1:8081/models/search?q=hello&page=2"
//   POST JSON to /models/register, PATCH /models/profile, POST form to /models/contact.

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/json_codec.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_form.h"
#include "ruvia/model_json.h"
#include "ruvia/routes.h"

namespace ruvia::examples::models_example {

[[nodiscard]] bool has_ruvia_code_prefix(const std::string& code) {
    return std::string_view(code).starts_with("CY-");
}

RUVIA_MODEL(profile_request, ruvia::validated,
    RUVIA_REQUIRED_FIELD_NAME("displayName", display_name, std::string),
    RUVIA_REQUIRED_FIELD(email, std::string),
    RUVIA_OPTIONAL_FIELD(age, std::uint32_t));
void validate(const profile_request& m, ruvia::validator& v) {
    v.field<"display_name">(m).min_chars(2, "display name is too short").max_chars(64, "display name is too long");
    v.field<"email">(m).email("email format is invalid");
    v.field<"age">(m).min(0, "age is too small").max(130, "age is too large");
}

RUVIA_MODEL(role_request, ruvia::validated, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(level, std::uint32_t));
void validate(const role_request& m, ruvia::validator& v) {
    v.field<"name">(m).one_of({"admin", "user", "editor"}, "role is not allowed");
    v.field<"level">(m).min(1, "level is too small").max(10, "level is too large");
}

RUVIA_MODEL(register_request, ruvia::validated,
    RUVIA_OPTIONAL_FIELD_NAME("user_name", username, std::string, RUVIA_DEFAULT_VALUE("guest")),
    RUVIA_REQUIRED_FIELD(password, std::string),
    RUVIA_OPTIONAL_FIELD(code, std::string),
    RUVIA_REQUIRED_FIELD(profile, profile_request),
    RUVIA_REQUIRED_FIELD(roles, ruvia::model_array<role_request>),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>),
    RUVIA_OPTIONAL_FIELD(newsletter, bool));
void validate(const register_request& m, ruvia::validator& v) {
    v.field<"username">(m).pattern<"^[a-z][a-z0-9_]*$">("username format is invalid");
    v.field<"password">(m).min_bytes(8, "password is too short");
    v.field<"code">(m).custom(has_ruvia_code_prefix, "code must use CY- prefix");
    v.field<"roles">(m).min(1, "too few roles").max(5, "too many roles");
}
RUVIA_MODEL(register_response, RUVIA_OPTIONAL_FIELD(username, std::string), RUVIA_OPTIONAL_FIELD_NAME("roleCount", role_count, std::uint32_t), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>));
RUVIA_MODEL(profile_changes, RUVIA_OPTIONAL_FIELD(enabled, bool), RUVIA_OPTIONAL_FIELD(remark, std::string, RUVIA_NULLABLE));
RUVIA_MODEL(model_config, RUVIA_OPTIONAL_FIELD(retries, std::uint8_t, RUVIA_INITIAL_VALUE(3)), RUVIA_OPTIONAL_FIELD_NAME("timeoutMs", timeout_ms, std::uint16_t, RUVIA_INITIAL_VALUE(250)), RUVIA_OPTIONAL_FIELD(payload, std::vector<std::byte>));

RUVIA_MODEL(contact_form, ruvia::validated, RUVIA_OPTIONAL_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(email, std::string), RUVIA_OPTIONAL_FIELD(message, std::string));
void validate(const contact_form& m, ruvia::validator& v) {
    v.field<"name">(m).min_chars(2, "name is too short");
    v.field<"email">(m).email("email format is invalid");
    v.field<"message">(m).min_chars(10, "message is too short");
}

RUVIA_MODEL(search_query, ruvia::validated, RUVIA_REQUIRED_FIELD(q, std::string), RUVIA_OPTIONAL_FIELD(page, std::uint32_t));
void validate(const search_query& m, ruvia::validator& v) {
    v.field<"q">(m).min_bytes(2, "query is too short");
    v.field<"page">(m).min(1, "page is too small");
}

RUVIA_MODEL(category_params, ruvia::validated, RUVIA_REQUIRED_FIELD(id, std::string));
void validate(const category_params& m, ruvia::validator& v) {
    v.field<"id">(m).min_bytes(2, "category id is too short");
}

RUVIA_MODEL(request_headers, ruvia::validated, RUVIA_REQUIRED_FIELD_NAME("x-request-id", request_id, std::string));
void validate(const request_headers& m, ruvia::validator& v) {
    v.field<"request_id">(m).min_bytes(8, "request id is too short");
}

RUVIA_MODEL(preferences_cookie, ruvia::validated, RUVIA_REQUIRED_FIELD(theme, std::string));
void validate(const preferences_cookie& m, ruvia::validator& v) {
    v.field<"theme">(m).one_of({"light", "dark"}, "theme is not allowed");
}
RUVIA_MODEL(category, RUVIA_OPTIONAL_FIELD(name, std::string), RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<category>));
RUVIA_MODEL(import_record, ruvia::validated, RUVIA_REQUIRED_FIELD(name, std::string), RUVIA_REQUIRED_FIELD(count, std::int64_t), RUVIA_OPTIONAL_FIELD(ratio, double), RUVIA_OPTIONAL_FIELD(enabled, bool), RUVIA_OPTIONAL_FIELD(labels, ruvia::model_array<std::string>), RUVIA_OPTIONAL_FIELD(metadata, ruvia::json_object));

void validate(const import_record& m, ruvia::validator& v) {
    v.field<"name">(m).min_bytes(2, "name is too short");
    v.field<"count">(m).between(1, 100);
}

class model_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto models = r.group("/models");
        models.post("/register", &model_controller::register_user, ruvia::json_body<register_request>{});
        models.patch("/profile", &model_controller::patch_profile, ruvia::json_body<profile_changes>{});
        models.post("/contact", &model_controller::contact, ruvia::form_body<contact_form>{});
        models.get("/search", &model_controller::search, ruvia::query_model<search_query>{});
        models.get("/category", &model_controller::category_tree);
        models.get("/category/:id", &model_controller::category_by_id, ruvia::path_model<category_params>{});
        models.get("/config", &model_controller::config);
        models.get("/headers", &model_controller::headers, ruvia::header_model<request_headers>{});
        models.get("/cookies", &model_controller::cookies, ruvia::cookie_model<preferences_cookie>{});
        models.post("/feedback", &model_controller::feedback);
    }

private:
    ruvia::http_response config(ruvia::buffered_context&) {
        model_config value;
        constexpr std::array<std::byte, 4> bytes_value{std::byte{0}, std::byte{1}, std::byte{2}, std::byte{255}};
        value.set<"payload">(ruvia::byte_view(bytes_value));
        return ruvia::response::json(value);
    }

    ruvia::http_response patch_profile(ruvia::buffered_context&, const profile_changes& patch) {
        return ruvia::response::json(patch);
    }

    ruvia::http_response register_user(ruvia::buffered_context&, const register_request& request) {
        register_response response;
        response.set<"username">(request.get<"username">());
        response.set<"role_count">(static_cast<std::uint32_t>(request.get<"roles">().size()));
        response.ensure<"tags">().emplace_back("created");
        response.ensure<"tags">().emplace_back("validated");
        return ruvia::response::json(response, {.status_ = ruvia::http_status::created});
    }

    ruvia::task<ruvia::http_response> feedback(ruvia::buffered_context& c) {
        auto reply = [](std::string_view kind, const contact_form& f) {
            std::string body(kind);
            const auto* name = f.try_get<"name">();
            body.append(" feedback from ").append(name ? std::string_view(*name) : "anonymous").push_back('\n');
            return ruvia::response::text(std::move(body));
        };
        if (const auto json = co_await ruvia::read_json_if<contact_form>(c); !json) {
            co_return ruvia::response::error(json.error());
        } else if (*json) {
            co_return reply("json", **json);
        }
        if (const auto form = co_await ruvia::read_form_if<contact_form>(c); !form) {
            co_return ruvia::response::error(form.error());
        } else if (*form) {
            co_return reply("form", **form);
        }
        co_return ruvia::response::text("no feedback body\n");
    }

    ruvia::http_response contact(ruvia::buffered_context&, const contact_form& f) {
        const auto* name = f.try_get<"name">();
        return ruvia::response::text(name ? std::string_view(*name) : "anonymous");
    }

    ruvia::http_response search(ruvia::buffered_context&, const search_query& q) {
        std::string body("search=");
        body.append(q.get<"q">());
        if (const auto* page = q.try_get<"page">()) {
            body.append(" page=");
            ruvia::append_decimal(body, *page);
        }
        body.push_back('\n');
        return ruvia::response::text(std::move(body));
    }

    ruvia::http_response category_tree(ruvia::buffered_context&) {
        category root;
        root.set<"name">("root");
        root.ensure<"children">().emplace_back().set<"name">("leaf");
        return ruvia::response::json(root);
    }

    ruvia::http_response category_by_id(ruvia::buffered_context&, const category_params& p) {
        return ruvia::response::text(p.get<"id">());
    }
    ruvia::http_response headers(ruvia::buffered_context&, const request_headers& h) {
        return ruvia::response::text(h.get<"request_id">());
    }
    ruvia::http_response cookies(ruvia::buffered_context&, const preferences_cookie& p) {
        return ruvia::response::text(p.get<"theme">());
    }
};

void print_issues(const std::vector<ruvia::validation_issue>& issues) {
    for (const auto& issue : issues) {
        std::cerr << issue.field() << ": " << issue.code() << ": " << issue.message() << '\n';
    }
}

void print_parse_error(const ruvia::model_parse_error& error) {
    std::cerr << error.message() << '\n';
    print_issues(error.issues());
}

int run_offline_demo() {
    std::string input(R"({"name":"sample","count":7,"ratio":1.25,"enabled":true,"labels":["a","b"],"metadata":{"revision":2}})");
    auto parsed = ruvia::parse_json<import_record>(input);
    if (!parsed) {
        print_parse_error(parsed.error());
        return 1;
    }
    auto owned = std::move(*parsed);
    if (auto obj = ruvia::json_object_view::parse(input); !obj) {
        print_parse_error(obj.error());
        return 1;
    } else {
        (void)obj->for_each_field([](std::string_view name, const ruvia::json_value_view& value) {
            std::cout << name << '=' << value.view() << '\n';
            return true;
        });
        const auto labels = obj->get<ruvia::json_value>("labels");
        if (labels.status() != ruvia::unique_lookup_status::found || !labels.value() || !labels.value()->for_each_element([](const ruvia::json_value& elem) {
            const auto label = elem.get<std::string>();
            if (label) {
                std::cout << "label=" << *label << '\n';
            }
            return label.has_value();
        })) {
            std::cerr << "labels must appear once as a string array\n";
            return 1;
        }
    }
    input.assign("original buffer overwritten");

    // A locally constructed record has not passed through a request binder.
    import_record local;
    local.set<"name">("local").set<"count">(1);
    const auto validation = ruvia::validate_model(local);
    if (!validation.ok()) {
        print_issues(validation.issues());
        return 1;
    }
    std::cout << ruvia::to_json(owned) << '\n';
    if (const auto form = ruvia::parse_form<contact_form>("name=Form+User&email=form@example.com&message=hello+from+form"); !form) {
        print_parse_error(form.error());
        return 1;
    } else {
        std::cout << ruvia::to_json(*form) << '\n';
    }
    if (const auto numbers = ruvia::parse_json<ruvia::model_array<std::uint64_t>>("[1,2,3]"); !numbers) {
        print_parse_error(numbers.error());
        return 1;
    } else {
        std::cout << ruvia::to_json(*numbers) << '\n';
    }
    if (const auto overflow = ruvia::parse_json<std::uint8_t>("256"); overflow) {
        std::cerr << "integer bounds were not enforced\n";
        return 1;
    } else {
        print_parse_error(overflow.error());
    }
    return 0;
}

}  // namespace ruvia::examples::models_example

int main(int argc, char** argv) {
    using namespace ruvia::examples::models_example;
    try {
        if (argc == 1) {
            return run_offline_demo();
        }
        if (argc == 2 && std::string_view(argv[1]) == "--serve") {
            ruvia::app()
                .controller<model_controller>()
                .append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = 8081}})
                .set_workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install})
                .run();
            return 0;
        }
        throw std::invalid_argument("usage: ruvia_example_models [--serve]");
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
