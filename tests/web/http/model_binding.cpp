#include "ruvia/model_binding.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "ruvia/http_content_codec.h"
#include "ruvia/http_error.h"
#include "ruvia/json_builder.h"
#include "ruvia/middleware.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/streaming.h"
#include "ruvia/test_app.h"

namespace model_binding_tests {

using ruvia::test_request;
namespace status = ruvia::http_status;

void expect_ok(const ruvia::dispatch_response& r, std::string_view body) {
    EXPECT_TRUE(r.status() == status::ok && r.body() == body) << r.body();
}

void expect_err(const ruvia::dispatch_response& r, ruvia::http_status_code st, std::string_view detail) {
    EXPECT_TRUE(r.status() == st && r.body().find(detail) != std::string_view::npos) << detail << " in " << r.body();
}

RUVIA_MODEL(nested_model_item, RUVIA_REQUIRED_FIELD(id, std::uint32_t), RUVIA_OPTIONAL_FIELD(label, std::string));
RUVIA_MODEL(nested_model_envelope, RUVIA_REQUIRED_FIELD(primary, nested_model_item), RUVIA_REQUIRED_FIELD(items, ruvia::model_array<nested_model_item>), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>));

RUVIA_MODEL(request_binding_params, ruvia::validated, RUVIA_REQUIRED_FIELD(id, std::string));
void validate(const request_binding_params& m, ruvia::validator& v) {
    v.field<"id">(m).min_bytes(2, "id short");
}

RUVIA_MODEL(request_binding_body, ruvia::validated, RUVIA_REQUIRED_FIELD(name, std::string));
void validate(const request_binding_body& m, ruvia::validator& v) {
    v.field<"name">(m).min_bytes(2, "name short");
}

RUVIA_MODEL(patch_binding_body, ruvia::validated, RUVIA_REQUIRED_FIELD(token, std::string), RUVIA_OPTIONAL_FIELD(retries, std::uint32_t, RUVIA_DEFAULT_VALUE(0)), RUVIA_OPTIONAL_FIELD(remark, std::string, RUVIA_NULLABLE, RUVIA_DEFAULT_VALUE("fallback")), RUVIA_OPTIONAL_FIELD(enabled, bool));
void validate(const patch_binding_body& m, ruvia::validator& v) {
    v.field<"retries">(m).min(1, "pos");
    v.field<"remark">(m).min_bytes(2, "short");
}
RUVIA_MODEL(request_binding_out, RUVIA_REQUIRED_FIELD(id, std::string), RUVIA_REQUIRED_FIELD(name, std::string));
RUVIA_MODEL(dynamic_binding_body, RUVIA_OPTIONAL_FIELD(payload, ruvia::json_value), RUVIA_OPTIONAL_FIELD(object, ruvia::json_object), RUVIA_OPTIONAL_FIELD(numbers, ruvia::model_array<std::uint32_t>));
RUVIA_MODEL(tags_binding_input, RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>), RUVIA_OPTIONAL_FIELD(numbers, ruvia::model_array<std::uint32_t>), RUVIA_OPTIONAL_FIELD(items, ruvia::model_array<request_binding_body>));

RUVIA_MODEL(patch_item_input, ruvia::validated, RUVIA_REQUIRED_FIELD(title, std::string), RUVIA_OPTIONAL_FIELD(tags, ruvia::model_array<std::string>));
void validate(const patch_item_input& m, ruvia::validator& v) {
    v.field<"title">(m).min_chars(2, "min chars").max_bytes(32, "max bytes");
}

RUVIA_MODEL(cookie_prefs_input, ruvia::validated, RUVIA_REQUIRED_FIELD(theme, std::string), RUVIA_OPTIONAL_FIELD(flags, ruvia::model_array<std::string>));
void validate(const cookie_prefs_input& m, ruvia::validator& v) {
    v.field<"theme">(m).min_bytes(2, "theme short");
}

RUVIA_MODEL(header_only_input, ruvia::validated, RUVIA_REQUIRED_FIELD_NAME("x-api-client", client, std::string, RUVIA_ALIAS("X-Api-Client")));
void validate(const header_only_input& m, ruvia::validator& v) {
    v.field<"client">(m).min_bytes(2, "client short");
}
RUVIA_MODEL(colliding_header_wire_input, RUVIA_REQUIRED_FIELD_NAME("X-Token", first, std::string), RUVIA_REQUIRED_FIELD_NAME("x-token", second, std::string));
RUVIA_MODEL(colliding_header_alias_input, RUVIA_REQUIRED_FIELD_NAME("X-Token", first, std::string, RUVIA_ALIAS("X-Api-Key")), RUVIA_REQUIRED_FIELD_NAME("x-api-key", second, std::string));
RUVIA_MODEL(case_sensitive_names, RUVIA_REQUIRED_FIELD(id, int), RUVIA_REQUIRED_FIELD(ID, int));
RUVIA_MODEL(case_sensitive_alias, RUVIA_REQUIRED_FIELD(id, int), RUVIA_REQUIRED_FIELD(other, int, RUVIA_ALIAS("ID")));
RUVIA_MODEL(output_only, RUVIA_REQUIRED_FIELD(name, ruvia::model_string_view));

constexpr ruvia::model_parse_limits reject_unknown_limits{.reject_unknown_fields_ = true};
constexpr ruvia::json_parse_options reject_unknown_json{.limits_ = {.reject_unknown_fields_ = true}};
constexpr ruvia::form_parse_options reject_unknown_form{.limits_ = {.reject_unknown_fields_ = true}};
constexpr ruvia::body_parse_options reject_unknown_body{.limits_ = {.reject_unknown_fields_ = true}};

constexpr ruvia::body_parse_options input_options{
    .limits_ = {.max_array_elements_ = 16, .max_scanned_tokens_ = 32, .reject_unknown_fields_ = true},
    .coerce_scalars_ = true,
    .bracket_notation_ = true,
};
constexpr ruvia::form_parse_options query_input_options{
    .limits_ = {.max_array_elements_ = 16, .max_scanned_tokens_ = 32, .reject_unknown_fields_ = true},
    .bracket_notation_ = true,
};
constexpr ruvia::json_parse_options tight_quota_json{.limits_ = {.max_array_elements_ = 2}};

