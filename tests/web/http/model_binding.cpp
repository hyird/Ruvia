#include "ruvia/model_binding.h"

#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/controller.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_error.h"
#include "ruvia/middleware.h"
#include "ruvia/model_json.h"
#include "ruvia/router.h"
#include "ruvia/test_app.h"

namespace model_binding_tests {

RUVIA_MODEL(nested_model_item, RUVIA_REQUIRED_FIELD(id, std::uint32_t), RUVIA_OPTIONAL_FIELD(label, ruvia::string));

RUVIA_MODEL(nested_model_envelope, RUVIA_REQUIRED_FIELD(primary, nested_model_item), RUVIA_REQUIRED_FIELD(items, ruvia::array<nested_model_item>), RUVIA_OPTIONAL_FIELD(tags, ruvia::array<ruvia::string>));

RUVIA_MODEL(request_binding_params, RUVIA_REQUIRED_FIELD(id, ruvia::string, RUVIA_MIN_BYTES(2, "id is too short")));

RUVIA_MODEL(request_binding_body, RUVIA_REQUIRED_FIELD(name, ruvia::string, RUVIA_MIN_BYTES(2, "name is too short")));

RUVIA_MODEL(patch_binding_body, RUVIA_REQUIRED_FIELD(token, ruvia::string), RUVIA_OPTIONAL_FIELD(retries, std::uint32_t, RUVIA_DEFAULT(0), RUVIA_MIN(1, "must be positive")), RUVIA_OPTIONAL_FIELD(remark, ruvia::string, RUVIA_NULLABLE, RUVIA_DEFAULT("fallback"), RUVIA_MIN_BYTES(2, "too short")), RUVIA_OPTIONAL_FIELD(enabled, bool));

RUVIA_MODEL(request_binding_out, RUVIA_REQUIRED_FIELD(id, ruvia::string), RUVIA_REQUIRED_FIELD(name, ruvia::string));

RUVIA_MODEL(dynamic_binding_body, RUVIA_OPTIONAL_FIELD(payload, ruvia::json_value), RUVIA_OPTIONAL_FIELD(object, ruvia::json_object), RUVIA_OPTIONAL_FIELD(numbers, ruvia::array<std::uint32_t>));

RUVIA_MODEL(tags_binding_input, RUVIA_OPTIONAL_FIELD(tags, ruvia::array<ruvia::string>), RUVIA_OPTIONAL_FIELD(numbers, ruvia::array<std::uint32_t>), RUVIA_OPTIONAL_FIELD(items, ruvia::array<request_binding_body>));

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
    const auto response = app.dispatch(ruvia::test_request::post("/grouped-binding/nested/items/42?tags=active").set_header("id", "42").set_header("name", "from-header").json(R"({"name":"checked"})"));
    EXPECT_EQ(response.status(), ruvia::http_status::ok);
    EXPECT_EQ(response.body(), R"({"id":"42","name":"checked"})");
}

TEST(Ruvia, request_binding_enforces_defaults_and_exposes_patch_states) {
    ruvia::test_app app;
    app.controllers<request_binding_controller>();
    for (const auto& [body, expected] : {std::pair{R"({"token":"ok","retries":1})", "unchanged"}, std::pair{R"({"token":"ok","retries":1,"remark":null})", "clear"}, std::pair{R"({"token":"ok","retries":1,"remark":"changed"})", "changed"}}) {
        const auto response = app.dispatch(ruvia::test_request::patch("/request-binding-patch").json(body));
        EXPECT_TRUE(response.status() == ruvia::http_status::ok);
        EXPECT_EQ(response.body(), std::string_view(expected));
    }
    for (const auto& [body, code] : {std::pair{R"({"token":"ok"})", "too_small"}, std::pair{R"({"retries":1})", "required"}, std::pair{R"({"token":"ok","retries":1,"enabled":null})", "invalid_type"}, std::pair{R"({"token":"ok","retries":1,"remark":""})", "too_small"}, std::pair{R"({"token":"ok","retries":1,"remark":null,"remark":"changed"})", "duplicate"}}) {
        const auto response = app.dispatch(ruvia::test_request::patch("/request-binding-patch").json(body));
        EXPECT_TRUE(response.status() == ruvia::http_status::bad_request);
        EXPECT_TRUE(response.body().find(code) != std::string_view::npos);
    }
}

