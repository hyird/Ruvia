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

using strict_binding_json = ruvia::json_body<request_binding_body, true>;
using strict_nested_json = ruvia::json_body<nested_model_envelope, true>;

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
    const auto response = app.dispatch(ruvia::test_request::post("/grouped-binding/nested/items/42?tags=active").header("id", "42").header("name", "from-header").json(R"({"name":"checked"})"));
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
    const auto response = app.dispatch(ruvia::test_request::post("/request-binding-echo").header("Content-Encoding", "gzip").body(*encoded, "application/json"));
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

using unprocessable_patch_json = ruvia::json_body<patch_item_input, false, 422>;
using unprocessable_strict_patch_json = ruvia::strict_json_body<patch_item_input, 422>;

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

    const auto multi_header = app.dispatch(ruvia::test_request::get("/request-binding-header-tags").header("Tags", "a").header("tags", "b"));
    EXPECT_EQ(multi_header.status(), ruvia::http_status::ok);
    EXPECT_EQ(multi_header.body(), std::string_view(R"({"tags":["a","b"]})"));

    const auto object_array_header = app.dispatch(ruvia::test_request::get("/request-binding-header-tags").header("Items", "a"));
    EXPECT_EQ(object_array_header.status(), ruvia::http_status::bad_request);
    EXPECT_NE(object_array_header.body().find("invalid_type"), std::string_view::npos);
}

namespace {

[[nodiscard]] std::exception_ptr capture_validation_exception() {
    ruvia::validator validator_value;
    validator_value.add(std::string(128, 'f'), "required", std::string(256, 'm'));
    try {
        throw ruvia::http_error({.status_ = ruvia::http_status::unprocessable_content, .code_ = "invalid_payload", .message_ = "payload failed validation", .validation_issues_ = validator_value.issues()});
    } catch (...) {
        return std::current_exception();
    }
}

void check_owned_error(const ruvia::validator& value, std::size_t count = 2) {
    const ruvia::http_error error({.status_ = ruvia::http_status::unprocessable_content, .code_ = "invalid_payload", .message_ = "payload failed validation", .validation_issues_ = value.issues()});
    EXPECT_EQ(error.info().status(), ruvia::http_status::unprocessable_content);
    EXPECT_EQ(error.info().code(), std::string_view("invalid_payload"));
    EXPECT_EQ(std::string_view(error.what()), std::string_view("payload failed validation"));
    EXPECT_EQ(error.validation_issues().size(), count);
    if (error.validation_issues().size() >= 2) {
        EXPECT_EQ(error.validation_issues()[0].field(), std::string_view(std::string(128, 'f')));
        EXPECT_EQ(error.validation_issues()[0].message(), std::string_view(std::string(256, 'm')));
        EXPECT_EQ(error.validation_issues()[1].field(), std::string_view("secondary"));
    }
}

}  // namespace

TEST(Ruvia, http_error_copy_move_and_assignment_preserve_owned_issues) {
    const auto exception = capture_validation_exception();

    try {
        std::rethrow_exception(exception);
    } catch (const ruvia::http_error& original) {
        ruvia::http_error copied(original);
        ruvia::http_error copy_assigned({.status_ = ruvia::http_status::bad_request});
        copy_assigned = original;

        ruvia::http_error moved(std::move(copied));
        ruvia::http_error move_assigned({.status_ = ruvia::http_status::bad_request});
        move_assigned = std::move(moved);

        for (const auto* error : {&copy_assigned, &move_assigned}) {
            EXPECT_EQ(error->validation_issues().size(), std::size_t{1});
            EXPECT_EQ(error->validation_issues()[0].field().size(), std::size_t{128});
            EXPECT_EQ(error->validation_issues()[0].message().size(), std::size_t{256});
            EXPECT_EQ(error->info().status(), ruvia::http_status::unprocessable_content);
            EXPECT_EQ(error->info().code(), std::string_view("invalid_payload"));
            EXPECT_EQ(std::string_view(error->what()), std::string_view("payload failed validation"));
        }
        EXPECT_EQ(copied.validation_issues().size(), std::size_t{0});
        EXPECT_EQ(moved.validation_issues().size(), std::size_t{0});
    }
}

TEST(Ruvia, http_error_retains_copied_and_moved_validator_issues) {
    ruvia::validator input;
    input.add(std::string(128, 'f'), std::string(96, 'c'), std::string(256, 'm'));
    input.add("secondary", "invalid", "second issue");
    ruvia::validator copied(input);
    check_owned_error(copied);
    ruvia::validator moved(std::move(copied));
    check_owned_error(moved);
}