using unprocessable_patch_json = ruvia::json_body<patch_item_input, ruvia::json_parse_options{}, status::unprocessable_content>;
using unprocessable_strict_patch_json = ruvia::json_body<patch_item_input, reject_unknown_json, status::unprocessable_content>;

template <typename value>
concept accepts_json = requires(ruvia::context& c) {
    typename ruvia::json_body<value>;
    ruvia::read_json<value>(c);
    ruvia::read_json_if<value>(c);
};

template <typename value>
concept accepts_any_object_source = requires { typename ruvia::form_body<value>; } ||
    requires { typename ruvia::body_model<value>; } ||
    requires { typename ruvia::request_input<value>; } ||
    requires { typename ruvia::query_model<value>; } ||
    requires { typename ruvia::path_model<value>; } ||
    requires { typename ruvia::header_model<value>; } ||
    requires { typename ruvia::cookie_model<value>; } ||
    requires(ruvia::context& c) { ruvia::read_form<value>(c); } ||
    requires(ruvia::context& c) { ruvia::read_form_if<value>(c); } ||
    requires(ruvia::context& c) { ruvia::read_body_model<value>(c); } ||
    requires(ruvia::context& c) { ruvia::read_body_model_if<value>(c); } ||
    requires(ruvia::context& c) { ruvia::read_input<value>(c); };

template <ruvia::body_parse_options options>
concept accepts_input_options = requires { typename ruvia::request_input<request_binding_body, options>; };

template <typename model_type>
concept accepts_header_model = requires { typename ruvia::header_model<model_type>; } || requires(ruvia::context& c) { ruvia::read_headers<model_type>(c); };

static_assert(accepts_json<int> && accepts_json<ruvia::model_array<int>>);
static_assert(!accepts_any_object_source<int> && !accepts_any_object_source<ruvia::model_array<int>>);
static_assert(!accepts_any_object_source<output_only> && !accepts_any_object_source<const request_binding_body>);
static_assert(!accepts_any_object_source<dynamic_binding_body>);
static_assert(!accepts_input_options<ruvia::body_parse_options{.limits_ = {.max_scanned_tokens_ = 0}}>);
static_assert(accepts_header_model<header_only_input>);
static_assert(!accepts_header_model<colliding_header_wire_input>);
static_assert(!accepts_header_model<colliding_header_alias_input>);

template <typename value>
concept header_binder = requires { typename ruvia::header_model<value>; };
template <typename value>
concept header_reader = requires(const ruvia::context& c) { ruvia::read_headers<value>(c); };
static_assert(header_binder<header_only_input> && header_reader<header_only_input>);
static_assert(!header_binder<case_sensitive_names> && !header_reader<case_sensitive_names>);
static_assert(!header_binder<case_sensitive_alias> && !header_reader<case_sensitive_alias>);

TEST(Ruvia, model_header_name_collisions_do_not_restrict_exact_sources) {
    const auto body = ruvia::parse_json<case_sensitive_names>(R"({"id":1,"ID":2})");
    ASSERT_TRUE(body) << body.error().message();
    EXPECT_EQ(body->get<"id">(), 1);
    EXPECT_EQ(body->get<"ID">(), 2);
    const auto form = ruvia::parse_form<case_sensitive_alias>("ID=2&id=1");
    ASSERT_TRUE(form) << form.error().message();
    EXPECT_EQ(form->get<"id">(), 1);
    EXPECT_EQ(form->get<"other">(), 2);
}

template <typename cb, typename... mods>
concept accepts_post = requires(ruvia::routes& r, cb fn) { r.template post<mods...>("/", fn); };
template <typename cb, typename... mods>
concept accepts_get = requires(ruvia::routes& r, cb fn) { r.template get<mods...>("/", fn); };
template <typename req>
concept has_unchecked_model_lookup = requires(req r) { r.template validated<patch_item_input>(); };

template <typename host>
concept can_stream_response = requires(host& c) { c.response().stream(); } || requires(host& c) { c.response().stream_text(); } || requires(host& c) { c.response().stream_sse(); };
template <typename host>
concept can_send_response = requires(host& c) { c.response().send(ruvia::http_response{}); } || requires(host& c) { c.response().send_file({}); } || requires(host& c) { c.response().send_progress(); };
static_assert(!can_stream_response<ruvia::buffered_context> && !can_stream_response<ruvia::context> && !can_stream_response<ruvia::upgraded_context>);
static_assert(!can_send_response<ruvia::buffered_context> && !can_send_response<ruvia::context> && !can_send_response<ruvia::upgraded_context>);
ruvia::task<request_binding_out> make_out(std::string_view id, std::string_view name) {
    request_binding_out o;
    o.set<"id">(id).set<"name">(name);
    co_return o;
}

