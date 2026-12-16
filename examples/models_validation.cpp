// Typed models and validation: rules live on model fields; routes select the
// source with json_body/form_body/Query/Path/Header/Cookie.
// Handlers return HTTP responses using c.json(model).
// read_json_if/read_form_if parse optional bodies and run field rules when media type matches.
// Run ruvia_example_models_validation on port 8081.
// curl "http://127.0.0.1:8081/models/search?q=hello&page=2"
// POST JSON to /models/register and form data to /models/contact.
// Missing required values and invalid fields become structured HTTP errors
// before a handler runs. Keep parsed request-backed models inside the request.

#include <cstdint>
#include <exception>
#include <iostream>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/app.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/controller.h"
#include "ruvia/middleware.h"
#include "ruvia/model_binding.h"
#include "ruvia/model_json.h"
namespace ruvia::examples::models_validation_example {

[[nodiscard]] bool has_ruvia_code_prefix(const ruvia::model_string& code) {
    return code.view().starts_with("CY-");
}

RUVIA_MODEL(profile_request, RUVIA_REQUIRED_FIELD_NAME("displayName", display_name, ruvia::model_string, RUVIA_MIN_CHARS(2, "display name is too short"), RUVIA_MAX_CHARS(64, "display name is too long")), RUVIA_REQUIRED_FIELD(email, ruvia::model_string, RUVIA_EMAIL("email format is invalid")), RUVIA_OPTIONAL_FIELD(age, std::uint32_t, RUVIA_MIN(0, "age is too small"), RUVIA_MAX(130, "age is too large")));

RUVIA_MODEL(role_request, RUVIA_REQUIRED_FIELD(name, ruvia::model_string, RUVIA_ONE_OF("role is not allowed", "admin", "user", "editor")), RUVIA_OPTIONAL_FIELD(level, std::uint32_t, RUVIA_MIN(1, "level is too small"), RUVIA_MAX(10, "level is too large")));

RUVIA_MODEL(register_request, RUVIA_OPTIONAL_FIELD_NAME("user_name", username, ruvia::model_string, RUVIA_DEFAULT("guest"), RUVIA_PATTERN("^[a-z][a-z0-9_]*$", "username format is invalid")), RUVIA_REQUIRED_FIELD(password, ruvia::model_string, RUVIA_MIN_BYTES(8, "password is too short")), RUVIA_OPTIONAL_FIELD(code, ruvia::model_string, RUVIA_CUSTOM(has_ruvia_code_prefix, "code must use CY- prefix")), RUVIA_REQUIRED_FIELD(profile, profile_request), RUVIA_REQUIRED_FIELD(roles, ruvia::model_array<role_request>, RUVIA_MIN(1, "too few roles"), RUVIA_MAX(5, "too many roles")), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<ruvia::model_string>), RUVIA_OPTIONAL_FIELD(newsletter, bool));

RUVIA_MODEL(register_response, RUVIA_OPTIONAL_FIELD(username, ruvia::model_string), RUVIA_OPTIONAL_FIELD_NAME("roleCount", role_count, std::uint32_t), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<ruvia::model_string>));

RUVIA_MODEL(profile_changes, RUVIA_OPTIONAL_FIELD(enabled, bool), RUVIA_OPTIONAL_FIELD(remark, ruvia::model_string, RUVIA_NULLABLE));

RUVIA_MODEL(model_config, RUVIA_OPTIONAL_FIELD(retries, std::uint8_t, RUVIA_INITIAL(3)), RUVIA_OPTIONAL_FIELD_NAME("timeoutMs", timeout_ms, std::uint16_t, RUVIA_INITIAL(250)), RUVIA_OPTIONAL_FIELD(payload, ruvia::model_bytes));

RUVIA_MODEL(contact_form, RUVIA_OPTIONAL_FIELD(name, ruvia::model_string, RUVIA_MIN_CHARS(2, "name is too short")), RUVIA_OPTIONAL_FIELD(email, ruvia::model_string, RUVIA_EMAIL("email format is invalid")), RUVIA_OPTIONAL_FIELD(message, ruvia::model_string, RUVIA_MIN_CHARS(10, "message is too short")));

RUVIA_MODEL(search_query, RUVIA_REQUIRED_FIELD(q, ruvia::model_string, RUVIA_MIN_BYTES(2, "query is too short")), RUVIA_OPTIONAL_FIELD(page, std::uint32_t, RUVIA_MIN(1, "page is too small")));

RUVIA_MODEL(category_params, RUVIA_REQUIRED_FIELD(id, ruvia::model_string, RUVIA_MIN_BYTES(2, "category id is too short")));

RUVIA_MODEL(request_headers, RUVIA_REQUIRED_FIELD_NAME("x-request-id", request_id, ruvia::model_string, RUVIA_MIN_BYTES(8, "request id is too short")));

RUVIA_MODEL(preferences_cookie, RUVIA_REQUIRED_FIELD(theme, ruvia::model_string, RUVIA_ONE_OF("theme is not allowed", "light", "dark")));

RUVIA_MODEL(category, RUVIA_OPTIONAL_FIELD(name, ruvia::model_string), RUVIA_OPTIONAL_FIELD(children, ruvia::model_boxed_array<category>));

