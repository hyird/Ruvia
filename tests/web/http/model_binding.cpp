#include "ruvia/model_binding.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/controller.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_error.h"
#include "ruvia/middleware.h"
#include "ruvia/router.h"
#include "ruvia/test_app.h"

namespace {

using ruvia::test_request;
namespace status = ruvia::http_status;

void expect_ok(const ruvia::dispatch_response& response, std::string_view body) {
    EXPECT_EQ(response.status(), status::ok);
    EXPECT_EQ(response.body(), body);
}

void expect_error(const ruvia::dispatch_response& response, ruvia::http_status_code expected, std::string_view detail) {
    EXPECT_EQ(response.status(), expected);
    EXPECT_NE(response.body().find(detail), std::string_view::npos) << detail << " in " << response.body();
}

}  // namespace

namespace model_binding_tests {

RUVIA_MODEL(nested_model_item, RUVIA_REQUIRED_FIELD(id, std::uint32_t), RUVIA_OPTIONAL_FIELD(label, ruvia::model_string));

RUVIA_MODEL(nested_model_envelope, RUVIA_REQUIRED_FIELD(primary, nested_model_item), RUVIA_REQUIRED_FIELD(items, ruvia::model_array<nested_model_item>), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<ruvia::model_string>));

RUVIA_MODEL(request_binding_params, RUVIA_REQUIRED_FIELD(id, ruvia::model_string, RUVIA_MIN_BYTES(2, "id is too short")));

RUVIA_MODEL(request_binding_body, RUVIA_REQUIRED_FIELD(name, ruvia::model_string, RUVIA_MIN_BYTES(2, "name is too short")));

RUVIA_MODEL(patch_binding_body, RUVIA_REQUIRED_FIELD(token, ruvia::model_string), RUVIA_OPTIONAL_FIELD(retries, std::uint32_t, RUVIA_DEFAULT(0), RUVIA_MIN(1, "must be positive")), RUVIA_OPTIONAL_FIELD(remark, ruvia::model_string, RUVIA_NULLABLE, RUVIA_DEFAULT("fallback"), RUVIA_MIN_BYTES(2, "too short")), RUVIA_OPTIONAL_FIELD(enabled, bool));

RUVIA_MODEL(request_binding_out, RUVIA_REQUIRED_FIELD(id, ruvia::model_string), RUVIA_REQUIRED_FIELD(name, ruvia::model_string));

RUVIA_MODEL(dynamic_binding_body, RUVIA_OPTIONAL_FIELD(payload, ruvia::json_value), RUVIA_OPTIONAL_FIELD(object, ruvia::json_object), RUVIA_OPTIONAL_FIELD(numbers, ruvia::model_array<std::uint32_t>));

RUVIA_MODEL(tags_binding_input, RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<ruvia::model_string>), RUVIA_OPTIONAL_FIELD(numbers, ruvia::model_array<std::uint32_t>), RUVIA_OPTIONAL_FIELD(items, ruvia::model_array<request_binding_body>));

using strict_binding_json = ruvia::json_body<request_binding_body, ruvia::unknown_field_policy::reject>;
using strict_nested_json = ruvia::json_body<nested_model_envelope, ruvia::unknown_field_policy::reject>;

ruvia::task<request_binding_out> make_response(std::string_view id, std::string_view name) {
    request_binding_out response;
    response.set<"id">(id);
    response.set<"name">(name);
    co_return response;
}

class request_binding_controller final {
public:
    RUVIA_ROUTES_BEGIN(request_binding_controller)
    RUVIA_PUT("/request-binding/:id", update, ruvia::path_model<request_binding_params>, ruvia::json_body<request_binding_body>);
    RUVIA_PATCH("/request-binding-patch", patch, ruvia::json_body<patch_binding_body>);
    RUVIA_POST("/request-binding-echo", echo, ruvia::json_body<request_binding_body>);
    RUVIA_POST("/request-binding-dynamic", dynamic, ruvia::json_body<dynamic_binding_body>);
    RUVIA_POST("/request-binding-strict", echo, strict_binding_json);
    RUVIA_POST("/request-binding-strict-nested", strict_nested, strict_nested_json);
    RUVIA_POST("/request-binding-form", echo, ruvia::form_body<request_binding_body>);
    RUVIA_GET("/request-binding-query-tags", tags, ruvia::query_model<tags_binding_input>);
    RUVIA_GET("/request-binding-header-tags", tags, ruvia::header_model<tags_binding_input>);
    RUVIA_ROUTES_END