class binding_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.put("/request-binding/:id", &binding_controller::update, ruvia::path_model<request_binding_params>{}, ruvia::json_body<request_binding_body>{});
        r.patch("/request-binding-patch", &binding_controller::patch, ruvia::json_body<patch_binding_body>{});
        r.post("/request-binding-echo", &binding_controller::echo, ruvia::json_body<request_binding_body>{});
        r.post("/request-binding-dynamic", &binding_controller::dynamic, ruvia::json_body<dynamic_binding_body>{});
        r.post("/request-binding-quota", &binding_controller::tags, ruvia::json_body<tags_binding_input, tight_quota_json>{});
        r.post("/request-binding-strict", &binding_controller::echo, ruvia::json_body<request_binding_body, reject_unknown_json>{});
        r.post("/request-binding-strict-nested", &binding_controller::strict_nested, ruvia::json_body<nested_model_envelope, reject_unknown_json>{});
        r.post("/request-binding-form", &binding_controller::echo, ruvia::form_body<request_binding_body>{});
        r.get("/request-binding-query-tags", &binding_controller::tags, ruvia::query_model<tags_binding_input>{});
        r.get("/request-binding-header-tags", &binding_controller::tags, ruvia::header_model<tags_binding_input>{});
        r.patch("/media-binding/items", &binding_controller::patch_item, unprocessable_patch_json{});
        r.patch("/media-binding/items-strict", &binding_controller::patch_item, unprocessable_strict_patch_json{});
        r.get("/cookies/permissive", &binding_controller::read_cookie, ruvia::cookie_model<cookie_prefs_input>{});
        r.get("/cookies/strict", &binding_controller::read_cookie, ruvia::cookie_model<cookie_prefs_input, reject_unknown_limits, status::unprocessable_content>{});
        r.get("/query/strict", &binding_controller::echo, ruvia::query_model<request_binding_body, reject_unknown_form>{});
        r.get("/path/permissive/:id/:extra", &binding_controller::read_path, ruvia::path_model<request_binding_params>{});
        r.get("/path/strict/:id/:extra", &binding_controller::read_path, ruvia::path_model<request_binding_params, reject_unknown_limits>{});
        r.get("/headers/strict", &binding_controller::read_header, ruvia::header_model<header_only_input, reject_unknown_limits>{});
        r.post("/form/strict", &binding_controller::echo, ruvia::form_body<request_binding_body, reject_unknown_form, status::unprocessable_content>{});
        r.post("/conditional/either", &binding_controller::read_either);
        r.post("/input", &binding_controller::strict_nested, ruvia::body_limit{128}, ruvia::request_input<nested_model_envelope, input_options, status::unprocessable_content>{});
        r.post("/manual/input", &binding_controller::manual_input, ruvia::body_limit{128});
        r.post("/manual/options", &binding_controller::invalid_options);
        r.post("/query/input", &binding_controller::query_input, ruvia::query_model<nested_model_envelope, query_input_options, status::unprocessable_content>{}, ruvia::json_body<request_binding_body>{});
    }

private:
    ruvia::task<ruvia::http_response> tags(ruvia::buffered_context&, const tags_binding_input& in) {
        co_return (!in.is_present<"tags">() && !in.is_present<"numbers">()) ? ruvia::response::text("absent") : ruvia::response::json(in);
    }
    ruvia::task<ruvia::http_response> dynamic(ruvia::buffered_context&, const dynamic_binding_body& b) {
        co_return ruvia::response::json(b);
    }
    ruvia::task<ruvia::http_response> echo(ruvia::buffered_context&, const request_binding_body& b) {
        co_return ruvia::response::json(b);
    }
    ruvia::task<ruvia::http_response> strict_nested(ruvia::buffered_context&, const nested_model_envelope& b) {
        co_return ruvia::response::json(b);
    }
    ruvia::task<ruvia::http_response> patch_item(ruvia::buffered_context&, const patch_item_input& b) {
        co_return ruvia::response::json(b);
    }
    ruvia::task<ruvia::http_response> read_cookie(ruvia::buffered_context&, const cookie_prefs_input& ck) {
        co_return ruvia::response::json(ck);
    }
    ruvia::task<ruvia::http_response> read_path(ruvia::buffered_context&, const request_binding_params& p) {
        co_return ruvia::response::json(p);
    }
    ruvia::task<ruvia::http_response> read_header(ruvia::buffered_context&, const header_only_input& h) {
        co_return ruvia::response::json(h);
    }
    ruvia::task<ruvia::http_response> patch(ruvia::buffered_context&, const patch_binding_body& b) {
        co_return ruvia::response::text(!b.is_present<"remark">() ? std::string_view("unchanged") : (b.is_null<"remark">() ? std::string_view("clear") : std::string_view(b.get<"remark">())));
    }
    ruvia::task<ruvia::http_response> update(ruvia::buffered_context&, const request_binding_params& p, const request_binding_body& b) {
        co_return ruvia::response::json(co_await make_out(p.get<"id">(), b.get<"name">()));
    }
    ruvia::task<ruvia::http_response> query_input(ruvia::buffered_context& c, const nested_model_envelope& query, const request_binding_body& body) {
        co_return ruvia::response::text(std::string(c.request().raw_query()) + "|" + ruvia::to_json(query) + "|" + ruvia::to_json(body));
    }
    ruvia::task<ruvia::http_response> manual_input(ruvia::buffered_context& c) {
        constexpr ruvia::request_model_parse_options<ruvia::body_parse_options> opts{.parse_ = input_options, .validation_error_status_ = status::unprocessable_content};
        auto parsed = co_await ruvia::read_input<nested_model_envelope>(c, {}, opts);
        if (!parsed) {
            co_return ruvia::response::error(parsed.error());
        }
        co_return ruvia::response::json(*parsed);
    }
    ruvia::task<ruvia::http_response> invalid_options(ruvia::buffered_context& c) {
        EXPECT_THROW((void)ruvia::read_input<request_binding_body>(c, {}, {.parse_ = {.limits_ = {.max_array_elements_ = 0}}}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::read_input<request_binding_body>(c, {}, {.validation_error_status_ = status::ok}), std::invalid_argument);
        co_return ruvia::response::text(co_await c.body().read_text());
    }
    ruvia::task<ruvia::http_response> read_either(ruvia::buffered_context& c) {
        constexpr ruvia::request_model_parse_options<ruvia::json_parse_options> json_opts{.parse_ = reject_unknown_json, .validation_error_status_ = status::unprocessable_content};
        auto j = co_await ruvia::read_json_if<request_binding_body>(c, {}, json_opts);
        if (!j) {
            co_return ruvia::response::error(j.error().view());
        }
        if (*j) {
            co_return ruvia::response::text("json:" + (*j)->get<"name">());
        }
        constexpr ruvia::request_model_parse_options<ruvia::form_parse_options> form_opts{.parse_ = reject_unknown_form, .validation_error_status_ = status::unprocessable_content};
        auto f = co_await ruvia::read_form_if<request_binding_body>(c, {}, form_opts);
        if (!f) {
            co_return ruvia::response::error(f.error().view());
        }
        co_return ruvia::response::text(*f ? "form:" + (*f)->get<"name">() : std::string("unmatched"));
    }
};

static_assert(can_stream_response<ruvia::stream_context> && accepts_post<ruvia::task<void> (binding_controller::*)(ruvia::stream_context&)>);
static_assert(!accepts_post<void (binding_controller::*)(ruvia::buffered_context&)> && !accepts_post<ruvia::http_response (binding_controller::*)(ruvia::stream_context&)>);
static_assert(!accepts_post<ruvia::http_response (binding_controller::*)(ruvia::context&)> && !accepts_post<ruvia::task<void> (binding_controller::*)(ruvia::context&)>);