class model_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/models")

    RUVIA_ROUTES_BEGIN(model_controller)
    RUVIA_POST("/register", register_user, ruvia::json_body<register_request>);
    RUVIA_PATCH("/profile", patch_profile, ruvia::json_body<profile_changes>);
    RUVIA_POST("/contact", contact, ruvia::form_body<contact_form>);
    RUVIA_GET("/search", search, ruvia::query_model<search_query>);
    RUVIA_GET("/category", category);
    RUVIA_GET("/config", config);
    RUVIA_GET("/category/:id", category_by_id, ruvia::path_model<category_params>);
    RUVIA_GET("/headers", headers, ruvia::header_model<request_headers>);
    RUVIA_GET("/cookies", cookies, ruvia::cookie_model<preferences_cookie>);
    RUVIA_POST("/feedback", feedback);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> config(ruvia::context& c) {
        // INITIAL applies to this construction, not to JSON request parsing.
        model_config value;
        constexpr std::array<std::byte, 4> bytes_value{std::byte{0}, std::byte{1}, std::byte{2}, std::byte{255}};
        value.set<"payload">(ruvia::byte_view(bytes_value));
        co_return c.json(value);  // payload is the base64 string "AAEC/w==".
    }

    // Echo the requested changes: omission means leave unchanged, null means
    // clear, and a concrete value means assign. No raw JSON inspection needed.
    ruvia::task<ruvia::http_response> patch_profile(ruvia::context& c, const profile_changes& patch) {
        co_return c.json(patch);
    }

    ruvia::task<ruvia::http_response> register_user(ruvia::context& c, const register_request& request) {
        register_response response;
        response.set<"username">(request.get<"username">().view());
        const auto& roles = request.get<"roles">();
        response.set<"role_count">(static_cast<std::uint32_t>(roles.size()));
        response.ensure<"tags">().emplace_back(ruvia::model_string("created"));
        response.ensure<"tags">().emplace_back(ruvia::model_string("validated"));
        co_return c.json(response, {.status_ = ruvia::http_status::created});
    }

    // read_json_if/read_form_if parse and validate when the media type matches. A malformed
    // selected body returns a request_bind_error; only a different Content-Type yields nullopt.
    ruvia::task<ruvia::http_response> feedback(ruvia::context& c) {
        if (const auto json = co_await c.read_json_if<contact_form>(); !json.has_value()) {
            co_return c.error_response(json.error());
        } else if (*json) {
            std::string body;
            body.append("json feedback from ");
            body.append((*json)->get<"name">().has_value() ? (*json)->get<"name">()->view() : "anonymous");
            body.push_back('\n');
            co_return c.text(std::move(body));
        }
        if (const auto form = co_await c.read_form_if<contact_form>(); !form.has_value()) {
            co_return c.error_response(form.error());
        } else if (*form) {
            std::string body;
            body.append("form feedback from ");
            body.append((*form)->get<"name">().has_value() ? (*form)->get<"name">()->view() : "anonymous");
            body.push_back('\n');
            co_return c.text(std::move(body));
        }
        co_return c.text("no feedback body\n");
    }

    ruvia::task<ruvia::http_response> contact(ruvia::context& c, const contact_form& form) {
        std::string body;
        body.append("message from ");
        body.append(form.get<"name">() ? form.get<"name">()->view() : "anonymous");
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> search(ruvia::context& c, const search_query& query) {
        const auto request_query = c.request().query("q");
        std::string body;
        body.append("search=");
        const auto query_value = query.get<"q">().view();
        body.append(query_value);
        body.append("\nquery-shared=");
        body.append(request_query.has_value() && request_query->data() == query_value.data() && request_query->size() == query_value.size() ? "true" : "false");
        if (const auto page = query.get<"page">()) {
            body.append("\npage=");
            ruvia::append_decimal(body, *page);
        }
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> category(ruvia::context& c) {
        models_validation_example::category root;
        root.set<"name">("root");
        root.ensure<"children">().emplace_back().set<"name">("leaf");
        co_return c.json(root);
    }

    ruvia::task<ruvia::http_response> category_by_id(ruvia::context& c, const category_params& params) {
        std::string body;
        body.append("category=");
        body.append(params.get<"id">().view());
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> headers(ruvia::context& c, const request_headers& headers) {
        std::string body;
        body.append("request-id=");
        body.append(headers.get<"request_id">().view());
        body.push_back('\n');
        co_return c.text(std::move(body));
    }

    ruvia::task<ruvia::http_response> cookies(ruvia::context& c, const preferences_cookie& cookies) {
        std::string body;
        body.append("theme=");
        body.append(cookies.get<"theme">().view());
        body.push_back('\n');
        co_return c.text(std::move(body));
    }
};

}  // namespace ruvia::examples::models_validation_example

int main() {
    try {
        ruvia::app().append_listener({.address_ = "0.0.0.0", .http_ = 8081}).set_workers({.worker_count_ = 2, .process_signal_handlers_ = ruvia::process_signal_handler_policy::install}).run();
    } catch (...) {
        std::cerr << ruvia::exception_text(std::current_exception()) << '\n';
        return 1;
    }
}