    ruvia::task<ruvia::http_response> tags(ruvia::context& c, const tags_binding_input& input) {
        if (!input.is_present<"tags">() && !input.is_present<"numbers">()) {
            co_return c.text("absent");
        }
        co_return c.json(input);
    }

    ruvia::task<ruvia::http_response> dynamic(ruvia::context& c, const dynamic_binding_body& body) {
        co_return c.json(body);
    }

    ruvia::task<ruvia::http_response> echo(ruvia::context& c, const request_binding_body& body) {
        co_return c.json(body);
    }

    ruvia::task<ruvia::http_response> strict_nested(ruvia::context& c, const nested_model_envelope& body) {
        co_return c.json(body);
    }

    ruvia::task<ruvia::http_response> patch(ruvia::context& c, const patch_binding_body& body) {
        if (!body.is_present<"remark">()) {
            co_return c.text("unchanged");
        }
        if (body.is_null<"remark">()) {
            co_return c.text("clear");
        }
        co_return c.text(body.get<"remark">()->view());
    }

    ruvia::task<ruvia::http_response> update(ruvia::context& c, const request_binding_params& params, const request_binding_body& body) {
        auto response = co_await make_response(params.get<"id">().view(), body.get<"name">().view());
        co_return c.json(response);
    }
};

class grouped_binding_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/grouped-binding", ruvia::path_model<request_binding_params>)
    RUVIA_ROUTES_BEGIN(grouped_binding_controller)
    RUVIA_GROUP_BEGIN("/nested", ruvia::query_model<tags_binding_input>)
    RUVIA_GROUP_BEGIN("/items", ruvia::header_model<request_binding_out>)
    RUVIA_POST("/:id", combine, ruvia::json_body<request_binding_body>);
    RUVIA_GROUP_END
    RUVIA_GROUP_END
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> combine(ruvia::context& c, const request_binding_params& path, const tags_binding_input& query, const request_binding_out& headers, const request_binding_body& body) const {
        const auto combined = co_await make_response(path.get<"id">().view(), body.get<"name">().view());
        if (!query.get<"tags">() || headers.get<"id">().view() != path.get<"id">().view()) {
            co_return c.text("unexpected route inputs");
        }
        co_return c.json(combined);
    }
};

TEST(Ruvia, grouped_route_injects_validated_models_in_outer_to_inner_order) {
    ruvia::test_app app;
    app.controllers<grouped_binding_controller>();
    auto request = test_request::post("/grouped-binding/nested/items/42?tags=active");
    request.set_header("id", "42").set_header("name", "from-header").json(R"({"name":"checked"})");
    expect_ok(app.dispatch(request), R"({"id":"42","name":"checked"})");
}

TEST(Ruvia, request_binding_enforces_defaults_and_exposes_patch_states) {
    ruvia::test_app app;
    app.controllers<request_binding_controller>();
    auto request = test_request::patch("/request-binding-patch");
    expect_ok(app.dispatch(request.json(R"({"token":"ok","retries":1})")), "unchanged");
    expect_ok(app.dispatch(request.json(R"({"token":"ok","retries":1,"remark":null})")), "clear");
    expect_ok(app.dispatch(request.json(R"({"token":"ok","retries":1,"remark":"changed"})")), "changed");

    for (const auto& [body, code] : {
             std::pair{R"({"token":"ok"})", "too_small"},
             std::pair{R"({"retries":1})", "required"},
             std::pair{R"({"token":"ok","retries":1,"enabled":null})", "invalid_type"},
             std::pair{R"({"token":"ok","retries":1,"remark":""})", "too_small"},
             std::pair{R"({"token":"ok","retries":1,"remark":null,"remark":"changed"})", "duplicate"},
         }) {
        SCOPED_TRACE(body);
        expect_error(app.dispatch(request.json(body)), status::bad_request, code);
    }
}