using typed_post = ruvia::task<ruvia::http_response> (binding_controller::*)(ruvia::buffered_context&, const patch_item_input&);
using string_post = ruvia::task<ruvia::http_response> (binding_controller::*)(ruvia::buffered_context&, const std::string&);
using validate_only_post = ruvia::task<ruvia::http_response> (binding_controller::*)(ruvia::buffered_context&);
static_assert(accepts_post<typed_post, unprocessable_patch_json> && accepts_post<validate_only_post, unprocessable_patch_json> && !accepts_post<string_post, unprocessable_patch_json> && accepts_post<typed_post> && !accepts_get<typed_post> && !accepts_post<typed_post, ruvia::json_body<request_binding_body>> && !has_unchecked_model_lookup<ruvia::context_request>);
static_assert(!accepts_post<typed_post, unprocessable_patch_json, unprocessable_strict_patch_json>);
static_assert(!accepts_post<validate_only_post, unprocessable_patch_json, ruvia::query_model<patch_item_input>>);

template <typename binder>
concept accepts_inherited_post = requires(ruvia::route_group<patch_item_input>& group, validate_only_post fn, binder value) {
    group.post("/item", fn, value);
};
template <typename binder>
concept accepts_nested_group = requires(ruvia::route_group<patch_item_input>& group, binder value) {
    group.group("/nested", value);
};
static_assert(accepts_inherited_post<ruvia::json_body<request_binding_body>> && !accepts_inherited_post<unprocessable_patch_json>);
static_assert(accepts_nested_group<ruvia::query_model<request_binding_params>> && !accepts_nested_group<ruvia::query_model<patch_item_input>>);

class grouped_binding_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto grouped = r.group("/grouped-binding", ruvia::path_model<request_binding_params>{});
        auto nested = grouped.group("/nested", ruvia::query_model<tags_binding_input>{});
        auto items = nested.group("/items", ruvia::header_model<request_binding_out>{});
        items.post("/:id", &grouped_binding_controller::combine, ruvia::json_body<request_binding_body>{});
    }

private:
    ruvia::task<ruvia::http_response> combine(ruvia::buffered_context&, const request_binding_params& path, const tags_binding_input& query, const request_binding_out& headers, const request_binding_body& body) const {
        const auto combined = co_await make_out(path.get<"id">(), body.get<"name">());
        co_return (!query.has_value<"tags">() || headers.get<"id">() != path.get<"id">()) ? ruvia::response::text("bad") : ruvia::response::json(combined);
    }
};