TEST(Ruvia, request_binding_serializes_the_validated_model_without_copying_fields) {
    ruvia::test_app app;
    app.controllers<request_binding_controller>();
    const auto ok = app.dispatch(ruvia::test_request::post("/request-binding-echo").json(R"({"name":"A\u006c"})"));
    EXPECT_TRUE(ok.status() == ruvia::http_status::ok);
    EXPECT_EQ(ok.body(), std::string_view(R"({"name":"Al"})"));
    for (const auto body : {R"({"name":"A"})", R"({"name":null})", R"({})", R"({"name":"Al","name":"Bob"})"}) {
        const auto rejected = app.dispatch(ruvia::test_request::post("/request-binding-echo").json(body));
        EXPECT_TRUE(rejected.status() == ruvia::http_status::bad_request);
    }
}

TEST(Ruvia, request_binding_decodes_a_compressed_model_above_the_inline_limit) {
    const std::string json = R"({"name":")" + std::string(96 * 1024, 'x') + R"("})";
    const auto encoded = ruvia::encode_http_content(ruvia::http_content_coding::gzip, json, {.max_encoded_bytes_ = json.size()});
    ASSERT_TRUE(encoded.has_value());

    ruvia::test_app app;
    app.controllers<request_binding_controller>();
    const auto response = app.dispatch(ruvia::test_request::post("/request-binding-echo").set_header("Content-Encoding", "gzip").body(*encoded, "application/json"));
    ASSERT_EQ(response.status(), ruvia::http_status::ok);
    EXPECT_EQ(response.body(), json);
}

TEST(Ruvia, json_body_strict_mode_rejects_unknown_fields_without_affecting_other_sources) {
    ruvia::test_app app;
    app.controllers<request_binding_controller>();
    const auto accepted = app.dispatch(ruvia::test_request::post("/request-binding-strict").json(R"({"name":"Al"})"));
    EXPECT_EQ(accepted.status(), ruvia::http_status::ok);
    const auto rejected = app.dispatch(ruvia::test_request::post("/request-binding-strict").json(R"({"name":"Al","extra":true})"));
    EXPECT_EQ(rejected.status(), ruvia::http_status::bad_request);
    EXPECT_NE(rejected.body().find("unknown_field"), std::string_view::npos);
    const auto nested = app.dispatch(ruvia::test_request::post("/request-binding-strict-nested").json(R"({"primary":{"id":1},"items":[{"id":2,"extra":true}]})"));
    EXPECT_EQ(nested.status(), ruvia::http_status::bad_request);
    EXPECT_NE(nested.body().find("items[0].extra"), std::string_view::npos);
    const auto permissive = app.dispatch(ruvia::test_request::post("/request-binding-echo").json(R"({"name":"Al","extra":true})"));
    EXPECT_EQ(permissive.status(), ruvia::http_status::ok);
    const auto form = app.dispatch(ruvia::test_request::post("/request-binding-form").form("name=Al&extra=true"));
    EXPECT_EQ(form.status(), ruvia::http_status::ok);
}

}  // namespace model_binding_tests

namespace media_binding_test {

RUVIA_MODEL(
    patch_item_input,
    RUVIA_REQUIRED_FIELD(title, ruvia::string, RUVIA_MIN_CHARS(2, "title requires at least 2 codepoints"), RUVIA_MAX_BYTES(32, "title exceeds byte ceiling")),
    RUVIA_OPTIONAL_FIELD(tags, ruvia::array<ruvia::string>));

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

    EXPECT_TRUE(ruvia::is_json_media_type("application/json"));
    EXPECT_TRUE(ruvia::is_json_media_type("application/json; charset=utf-8"));
    EXPECT_TRUE(ruvia::is_json_media_type("application/merge-patch+json; charset=\"UTF-8\""));
    EXPECT_TRUE(ruvia::is_json_media_type("application/vnd.api+json"));
    EXPECT_FALSE(ruvia::is_json_media_type("application/+json"));
    EXPECT_FALSE(ruvia::is_json_media_type("text/plain+json"));
    EXPECT_FALSE(ruvia::is_json_media_type("application/json; charset=iso-8859-1"));