TEST(Ruvia, request_binding_serializes_the_validated_model_without_copying_fields) {
    ruvia::test_app app;
    app.controllers<request_binding_controller>();
    auto request = test_request::post("/request-binding-echo");
    expect_ok(app.dispatch(request.json(R"({"name":"A\u006c"})")), R"({"name":"Al"})");
    for (const auto body : {R"({"name":"A"})", R"({"name":null})", R"({})", R"({"name":"Al","name":"Bob"})"}) {
        EXPECT_EQ(app.dispatch(request.json(body)).status(), status::bad_request) << body;
    }
}

TEST(Ruvia, request_binding_decodes_a_compressed_model_above_the_inline_limit) {
    const std::string json = R"({"name":")" + std::string(96 * 1024, 'x') + R"("})";
    const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, json, {.max_encoded_bytes_ = json.size()});
    ASSERT_TRUE(encoded.has_value());

    ruvia::test_app app;
    app.controllers<request_binding_controller>();
    const auto response = app.dispatch(test_request::post("/request-binding-echo").set_header("Content-Encoding", "gzip").body(*encoded, "application/json"));
    ASSERT_EQ(response.status(), status::ok);
    EXPECT_EQ(response.body(), json);
}

TEST(Ruvia, json_body_strict_mode_rejects_unknown_fields_without_affecting_other_sources) {
    ruvia::test_app app;
    app.controllers<request_binding_controller>();
    constexpr auto extra = R"({"name":"Al","extra":true})";
    auto strict = test_request::post("/request-binding-strict");
    EXPECT_EQ(app.dispatch(strict.json(R"({"name":"Al"})")).status(), status::ok);
    expect_error(app.dispatch(strict.json(extra)), status::bad_request, "unknown_field");
    expect_error(app.dispatch(test_request::post("/request-binding-strict-nested").json(R"({"primary":{"id":1},"items":[{"id":2,"extra":true}]})")), status::bad_request, "items[0].extra");
    EXPECT_EQ(app.dispatch(test_request::post("/request-binding-echo").json(extra)).status(), status::ok);
    EXPECT_EQ(app.dispatch(test_request::post("/request-binding-form").form("name=Al&extra=true")).status(), status::ok);
}

}  // namespace model_binding_tests

namespace media_binding_test {

RUVIA_MODEL(
    patch_item_input,
    RUVIA_REQUIRED_FIELD(title, ruvia::model_string, RUVIA_MIN_CHARS(2, "title requires at least 2 codepoints"), RUVIA_MAX_BYTES(32, "title exceeds byte ceiling")),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<ruvia::model_string>));

using unprocessable_patch_json = ruvia::json_body<patch_item_input, ruvia::unknown_field_policy::ignore, ruvia::http_status::unprocessable_content>;
using unprocessable_strict_patch_json = ruvia::strict_json_body<patch_item_input, ruvia::http_status::unprocessable_content>;

template <typename callback, typename... modifiers>
concept accepts_post = requires(ruvia::router& routes, callback fn) { routes.template post<modifiers...>("/", fn); };

using typed_post = ruvia::task<ruvia::http_response> (*)(ruvia::context&, const patch_item_input&);
using string_post = ruvia::task<ruvia::http_response> (*)(ruvia::context&, const std::string&);
using validate_only_post = ruvia::task<ruvia::http_response> (*)(ruvia::context&);
static_assert(accepts_post<typed_post, unprocessable_patch_json>);
static_assert(accepts_post<validate_only_post, unprocessable_patch_json>);
static_assert(!accepts_post<string_post, unprocessable_patch_json>);
static_assert(!accepts_post<typed_post>);

template <typename request_type>
concept has_unchecked_model_lookup = requires(request_type request) { request.template validated<patch_item_input>(); };
static_assert(!has_unchecked_model_lookup<ruvia::context_request>);