TEST(Ruvia, model_binding_json_patch_compressed_strict_media_types_and_grouped_routes) {
    ruvia::test_app app;
    app.controller<binding_controller>().controller<grouped_binding_controller>();

    // Grouped outer-to-inner injection & path+body update.
    expect_ok(app.dispatch(test_request::post("/grouped-binding/nested/items/42?tags=active").set_header("id", "42").set_header("name", "hdr").json(R"({"name":"checked"})")), R"({"id":"42","name":"checked"})");
    const auto up = app.dispatch(test_request::put("/request-binding/u1").json(R"({"name":"Al"})"));
    EXPECT_TRUE(up.status() == status::ok && up.body().find(R"("id":"u1")") != std::string_view::npos && up.body().find(R"("name":"Al")") != std::string_view::npos);
    EXPECT_EQ(app.dispatch(test_request::put("/request-binding/x").json(R"({"name":"Al"})")).status(), status::bad_request);
    EXPECT_EQ(app.dispatch(test_request::put("/request-binding/u1").json(R"({"name":"A"})")).status(), status::bad_request);

    // Patch presence/nullability states & defaults validation matrix.
    auto p_req = test_request::patch("/request-binding-patch");
    expect_ok(app.dispatch(p_req.json(R"({"token":"ok","retries":1})")), "unchanged");
    expect_ok(app.dispatch(p_req.json(R"({"token":"ok","retries":1,"remark":null})")), "clear");
    expect_ok(app.dispatch(p_req.json(R"({"token":"ok","retries":1,"remark":"changed"})")), "changed");
    for (const auto& [b, code] : {std::pair{R"({"token":"ok"})", "too_small"}, std::pair{R"({"retries":1})", "required"}, std::pair{R"({"token":"ok","retries":1,"enabled":null})", "invalid_type"}, std::pair{R"({"token":"ok","retries":1,"remark":""})", "too_small"}, std::pair{R"({"token":"ok","retries":1,"remark":null,"remark":"changed"})", "duplicate"}}) {
        expect_err(app.dispatch(p_req.json(b)), status::bad_request, code);
    }

    // Echo, 96KiB gzipped model, strict vs permissive unknown fields, form malformed percent sequences.
    auto e_req = test_request::post("/request-binding-echo");
    expect_ok(app.dispatch(e_req.json(R"({"name":"A\u006c"})")), R"({"name":"Al"})");
    for (const auto* b : {R"({"name":"A"})", R"({"name":null})", R"({})", R"({"name":"Al","name":"Bob"})"}) {
        EXPECT_EQ(app.dispatch(e_req.json(b)).status(), status::bad_request);
    }
    const std::string big_json = R"({"name":")" + std::string(96 * 1024, 'x') + R"("})";
    const auto gz = ruvia::encode_http_content(ruvia::http_content_coding::gzip, big_json, {.max_encoded_bytes_ = big_json.size()});
    ASSERT_TRUE(gz.has_value());
    expect_ok(app.dispatch(test_request::post("/request-binding-echo").set_header("Content-Encoding", "gzip").body(*gz, "application/json")), big_json);

    constexpr auto extra = R"({"name":"Al","extra":true})";
    EXPECT_EQ(app.dispatch(test_request::post("/request-binding-strict").json(R"({"name":"Al"})")).status(), status::ok);
    expect_err(app.dispatch(test_request::post("/request-binding-strict").json(extra)), status::bad_request, "unknown_field");
    expect_err(app.dispatch(test_request::post("/request-binding-strict-nested").json(R"({"primary":{"id":1},"items":[{"id":2,"extra":true}]})")), status::bad_request, "items[0].extra");
    EXPECT_EQ(app.dispatch(e_req.json(extra)).status(), status::ok);
    EXPECT_EQ(app.dispatch(test_request::post("/request-binding-form").form("name=Al&extra=true")).status(), status::ok);

    auto f_req = test_request::post("/request-binding-form");
    for (const auto* inv : {"%", "%G0", "%0G"}) {
        const auto nm = std::string("name=Al") + inv, unk = std::string("unknown=") + inv, exp = std::string(R"({"name":"Al)") + inv + R"("})";
        expect_ok(app.dispatch(f_req.form(nm + '&' + unk)), exp);
        expect_ok(app.dispatch(f_req.form(unk + '&' + nm)), exp);
    }
    expect_ok(app.dispatch(f_req.form("name=A%6C&unknown=%00%26%3D%FF")), R"({"name":"Al"})");

    // Structured JSON / form media types & custom 422 validation status.
    for (const auto* t : {"application/json", "application/json; charset=utf-8", R"(application/merge-patch+json; charset="UTF-8")", "application/vnd.api+json", "application/json;charset=CsUtF8", R"(application/json; x=";charset=latin1"; charset="utf\8")"}) {
        EXPECT_TRUE(ruvia::is_json_media_type(t)) << t;
    }
    for (const std::string label : {R"("Unicode-1-1-UTF\-8")", "unicode11utf8", "unicode20utf8", "X-Unicode20UTF8"}) {
        EXPECT_TRUE(ruvia::is_json_media_type("application/json; charset=" + label)) << label;
        EXPECT_TRUE(ruvia::is_form_urlencoded_media_type("application/x-www-form-urlencoded; charset=" + label)) << label;
    }
    EXPECT_FALSE(ruvia::is_json_media_type(R"(application/json; charset="unicode-1-1-utf-8x")"));
    for (const auto* t : {"application/+json", "text/plain+json", "application/json; charset=iso-8859-1"}) {
        EXPECT_FALSE(ruvia::is_json_media_type(t)) << t;
    }
    for (const auto* t : {"application/x-www-form-urlencoded", "application/x-www-form-urlencoded; charset=UTF-8", R"(application/x-www-form-urlencoded; charset="\u\t\f\-8")", R"(application/x-www-form-urlencoded; charset="cs\UTF8")", "application/x-www-form-urlencoded;charset=utf8"}) {
        EXPECT_TRUE(ruvia::is_form_urlencoded_media_type(t)) << t;
    }
    for (const auto* t : {R"(application/x-www-form-urlencoded; charset="\l\a\t\i\n1")", "application/x-www-form-urlencoded; charset=latin1", R"(application/x-www-form-urlencoded; charset="csUTF8x")"}) {
        EXPECT_FALSE(ruvia::is_form_urlencoded_media_type(t)) << t;
    }
    constexpr auto mp = "application/merge-patch+json", valid_u8 = R"({"title":"你好","tags":["x"]})";
    auto pi = test_request::patch("/media-binding/items"), pis = test_request::patch("/media-binding/items-strict");
    expect_ok(app.dispatch(pi.body(valid_u8, mp)), valid_u8);
    expect_err(app.dispatch(pi.body(R"({"title":"你"})", mp)), status::unprocessable_content, "validation_failed");
    expect_err(app.dispatch(pis.json(R"({"title":"ok","extra":1})")), status::unprocessable_content, "unknown_field");
    EXPECT_EQ(app.dispatch(pis.json("{not-json")).status(), status::bad_request);
}

TEST(Ruvia, mutable_json_promotes_descendants_and_rejects_ownership_cycles) {
    auto root = ruvia::mutable_json::object();
    root.set("items", ruvia::mutable_json::array().push_back(ruvia::mutable_json::object().set("id", 42)));
    auto& items = root.as_object().at("items");
    auto& child = items.as_array().at(0);
    EXPECT_THROW(child = std::move(root), std::invalid_argument);
    EXPECT_THROW(items.push_back(std::move(root)), std::invalid_argument);
    EXPECT_THROW(items.push_back(std::move(items)), std::invalid_argument);
    EXPECT_THROW(root.set("self", std::move(root)), std::invalid_argument);
    EXPECT_THROW(child.set("parent", std::move(root)), std::invalid_argument);
    auto& members = child.as_object();
    ASSERT_THROW(members.insert_or_assign("parent", std::move(root.as_object())), std::invalid_argument);
    ASSERT_THROW(members.insert_or_assign("id", std::move(items.as_array())), std::invalid_argument);
    ASSERT_THROW(members.insert_or_assign("self", std::move(members)), std::invalid_argument);
    EXPECT_EQ(root.to_json_string(), R"({"items":[{"id":42}]})");

    root = std::move(child);
    EXPECT_EQ(root.to_json_string(), R"({"id":42})");
    root = std::move(root.as_object().at("id"));
    EXPECT_EQ(root.to_json_string(), "42");
}

TEST(Ruvia, model_binding_dynamic_json_arrays_strict_sources_and_conditional_readers) {
    ruvia::test_app app;
    app.controller<binding_controller>();

    // Dynamic JSON syntax vs type errors & 40k-element wrong-type arrays.
    auto dyn = test_request::post("/request-binding-dynamic");
    for (const auto* b : {R"({"object":[1]})", R"({"object": [1]})", R"({"object":"x"})", R"({"object": "x"})"}) {
        expect_err(app.dispatch(dyn.json(b)), status::bad_request, "invalid_type");
    }
    for (const auto* b : {R"({"payload":})", R"({"payload": })", R"({"payload":[1,})", R"({"object":{"x":}})"}) {
        const auto r = app.dispatch(dyn.json(b));
        expect_err(r, status::bad_request, "invalid JSON");
        EXPECT_EQ(r.body().find("validation_failed"), std::string_view::npos);
    }
    expect_err(app.dispatch(test_request::post("/request-binding-quota").json(R"({"numbers":[1,2,3]})")), status::bad_request, "JSON quota exceeded");
    std::string elems = "0";
    for (std::size_t i = 1; i < 40000; ++i) {
        elems += ",0";
    }
    for (const auto& b : {R"({"object":[)" + elems + "]}", R"({"numbers":[)" + elems + R"(,"wrong type"]})"}) {
        const auto r = app.dispatch(dyn.json(b));
        expect_err(r, status::bad_request, "validation_failed");
        EXPECT_TRUE(r.body().find("invalid_type") != std::string_view::npos && r.body().find("invalid JSON") == std::string_view::npos);
    }

    // Query & header scalar arrays vs object arrays.
    for (const auto* t : {"/request-binding-query-tags", "/request-binding-header-tags"}) {
        expect_ok(app.dispatch(test_request::get(t)), "absent");
    }
    expect_ok(app.dispatch(test_request::get("/request-binding-query-tags?tags=a")), R"({"tags":["a"]})");
    expect_ok(app.dispatch(test_request::get("/request-binding-query-tags?tags=a&tags=b&numbers=1&numbers=2")), R"({"tags":["a","b"],"numbers":[1,2]})");
    const auto bad_el = app.dispatch(test_request::get("/request-binding-query-tags?numbers=1&numbers=bad"));
    expect_err(bad_el, status::bad_request, "numbers[1]");
    EXPECT_NE(bad_el.body().find("invalid_type"), std::string_view::npos);
    expect_err(app.dispatch(test_request::get("/request-binding-query-tags?items=a")), status::bad_request, "invalid_type");
    expect_ok(app.dispatch(test_request::get("/request-binding-header-tags").append_header("Tags", "a").append_header("tags", "b")), R"({"tags":["a","b"]})");
    expect_err(app.dispatch(test_request::get("/request-binding-header-tags").set_header("Items", "a")), status::bad_request, "invalid_type");

    // Cookie & strict field binders (unknown-field & UTF-8/NUL safety).
    expect_ok(app.dispatch(test_request::get("/cookies/permissive").set_header("Cookie", "theme=dark; flags=a; flags=b; extra=1")), R"({"theme":"dark","flags":["a","b"]})");
    auto ck = test_request::get("/cookies/strict");
    expect_err(app.dispatch(ck.set_header("Cookie", "theme=x")), status::unprocessable_content, "too_small");
    expect_ok(app.dispatch(ck.set_header("Cookie", "theme=light; flags=one")), R"({"theme":"light","flags":["one"]})");
    for (const auto* bad : {"theme=light; tracking=xyz", "Theme=light"}) {
        expect_err(app.dispatch(ck.set_header("Cookie", bad)), status::unprocessable_content, "unknown_field");
    }
    EXPECT_EQ(app.dispatch(test_request::get("/query/strict?name=Alice")).status(), status::ok);
    expect_err(app.dispatch(test_request::get("/query/strict?name=Alice&rogue=1")), status::bad_request, "unknown_field");
    for (const auto* t : {"/query/strict?name=ab%00cd", "/query/strict?name=ab%FFcd"}) {
        EXPECT_EQ(app.dispatch(test_request::get(t)).status(), status::bad_request);
    }
    EXPECT_EQ(app.dispatch(test_request::get("/path/permissive/ab/ignored")).status(), status::ok);
    expect_err(app.dispatch(test_request::get("/path/strict/ab/undeclared")), status::bad_request, "unknown_field");
    auto hdr = test_request::get("/headers/strict");
    EXPECT_EQ(app.dispatch(hdr.set_header("X-Api-Client", "cli")).status(), status::ok);
    expect_err(app.dispatch(hdr.set_header("X-Extra", "1")), status::bad_request, "unknown_field");
    auto fm = test_request::post("/form/strict");
    EXPECT_EQ(app.dispatch(fm.form("name=Bob")).status(), status::ok);
    expect_err(app.dispatch(fm.form("name=Bob&extra=1")), status::unprocessable_content, "unknown_field");
    EXPECT_EQ(app.dispatch(fm.form("name=Bo%00b")).status(), status::unprocessable_content);

    // read_json_if / read_form_if conditional dispatch.
    auto cond = test_request::post("/conditional/either");
    expect_ok(app.dispatch(cond.body(R"({"name":"Alice"})", "application/merge-patch+json; charset=utf-8")), "json:Alice");
    expect_err(app.dispatch(cond.json("{broken")), status::bad_request, "invalid JSON");
    expect_err(app.dispatch(cond.json(R"({"name":"A"})")), status::unprocessable_content, "too_small");
    expect_err(app.dispatch(cond.json(R"({"name":"Alice","extra":1})")), status::unprocessable_content, "unknown_field");
    expect_ok(app.dispatch(cond.form("name=Charlie")), "form:Charlie");
    expect_err(app.dispatch(cond.form("name=C")), status::unprocessable_content, "too_small");
    expect_err(app.dispatch(cond.form("name=Charlie&extra=1")), status::unprocessable_content, "unknown_field");
    expect_ok(app.dispatch(cond.body("name=Charlie", "text/plain")), "unmatched");
    expect_ok(app.dispatch(test_request::post("/conditional/either").body("raw")), "unmatched");
}

TEST(Ruvia, request_input_selects_one_source_and_shares_query_options) {
    ruvia::test_app app;
    app.controller<binding_controller>();

    const std::string query = "primary%5Bid%5D=1&primary%5Blabel%5D=a%2Bb+c%26d%3De?&&items%5B0%5D%5Bid%5D=2";
    constexpr auto from_query = R"({"primary":{"id":1,"label":"a+b c&d=e?"},"items":[{"id":2}]})";
    constexpr auto json = R"({"primary":{"id":"3","label":42},"items":[{"id":"4"}]})";
    constexpr auto from_json = R"({"primary":{"id":3,"label":"42"},"items":[{"id":4}]})";
    const auto empty_gzip = ruvia::encode_http_content(ruvia::http_content_coding::gzip, "", {.max_encoded_bytes_ = 128});
    ASSERT_TRUE(empty_gzip && !empty_gzip->empty());
    for (const std::string route : {"/input", "/manual/input"}) {
        SCOPED_TRACE(route);
        const auto target = route + "?" + query;
        expect_ok(app.dispatch(test_request::post(target)), from_query);
        expect_ok(app.dispatch(test_request::post(target).json("")), from_query);
        expect_ok(app.dispatch(test_request::post(target).form("")), from_query);
        expect_ok(app.dispatch(test_request::post(target).set_header("Content-Encoding", "gzip").body(*empty_gzip, "text/plain")), from_query);
        expect_err(app.dispatch(test_request::post(route)), status::unprocessable_content, "required");

        // Only the selected source is validated, including its unknown fields.
        expect_ok(app.dispatch(test_request::post(route + "?unknown=1").body(json, "application/vnd.api+json; charset=utf-8")), from_json);
        expect_ok(app.dispatch(test_request::post(route).body(json, "application/json; charset=unicode-1-1-utf-8")), from_json);
        expect_ok(app.dispatch(test_request::post(target).form("primary[id]=5&items[0][id]=6&tags[]=a&tags[]=b")), R"({"primary":{"id":5},"items":[{"id":6}],"tags":["a","b"]})");
    }

    // Invalid options fail before a cold task is returned, without reading the body.
    expect_ok(app.dispatch(test_request::post("/manual/options").body("untouched")), "untouched");

    // A query-only binder leaves the body for the next binder and the raw query intact.
    expect_ok(app.dispatch(test_request::post("/query/input?" + query).json(R"({"name":"Al"})")), query + "|" + from_query + R"(|{"name":"Al"})");
    expect_err(app.dispatch(test_request::post("/query/input?" + query + "&extra=1").json(R"({"name":"Al"})")), status::unprocessable_content, "unknown_field");
    expect_err(app.dispatch(test_request::post("/input?primary%5Bid%5D=1&items%5B0%5D%5Bid%5D=x")), status::unprocessable_content, "items[0].id");

    const auto compressed = ruvia::encode_http_content(ruvia::http_content_coding::gzip, json, {.max_encoded_bytes_ = 128});
    ASSERT_TRUE(compressed.has_value());
    expect_ok(app.dispatch(test_request::post("/input?" + query).set_header("Content-Encoding", "gzip").json(*compressed)), from_json);
}

TEST(Ruvia, request_input_never_retries_failed_bodies_as_query) {
    ruvia::test_app app;
    app.controller<binding_controller>();

    const auto compressed = ruvia::encode_http_content(ruvia::http_content_coding::gzip, std::string(256, 'x'), {.max_encoded_bytes_ = 128});
    ASSERT_TRUE(compressed.has_value());
    for (const std::string route : {"/input", "/manual/input"}) {
        SCOPED_TRACE(route);
        const auto target = route + "?primary%5Bid%5D=1&items%5B0%5D%5Bid%5D=2";
        for (const auto* malformed : {" ", "{broken"}) {
            expect_err(app.dispatch(test_request::post(target).json(malformed)), status::bad_request, "invalid JSON");
        }
        expect_err(app.dispatch(test_request::post(target).json(R"({"primary":{"id":"bad"}})")), status::unprocessable_content, "primary.id");
        expect_err(app.dispatch(test_request::post(target).json(R"({"primary":{"id":3}})")), status::unprocessable_content, "required");
        expect_err(app.dispatch(test_request::post(target).form("primary[id]=3&items[0][id]=4&extra=1")), status::unprocessable_content, "unknown_field");
        expect_err(app.dispatch(test_request::post(target).body("raw")), status::unsupported_media_type, "unsupported_media_type");
        expect_err(app.dispatch(test_request::post(target).body("{}", "application/json; charset=latin1")), status::unsupported_media_type, "unsupported_media_type");
        expect_err(app.dispatch(test_request::post(target).set_header("Content-Encoding", "unknown")), status::unsupported_media_type, "unsupported_content_coding");
        expect_err(app.dispatch(test_request::post(target).set_header("Content-Encoding", "gzip").json("broken")), status::bad_request, "invalid_content_coding");
        EXPECT_EQ(app.dispatch(test_request::post(target).set_header("Content-Encoding", "gzip").json(*compressed)).status(), status::content_too_large);

        // Bracket syntax and parser quota failures are not field validation errors.
        for (const auto* form : {"primary[id=3", "items[16][id]=4", "items[18446744073709551615][id]=4"}) {
            expect_err(app.dispatch(test_request::post(target).form(form)), status::bad_request, "invalid_request");
        }
        expect_err(app.dispatch(test_request::post(route + "?items%5B16%5D%5Bid%5D=1")), status::bad_request, "invalid_request");
        std::string fields = target;
        for (std::size_t i = 2; i < input_options.limits_.max_scanned_tokens_; ++i) {
            fields.append("&extra=a");
        }
        expect_err(app.dispatch(test_request::post(fields)), status::unprocessable_content, "unknown_field");
        expect_err(app.dispatch(test_request::post(fields + "&extra=b")), status::bad_request, "invalid_request");
    }
}

TEST(Ruvia, http_error_value_and_validator_copy_move_preserve_owned_issues) {
    const auto make_err = [](const ruvia::validator& v) {
        return ruvia::http_error_value({.status_ = status::unprocessable_content, .code_ = "invalid_payload", .message_ = "payload failed", .validation_issues_ = v.issues()});
    };
    const auto check = [](const ruvia::http_error_value& e, std::size_t n) {
        const auto issues = e.validation_issues();
        ASSERT_TRUE(e.view().status() == status::unprocessable_content && e.view().code() == "invalid_payload" && e.message() == "payload failed" && issues.size() == n);
        EXPECT_TRUE(issues[0].field() == std::string(128, 'f') && issues[0].message() == std::string(256, 'm'));
        if (n == 2) {
            EXPECT_EQ(issues[1].field(), "secondary");
        }
    };
    const auto orig = [&] {
        ruvia::validator v;
        v.add(std::string(128, 'f'), "required", std::string(256, 'm'));
        return make_err(v);
    }();
    ruvia::http_error_value copied(orig), copy_a({.status_ = status::bad_request}), move_a({.status_ = status::bad_request});
    copy_a = orig;
    ruvia::http_error_value moved(std::move(copied));
    move_a = std::move(moved);
    check(copy_a, 1);
    check(move_a, 1);
    EXPECT_TRUE(copied.validation_issues().empty() && moved.validation_issues().empty());

    ruvia::validator v2;
    v2.add(std::string(128, 'f'), std::string(96, 'c'), std::string(256, 'm'));
    v2.add("secondary", "invalid", "second");
    ruvia::validator v_copy(v2);
    check(make_err(v_copy), 2);
    ruvia::validator v_move(std::move(v_copy));
    check(make_err(v_move), 2);
}

RUVIA_MODEL(body_model_payload, RUVIA_REQUIRED_FIELD(name, std::string));

class body_model_controller final {
public:
    static void routes(ruvia::routes& r) {
        r.post("/auto", &body_model_controller::auto_bind, ruvia::body_model<body_model_payload, reject_unknown_body, status::unprocessable_content>{});
        r.post("/manual", &body_model_controller::manual_bind);
        r.post("/manual-if", &body_model_controller::manual_if_bind);
        r.post("/manual-fields/:id", &body_model_controller::manual_fields_bind);
    }

private:
    ruvia::task<ruvia::http_response> auto_bind(ruvia::buffered_context&, const body_model_payload& payload) {
        co_return ruvia::response::text(payload.get<"name">());
    }

    ruvia::task<ruvia::http_response> manual_bind(ruvia::buffered_context& c) {
        const ruvia::request_model_parse_options<ruvia::body_parse_options> opts{
            .parse_ = {.limits_ = {.reject_unknown_fields_ = true}, .coerce_scalars_ = true, .bracket_notation_ = true},
            .validation_error_status_ = status::unprocessable_content,
        };
        auto parsed = co_await ruvia::read_body_model<body_model_payload>(c, {}, opts);
        if (!parsed) {
            co_return ruvia::response::error(parsed.error().view());
        }
        co_return ruvia::response::text(parsed->get<"name">());
    }

    ruvia::task<ruvia::http_response> manual_if_bind(ruvia::buffered_context& c) {
        auto parsed = co_await ruvia::read_body_model_if<body_model_payload>(c);
        if (!parsed) {
            co_return ruvia::response::error(parsed.error().view());
        }
        co_return ruvia::response::text(parsed->has_value() ? (**parsed).get<"name">() : std::string("skipped"));
    }

    ruvia::task<ruvia::http_response> manual_fields_bind(ruvia::buffered_context& c) {
        const auto q = ruvia::read_query<body_model_payload>(c);
        const auto p = ruvia::read_params<request_binding_params>(c);
        const auto h = ruvia::read_headers<header_only_input>(c);
        const auto ck = ruvia::read_cookies<cookie_prefs_input>(c);
        if (!q || !p || !h || !ck) {
            co_return ruvia::response::error(!q ? q.error().view() : (!p ? p.error().view() : (!h ? h.error().view() : ck.error().view())));
        }
        const auto in_if = co_await ruvia::read_input_if<body_model_payload>(c);
        if (!in_if) {
            co_return ruvia::response::error(in_if.error().view());
        }
        // When read_input_if skips an unmatched Content-Type, the request body must remain unread.
        const std::string suffix = in_if->has_value() ? (**in_if).get<"name">() : std::string("skipped:").append(co_await c.body().read_text());
        co_return ruvia::response::text(p->get<"id">() + ":" + q->get<"name">() + ":" + h->get<"client">() + ":" + ck->get<"theme">() + ":" + suffix);
    }
};

TEST(Ruvia, body_model_and_read_body_model_dispatch_json_and_form_without_mixing_query) {
    ruvia::test_app app;
    app.controller<body_model_controller>();

    expect_ok(app.dispatch(test_request::post("/auto").json(R"({"name":"Alice"})")), "Alice");
    expect_ok(app.dispatch(test_request::post("/auto").form("name=Bob")), "Bob");
    expect_err(app.dispatch(test_request::post("/auto").body("name=Bob", "text/plain")), status::unsupported_media_type, "unsupported_media_type");
    // Query parameters are never merged into body_model.
    expect_err(app.dispatch(test_request::post("/auto?name=FromQuery")), status::unsupported_media_type, "unsupported_media_type");
    expect_err(app.dispatch(test_request::post("/auto?name=FromQuery").json("")), status::bad_request, "invalid JSON");
    expect_err(app.dispatch(test_request::post("/auto?name=FromQuery").json(R"({})")), status::unprocessable_content, "required");
    expect_err(app.dispatch(test_request::post("/auto").json(R"({"name":"Alice","extra":1})")), status::unprocessable_content, "unknown_field");

    // Manual read_body_model passes coerce_scalars_ to JSON and rejects unsupported media types.
    expect_ok(app.dispatch(test_request::post("/manual").json(R"({"name":12345})")), "12345");
    expect_ok(app.dispatch(test_request::post("/manual").form("name=Charlie")), "Charlie");
    expect_err(app.dispatch(test_request::post("/manual").body("raw", "text/plain")), status::unsupported_media_type, "unsupported_media_type");

    // Conditional read_body_model_if skips unmatched media types.
    expect_ok(app.dispatch(test_request::post("/manual-if").json(R"({"name":"Dana"})")), "Dana");
    expect_ok(app.dispatch(test_request::post("/manual-if").form("name=Erin")), "Erin");
    expect_ok(app.dispatch(test_request::post("/manual-if").body("raw", "text/plain")), "skipped");

    // Imperative read_query / read_params / read_headers / read_cookies / read_input_if.
    expect_ok(app.dispatch(test_request::post("/manual-fields/u42?name=QName").set_header("X-Api-Client", "sdk").cookie("theme", "dark").body("untouched-raw", "text/plain")), "u42:QName:sdk:dark:skipped:untouched-raw");
    expect_ok(app.dispatch(test_request::post("/manual-fields/u42?name=QName").set_header("X-Api-Client", "sdk").cookie("theme", "dark")), "u42:QName:sdk:dark:QName");
    expect_ok(app.dispatch(test_request::post("/manual-fields/u42?name=QName").set_header("X-Api-Client", "sdk").cookie("theme", "dark").json(R"({"name":"BodyName"})")), "u42:QName:sdk:dark:BodyName");
}

}  // namespace model_binding_tests