    EXPECT_TRUE(ruvia::is_form_urlencoded_media_type("application/x-www-form-urlencoded"));
    EXPECT_TRUE(ruvia::is_form_urlencoded_media_type("application/x-www-form-urlencoded; charset=UTF-8"));
    EXPECT_TRUE(ruvia::is_form_urlencoded_media_type(R"(application/x-www-form-urlencoded; charset="\u\t\f\-8")"));
    EXPECT_FALSE(ruvia::is_form_urlencoded_media_type(R"(application/x-www-form-urlencoded; charset="\l\a\t\i\n1")"));
    EXPECT_FALSE(ruvia::is_form_urlencoded_media_type("application/x-www-form-urlencoded; charset=latin1"));

    ruvia::test_app app;
    app.controllers<media_binding_controller>();

    // UTF-8 2-codepoint title ("你好" = 6 bytes, 2 chars) over application/merge-patch+json succeeds.
    const auto ok = app.dispatch(ruvia::test_request::patch("/media-binding/items").body(R"({"title":"你好","tags":["x"]})", "application/merge-patch+json"));
    EXPECT_EQ(ok.status(), ruvia::http_status::ok);
    EXPECT_EQ(ok.body(), R"({"title":"你好","tags":["x"]})");

    // 1-codepoint title fails RUVIA_MIN_CHARS(2) with configured 422 status.
    const auto too_few_chars = app.dispatch(ruvia::test_request::patch("/media-binding/items").body(R"({"title":"你"})", "application/merge-patch+json"));
    EXPECT_EQ(too_few_chars.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(too_few_chars.body().find("validation_failed"), std::string_view::npos);

    // Strict mode rejects undeclared fields with configured 422 status, while malformed JSON remains 400.
    const auto unknown_field = app.dispatch(ruvia::test_request::patch("/media-binding/items-strict").json(R"({"title":"ok","extra":1})"));
    EXPECT_EQ(unknown_field.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(unknown_field.body().find("unknown_field"), std::string_view::npos);

    const auto bad_syntax = app.dispatch(ruvia::test_request::patch("/media-binding/items-strict").json("{not-json"));
    EXPECT_EQ(bad_syntax.status(), ruvia::http_status::bad_request);
}

TEST(Ruvia, request_binding_form_keeps_malformed_percent_sequences_literally) {
    // WHATWG application/x-www-form-urlencoded parsing keeps a '%' that does not
    // start a valid escape.
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    for (const std::string_view invalid : {"%", "%G0", "%0G"}) {
        for (const auto& body : {std::move(std::string("name=Al").append(invalid)) + "&unknown=" + std::string(invalid), std::move(std::string("unknown=").append(invalid)) + "&name=Al" + std::string(invalid)}) {
            const auto response = app.dispatch(ruvia::test_request::post("/request-binding-form").form(body));
            EXPECT_TRUE(response.status() == ruvia::http_status::ok);
            EXPECT_EQ(response.body(), std::move(std::string(R"({"name":"Al)").append(invalid)) + R"("})");
        }
    }
    const auto valid = app.dispatch(ruvia::test_request::post("/request-binding-form").form("name=A%6C&unknown=%00%26%3D%FF"));
    EXPECT_TRUE(valid.status() == ruvia::http_status::ok);
    EXPECT_EQ(valid.body(), std::string_view(R"({"name":"Al"})"));
}

TEST(Ruvia, request_binding_validates_inputs_and_serializes_service_model) {
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    const auto ok = app.dispatch(ruvia::test_request::put("/request-binding/u1").json(R"({"name":"Al"})"));
    EXPECT_TRUE(ok.status() == ruvia::http_status::ok);
    EXPECT_TRUE(ok.body().find("\"id\":\"u1\"") != std::string_view::npos);
    EXPECT_TRUE(ok.body().find("\"name\":\"Al\"") != std::string_view::npos);

    const auto short_id = app.dispatch(ruvia::test_request::put("/request-binding/x").json(R"({"name":"Al"})"));
    EXPECT_TRUE(short_id.status() == ruvia::http_status::bad_request);

    const auto short_name = app.dispatch(ruvia::test_request::put("/request-binding/u1").json(R"({"name":"A"})"));
    EXPECT_TRUE(short_name.status() == ruvia::http_status::bad_request);
}

TEST(Ruvia, request_binding_dynamic_json_distinguishes_syntax_from_field_type_errors) {
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    for (const auto body : {R"({"object":[1]})", R"({"object": [1]})", R"({"object":"x"})", R"({"object": "x"})"}) {
        const auto response = app.dispatch(ruvia::test_request::post("/request-binding-dynamic").json(body));
        EXPECT_TRUE(response.status() == ruvia::http_status::bad_request);
        EXPECT_TRUE(response.body().find("invalid_type") != std::string_view::npos);
    }
    for (const auto body : {R"({"payload":})", R"({"payload": })", R"({"payload":[1,})", R"({"object":{"x":}})"}) {
        const auto response = app.dispatch(ruvia::test_request::post("/request-binding-dynamic").json(body));
        EXPECT_TRUE(response.status() == ruvia::http_status::bad_request);
        EXPECT_TRUE(response.body().find("invalid json body") != std::string_view::npos);
        EXPECT_TRUE(response.body().find("validation_failed") == std::string_view::npos);
    }
}

TEST(Ruvia, request_binding_large_wrong_type_arrays_report_field_validation) {
    std::string elements{};
    for (std::size_t index = 0; index < 40000; ++index) {
        if (index != 0) {
            elements.push_back(',');
        }
        elements.push_back('0');
    }
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    for (const auto& body : {std::string("{\"object\":[") + elements + "]}", std::string("{\"numbers\":[") + elements + ",\"wrong type\"]}"}) {
        const auto response = app.dispatch(ruvia::test_request::post("/request-binding-dynamic").json(body));
        EXPECT_TRUE(response.status() == ruvia::http_status::bad_request);
        EXPECT_TRUE(response.body().find("validation_failed") != std::string_view::npos);
        EXPECT_TRUE(response.body().find("invalid_type") != std::string_view::npos);
        EXPECT_TRUE(response.body().find("invalid json body") == std::string_view::npos);
    }
}

TEST(Ruvia, request_binding_collects_scalar_arrays_and_rejects_object_arrays_in_query_and_headers) {
    ruvia::test_app app;
    app.controllers<model_binding_tests::request_binding_controller>();
    for (const auto target : {"/request-binding-query-tags", "/request-binding-header-tags"}) {
        const auto absent = app.dispatch(ruvia::test_request::get(target));
        EXPECT_TRUE(absent.status() == ruvia::http_status::ok);
        EXPECT_EQ(absent.body(), std::string_view("absent"));
    }
    const auto single_query = app.dispatch(ruvia::test_request::get("/request-binding-query-tags?tags=a"));
    EXPECT_EQ(single_query.status(), ruvia::http_status::ok);
    EXPECT_EQ(single_query.body(), std::string_view(R"({"tags":["a"]})"));

    const auto multi_query = app.dispatch(ruvia::test_request::get("/request-binding-query-tags?tags=a&tags=b&numbers=1&numbers=2"));
    EXPECT_EQ(multi_query.status(), ruvia::http_status::ok);
    EXPECT_EQ(multi_query.body(), std::string_view(R"({"tags":["a","b"],"numbers":[1,2]})"));

    const auto bad_elem = app.dispatch(ruvia::test_request::get("/request-binding-query-tags?numbers=1&numbers=bad"));
    EXPECT_EQ(bad_elem.status(), ruvia::http_status::bad_request);
    EXPECT_NE(bad_elem.body().find("numbers[1]"), std::string_view::npos);
    EXPECT_NE(bad_elem.body().find("invalid_type"), std::string_view::npos);

    const auto object_array_query = app.dispatch(ruvia::test_request::get("/request-binding-query-tags?items=a"));
    EXPECT_EQ(object_array_query.status(), ruvia::http_status::bad_request);
    EXPECT_NE(object_array_query.body().find("invalid_type"), std::string_view::npos);

    const auto multi_header = app.dispatch(ruvia::test_request::get("/request-binding-header-tags").append_header("Tags", "a").append_header("tags", "b"));
    EXPECT_EQ(multi_header.status(), ruvia::http_status::ok);
    EXPECT_EQ(multi_header.body(), std::string_view(R"({"tags":["a","b"]})"));

    const auto object_array_header = app.dispatch(ruvia::test_request::get("/request-binding-header-tags").set_header("Items", "a"));
    EXPECT_EQ(object_array_header.status(), ruvia::http_status::bad_request);
    EXPECT_NE(object_array_header.body().find("invalid_type"), std::string_view::npos);
}

namespace {

[[nodiscard]] ruvia::http_error_value make_validation_error() {
    ruvia::validator validator_value;
    validator_value.add(std::string(128, 'f'), "required", std::string(256, 'm'));
    return ruvia::http_error_value({.status_ = ruvia::http_status::unprocessable_content, .code_ = "invalid_payload", .message_ = "payload failed validation", .validation_issues_ = validator_value.issues()});
}

void check_owned_error(const ruvia::validator& value, std::size_t count = 2) {
    const ruvia::http_error_value error({.status_ = ruvia::http_status::unprocessable_content, .code_ = "invalid_payload", .message_ = "payload failed validation", .validation_issues_ = value.issues()});
    EXPECT_EQ(error.view().status(), ruvia::http_status::unprocessable_content);
    EXPECT_EQ(error.view().code(), std::string_view("invalid_payload"));
    EXPECT_EQ(error.message(), std::string_view("payload failed validation"));
    EXPECT_EQ(error.validation_issues().size(), count);
    if (error.validation_issues().size() >= 2) {
        EXPECT_EQ(error.validation_issues()[0].field(), std::string_view(std::string(128, 'f')));
        EXPECT_EQ(error.validation_issues()[0].message(), std::string_view(std::string(256, 'm')));
        EXPECT_EQ(error.validation_issues()[1].field(), std::string_view("secondary"));
    }
}

}  // namespace

TEST(Ruvia, http_error_value_copy_move_and_assignment_preserve_owned_issues) {
    const auto original = make_validation_error();
    ruvia::http_error_value copied(original);
    ruvia::http_error_value copy_assigned({.status_ = ruvia::http_status::bad_request});
    copy_assigned = original;

    ruvia::http_error_value moved(std::move(copied));
    ruvia::http_error_value move_assigned({.status_ = ruvia::http_status::bad_request});
    move_assigned = std::move(moved);

    for (const auto* error : {&copy_assigned, &move_assigned}) {
        EXPECT_EQ(error->validation_issues().size(), std::size_t{1});
        EXPECT_EQ(error->validation_issues()[0].field().size(), std::size_t{128});
        EXPECT_EQ(error->validation_issues()[0].message().size(), std::size_t{256});
        EXPECT_EQ(error->view().status(), ruvia::http_status::unprocessable_content);
        EXPECT_EQ(error->view().code(), std::string_view("invalid_payload"));
        EXPECT_EQ(error->message(), std::string_view("payload failed validation"));
    }
    EXPECT_EQ(copied.validation_issues().size(), std::size_t{0});
    EXPECT_EQ(moved.validation_issues().size(), std::size_t{0});
}

TEST(Ruvia, http_error_value_retains_copied_and_moved_validator_issues) {
    ruvia::validator input;
    input.add(std::string(128, 'f'), std::string(96, 'c'), std::string(256, 'm'));
    input.add("secondary", "invalid", "second issue");
    ruvia::validator copied(input);
    check_owned_error(copied);
    ruvia::validator moved(std::move(copied));
    check_owned_error(moved);
}

namespace strict_sources_and_conditional_readers_test {

RUVIA_MODEL(
    cookie_prefs_input,
    RUVIA_REQUIRED_FIELD(theme, ruvia::string, RUVIA_MIN_BYTES(2, "theme too short")),
    RUVIA_OPTIONAL_FIELD(flags, ruvia::array<ruvia::string>));

RUVIA_MODEL(
    header_only_input,
    RUVIA_REQUIRED_FIELD_NAME("x-api-client", client, ruvia::string, RUVIA_MIN_BYTES(2, "client too short")));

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
        auto as_json = co_await c.read_json_if<model_binding_tests::request_binding_body>({}, {
                                                                                                  .parse_ = {.reject_unknown_fields_ = true},
                                                                                                  .validation_error_status_ = ruvia::http_status::unprocessable_content,
                                                                                              });
        if (!as_json.has_value()) {
            co_return c.error(as_json.error().view());
        }
        if (as_json->has_value()) {
            co_return c.text("json:" + std::string((*as_json)->get<"name">().view()));
        }

        auto as_form = co_await c.read_form_if<model_binding_tests::request_binding_body>({}, {
                                                                                                  .parse_ = {.reject_unknown_fields_ = true},
                                                                                                  .validation_error_status_ = ruvia::http_status::unprocessable_content,
                                                                                              });
        if (!as_form.has_value()) {
            co_return c.error(as_form.error().view());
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

    // cookie_model accepts extra cookies; strict_cookie_model rejects undeclared cookies.
    const auto cookie_ok = app.dispatch(ruvia::test_request::get("/cookies/permissive").set_header("Cookie", "theme=dark; flags=a; flags=b; extra=1"));
    EXPECT_EQ(cookie_ok.status(), ruvia::http_status::ok);
    EXPECT_EQ(cookie_ok.body(), R"({"theme":"dark","flags":["a","b"]})");

    const auto cookie_rule_fail = app.dispatch(ruvia::test_request::get("/cookies/strict").set_header("Cookie", "theme=x"));
    EXPECT_EQ(cookie_rule_fail.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(cookie_rule_fail.body().find("too_small"), std::string_view::npos);

    const auto cookie_strict_ok = app.dispatch(ruvia::test_request::get("/cookies/strict").set_header("Cookie", "theme=light; flags=one"));
    EXPECT_EQ(cookie_strict_ok.status(), ruvia::http_status::ok);
    EXPECT_EQ(cookie_strict_ok.body(), R"({"theme":"light","flags":["one"]})");

    const auto cookie_strict_unknown = app.dispatch(ruvia::test_request::get("/cookies/strict").set_header("Cookie", "theme=light; tracking=xyz"));
    EXPECT_EQ(cookie_strict_unknown.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(cookie_strict_unknown.body().find("unknown_field"), std::string_view::npos);

    // Case-sensitivity of cookies: "Theme" is an unknown cookie name for "theme"!
    const auto cookie_wrong_case = app.dispatch(ruvia::test_request::get("/cookies/strict").set_header("Cookie", "Theme=light"));
    EXPECT_EQ(cookie_wrong_case.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(cookie_wrong_case.body().find("unknown_field"), std::string_view::npos);

    // strict_query_model
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/query/strict?name=Alice")).status(), ruvia::http_status::ok);
    const auto query_unknown = app.dispatch(ruvia::test_request::get("/query/strict?name=Alice&rogue=1"));
    EXPECT_EQ(query_unknown.status(), ruvia::http_status::bad_request);
    EXPECT_NE(query_unknown.body().find("unknown_field"), std::string_view::npos);

    // Malformed UTF-8 and embedded NUL (%00) in non-JSON string binding are rejected.
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/query/strict?name=ab%00cd")).status(), ruvia::http_status::bad_request);
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/query/strict?name=ab%FFcd")).status(), ruvia::http_status::bad_request);

    // path_model vs strict_path_model when route captures an undeclared ":extra" parameter.
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/path/permissive/ab/ignored")).status(), ruvia::http_status::ok);
    const auto path_unknown = app.dispatch(ruvia::test_request::get("/path/strict/ab/undeclared"));
    EXPECT_EQ(path_unknown.status(), ruvia::http_status::bad_request);
    EXPECT_NE(path_unknown.body().find("unknown_field"), std::string_view::npos);

    // strict_header_model (test_app injects no extra request headers unless set on test_request).
    EXPECT_EQ(app.dispatch(ruvia::test_request::get("/headers/strict").set_header("X-Api-Client", "cli")).status(), ruvia::http_status::ok);
    const auto header_unknown = app.dispatch(ruvia::test_request::get("/headers/strict").set_header("X-Api-Client", "cli").set_header("X-Extra", "1"));
    EXPECT_EQ(header_unknown.status(), ruvia::http_status::bad_request);
    EXPECT_NE(header_unknown.body().find("unknown_field"), std::string_view::npos);

    // strict_form_body
    EXPECT_EQ(app.dispatch(ruvia::test_request::post("/form/strict").form("name=Bob")).status(), ruvia::http_status::ok);
    const auto form_unknown = app.dispatch(ruvia::test_request::post("/form/strict").form("name=Bob&extra=1"));
    EXPECT_EQ(form_unknown.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(form_unknown.body().find("unknown_field"), std::string_view::npos);
    EXPECT_EQ(app.dispatch(ruvia::test_request::post("/form/strict").form("name=Bo%00b")).status(), ruvia::http_status::unprocessable_content);
}

TEST(Ruvia, context_read_json_if_and_read_form_if_dispatch_by_media_type_and_report_errors) {
    ruvia::test_app app;
    app.controllers<strict_sources_and_conditional_readers_test::strict_sources_controller>();

    // JSON match -> parsed & validated.
    const auto json_ok = app.dispatch(ruvia::test_request::post("/conditional/either").body(R"({"name":"Alice"})", "application/merge-patch+json; charset=utf-8"));
    EXPECT_EQ(json_ok.status(), ruvia::http_status::ok);
    EXPECT_EQ(json_ok.body(), "json:Alice");

    // JSON match + syntax error -> 400 invalid_request.
    const auto json_bad_syntax = app.dispatch(ruvia::test_request::post("/conditional/either").json("{broken"));
    EXPECT_EQ(json_bad_syntax.status(), ruvia::http_status::bad_request);
    EXPECT_NE(json_bad_syntax.body().find("invalid json body"), std::string_view::npos);

    // JSON match + validation / unknown_field error -> 422 validation_failed.
    const auto json_bad_rule = app.dispatch(ruvia::test_request::post("/conditional/either").json(R"({"name":"A"})"));
    EXPECT_EQ(json_bad_rule.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(json_bad_rule.body().find("too_small"), std::string_view::npos);

    const auto json_unknown = app.dispatch(ruvia::test_request::post("/conditional/either").json(R"({"name":"Alice","extra":1})"));
    EXPECT_EQ(json_unknown.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(json_unknown.body().find("unknown_field"), std::string_view::npos);

    // Form match (read_json_if returns nullopt without consuming body, then read_form_if parses!).
    const auto form_ok = app.dispatch(ruvia::test_request::post("/conditional/either").form("name=Charlie"));
    EXPECT_EQ(form_ok.status(), ruvia::http_status::ok);
    EXPECT_EQ(form_ok.body(), "form:Charlie");

    // Form match + validation / unknown_field error -> 422 validation_failed.
    const auto form_bad_rule = app.dispatch(ruvia::test_request::post("/conditional/either").form("name=C"));
    EXPECT_EQ(form_bad_rule.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(form_bad_rule.body().find("too_small"), std::string_view::npos);

    const auto form_unknown = app.dispatch(ruvia::test_request::post("/conditional/either").form("name=Charlie&extra=1"));
    EXPECT_EQ(form_unknown.status(), ruvia::http_status::unprocessable_content);
    EXPECT_NE(form_unknown.body().find("unknown_field"), std::string_view::npos);

    // Neither JSON nor Form (or absent Content-Type) -> both return nullopt!
    const auto plain_mismatch = app.dispatch(ruvia::test_request::post("/conditional/either").body("name=Charlie", "text/plain"));
    EXPECT_EQ(plain_mismatch.status(), ruvia::http_status::ok);
    EXPECT_EQ(plain_mismatch.body(), "unmatched");

    const auto absent_ct = app.dispatch(ruvia::test_request::post("/conditional/either").body("raw"));
    EXPECT_EQ(absent_ct.status(), ruvia::http_status::ok);
    EXPECT_EQ(absent_ct.body(), "unmatched");
}