class media_binding_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/media-binding")

    RUVIA_ROUTES_BEGIN(media_binding_controller)
    RUVIA_PATCH("/items", patch_item, unprocessable_patch_json);
    RUVIA_PATCH("/items-strict", patch_item, unprocessable_strict_patch_json);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> patch_item(ruvia::context& c, const patch_item_input& body) {
        co_return c.json(body);
    }
};

}  // namespace media_binding_test

TEST(Ruvia, model_binding_accepts_structured_json_suffixes_and_custom_validation_status) {
    using namespace media_binding_test;

    for (const auto type : {"application/json", "application/json; charset=utf-8", R"(application/merge-patch+json; charset="UTF-8")", "application/vnd.api+json"}) {
        EXPECT_TRUE(ruvia::is_json_media_type(type)) << type;
    }
    for (const auto type : {"application/+json", "text/plain+json", "application/json; charset=iso-8859-1"}) {
        EXPECT_FALSE(ruvia::is_json_media_type(type)) << type;
    }
    for (const auto type : {"application/x-www-form-urlencoded", "application/x-www-form-urlencoded; charset=UTF-8", R"(application/x-www-form-urlencoded; charset="\u\t\f\-8")"}) {
        EXPECT_TRUE(ruvia::is_form_urlencoded_media_type(type)) << type;
    }
    for (const auto type : {R"(application/x-www-form-urlencoded; charset="\l\a\t\i\n1")", "application/x-www-form-urlencoded; charset=latin1"}) {
        EXPECT_FALSE(ruvia::is_form_urlencoded_media_type(type)) << type;
    }

    ruvia::test_app app;
    app.controllers<media_binding_controller>();

    constexpr auto merge_patch = "application/merge-patch+json";
    constexpr auto valid = R"({"title":"你好","tags":["x"]})";
    auto patch = test_request::patch("/media-binding/items");
    expect_ok(app.dispatch(patch.body(valid, merge_patch)), valid);
    expect_error(app.dispatch(patch.body(R"({"title":"你"})", merge_patch)), status::unprocessable_content, "validation_failed");

    auto strict = test_request::patch("/media-binding/items-strict");
    expect_error(app.dispatch(strict.json(R"({"title":"ok","extra":1})")), status::unprocessable_content, "unknown_field");
    EXPECT_EQ(app.dispatch(strict.json("{not-json")).status(), status::bad_request);
}

TEST(Ruvia, request_binding_form_keeps_malformed_percent_sequences_literally) {
    // WHATWG application/x-www-form-urlencoded parsing keeps a '%' that does not
    // start a valid escape.
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    auto request = test_request::post("/request-binding-form");
    for (const auto invalid : {"%", "%G0", "%0G"}) {
        const auto name = std::string("name=Al") + invalid;
        const auto unknown = std::string("unknown=") + invalid;
        const auto expected = std::string(R"({"name":"Al)") + invalid + R"("})";
        expect_ok(app.dispatch(request.form(name + '&' + unknown)), expected);
        expect_ok(app.dispatch(request.form(unknown + '&' + name)), expected);
    }
    expect_ok(app.dispatch(request.form("name=A%6C&unknown=%00%26%3D%FF")), R"({"name":"Al"})");
}

TEST(Ruvia, request_binding_validates_inputs_and_serializes_service_model) {
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    auto update = test_request::put("/request-binding/u1");
    const auto ok = app.dispatch(update.json(R"({"name":"Al"})"));
    EXPECT_EQ(ok.status(), status::ok);
    EXPECT_NE(ok.body().find(R"("id":"u1")"), std::string_view::npos);
    EXPECT_NE(ok.body().find(R"("name":"Al")"), std::string_view::npos);
    EXPECT_EQ(app.dispatch(test_request::put("/request-binding/x").json(R"({"name":"Al"})")).status(), status::bad_request);
    EXPECT_EQ(app.dispatch(update.json(R"({"name":"A"})")).status(), status::bad_request);
}

TEST(Ruvia, request_binding_dynamic_json_distinguishes_syntax_from_field_type_errors) {
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    auto request = test_request::post("/request-binding-dynamic");
    for (const auto body : {R"({"object":[1]})", R"({"object": [1]})", R"({"object":"x"})", R"({"object": "x"})"}) {
        SCOPED_TRACE(body);
        expect_error(app.dispatch(request.json(body)), status::bad_request, "invalid_type");
    }
    for (const auto body : {R"({"payload":})", R"({"payload": })", R"({"payload":[1,})", R"({"object":{"x":}})"}) {
        SCOPED_TRACE(body);
        const auto response = app.dispatch(request.json(body));
        expect_error(response, status::bad_request, "invalid json body");
        EXPECT_EQ(response.body().find("validation_failed"), std::string_view::npos);
    }
}

TEST(Ruvia, request_binding_large_wrong_type_arrays_report_field_validation) {
    std::string elements = "0";
    for (std::size_t index = 1; index < 40000; ++index) {
        elements += ",0";
    }
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    auto request = test_request::post("/request-binding-dynamic");
    for (const auto& body : {R"({"object":[)" + elements + "]}", R"({"numbers":[)" + elements + R"(,"wrong type"]})"}) {
        const auto response = app.dispatch(request.json(body));
        expect_error(response, status::bad_request, "validation_failed");
        EXPECT_NE(response.body().find("invalid_type"), std::string_view::npos);
        EXPECT_EQ(response.body().find("invalid json body"), std::string_view::npos);
    }
}

TEST(Ruvia, request_binding_collects_scalar_arrays_and_rejects_object_arrays_in_query_and_headers) {
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    for (const auto target : {"/request-binding-query-tags", "/request-binding-header-tags"}) {
        SCOPED_TRACE(target);
        expect_ok(app.dispatch(test_request::get(target)), "absent");
    }
    expect_ok(app.dispatch(test_request::get("/request-binding-query-tags?tags=a")), R"({"tags":["a"]})");
    expect_ok(app.dispatch(test_request::get("/request-binding-query-tags?tags=a&tags=b&numbers=1&numbers=2")), R"({"tags":["a","b"],"numbers":[1,2]})");

    const auto bad_elem = app.dispatch(test_request::get("/request-binding-query-tags?numbers=1&numbers=bad"));
    expect_error(bad_elem, status::bad_request, "numbers[1]");
    EXPECT_NE(bad_elem.body().find("invalid_type"), std::string_view::npos);
    expect_error(app.dispatch(test_request::get("/request-binding-query-tags?items=a")), status::bad_request, "invalid_type");

    constexpr auto headers = "/request-binding-header-tags";
    expect_ok(app.dispatch(test_request::get(headers).append_header("Tags", "a").append_header("tags", "b")), R"({"tags":["a","b"]})");
    expect_error(app.dispatch(test_request::get(headers).set_header("Items", "a")), status::bad_request, "invalid_type");
}

namespace {

[[nodiscard]] ruvia::http_error_value make_validation_error(const ruvia::validator& value) {
    return ruvia::http_error_value({.status_ = status::unprocessable_content, .code_ = "invalid_payload", .message_ = "payload failed validation", .validation_issues_ = value.issues()});
}

void check_owned_error(const ruvia::http_error_value& error, std::size_t count) {
    EXPECT_EQ(error.view().status(), status::unprocessable_content);
    EXPECT_EQ(error.view().code(), "invalid_payload");
    EXPECT_EQ(error.message(), "payload failed validation");
    const auto issues = error.validation_issues();
    ASSERT_EQ(issues.size(), count);
    EXPECT_EQ(issues[0].field(), std::string(128, 'f'));
    EXPECT_EQ(issues[0].message(), std::string(256, 'm'));
    if (count == 2) {
        EXPECT_EQ(issues[1].field(), "secondary");
    }
}

}  // namespace

TEST(Ruvia, http_error_value_copy_move_and_assignment_preserve_owned_issues) {
    const auto original = [] {
        ruvia::validator input;
        input.add(std::string(128, 'f'), "required", std::string(256, 'm'));
        return make_validation_error(input);
    }();
    ruvia::http_error_value copied(original);
    ruvia::http_error_value copy_assigned({.status_ = ruvia::http_status::bad_request});
    copy_assigned = original;

    ruvia::http_error_value moved(std::move(copied));
    ruvia::http_error_value move_assigned({.status_ = ruvia::http_status::bad_request});
    move_assigned = std::move(moved);

    check_owned_error(copy_assigned, 1);
    check_owned_error(move_assigned, 1);
    EXPECT_TRUE(copied.validation_issues().empty());
    EXPECT_TRUE(moved.validation_issues().empty());
}

TEST(Ruvia, http_error_value_retains_copied_and_moved_validator_issues) {
    ruvia::validator input;
    input.add(std::string(128, 'f'), std::string(96, 'c'), std::string(256, 'm'));
    input.add("secondary", "invalid", "second issue");
    ruvia::validator copied(input);
    check_owned_error(make_validation_error(copied), 2);
    ruvia::validator moved(std::move(copied));
    check_owned_error(make_validation_error(moved), 2);
}

namespace strict_sources_and_conditional_readers_test {

RUVIA_MODEL(
    cookie_prefs_input,
    RUVIA_REQUIRED_FIELD(theme, ruvia::model_string, RUVIA_MIN_BYTES(2, "theme too short")),
    RUVIA_OPTIONAL_FIELD(flags, ruvia::model_array<ruvia::model_string>));

RUVIA_MODEL(
    header_only_input,
    RUVIA_REQUIRED_FIELD_NAME("x-api-client", client, ruvia::model_string, RUVIA_MIN_BYTES(2, "client too short")));

class strict_sources_controller final {
public:
    RUVIA_ROUTES_BEGIN(strict_sources_controller)
    RUVIA_GET("/cookies/permissive", read_cookie, ruvia::cookie_model<cookie_prefs_input>);
    RUVIA_GET("/cookies/strict", read_cookie, ruvia::strict_cookie_model<cookie_prefs_input, ruvia::http_status::unprocessable_content>);
    RUVIA_GET("/query/strict", read_name, ruvia::strict_query_model<model_binding_tests::request_binding_body>);
    RUVIA_GET("/path/permissive/:id/:extra", read_path, ruvia::path_model<model_binding_tests::request_binding_params>);
    RUVIA_GET("/path/strict/:id/:extra", read_path, ruvia::strict_path_model<model_binding_tests::request_binding_params>);
    RUVIA_GET("/headers/strict", read_header, ruvia::strict_header_model<header_only_input>);
    RUVIA_POST("/form/strict", read_name, ruvia::strict_form_body<model_binding_tests::request_binding_body, ruvia::http_status::unprocessable_content>);
    RUVIA_POST("/conditional/either", read_either);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> read_cookie(ruvia::context& c, const cookie_prefs_input& cookies) {
        co_return c.json(cookies);
    }

    ruvia::task<ruvia::http_response> read_name(ruvia::context& c, const model_binding_tests::request_binding_body& model) {
        co_return c.json(model);
    }

    ruvia::task<ruvia::http_response> read_path(ruvia::context& c, const model_binding_tests::request_binding_params& params) {
        co_return c.json(params);
    }

    ruvia::task<ruvia::http_response> read_header(ruvia::context& c, const header_only_input& headers) {
        co_return c.json(headers);
    }

    ruvia::task<ruvia::http_response> read_either(ruvia::context& c) {
        constexpr ruvia::request_model_parse_options options{
            .parse_ = {.reject_unknown_fields_ = true},
            .validation_error_status_ = status::unprocessable_content,
        };
        auto as_json = co_await c.read_json_if<model_binding_tests::request_binding_body>({}, options);
        if (!as_json.has_value()) {
            co_return c.error_response(as_json.error().view());
        }
        if (as_json->has_value()) {
            co_return c.text("json:" + std::string((*as_json)->get<"name">().view()));
        }

        auto as_form = co_await c.read_form_if<model_binding_tests::request_binding_body>({}, options);
        if (!as_form.has_value()) {
            co_return c.error_response(as_form.error().view());
        }
        if (as_form->has_value()) {
            co_return c.text("form:" + std::string((*as_form)->get<"name">().view()));
        }
        co_return c.text("unmatched");
    }
};

}  // namespace strict_sources_and_conditional_readers_test

TEST(Ruvia, cookie_and_strict_field_binders_enforce_unknown_field_policy_and_utf8_safety) {
    ruvia::test_app app;
    app.controllers<strict_sources_and_conditional_readers_test::strict_sources_controller>();

    expect_ok(app.dispatch(test_request::get("/cookies/permissive").set_header("Cookie", "theme=dark; flags=a; flags=b; extra=1")), R"({"theme":"dark","flags":["a","b"]})");
    auto cookies = test_request::get("/cookies/strict");
    expect_error(app.dispatch(cookies.set_header("Cookie", "theme=x")), status::unprocessable_content, "too_small");
    expect_ok(app.dispatch(cookies.set_header("Cookie", "theme=light; flags=one")), R"({"theme":"light","flags":["one"]})");
    for (const auto cookie : {"theme=light; tracking=xyz", "Theme=light"}) {
        SCOPED_TRACE(cookie);
        expect_error(app.dispatch(cookies.set_header("Cookie", cookie)), status::unprocessable_content, "unknown_field");
    }

    EXPECT_EQ(app.dispatch(test_request::get("/query/strict?name=Alice")).status(), status::ok);
    expect_error(app.dispatch(test_request::get("/query/strict?name=Alice&rogue=1")), status::bad_request, "unknown_field");
    for (const auto target : {"/query/strict?name=ab%00cd", "/query/strict?name=ab%FFcd"}) {
        EXPECT_EQ(app.dispatch(test_request::get(target)).status(), status::bad_request) << target;
    }

    EXPECT_EQ(app.dispatch(test_request::get("/path/permissive/ab/ignored")).status(), status::ok);
    expect_error(app.dispatch(test_request::get("/path/strict/ab/undeclared")), status::bad_request, "unknown_field");

    auto headers = test_request::get("/headers/strict");
    EXPECT_EQ(app.dispatch(headers.set_header("X-Api-Client", "cli")).status(), status::ok);
    expect_error(app.dispatch(headers.set_header("X-Extra", "1")), status::bad_request, "unknown_field");

    auto form = test_request::post("/form/strict");
    EXPECT_EQ(app.dispatch(form.form("name=Bob")).status(), status::ok);
    expect_error(app.dispatch(form.form("name=Bob&extra=1")), status::unprocessable_content, "unknown_field");
    EXPECT_EQ(app.dispatch(form.form("name=Bo%00b")).status(), status::unprocessable_content);
}

TEST(Ruvia, context_read_json_if_and_read_form_if_dispatch_by_media_type_and_report_errors) {
    ruvia::test_app app;
    app.controllers<strict_sources_and_conditional_readers_test::strict_sources_controller>();

    constexpr auto target = "/conditional/either";
    auto request = test_request::post(target);
    expect_ok(app.dispatch(request.body(R"({"name":"Alice"})", "application/merge-patch+json; charset=utf-8")), "json:Alice");
    expect_error(app.dispatch(request.json("{broken")), status::bad_request, "invalid json body");
    expect_error(app.dispatch(request.json(R"({"name":"A"})")), status::unprocessable_content, "too_small");
    expect_error(app.dispatch(request.json(R"({"name":"Alice","extra":1})")), status::unprocessable_content, "unknown_field");

    // A JSON mismatch must leave the body available to the form reader.
    expect_ok(app.dispatch(request.form("name=Charlie")), "form:Charlie");
    expect_error(app.dispatch(request.form("name=C")), status::unprocessable_content, "too_small");
    expect_error(app.dispatch(request.form("name=Charlie&extra=1")), status::unprocessable_content, "unknown_field");

    expect_ok(app.dispatch(request.body("name=Charlie", "text/plain")), "unmatched");
    expect_ok(app.dispatch(test_request::post(target).body("raw")), "unmatched");
}
