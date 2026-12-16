#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http1_connection_plan.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_authority.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_cookie_jar.h"
#include "ruvia/http_date.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"

namespace {

template <typename target_type>
concept accepts_request_path_target = requires(target_type&& target) {
    ruvia::http_cookie_jar::request_path_only(std::forward<target_type>(target));
};

template <typename target_type>
concept accepts_default_cookie_path_target = requires(target_type&& target) {
    ruvia::http_cookie_jar::default_cookie_path(std::forward<target_type>(target));
};

static_assert(accepts_request_path_target<const std::string&> && accepts_default_cookie_path_target<const std::string&>);
static_assert(accepts_request_path_target<std::string_view> && accepts_default_cookie_path_target<std::string_view>);
static_assert(!accepts_request_path_target<std::string> && !accepts_default_cookie_path_target<std::string>);
static_assert(!accepts_request_path_target<const std::string> && !accepts_default_cookie_path_target<const std::string>);
static_assert(!accepts_request_path_target<std::initializer_list<char>> && !accepts_default_cookie_path_target<std::initializer_list<char>>);

// True if a public cookie plan rejects the options.
bool rejects(const ruvia::cookie_options& options) {
    try {
        (void)ruvia::set_cookie_plan("sid", "value", options);
        return false;
    } catch (const std::invalid_argument&) {
        return true;
    }
}

}  // namespace

TEST(Ruvia, cookie_public_validation_and_prefix_parsing) {
    EXPECT_TRUE(ruvia::is_valid_cookie_value("session-token"));
    EXPECT_TRUE(!ruvia::is_valid_cookie_value("invalid;value"));
    EXPECT_TRUE(ruvia::is_valid_cookie_value("\"abc\""));
    EXPECT_TRUE(ruvia::is_valid_cookie_value("\"\""));
    EXPECT_TRUE(!ruvia::is_valid_cookie_value("\"abc"));
    EXPECT_TRUE(!ruvia::is_valid_cookie_value("\"a\"b\""));
    EXPECT_TRUE(!ruvia::is_valid_cookie_value("\""));
    const ruvia::cookie_options no_attributes{.path_ = ""};
    const ruvia::set_cookie_plan quoted("sid", "\"abc\"", no_attributes);
    std::string quoted_wire(quoted.size(), '\0');
    (void)quoted.write(quoted_wire);
    EXPECT_EQ(quoted_wire, "sid=\"abc\"");
    EXPECT_TRUE(ruvia::cookie_name_prefix("__secure-id") == ruvia::cookie_prefix::secure);
    EXPECT_TRUE(ruvia::cookie_name_prefix("__HOST-id") == ruvia::cookie_prefix::host);
    EXPECT_TRUE(!ruvia::cookie_name_prefix("id").has_value());
    EXPECT_TRUE(ruvia::cookie_prefix_requirements_met(ruvia::cookie_prefix::secure, true, "/a", "example.com"));
    EXPECT_TRUE(!ruvia::cookie_prefix_requirements_met(ruvia::cookie_prefix::secure, false, "/", ""));
    EXPECT_TRUE(ruvia::cookie_prefix_requirements_met(ruvia::cookie_prefix::host, true, "/", ""));
    EXPECT_TRUE(!ruvia::cookie_prefix_requirements_met(ruvia::cookie_prefix::host, true, "", ""));
    EXPECT_TRUE(!ruvia::cookie_prefix_requirements_met(ruvia::cookie_prefix::host, true, "/", "example.com"));
    EXPECT_EQ(ruvia::http_cookie_prefix_text(ruvia::cookie_prefix::host), std::string_view("__Host-"));
}

TEST(Ruvia, cookie_borrowed_text_accepts_stable_string_owners) {
    const std::string path = "/account";
    const std::string domain = "example.com";
    std::string name = "sid";
    const std::string value = "value";

    ruvia::cookie_options options;
    options.path_ = path;
    options.domain_ = domain;
    EXPECT_TRUE(!rejects(options));

    const ruvia::set_cookie_plan plan(name, value, options);
    std::string wire(plan.size(), '\0');
    (void)plan.write(wire);
    name.assign("changed");
    EXPECT_EQ(wire, std::string("sid=value; Path=/account; Domain=example.com"));
    const auto parsed_value = ruvia::parse_set_cookie(wire);
    EXPECT_TRUE(parsed_value.has_value());
    if (parsed_value) {
        EXPECT_EQ(parsed_value->name(), "sid");
        EXPECT_EQ(parsed_value->path(), "/account");
        EXPECT_EQ(parsed_value->domain(), "example.com");
        EXPECT_TRUE(parsed_value->name().data() == wire.data());
        EXPECT_TRUE(parsed_value->path().data() == wire.data() + wire.find("/account"));
        EXPECT_TRUE(parsed_value->domain().data() == wire.data() + wire.find("example.com"));
    }
}

TEST(Ruvia, cookie_expires_formats_historical_dates_at_second_resolution) {
    using namespace std::chrono;
    ruvia::cookie_options options;
    options.expires_ = system_clock::time_point{seconds{-315619200}};
    EXPECT_TRUE(!rejects(options));
    const ruvia::set_cookie_plan historical("sid", "value", options);
    std::string wire(historical.size(), '\0');
    (void)historical.write(wire);
    EXPECT_EQ(wire, std::string("sid=value; Path=/; Expires=Fri, 01 Jan 1960 00:00:00 GMT"));

    options.expires_ = system_clock::time_point{} - system_clock::duration{1};
    const ruvia::set_cookie_plan fractional("sid", "value", options);
    wire.resize(fractional.size());
    (void)fractional.write(wire);
    EXPECT_EQ(wire, std::string("sid=value; Path=/; Expires=Wed, 31 Dec 1969 23:59:59 GMT"));
}

TEST(Ruvia, cookie_expires_rejects_dates_before_the_cookie_calendar_range) {
    using namespace std::chrono;
    constexpr auto cutoff = duration_cast<seconds>(sys_days{year{1601} / January / 1}.time_since_epoch());
    // Clocks with nanosecond int64 storage cannot represent dates this early;
    // wider calendar ranges (including MSVC's 100ns clock) exercise the edge.
    if constexpr (ceil<seconds>(system_clock::duration::min()) < cutoff) {
        ruvia::cookie_options options;
        options.expires_ = system_clock::time_point{duration_cast<system_clock::duration>(cutoff)};
        EXPECT_TRUE(!rejects(options));
        const ruvia::set_cookie_plan first("sid", "value", options);
        std::string wire(first.size(), '\0');
        (void)first.write(wire);
        EXPECT_TRUE(wire.find("01 Jan 1601") != std::string::npos);
        options.expires_ = *options.expires_ - system_clock::duration{1};
        EXPECT_TRUE(rejects(options));

        options.max_age_ = seconds{0};
        const ruvia::set_cookie_plan deletion("sid", "", options);
        wire.resize(deletion.size());
        (void)deletion.write(wire);
        EXPECT_EQ(wire, "sid=; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT");
    }
}

TEST(Ruvia, cookie_samesite_none_requires_secure) {
    ruvia::cookie_options insecure_none;
    insecure_none.same_site_ = ruvia::cookie_same_site::none;
    insecure_none.secure_ = ruvia::cookie_attribute_policy::omit;
    EXPECT_TRUE(rejects(insecure_none));  // RFC 6265bis §5.5

    ruvia::cookie_options secure_none;
    secure_none.same_site_ = ruvia::cookie_same_site::none;
    secure_none.secure_ = ruvia::cookie_attribute_policy::emit;
    EXPECT_TRUE(!rejects(secure_none));
}

TEST(Ruvia, cookie_domain_requires_dns_subdomain_syntax) {
    const auto accepts_domain = [](std::string_view domain) {
        ruvia::cookie_options options;
        options.domain_ = domain;
        return !rejects(options);
    };

    EXPECT_TRUE(accepts_domain("example.com"));
    EXPECT_TRUE(accepts_domain("EXAMPLE.com"));
    EXPECT_TRUE(accepts_domain("localhost"));
    EXPECT_TRUE(accepts_domain("3.example"));
    EXPECT_TRUE(accepts_domain("xn--bcher-kva.example"));

    // Domain= is a DNS subdomain, not the generic Set-Cookie av-octet syntax
    // used by Path. Emitting any of these values produces a non-conforming
    // Set-Cookie field that user agents ignore or interpret inconsistently.
    EXPECT_TRUE(!accepts_domain(".example.com"));
    EXPECT_TRUE(!accepts_domain("example.com."));
    EXPECT_TRUE(!accepts_domain("bad domain.example"));
    EXPECT_TRUE(!accepts_domain("bad_domain.example"));
    EXPECT_TRUE(!accepts_domain("-bad.example"));
    EXPECT_TRUE(!accepts_domain("bad-.example"));
    EXPECT_TRUE(!accepts_domain("bad..example"));
    EXPECT_TRUE(!accepts_domain("[::1]"));
    EXPECT_TRUE(!accepts_domain("caf\xc3\xa9.example"));
    EXPECT_TRUE(!accepts_domain(std::string(64, 'a') + ".example"));
}

TEST(Ruvia, cookie_validation_rejects_injection_and_bad_options) {
    const auto rejects_cookie = [](std::string_view name, std::string_view value, const ruvia::cookie_options& options) {
        try {
            (void)ruvia::set_cookie_plan(name, value, options);
            return false;
        } catch (const std::invalid_argument&) {
            return true;
        }
    };
    const ruvia::cookie_options clean;
    EXPECT_TRUE(!rejects_cookie("sid", "value", clean));
    EXPECT_TRUE(rejects_cookie("bad name", "value", clean));  // space -> not a token name
    EXPECT_TRUE(rejects_cookie("sid", "a;b", clean));         // ';' in value
    ruvia::cookie_options bad_path;
    bad_path.path_ = "a;b";
    EXPECT_TRUE(rejects_cookie("sid", "value", bad_path));  // ';' in path attribute
    // Inputs the Set-Cookie parser would trim, drop, or ignore cannot be found
    // again for same-name replacement.
    for (const std::string_view path : {" /", "/ ", " "}) {
        ruvia::cookie_options spaced_path;
        spaced_path.path_ = path;
        EXPECT_TRUE(rejects_cookie("sid", "value", spaced_path));
    }
    const std::string long_path(1025, 'p');
    ruvia::cookie_options oversized_path;
    oversized_path.path_ = long_path;
    EXPECT_TRUE(rejects_cookie("sid", "value", oversized_path));
    oversized_path.path_ = std::string_view(long_path).substr(1);
    EXPECT_TRUE(!rejects_cookie("sid", "value", oversized_path));
    const std::string long_value(4093, 'v');
    EXPECT_TRUE(!rejects_cookie("sid", long_value, clean));
    EXPECT_TRUE(rejects_cookie("sidx", long_value, clean));
    ruvia::cookie_options typed_prefix;
    typed_prefix.secure_ = ruvia::cookie_attribute_policy::emit;
    typed_prefix.prefix_ = ruvia::cookie_prefix::secure;
    EXPECT_TRUE(rejects_cookie("sid", long_value, typed_prefix));
    ruvia::cookie_options bad_priority;
    bad_priority.priority_ = static_cast<ruvia::cookie_priority>(255);
    EXPECT_TRUE(rejects_cookie("sid", "value", bad_priority));
    ruvia::cookie_options bad_same_site;
    bad_same_site.same_site_ = static_cast<ruvia::cookie_same_site>(255);
    EXPECT_TRUE(rejects_cookie("sid", "value", bad_same_site));
    ruvia::cookie_options bad_prefix;
    bad_prefix.prefix_ = static_cast<ruvia::cookie_prefix>(255);
    EXPECT_TRUE(rejects_cookie("sid", "value", bad_prefix));
    ruvia::cookie_options partitioned;
    partitioned.partitioned_ = ruvia::cookie_attribute_policy::emit;  // partitioned requires Secure
    EXPECT_TRUE(rejects_cookie("sid", "value", partitioned));
    ruvia::cookie_options bad_http_only;
    bad_http_only.http_only_ = static_cast<ruvia::cookie_attribute_policy>(255);
    EXPECT_TRUE(rejects_cookie("sid", "value", bad_http_only));
    ruvia::cookie_options bad_secure;
    bad_secure.secure_ = static_cast<ruvia::cookie_attribute_policy>(255);
    EXPECT_TRUE(rejects_cookie("sid", "value", bad_secure));
    ruvia::cookie_options bad_partitioned;
    bad_partitioned.partitioned_ = static_cast<ruvia::cookie_attribute_policy>(255);
    EXPECT_TRUE(rejects_cookie("sid", "value", bad_partitioned));
    ruvia::cookie_options negative_max_age;
    negative_max_age.max_age_ = std::chrono::seconds{-1};
    EXPECT_TRUE(rejects_cookie("sid", "value", negative_max_age));
}

TEST(Ruvia, cookie_secure_prefix_requires_secure) {
    ruvia::cookie_options secured;
    secured.prefix_ = ruvia::cookie_prefix::secure;
    secured.secure_ = ruvia::cookie_attribute_policy::emit;
    EXPECT_TRUE(!rejects(secured));

    ruvia::cookie_options insecure;
    insecure.prefix_ = ruvia::cookie_prefix::secure;
    insecure.secure_ = ruvia::cookie_attribute_policy::omit;
    EXPECT_TRUE(rejects(insecure));  // __Secure- requires Secure
}

TEST(Ruvia, cookie_host_prefix_requires_secure_root_path_no_domain) {
    // __Host- is the strictest prefix (RFC 6265bis 4.1.3.2).
    ruvia::cookie_options valid;
    valid.prefix_ = ruvia::cookie_prefix::host;
    valid.secure_ = ruvia::cookie_attribute_policy::emit;  // path defaults to "/", domain is empty
    EXPECT_TRUE(!rejects(valid));

    ruvia::cookie_options not_secure = valid;
    not_secure.secure_ = ruvia::cookie_attribute_policy::omit;
    EXPECT_TRUE(rejects(not_secure));

    ruvia::cookie_options sub_path = valid;
    sub_path.path_ = "/sub";
    EXPECT_TRUE(rejects(sub_path));  // Path must be exactly "/"

    ruvia::cookie_options with_domain = valid;
    with_domain.domain_ = "example.com";
    EXPECT_TRUE(rejects(with_domain));  // Domain must be absent
}

TEST(Ruvia, cookie_literal_prefix_name_enforces_requirements) {
    const auto rejects_with_name = [](std::string_view name, const ruvia::cookie_options& options) {
        try {
            (void)ruvia::set_cookie_plan(name, "value", options);
            return false;
        } catch (const std::exception&) {
            return true;
        }
    };

    // RFC 6265bis user agents match these prefixes case-insensitively. Reject
    // every spelling the UA would reject instead of emitting a silently dropped
    // cookie.
    ruvia::cookie_options insecure;                            // Secure defaults to omitted
    EXPECT_TRUE(rejects_with_name("__Secure-tok", insecure));  // __Secure- requires Secure
    EXPECT_TRUE(rejects_with_name("__secure-tok", insecure));
    EXPECT_TRUE(rejects_with_name("__SeCuRe-tok", insecure));

    ruvia::cookie_options host_bad_domain;
    host_bad_domain.secure_ = ruvia::cookie_attribute_policy::emit;
    host_bad_domain.domain_ = "example.com";  // __Host- forbids Domain
    EXPECT_TRUE(rejects_with_name("__Host-sid", host_bad_domain));
    EXPECT_TRUE(rejects_with_name("__HOST-sid", host_bad_domain));
    EXPECT_TRUE(rejects_with_name("__hOsT-sid", host_bad_domain));

    // A literal-prefixed name that meets the constraints is accepted.
    ruvia::cookie_options ok_secure;
    ok_secure.secure_ = ruvia::cookie_attribute_policy::emit;
    EXPECT_TRUE(!rejects_with_name("__Secure-tok", ok_secure));
    EXPECT_TRUE(!rejects_with_name("__sEcUrE-tok", ok_secure));
    ruvia::cookie_options ok_host;
    ok_host.secure_ = ruvia::cookie_attribute_policy::emit;  // path defaults to "/", domain empty
    EXPECT_TRUE(!rejects_with_name("__Host-sid", ok_host));
    EXPECT_TRUE(!rejects_with_name("__hOsT-sid", ok_host));

    // A name that only resembles a prefix (missing the trailing '-') is unaffected.
    ruvia::cookie_options plain;
    EXPECT_TRUE(!rejects_with_name("__Secured", plain));
    EXPECT_TRUE(!rejects_with_name("__Hostname", plain));
}

TEST(Ruvia, cookie_writer_leaves_lifetime_caps_to_user_agents) {
    // RFC 6265bis' 400-day cookie-age-limit binds user agents, not servers.
    ruvia::cookie_options over_cap;
    over_cap.max_age_ = std::chrono::seconds(34560001);
    EXPECT_TRUE(!rejects(over_cap));

    ruvia::cookie_options far_expires;
    far_expires.expires_ = std::chrono::system_clock::now() + std::chrono::hours(24 * 500);
    EXPECT_TRUE(!rejects(far_expires));

    ruvia::cookie_options deletion;
    deletion.max_age_ = std::chrono::seconds(0);
    EXPECT_TRUE(!rejects(deletion));

    ruvia::cookie_options negative;
    negative.max_age_ = std::chrono::seconds(-1);
    EXPECT_TRUE(rejects(negative));
}

TEST(Ruvia, cookie_request_pair_keeps_equals_for_empty_names) {
    const auto pair = [&](std::string_view name, std::string_view value) {
        std::string wire(ruvia::cookie_request_pair_size(name, value), '\0');
        const auto written = ruvia::write_cookie_request_pair(wire, name, value);
        EXPECT_TRUE(written.data() + written.size() == wire.data() + wire.size());
        return wire;
    };
    EXPECT_EQ(pair("sid", "abc"), std::string("sid=abc"));
    // A nameless value that looks like a cookie-pair must stay behind '='.
    EXPECT_EQ(pair("", "session=forged"), std::string("=session=forged"));
    EXPECT_EQ(pair("", "sid"), std::string("=sid"));
    EXPECT_EQ(pair("sid", ""), std::string("sid="));
    EXPECT_EQ(pair(std::string_view("\0", 1), std::string_view("\0", 1)), std::string("\0=\0", 3));
}

TEST(Ruvia, cookie_request_pair_accepts_inputs_inside_the_written_bytes) {
    // Each input is consumed before an output byte overwrites it.
    std::string buffer("valuename");
    buffer.resize(16, '#');
    const std::string_view value(buffer.data(), 5);
    const std::string_view name(buffer.data() + 5, 4);
    const auto written = ruvia::write_cookie_request_pair(buffer, name, value);
    EXPECT_TRUE(written.data() + written.size() == buffer.data() + 10);
    EXPECT_EQ(std::string_view(buffer.data(), 10), std::string_view("name=value"));
}

TEST(Ruvia, cookie_request_pair_preserves_aliased_inputs_and_terminators) {
    std::string header = "a";
    header.reserve(16);
    const std::string_view terminator(header.data() + header.size(), 1);
    ruvia::append_cookie_request_pair(header, "b", terminator);
    EXPECT_EQ(header, std::string("a; b=\0", 6));

    std::string empty;
    const std::string_view empty_terminator(empty.data(), 1);
    ruvia::append_cookie_request_pair(empty, empty_terminator, empty_terminator);
    EXPECT_EQ(std::string_view(empty), std::string_view("\0=\0", 3));

    std::string growing = "sid=abc";
    growing.resize(growing.capacity(), 'x');
    const auto original = growing;
    const std::string_view name(growing.data(), 3);
    const std::string_view value(growing.data() + 4, growing.size() - 3);
    ruvia::append_cookie_request_pair(growing, name, value);
    auto expected = original + "; sid=" + original.substr(4);
    expected.push_back('\0');
    EXPECT_EQ(growing, expected);
}

TEST(Ruvia, cookie_request_pair_accepts_one_aliased_input_and_one_independent_input) {
    for (const bool alias_name : {false, true}) {
        for (const auto aliased_size : {3U, 300U}) {
            SCOPED_TRACE(alias_name);
            SCOPED_TRACE(aliased_size);
            const std::string aliased(aliased_size, alias_name ? 'n' : 'v');
            const std::string independent(300, alias_name ? 'v' : 'n');
            const auto expected = alias_name ? aliased + "=" + independent : independent + "=" + aliased;
            std::string output = aliased;
            output.resize(expected.size());
            const std::string_view borrowed(output.data(), aliased.size());

            (void)ruvia::write_cookie_request_pair(output, alias_name ? borrowed : independent, alias_name ? independent : borrowed);

            EXPECT_EQ(output, expected);
        }
    }
}

TEST(Ruvia, cookie_plan_serialization_emits_fields_without_attributes) {
    const ruvia::cookie_options options{.path_ = ""};
    struct value_case final {
        std::string_view value_;
        std::string_view wire_;
    };
    constexpr value_case cases[]{{"value", "sid=value"}, {"", "sid="}, {"\"\"", "sid=\"\""}, {"\"abc==\"", "sid=\"abc==\""}};
    for (const auto& entry : cases) {
        const ruvia::set_cookie_plan plan("sid", entry.value_, options);
        std::string wire(plan.size(), '\0');
        (void)plan.write(wire);
        EXPECT_EQ(wire, entry.wire_);
        const auto parsed_value = ruvia::parse_set_cookie(wire);
        ASSERT_TRUE(parsed_value.has_value());
        EXPECT_EQ(parsed_value->name(), "sid");
        EXPECT_EQ(parsed_value->value(), entry.value_);
        EXPECT_TRUE(parsed_value->name().data() == wire.data());
        EXPECT_TRUE(parsed_value->path().empty());
        EXPECT_TRUE(parsed_value->domain().empty());
    }
}

TEST(Ruvia, cookie_plan_serialization_formats_exact_max_age_widths_and_prefixed_fields) {
    constexpr std::int64_t ages[]{9, 10, ruvia::max_cookie_age_seconds};
    for (const auto age : ages) {
        const ruvia::cookie_options options{.path_ = "/", .max_age_ = std::chrono::seconds{age}, .prefix_ = ruvia::cookie_prefix::host, .secure_ = ruvia::cookie_attribute_policy::emit};
        const ruvia::set_cookie_plan plan("sid", "value", options);
        std::string wire(plan.size(), '\0');
        (void)plan.write(wire);
        EXPECT_EQ(wire, std::string("__Host-sid=value; Path=/; Max-Age=") + std::to_string(age).c_str() + "; Secure");
        const auto parsed_value = ruvia::parse_set_cookie(wire);
        EXPECT_TRUE(parsed_value.has_value());
        if (parsed_value) {
            EXPECT_EQ(parsed_value->name(), "__Host-sid");
            EXPECT_EQ(parsed_value->path(), "/");
            EXPECT_EQ(parsed_value->max_age_seconds(), age);
            EXPECT_TRUE(parsed_value->domain().empty());
            EXPECT_TRUE(parsed_value->name().data() == wire.data());
            EXPECT_TRUE(parsed_value->path().data() == wire.data() + wire.find('/'));
        }
    }
}

TEST(Ruvia, cookie_plan_serialization_writes_zero_max_age_as_deletion_expires) {
    // max-age-av = "Max-Age=" non-zero-digit *DIGIT (RFC 6265 section 4.1.1).
    const ruvia::cookie_options options{.path_ = "/", .expires_ = std::chrono::system_clock::time_point{std::chrono::hours{24 * 365 * 40}}, .max_age_ = std::chrono::seconds{0}};
    const ruvia::set_cookie_plan plan("sid", "", options);
    std::string wire(plan.size(), '\0');
    (void)plan.write(wire);
    EXPECT_EQ(wire, "sid=; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT");
}

TEST(Ruvia, response_cookie_plan_replaces_default_paths_without_merging_explicit_paths) {
    const ruvia::cookie_options relative{.path_ = "Account", .domain_ = "MiXeD.Example"};
    const ruvia::cookie_options omitted{.path_ = "", .domain_ = "mixed.example"};
    const ruvia::cookie_options explicit_upper{.path_ = "/Account", .domain_ = "mixed.example"};
    const ruvia::cookie_options explicit_lower{.path_ = "/account", .domain_ = "mixed.example"};

    ruvia::http_response response;
    response.set_cookie(ruvia::set_cookie_plan("sid", "first", relative));
    response.set_cookie(ruvia::set_cookie_plan("sid", "\"second==\"", relative));
    ASSERT_EQ(response.headers().size(), 1U);
    EXPECT_EQ(response.header("Set-Cookie"), "sid=\"second==\"; Path=Account; Domain=MiXeD.Example");

    response.set_cookie(ruvia::set_cookie_plan("sid", "upper", explicit_upper));
    response.set_cookie(ruvia::set_cookie_plan("sid", "lower", explicit_lower));
    response.set_cookie(ruvia::set_cookie_plan("sid", "", omitted));
    ASSERT_EQ(response.headers().size(), 3U);
    for (const std::string_view expected : {"sid=; Domain=mixed.example", "sid=upper; Path=/Account; Domain=mixed.example", "sid=lower; Path=/account; Domain=mixed.example"}) {
        EXPECT_TRUE(std::ranges::any_of(response.headers(), [expected](const auto& field) {
            return field.value() == expected;
        })) << expected;
    }
}

TEST(RuviaHttpPublicApi, cookie_jar_rejects_invalid_fixed_origins) {
    using ruvia::http_cookie_jar;
    using ruvia::http_scheme;

    EXPECT_THROW((http_cookie_jar(static_cast<http_scheme>(2), "example.test")), std::invalid_argument);
    EXPECT_THROW((http_cookie_jar(http_scheme::http, "")), std::invalid_argument);
    EXPECT_THROW((http_cookie_jar(http_scheme::http, "example.test:443")), std::invalid_argument);
    EXPECT_THROW((http_cookie_jar(http_scheme::https, std::string{"[not-an-ip]"})), std::invalid_argument);
    EXPECT_THROW((http_cookie_jar(http_scheme::https, std::string_view("example.test\0", 13))), std::invalid_argument);
}

TEST(RuviaHttpPublicApi, cookie_jar_distinguishes_ip_literals_from_dns_names) {
    const auto now = std::chrono::system_clock::time_point{};
    ruvia::http_cookie_jar future(ruvia::http_scheme::https, "[v1.example.test]");
    EXPECT_FALSE(future.apply_set_cookie("/", "sid=domain; Domain=example.test", now));
    EXPECT_TRUE(future.apply_set_cookie("/", "sid=host-only; Secure", now));
    EXPECT_EQ(future.format_cookie_header("/", true, now), "sid=host-only");

    for (std::string_view host : {"[::1]", "::1"}) {
        ruvia::http_cookie_jar ipv6(ruvia::http_scheme::https, host);
        EXPECT_TRUE(ipv6.apply_set_cookie("/", "sid=v6; Secure", now));
        EXPECT_EQ(ipv6.format_cookie_header("/", true, now), "sid=v6");
    }
}

TEST(RuviaHttpPublicApi, cookie_jar_matches_and_replaces_equivalent_ipv6_domains) {
    const auto now = std::chrono::system_clock::time_point{};
    const auto origin = ruvia::http_origin_view::https({.host_ = "[::ffff:192.0.2.1]"});
    ruvia::http_cookie_jar jar(origin);
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=first; Secure", now));
    EXPECT_TRUE(jar.apply_set_cookie("/", "sid=second; Domain=0:0:0:0:0:FFFF:C000:0201; Secure", now));
    EXPECT_EQ(jar.format_cookie_header("/", true, now), "sid=second");
    EXPECT_EQ(jar.storage_bytes(), std::string_view("sidsecond/0:0:0:0:0:FFFF:C000:0201").size());
    EXPECT_FALSE(jar.apply_set_cookie("/", "sid=wrong; Domain=[::ffff:192.0.2.2]; Secure", now));
    EXPECT_FALSE(jar.apply_set_cookie("/", "sid=wrong; Domain=0.2.1; Secure", now));
    EXPECT_TRUE(jar.apply_set_cookie("/", "sid=; Domain=[::FFFF:C000:201]; Max-Age=0; Secure", now));
    EXPECT_TRUE(jar.format_cookie_header("/", true, now).empty());
}

TEST(RuviaHttpPublicApi, cookie_jar_charges_the_accepted_domain_spelling_on_replacement) {
    const auto now = std::chrono::system_clock::time_point{};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "sub.example.test", {.max_cookie_bytes_ = 19});
    ASSERT_TRUE(jar.apply_set_cookie("/", "id=a", now));
    EXPECT_FALSE(jar.apply_set_cookie("/", "id=b; Domain=sub.example.test", now));
    EXPECT_EQ(jar.format_cookie_header("/", true, now), "id=a");
    ASSERT_TRUE(jar.apply_set_cookie("/", "id=; Domain=.SUB.EXAMPLE.TEST", now));
    EXPECT_EQ(jar.storage_bytes(), 19U);
    EXPECT_FALSE(jar.apply_set_cookie("/", "id=c; Domain=example.test", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "id=d", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "id=; Domain=example.test", now));
    EXPECT_EQ(jar.format_cookie_header("/", true, now), "id=d; id=");
    EXPECT_EQ(jar.storage_bytes(), 19U);
}

TEST(RuviaHttpPublicApi, cookie_jar_scopes_prefixes_and_deletes_by_max_age) {
    const auto now = std::chrono::system_clock::now();
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "sub.example.com", {.max_cookies_ = 8, .max_cookie_bytes_ = 1024});
    jar.set_cookie("static", "1");
    EXPECT_TRUE(jar.apply_set_cookie("/app/login", "sid=abc; Path=/app; Secure; HttpOnly", now));
    EXPECT_TRUE(jar.apply_set_cookie("/app/login", "__Host-token=xyz; Path=/; Secure", now));
    // __Host- with Domain must be rejected.
    EXPECT_FALSE(jar.apply_set_cookie("/app/login", "__Host-bad=1; Domain=example.com; Path=/; Secure", now));
    EXPECT_EQ(jar.format_cookie_header("/app/dashboard", true, now), "sid=abc; static=1; __Host-token=xyz");
    EXPECT_EQ(jar.format_cookie_header("/other", true, now), "static=1; __Host-token=xyz");
    // Max-Age=0 deletes the stored cookie.
    EXPECT_TRUE(jar.apply_set_cookie("/app/logout", "sid=deleted; Path=/app; Max-Age=0", now));
    EXPECT_EQ(jar.format_cookie_header("/app/dashboard", true, now), "static=1; __Host-token=xyz");
}

TEST(RuviaHttpPublicApi, cookie_jar_preserves_configured_values_that_share_the_name_storage) {
    const auto now = std::chrono::system_clock::from_time_t(1'700'000'000);
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    std::string theme_name = "dark-theme";
    const auto theme = std::string_view(theme_name).substr(0, 4);
    jar.set_cookie(std::move(theme_name), theme);
    std::string locale = "locale";
    jar.set_cookie(std::move(locale), std::move(locale));

    EXPECT_EQ(jar.format_cookie_header("/shop/checkout", false, now), "dark-theme=dark; locale=locale");
}

TEST(RuviaHttpPublicApi, cookie_jar_replaces_a_configured_value_borrowed_from_the_evicted_cookie) {
    const auto now = std::chrono::system_clock::time_point{};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test", {.max_cookie_bytes_ = 11});
    ASSERT_TRUE(jar.apply_set_cookie("/", "r=borrow", now));
    jar.set_cookie("c", "x");
    std::string_view borrowed;
    jar.visit_matching_cookies("/", true, now, [&borrowed](std::string_view name, std::string_view value) {
        if (name == "r") {
            borrowed = value;
        }
    });
    ASSERT_EQ(borrowed, "borrow");
    jar.set_cookie("c", borrowed);
    EXPECT_EQ(jar.format_cookie_header("/", true, now), "c=borrow");
    EXPECT_EQ(jar.storage_bytes(), 8U);
}

TEST(RuviaHttpPublicApi, cookie_jar_evicts_by_receipt_across_paths_without_reordering_survivors) {
    using namespace std::chrono;
    const auto start = system_clock::time_point{};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test", {.max_cookie_bytes_ = 24});
    ASSERT_TRUE(jar.apply_set_cookie("/", "a=1; Path=/p; Max-Age=5", start + seconds{2}));
    ASSERT_TRUE(jar.apply_set_cookie("/", "b=2", start));
    ASSERT_TRUE(jar.apply_set_cookie("/", "c=3; Path=/p/", start + seconds{1}));
    jar.set_cookie("z", "x");
    ASSERT_TRUE(jar.apply_set_cookie("/", "d=4", start + seconds{3}));

    // Eight bytes must be retired: the oldest root cookie and the next
    // receipt on /p/, not the first two entries in path order.
    jar.set_cookie("z", "123456789012345");
    EXPECT_EQ(jar.storage_bytes(), 24U);
    EXPECT_EQ(jar.format_cookie_header("/p/file", true, start + seconds{3}), "a=1; z=123456789012345; d=4");
    EXPECT_EQ(jar.format_cookie_header("/p/file", true, start + seconds{7}), "z=123456789012345; d=4");
}

TEST(RuviaHttpPublicApi, cookie_jar_evicts_equal_time_receipts_by_field_order_not_path_length) {
    const auto now = std::chrono::system_clock::time_point{};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test", {.max_cookies_ = 3});
    const std::array fields{
        ruvia::http_header_view("Set-Cookie", "a=1"),
        ruvia::http_header_view("Set-Cookie", "b=2; Path=/shop"),
        ruvia::http_header_view("Set-Cookie", "c=3; Path=/shop/item"),
        ruvia::http_header_view("Set-Cookie", "a=updated"),
    };
    jar.apply_response_cookies("/", fields, now);
    jar.set_cookie("fixed", "1");
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, now), "c=3; b=2; fixed=1");
    jar.set_cookie("other", "2");
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, now), "c=3; fixed=1; other=2");
}

TEST(RuviaHttpPublicApi, cookie_jar_preserves_borrowed_field_and_target_during_expiry) {
    using namespace std::chrono;
    const auto now = system_clock::time_point{};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "field=id=fresh; Max-Age=1", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "target=/shop/item; Max-Age=1", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "keep=x", now));
    std::string_view field;
    std::string_view target;
    jar.visit_matching_cookies("/", true, now, [&](std::string_view name, std::string_view value) {
        if (name == "field") {
            field = value;
        } else if (name == "target") {
            target = value;
        }
    });
    ASSERT_TRUE(jar.apply_set_cookie(target, field, now + seconds{1}));
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, now + seconds{1}), "id=fresh; keep=x");
    EXPECT_EQ(jar.format_cookie_header("/", true, now + seconds{1}), "keep=x");
}

TEST(RuviaHttpPublicApi, cookie_jar_matches_the_borrowed_request_path_before_expiry_compacts_it) {
    using namespace std::chrono;
    const auto now = system_clock::time_point{};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "target=/shop/item; Max-Age=1", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "keep=/news/item", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "id=x; Path=/shop", now));
    std::string_view target;
    jar.visit_matching_cookies("/", true, now, [&target](std::string_view name, std::string_view value) {
        if (name == "target") {
            target = value;
        }
    });
    EXPECT_EQ(jar.format_cookie_header(target, true, now + seconds{1}), "id=x; keep=/news/item");
}

TEST(RuviaHttpPublicApi, cookie_jar_preserves_borrowed_batch_fields_and_default_path) {
    const auto now = std::chrono::system_clock::time_point{};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "target=/shop/item", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "key=Set-Cookie", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "field=next=value", now));
    std::string_view target;
    std::string_view key;
    std::string_view field;
    jar.visit_matching_cookies("/", true, now, [&](std::string_view name, std::string_view value) {
        if (name == "target") {
            target = value;
        } else if (name == "key") {
            key = value;
        } else {
            field = value;
        }
    });
    const std::array fields{
        ruvia::http_header_view("Set-Cookie", "target=/news/item; Path=/"),
        ruvia::http_header_view("Set-Cookie", "key=overwritten; Path=/"),
        ruvia::http_header_view("Set-Cookie", "field=replaced; Path=/"),
        ruvia::http_header_view(key, "other=1"),
        ruvia::http_header_view("Set-Cookie", field),
    };
    jar.apply_response_cookies(target, fields, now);
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, now), "other=1; next=value; target=/news/item; key=overwritten; field=replaced");
    EXPECT_EQ(jar.format_cookie_header("/news/item", true, now), "target=/news/item; key=overwritten; field=replaced");
}

TEST(RuviaHttpPublicApi, cookie_pair_visitor_skips_empty_runs_and_stops_at_the_first_rejected_pair) {
    constexpr std::string_view field = ";;;ignored;;\t sid = v=1\t;;; = ;;;sid=last";
    std::size_t visited = 0;
    ruvia::http_visit_cookie_pairs(field, [&](std::string_view name, std::string_view value) {
        if (visited == 0) {
            EXPECT_EQ(name, "sid");
            EXPECT_EQ(value, "v=1");
        } else {
            EXPECT_TRUE(name.empty());
            EXPECT_TRUE(value.empty());
        }
        return ++visited < 2;
    });
    EXPECT_EQ(visited, 2U);
}

TEST(RuviaHttpPublicApi, cookie_round_trip_preserves_quotes_delimiters_and_name_case) {
    const auto now = std::chrono::sys_days{std::chrono::year{2024} / 1 / 1};
    const ruvia::cookie_options options{.path_ = "/account"};
    ruvia::http_response response;
    response.set_cookie(ruvia::set_cookie_plan("ID", R"("=Ab%2F==")", options));
    response.set_cookie(ruvia::set_cookie_plan("empty", "", options));
    response.set_cookie(ruvia::set_cookie_plan("id", R"("")", options));

    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    jar.apply_response_cookies("/account/checkout", response, now);
    const auto cookie_header = jar.format_cookie_header("/account/receipt", true, now);
    EXPECT_EQ(cookie_header, R"(ID="=Ab%2F=="; empty=; id="")");

    const ruvia::http_header_view headers[]{{"Cookie", cookie_header}};
    const auto request = ruvia::make_http_request("GET", "/account/receipt", headers, {}).value();
    EXPECT_EQ(request.cookie("ID"), R"("=Ab%2F==")");
    EXPECT_EQ(request.cookie("empty"), std::string_view{});
    EXPECT_EQ(request.cookie("id"), R"("")");
    EXPECT_FALSE(request.cookie("Id").has_value());
}

TEST(RuviaHttpPublicApi, cookie_wire_round_trip_preserves_empty_and_quoted_values_by_path) {
    const auto now = std::chrono::sys_days{std::chrono::year{2024} / 1 / 1};
    constexpr std::string_view response_target = "/shop/checkout";
    const ruvia::cookie_options root{.path_ = "/"};
    const ruvia::cookie_options shop{.path_ = "/shop"};
    const ruvia::cookie_options cart{.path_ = "/shop/cart"};
    ruvia::http_response response;
    response.set_cookie(ruvia::set_cookie_plan("theme", R"("")", root));
    response.set_cookie(ruvia::set_cookie_plan("theme", "light", shop));
    response.set_cookie(ruvia::set_cookie_plan("layout", "grid", shop));
    response.set_cookie(ruvia::set_cookie_plan("theme", R"("blue==")", cart));
    response.set_cookie(ruvia::set_cookie_plan("theme", "", shop));

    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    const auto connection = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    const auto head_plan = ruvia::plan_http1_buffered_response_head(write_plan, connection);
    ruvia::http_response_head_buffer wire;
    const auto written = ruvia::append_http1_response_head(response, wire, head_plan);
    ASSERT_TRUE(written.has_value());

    std::array<char, 256> request_buffer;
    auto prepared = ruvia::prepare_http1_client_request(ruvia::http_origin_view::http({.host_ = "shop.example.test"}), {.target_ = response_target}, request_buffer);
    auto* request = std::get_if<ruvia::prepared_http1_client_request>(&prepared);
    ASSERT_NE(request, nullptr);
    ruvia::http1_client_response_parser parser(std::move(*request).take_exchange_state());
    const auto parsed = parser.parse(wire.view());
    const auto* received = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(received, nullptr);

    constexpr std::array<std::string_view, 4> expected_fields{R"(theme=""; Path=/)", "theme=; Path=/shop", "layout=grid; Path=/shop", R"(theme="blue=="; Path=/shop/cart)"};
    std::size_t field_index = 0;
    for (const auto& field : received->head().headers()) {
        if (!ruvia::http_ascii_equals_ignore_case(field.name(), "Set-Cookie")) {
            continue;
        }
        ASSERT_LT(field_index, expected_fields.size());
        EXPECT_EQ(field.value(), expected_fields[field_index++]);
    }
    EXPECT_EQ(field_index, expected_fields.size());

    ruvia::http_cookie_jar jar(ruvia::http_scheme::http, "shop.example.test");
    jar.apply_response_cookies(response_target, received->head(), now);
    EXPECT_EQ(jar.format_cookie_header("/shop/cart/item", true, now), R"(theme="blue=="; theme=; layout=grid; theme="")");
    EXPECT_EQ(jar.format_cookie_header("/shop/receipt", true, now), R"(theme=; layout=grid; theme="")");
    EXPECT_EQ(jar.format_cookie_header("/home", true, now), R"(theme="")");
}

TEST(RuviaHttpPublicApi, cookie_preference_round_trip_keeps_leap_day_expiry_separate_from_deletion) {
    using namespace std::chrono;
    const auto expiry = sys_days{year{2024} / February / 29} + hours{23} + minutes{59} + seconds{58};
    const auto received = expiry - seconds{2};
    const ruvia::cookie_options until_leap_day{.expires_ = expiry};
    const ruvia::cookie_options delete_now{.expires_ = expiry, .max_age_ = seconds{0}};

    ruvia::http_cookie_jar jar(ruvia::http_scheme::http, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "layout=grid; Path=/", received - seconds{1}));

    ruvia::http_response response;
    response.set_cookie(ruvia::set_cookie_plan("theme", "dark", until_leap_day));
    response.set_cookie(ruvia::set_cookie_plan("layout", "", delete_now));
    ASSERT_EQ(response.headers().size(), 2U);
    for (const std::string_view expected : {"theme=dark; Path=/; Expires=Thu, 29 Feb 2024 23:59:58 GMT", "layout=; Path=/; Expires=Thu, 01 Jan 1970 00:00:00 GMT"}) {
        EXPECT_TRUE(std::ranges::any_of(response.headers(), [expected](const auto& field) {
            return field.value() == expected;
        })) << expected;
    }

    jar.apply_response_cookies("/", response, received);
    EXPECT_EQ(jar.format_cookie_header("/", true, received), "theme=dark");
    EXPECT_EQ(jar.format_cookie_header("/", true, expiry - milliseconds{1}), "theme=dark");
    EXPECT_TRUE(jar.format_cookie_header("/", true, expiry).empty());
}

TEST(RuviaHttpPublicApi, cookie_preference_round_trip_uses_positive_max_age_over_past_expires) {
    using namespace std::chrono;
    const auto past = sys_days{year{2024} / January / 1} - seconds{1};
    const auto received_at = past + milliseconds{1250};
    constexpr auto max_age = seconds{2};
    const auto deadline = received_at + max_age;
    constexpr std::string_view target = "/preferences";

    ruvia::http_response response;
    const ruvia::cookie_options options{.expires_ = past, .max_age_ = max_age};
    response.set_cookie(ruvia::set_cookie_plan("theme", "dark", options));
    const auto write_plan = ruvia::plan_buffered_http_response_write(ruvia::http_known_method::get, response);
    const auto connection = ruvia::plan_http1_request_connection(ruvia::http_protocol_version::http11, {.close_ = false, .keep_alive_ = false});
    const auto head_plan = ruvia::plan_http1_buffered_response_head(write_plan, connection);
    ruvia::http_response_head_buffer wire;
    const auto written = ruvia::append_http1_response_head(response, wire, head_plan);
    ASSERT_TRUE(written.has_value());

    std::array<char, 256> request_buffer;
    auto prepared = ruvia::prepare_http1_client_request(ruvia::http_origin_view::http({.host_ = "shop.example.test"}), {.target_ = target}, request_buffer);
    auto* request = std::get_if<ruvia::prepared_http1_client_request>(&prepared);
    ASSERT_NE(request, nullptr);
    ruvia::http1_client_response_parser parser(std::move(*request).take_exchange_state());
    const auto parsed = parser.parse(wire.view());
    const auto* received = parsed.get_if<ruvia::http1_parsed_client_response_head>();
    ASSERT_NE(received, nullptr);
    EXPECT_TRUE(std::ranges::any_of(received->head().headers(), [](const auto& field) {
        if (!ruvia::http_ascii_equals_ignore_case(field.name(), "Set-Cookie")) {
            return false;
        }
        const auto value = field.value();
        return value.find("; Max-Age=2") != std::string_view::npos && value.find("; Expires=Sun, 31 Dec 2023 23:59:59 GMT") != std::string_view::npos;
    }));

    ruvia::http_cookie_jar jar(ruvia::http_scheme::http, "shop.example.test");
    jar.apply_response_cookies(target, received->head(), received_at);
    EXPECT_EQ(jar.format_cookie_header(target, true, received_at), "theme=dark");
    EXPECT_EQ(jar.format_cookie_header(target, true, deadline - milliseconds{1}), "theme=dark");
    EXPECT_TRUE(jar.format_cookie_header(target, true, deadline).empty());
}

TEST(Ruvia, set_cookie_parser_handles_deterministic_arbitrary_bytes) {
    std::uint64_t state_value = 0x5345'5443'4F4F'4B49ULL;
    const auto next_value = [&state_value]() {
        state_value ^= state_value << 7U;
        state_value ^= state_value >> 9U;
        return state_value;
    };
    const auto verify_borrowed_fields = [&](std::string_view input, const ruvia::http_set_cookie_view& parsed_value) {
        const auto is_borrowed_input_text = [input](std::string_view value) {
            return value.empty() || input.find(value) != std::string_view::npos;
        };
        EXPECT_TRUE(is_borrowed_input_text(parsed_value.name()));
        EXPECT_TRUE(is_borrowed_input_text(parsed_value.value()));
        EXPECT_TRUE(is_borrowed_input_text(parsed_value.path()));
        EXPECT_TRUE(is_borrowed_input_text(parsed_value.domain()));
        EXPECT_TRUE(!parsed_value.has(static_cast<ruvia::http_set_cookie_attribute>(0)));
        EXPECT_TRUE(!parsed_value.has(static_cast<ruvia::http_set_cookie_attribute>(static_cast<std::uint8_t>(ruvia::http_set_cookie_attribute::secure) | static_cast<std::uint8_t>(ruvia::http_set_cookie_attribute::partitioned))));
    };
    constexpr std::string_view cookie_octets = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!#$%&'*+-.^_`|~";

    for (std::size_t sample = 0; sample < 4096; ++sample) {
        std::string input(static_cast<std::size_t>(next_value() % 1025U), '\0');
        for (auto& byte : input) {
            byte = static_cast<char>(next_value());
        }

        const auto parsed_value = ruvia::parse_set_cookie(input);
        if (parsed_value.has_value()) {
            verify_borrowed_fields(input, *parsed_value);
        }

        std::string accepted_input("sid=");
        for (std::size_t index = 0; index < next_value() % 129U; ++index) {
            accepted_input.push_back(cookie_octets[next_value() % cookie_octets.size()]);
        }
        accepted_input.append("; Path=/api; Domain=.example.test; Secure; SameSite=None");
        const auto accepted = ruvia::parse_set_cookie(accepted_input);
        EXPECT_TRUE(accepted.has_value());
        if (accepted.has_value()) {
            verify_borrowed_fields(accepted_input, *accepted);
        }
    }
}

TEST(Ruvia, set_cookie_parser_exposes_client_storage_fields) {
    const auto parsed_value = ruvia::parse_set_cookie("sid=abc; pAtH=/Api/%2f; dOmAiN=.MiXeD.Example; mAx-aGe=120; eXpIrEs=Thu, 29 fEb 2024 12:00:03 GMT; sEcUrE; hTtPoNlY");
    ASSERT_TRUE(parsed_value.has_value());
    EXPECT_TRUE(parsed_value->name() == "sid");
    EXPECT_TRUE(parsed_value->value() == "abc");
    EXPECT_EQ(parsed_value->path(), "/Api/%2f");
    EXPECT_EQ(parsed_value->domain(), "MiXeD.Example");
    EXPECT_EQ(parsed_value->max_age_seconds(), 120);
    EXPECT_EQ(parsed_value->expires(), std::time_t{1'709'208'003});
    EXPECT_TRUE(parsed_value->has(ruvia::http_set_cookie_attribute::secure));
    EXPECT_TRUE(parsed_value->has(ruvia::http_set_cookie_attribute::http_only));
    EXPECT_TRUE(parsed_value->http_only());
    EXPECT_TRUE(!parsed_value->same_site().has_value());
    EXPECT_TRUE(!parsed_value->same_site_none());
    EXPECT_TRUE(!parsed_value->has(static_cast<ruvia::http_set_cookie_attribute>(static_cast<std::uint8_t>(ruvia::http_set_cookie_attribute::secure) | static_cast<std::uint8_t>(ruvia::http_set_cookie_attribute::partitioned))));
}

TEST(Ruvia, set_cookie_parser_accepts_user_agent_cookie_pair_grammar) {
    const auto spaced_name = ruvia::parse_set_cookie("bad name=value");
    EXPECT_TRUE(spaced_name.has_value());
    if (!spaced_name) {
        return;
    }
    EXPECT_TRUE(spaced_name->name() == "bad name");

    const auto spaced_value = ruvia::parse_set_cookie("name=bad value");
    EXPECT_TRUE(spaced_value.has_value());
    if (!spaced_value) {
        return;
    }
    EXPECT_TRUE(spaced_value->value() == "bad value");
}

TEST(Ruvia, set_cookie_parser_preserves_equals_inside_values) {
    constexpr std::string_view input = " \tsid = part=one \t;; Path = /v=a ; Secure;";
    const auto parsed = ruvia::parse_set_cookie(input);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->name(), "sid");
    EXPECT_EQ(parsed->value(), "part=one");
    EXPECT_EQ(parsed->path(), "/v=a");
    EXPECT_TRUE(parsed->has(ruvia::http_set_cookie_attribute::secure));
    EXPECT_FALSE(ruvia::parse_set_cookie("sid=value; Unknown=x\x7f").has_value());
}

TEST(Ruvia, set_cookie_parser_ignores_nameless_cookies) {
    // RFC 6265 section 5.2 steps 2 and 5.
    EXPECT_TRUE(!ruvia::parse_set_cookie("sid; Path=/").has_value());
    EXPECT_TRUE(!ruvia::parse_set_cookie("=value").has_value());
    EXPECT_TRUE(!ruvia::parse_set_cookie(" =value").has_value());
}

TEST(Ruvia, set_cookie_parser_rejects_invalid_received_cookie) {
    EXPECT_TRUE(!ruvia::parse_set_cookie("=").has_value());
    EXPECT_TRUE(!ruvia::parse_set_cookie("name=bad\x01value").has_value());

    std::string oversized(4097, 'v');
    EXPECT_TRUE(!ruvia::parse_set_cookie(oversized).has_value());
}

TEST(Ruvia, set_cookie_parser_follows_user_agent_domain_and_path_algorithm) {
    // RFC 6265 section 5.2.3: "Domain=." leaves an empty cookie-domain (host-only);
    // an empty Domain value is ignored rather than overriding an earlier one.
    const auto dot = ruvia::parse_set_cookie("a=b; Domain=.");
    EXPECT_TRUE(dot.has_value() && dot->domain().empty());
    const auto later_empty = ruvia::parse_set_cookie("a=b; Domain=example.com; Domain=");
    EXPECT_TRUE(later_empty.has_value() && later_empty->domain() == "example.com");
    const auto later_dot = ruvia::parse_set_cookie("a=b; Domain=example.com; Domain=.");
    EXPECT_TRUE(later_dot.has_value() && later_dot->domain().empty());
    const auto underscore = ruvia::parse_set_cookie("a=b; Domain=my_host.example");
    EXPECT_TRUE(underscore.has_value() && underscore->domain() == "my_host.example");

    // Section 5.2.4: Path never rejects the cookie.
    const auto tab = ruvia::parse_set_cookie("a=b; Path=/a\tb");
    EXPECT_TRUE(tab.has_value() && tab->path() == "/a\tb");
    const auto utf8 = ruvia::parse_set_cookie("a=b; Path=/caf\xc3\xa9");
    EXPECT_TRUE(utf8.has_value() && utf8->path() == "/caf\xc3\xa9");
    const auto relative = ruvia::parse_set_cookie("a=b; Path=/api; Path=relative");
    EXPECT_TRUE(relative.has_value() && relative->path().empty());
}

TEST(Ruvia, set_cookie_parser_ignores_oversized_attribute_value) {
    std::string value = "sid=abc; Path=";
    value.append(1025, 'p');
    const auto parsed_value = ruvia::parse_set_cookie(value);
    EXPECT_TRUE(parsed_value.has_value());
    if (!parsed_value) {
        return;
    }
    EXPECT_TRUE(parsed_value->path().empty());
}

TEST(Ruvia, set_cookie_parser_tracks_storage_security_attributes) {
    const auto parsed_value = ruvia::parse_set_cookie("sid=abc; Path=/rel; SameSite=None");
    EXPECT_TRUE(parsed_value.has_value());
    if (!parsed_value) {
        return;
    }
    EXPECT_TRUE(parsed_value->path() == "/rel");
    EXPECT_TRUE(parsed_value->same_site_none());

    const auto overridden = ruvia::parse_set_cookie("sid=abc; SameSite=None; SameSite=Lax");
    EXPECT_TRUE(overridden.has_value());
    if (!overridden) {
        return;
    }
    EXPECT_TRUE(parsed_value->same_site_none());
    EXPECT_TRUE(parsed_value->same_site() == ruvia::cookie_same_site::none);
    EXPECT_TRUE(!overridden->same_site_none());
    EXPECT_TRUE(overridden->same_site() == ruvia::cookie_same_site::lax);
    const auto strict = ruvia::parse_set_cookie("sid=abc; samesite=STRICT");
    EXPECT_TRUE(strict.has_value() && strict->same_site() == ruvia::cookie_same_site::strict);
    const auto unknown_same_site = ruvia::parse_set_cookie("sid=abc; SameSite=Strict; SameSite=Unknown");
    EXPECT_TRUE(unknown_same_site.has_value() && !unknown_same_site->same_site().has_value() && !unknown_same_site->same_site_none());
}

TEST(Ruvia, set_cookie_parser_saturates_max_age_overflow) {
    const auto positive = ruvia::parse_set_cookie("sid=abc; Max-Age=999999999999999999999999999999999999");
    EXPECT_TRUE(positive.has_value());
    EXPECT_TRUE(positive->max_age_seconds() == std::chrono::duration_cast<std::chrono::seconds>(std::chrono::days(400)).count());

    const auto negative = ruvia::parse_set_cookie("sid=abc; Max-Age=-999999999999999999999999999999999999");
    EXPECT_TRUE(negative.has_value());
    EXPECT_TRUE(negative->max_age_seconds() == std::numeric_limits<std::int64_t>::min());

    const auto exact = ruvia::parse_set_cookie("sid=abc; Max-Age=-9223372036854775808");
    ASSERT_TRUE(exact);
    EXPECT_EQ(exact->max_age_seconds(), (std::numeric_limits<std::int64_t>::min)());
    const auto above = ruvia::parse_set_cookie("sid=abc; Max-Age=-9223372036854775807");
    ASSERT_TRUE(above);
    EXPECT_EQ(above->max_age_seconds(), -(std::numeric_limits<std::int64_t>::max)());
}

TEST(Ruvia, set_cookie_parser_ignores_overflowing_max_age_with_trailing_bytes) {
    const auto parsed_value = ruvia::parse_set_cookie("sid=abc; Max-Age=60; Max-Age=999999999999999999999999suffix; Path=/api");
    ASSERT_TRUE(parsed_value.has_value());
    EXPECT_EQ(parsed_value->max_age_seconds(), 60);
    EXPECT_EQ(parsed_value->path(), "/api");
}

TEST(Ruvia, set_cookie_parser_accepts_mixed_case_months_and_uses_fixed_two_digit_year_pivot) {
    using namespace std::chrono;
    struct date_case final {
        std::string_view header_;
        sys_seconds expires_;
    };
    constexpr date_case cases[]{
        {"sid=abc; Expires=Wed, 09-jUn-2021 10:18:14 GMT", sys_days{year{2021} / June / 9} + hours{10} + minutes{18} + seconds{14}},
        {"sid=abc; Expires=Wednesday, 01-MaY-69 00:00:00 GMT", sys_days{year{2069} / May / 1}},
        {"sid=abc; Expires=Thursday, 01-JAN-70 00:00:00 GMT", sys_days{year{1970} / January / 1}},
    };
    for (const auto& entry : cases) {
        SCOPED_TRACE(entry.header_);
        const auto parsed = ruvia::parse_set_cookie(entry.header_);
        ASSERT_TRUE(parsed);
        EXPECT_EQ(parsed->expires(), entry.expires_.time_since_epoch().count());
    }
}

TEST(Ruvia, set_cookie_parser_accepts_date_token_suffixes) {
    const auto expected = std::chrono::system_clock::to_time_t(std::chrono::sys_days{std::chrono::year{2021} / 6 / 9} + std::chrono::hours{10} + std::chrono::minutes{18} + std::chrono::seconds{14});
    constexpr std::string_view dates[]{"Wed, 09th Jun 2021 10:18:14 GMT", "Wed, 09 June 2021 10:18:14 GMT", "Wed, 09 jUn123 2021 10:18:14 GMT", "Wed, 09 Jun 2021year123 10:18:14 GMT", "Wed, 09 Jun 2021 10:18:14clock123 GMT", "Wed, 09 Jun 2021 10:18:14:GMT", "10:18:14clock 09th June123 2021year", "2021year June123 09th 10:18:14clock"};
    for (const auto date : dates) {
        const auto input = std::string("sid=abc; Expires=") + std::string(date);
        const auto parsed_value = ruvia::parse_set_cookie(input);
        EXPECT_TRUE(parsed_value.has_value());
        if (parsed_value) {
            EXPECT_TRUE(parsed_value->expires() == expected);
        }
    }

    struct year_case final {
        std::string_view value_;
        int year_;
    };
    constexpr year_case years[]{{"70year", 1970}, {"69year", 2069}, {"00year", 2000}};
    for (const auto& entry : years) {
        const auto input = std::string("sid=abc; Expires=01 January ") + std::string(entry.value_) + " 0:0:0clock";
        const auto parsed_value = ruvia::parse_set_cookie(input);
        EXPECT_TRUE(parsed_value.has_value());
        if (parsed_value) {
            const auto year_start = std::chrono::system_clock::to_time_t(std::chrono::sys_days{std::chrono::year{entry.year_} / 1 / 1});
            EXPECT_TRUE(parsed_value->expires() == year_start);
        }
    }

    EXPECT_TRUE(!ruvia::parse_http_date("Wed, 09th June 2021year 10:18:14clock GMT"));
}

TEST(Ruvia, set_cookie_parser_preserves_date_token_widths_and_calendar_bounds) {
    constexpr std::string_view dates[]{"Wed, 009th Jun 2021 10:18:14clock", "Wed, 09 Jun 02021year 10:18:14clock", "Wed, 09 Jun 1year 10:18:14clock", "Wed, 09 Jun 2021 010:18:14clock", "Wed, 09 Jun 2021 10:018:14clock", "Wed, 09 Jun 2021 10:18:014clock", "Wed, 09 Jun 2021 10x:18:14clock", "Wed, 09 Jun 2021 10:18x:14clock", "Wed, 09 Jux 2021 10:18:14clock", "Wed, 32nd June 2021year 10:18:14clock", "Wed, 29th February 2021year 10:18:14clock", "Wed, 09th June 1600year 10:18:14clock", "Wed, 09th June 2021year 24:18:14clock", "Wed, 09th June 2021year 10:60:14clock", "Wed, 09th June 2021year 10:18:60clock", "32nd 09 June 2021year 10:18:14clock", "09th June 2021year 24:00:00clock 10:18:14clock"};
    for (const auto date : dates) {
        const auto input = std::string("sid=abc; Expires=") + std::string(date);
        const auto parsed_value = ruvia::parse_set_cookie(input);
        EXPECT_TRUE(parsed_value.has_value());
        if (parsed_value) {
            EXPECT_TRUE(!parsed_value->expires());
        }
    }
}

TEST(Ruvia, cookie_jar_deduplicates_and_expires_by_partitioned_four_tuple) {
    const auto now = std::chrono::system_clock::from_time_t(1'700'000'000);
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test");
    EXPECT_TRUE(jar.apply_set_cookie("/", "sid=part1; Path=/; Secure; Partitioned", now));
    EXPECT_TRUE(jar.apply_set_cookie("/", "sid=unpart1; Path=/; Secure", now));
    EXPECT_EQ(jar.size(), std::size_t{2});

    // Updating the unpartitioned cookie leaves the partitioned entry intact.
    EXPECT_TRUE(jar.apply_set_cookie("/", "sid=unpart2; Path=/; Secure", now));
    EXPECT_EQ(jar.size(), std::size_t{2});
    const auto both = jar.format_cookie_header("/", true, now);
    EXPECT_NE(both.find("sid=part1"), std::string::npos);
    EXPECT_NE(both.find("sid=unpart2"), std::string::npos);

    // Expiring the partitioned cookie removes only the partitioned entry.
    EXPECT_TRUE(jar.apply_set_cookie("/", "sid=; Path=/; Max-Age=0; Secure; Partitioned", now));
    EXPECT_EQ(jar.size(), std::size_t{1});
    EXPECT_EQ(jar.format_cookie_header("/", true, now), "sid=unpart2");
}

TEST(Ruvia, cookie_jar_max_age_is_exact_before_the_epoch) {
    using namespace std::chrono;
    const auto now = system_clock::time_point{} - seconds{2};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=value; Max-Age=1", now));
    EXPECT_EQ(jar.format_cookie_header("/", true, now), "sid=value");
    EXPECT_TRUE(jar.format_cookie_header("/", true, now + seconds{1}).empty());
}

TEST(Ruvia, cookie_jar_max_age_saturates_only_when_the_deadline_does_not_fit) {
    using namespace std::chrono;
    const auto maximum = (system_clock::time_point::max)();
    const auto tick = system_clock::duration{1};
    const auto now = maximum - seconds{1} - tick;
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=value; Max-Age=1", now));
    EXPECT_TRUE(jar.format_cookie_header("/", true, maximum - tick).empty());

    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=value; Max-Age=3", maximum - seconds{2}));
    EXPECT_EQ(jar.format_cookie_header("/", true, maximum - tick), "sid=value");
    EXPECT_TRUE(jar.format_cookie_header("/", true, maximum).empty());
}

TEST(Ruvia, cookie_jar_expires_preserves_subsecond_clock_boundaries) {
    using namespace std::chrono;
    const auto epoch = system_clock::time_point{};
    const auto tick = system_clock::duration{1};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=value; Expires=Thu, 01 Jan 1970 00:00:00 GMT", epoch - tick));
    EXPECT_EQ(jar.format_cookie_header("/", true, epoch - tick), "sid=value");
    EXPECT_TRUE(jar.format_cookie_header("/", true, epoch).empty());

    const auto now = epoch + tick;
    const auto limit = now + seconds{ruvia::max_cookie_age_seconds};
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=value; Expires=Tue, 01 Jan 2030 00:00:00 GMT", now));
    EXPECT_EQ(jar.format_cookie_header("/", true, limit - tick), "sid=value");
    EXPECT_TRUE(jar.format_cookie_header("/", true, limit).empty());
}

TEST(RuviaHttpPublicApi, cookie_jar_does_not_charge_due_cookies_against_batch_capacity) {
    const auto now = (std::chrono::system_clock::time_point::max)();
    for (const std::string_view expiry : {"sid=value; Max-Age=1", "sid=value; Expires=Fri, 31 Dec 9999 23:59:59 GMT"}) {
        SCOPED_TRACE(expiry);
        ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test", {.max_cookies_ = 1});
        const std::array fields{
            ruvia::http_header_view("Set-Cookie", expiry),
            ruvia::http_header_view("Set-Cookie", "theme=light"),
        };
        jar.apply_response_cookies("/", fields, now);
        EXPECT_EQ(jar.format_cookie_header("/", true, now), "theme=light");
    }
}

TEST(RuviaHttpPublicApi, cookie_jar_reuses_capacity_at_the_next_deadline_after_batch_updates) {
    using namespace std::chrono;
    const auto start = sys_days{year{2024} / 1 / 1};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test", {.max_cookies_ = 3});
    ASSERT_TRUE(jar.apply_set_cookie("/", "first=old; Max-Age=2", start));
    ASSERT_TRUE(jar.apply_set_cookie("/", "second=old; Max-Age=4", start));
    ASSERT_TRUE(jar.apply_set_cookie("/", "third=old; Max-Age=6", start));
    const std::array fields{
        ruvia::http_header_view("Set-Cookie", "first=; Max-Age=0"),
        ruvia::http_header_view("Set-Cookie", "second=new; Max-Age=9"),
        ruvia::http_header_view("Set-Cookie", "fourth=keep"),
    };
    jar.apply_response_cookies("/", fields, start + seconds{1});
    EXPECT_FALSE(jar.apply_set_cookie("/", "fifth=keep", start + seconds{5}));
    const std::array next_fields{
        ruvia::http_header_view("Set-Cookie", "invalid-without-equals"),
        ruvia::http_header_view("Set-Cookie", "fifth=keep"),
    };
    jar.apply_response_cookies("/", next_fields, start + seconds{6});
    EXPECT_EQ(jar.format_cookie_header("/", true, start + seconds{6}), "second=new; fourth=keep; fifth=keep");
    EXPECT_EQ(jar.format_cookie_header("/", true, start + seconds{10}), "fourth=keep; fifth=keep");
}

TEST(RuviaHttpPublicApi, cookie_jar_uses_the_path_of_an_absolute_request_target) {
    const auto now = std::chrono::sys_days{std::chrono::year{2024} / 1 / 1};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("https://shop.example.test/cart/checkout?next=/orders/view", "sid=cart; Path=/; Path=relative", now));
    EXPECT_EQ(jar.format_cookie_header("/cart?next=/orders/view", true, now), "sid=cart");
    EXPECT_EQ(jar.format_cookie_header("https://shop.example.test/cart/receipt", true, now), "sid=cart");
    EXPECT_TRUE(jar.format_cookie_header("/cartoon", true, now).empty());
    EXPECT_TRUE(jar.format_cookie_header("/orders/view", true, now).empty());

    const std::array batch{
        ruvia::http_header_view{"Set-Cookie", "mode=explicit; Path=/orders"},
        ruvia::http_header_view{"Set-Cookie", "sid=batch; Path=/; Path=relative"},
        ruvia::http_header_view{"Set-Cookie", "screen=compact"},
    };
    jar.apply_response_cookies("https://shop.example.test/cart/checkout?next=/orders/view", batch, now);
    EXPECT_EQ(jar.format_cookie_header("/cart", true, now), "sid=batch; screen=compact");
    EXPECT_EQ(jar.format_cookie_header("/orders/view", true, now), "mode=explicit");
    EXPECT_TRUE(jar.format_cookie_header("/cartoon", true, now).empty());

    ASSERT_TRUE(jar.apply_set_cookie("https://shop.example.test?next=/cart/checkout", "theme=light", now));
    EXPECT_EQ(jar.format_cookie_header("https://shop.example.test?next=/cart/checkout", true, now), "theme=light");
    EXPECT_EQ(jar.format_cookie_header("/orders/view", true, now), "mode=explicit; theme=light");
}

TEST(RuviaHttpPublicApi, cookie_jar_uses_last_valid_expiry_attributes_regardless_of_case) {
    using namespace std::chrono;
    const auto now = sys_days{year{2024} / 6 / 9} + hours{10} + minutes{18} + seconds{12} + milliseconds{250};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "dated=1; Expires=Sun, 09 Jun 2024 10:18:13 GMT; eXpIrEs=Sunday, 09-jUn-24 10:18:14 GMT; EXPIRES=invalid", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "aged=1; eXPiReS=Thu, 01 Jan 1970 00:00:00 GMT; Max-Age=1; mAx-aGe=3; MAX-AGE=+2", now));

    const auto date_deadline = floor<seconds>(now) + seconds{2};
    const auto age_deadline = now + seconds{3};
    EXPECT_EQ(jar.format_cookie_header("/", true, date_deadline - milliseconds{1}), "dated=1; aged=1");
    EXPECT_EQ(jar.format_cookie_header("/", true, date_deadline), "aged=1");
    EXPECT_EQ(jar.format_cookie_header("/", true, age_deadline - milliseconds{1}), "aged=1");
    EXPECT_TRUE(jar.format_cookie_header("/", true, age_deadline).empty());
}

TEST(RuviaHttpPublicApi, cookie_jar_falls_back_to_cookie_date_when_max_age_is_invalid) {
    using namespace std::chrono;
    const auto deadline = sys_days{year{2024} / June / 9} + hours{10} + minutes{18} + seconds{14};
    const auto now = deadline - milliseconds{1750};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=value; Max-Age=+1; Expires=10:18:14clock [09th]/jUnE/2024year GMT", now));
    EXPECT_EQ(jar.format_cookie_header("/", true, deadline - milliseconds{1}), "sid=value");
    EXPECT_TRUE(jar.format_cookie_header("/", true, deadline).empty());
}

TEST(RuviaHttpPublicApi, cookie_jar_applies_max_age_over_expires_on_update) {
    using namespace std::chrono;
    const auto start = sys_days{year{2024} / January / 1} + milliseconds{250};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=original; Expires=Mon, 01 Jan 2024 00:01:00 GMT", start));
    ASSERT_TRUE(jar.apply_set_cookie("/", "lang=en", start));
    ASSERT_TRUE(jar.apply_set_cookie("/", "theme=light", start));

    const std::array updates{
        ruvia::http_header_view("Set-Cookie", "sid=renewed; Max-Age=002; Expires=Mon, 01 Jan 2024 00:01:00 GMT"),
        ruvia::http_header_view("Set-Cookie", "lang=; Expires=Mon, 01 Jan 2024 00:01:00 GMT; Max-Age=0"),
        ruvia::http_header_view("Set-Cookie", "theme=; Max-Age=-1; Expires=Mon, 01 Jan 2024 00:01:00 GMT"),
    };
    const auto received = start + seconds{3};
    jar.apply_response_cookies("/", updates, received);
    const auto deadline = received + seconds{2};
    EXPECT_EQ(jar.format_cookie_header("/", true, deadline - milliseconds{1}), "sid=renewed");
    EXPECT_TRUE(jar.format_cookie_header("/", true, deadline).empty());
}

TEST(RuviaHttpPublicApi, cookie_jar_replaces_live_and_expired_cookies_with_session_cookies) {
    using namespace std::chrono;
    const auto start = sys_days{year{2024} / January / 1};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=persistent; Expires=Mon, 01 Jan 2024 00:00:02 GMT", start));
    ASSERT_TRUE(jar.apply_set_cookie("/", "lang=en; Expires=Mon, 01 Jan 2024 00:00:04 GMT", start));
    ASSERT_TRUE(jar.apply_set_cookie("/", "theme=light", start + seconds{1}));

    const std::array updates{
        ruvia::http_header_view("Set-Cookie", "sid=session"),
        ruvia::http_header_view("Set-Cookie", "lang=fr; Expires=Fri, 30 Feb 2024 00:00:00 GMT; Max-Age=-"),
    };
    const auto received = start + seconds{2};
    jar.apply_response_cookies("/", updates, received);
    // Only the still-live cookie keeps its creation order after replacement.
    EXPECT_EQ(jar.format_cookie_header("/", true, received), "lang=fr; theme=light; sid=session");
    EXPECT_EQ(jar.format_cookie_header("/", true, start + seconds{4}), "lang=fr; theme=light; sid=session");
}

TEST(RuviaHttpPublicApi, cookie_jar_replaces_expiry_without_resetting_creation_order) {
    using namespace std::chrono;
    const auto now = sys_days{year{2024} / 1 / 1};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=persistent; Max-Age=2", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "theme=light", now + seconds{1}));
    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=session; Domain=shop.example.test", now + seconds{1}));
    EXPECT_EQ(jar.format_cookie_header("/", true, now + seconds{2}), "sid=session; theme=light");

    ASSERT_TRUE(jar.apply_set_cookie("/", "sid=persistent-again; Max-Age=2", now + seconds{2}));
    EXPECT_EQ(jar.format_cookie_header("/", true, now + seconds{3}), "sid=persistent-again; theme=light");
    EXPECT_EQ(jar.format_cookie_header("/", true, now + seconds{4}), "theme=light");
}

TEST(RuviaHttpPublicApi, cookie_jar_keeps_empty_session_replacement_until_explicit_deletion) {
    using namespace std::chrono;
    const auto now = sys_days{year{2024} / January / 1};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test", {.max_cookies_ = 1});
    ASSERT_TRUE(jar.apply_set_cookie("/account", "sid=original; Max-Age=2", now));

    ruvia::http_response response;
    const ruvia::cookie_options session;
    response.set_cookie(ruvia::set_cookie_plan("sid", "", session));
    jar.apply_response_cookies("/account", response, now + seconds{1});
    EXPECT_EQ(jar.format_cookie_header("/account", true, now + seconds{2}), "sid=");

    const ruvia::cookie_options deletion{.expires_ = now + days{1}, .max_age_ = seconds{0}};
    response.set_cookie(ruvia::set_cookie_plan("sid", "", deletion));
    jar.apply_response_cookies("/account", response, now + seconds{3});
    EXPECT_TRUE(jar.format_cookie_header("/account", true, now + seconds{3}).empty());
    EXPECT_TRUE(jar.apply_set_cookie("/account", "theme=light", now + seconds{3}));
}

TEST(RuviaHttpPublicApi, cookie_jar_sorts_by_original_receipt_time_and_keeps_equal_times_stable) {
    using namespace std::chrono;
    const auto start = sys_days{year{2024} / 1 / 1} + milliseconds{250};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/shop/item", "later=1", start + seconds{2}));

    // The supplied wall clock moved backwards between receipts.
    ruvia::http_response response;
    const ruvia::cookie_options persistent{.path_ = "", .max_age_ = seconds{8}};
    const ruvia::cookie_options session{.path_ = ""};
    response.set_cookie(ruvia::set_cookie_plan("earlier", "first", persistent));
    response.set_cookie(ruvia::set_cookie_plan("peer", "2", session));
    jar.apply_response_cookies("/shop/item", response, start + seconds{1});
    ASSERT_TRUE(jar.apply_set_cookie("/shop/item", "single=3", start + seconds{1}));
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, start + seconds{2}), "earlier=first; peer=2; single=3; later=1");

    // Replacing the cookie preserves its creation time but computes Max-Age from the new receipt.
    ASSERT_TRUE(jar.apply_set_cookie("/shop/item", "earlier=updated; Max-Age=2", start + seconds{3}));
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, start + seconds{5} - milliseconds{1}), "earlier=updated; peer=2; single=3; later=1");
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, start + seconds{5}), "peer=2; single=3; later=1");

    ASSERT_TRUE(jar.apply_set_cookie("/shop/item", "earlier=fresh", start + seconds{5}));
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, start + seconds{5}), "peer=2; single=3; later=1; earlier=fresh");

    ASSERT_TRUE(jar.apply_set_cookie("/", "region=received", start));
    jar.set_cookie("region", "configured");
    ASSERT_TRUE(jar.apply_set_cookie("/", "other=late", start + seconds{2}));
    ASSERT_TRUE(jar.apply_set_cookie("/", "peer=between", start + seconds{1}));
    ASSERT_TRUE(jar.apply_set_cookie("/", "region=updated", start + seconds{3}));
    EXPECT_EQ(jar.format_cookie_header("/", true, start + seconds{5}), "region=updated; region=configured; peer=between; other=late");
    EXPECT_EQ(jar.format_cookie_header("/", false, start + seconds{5}), "region=configured");
}

TEST(RuviaHttpPublicApi, cookie_jar_selects_case_sensitive_paths_and_replaces_only_the_matching_key) {
    using namespace std::chrono;
    const auto start = sys_days{year{2024} / 1 / 1};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/checkout?continue=/Cart/confirm", "sid=root", start));
    ASSERT_TRUE(jar.apply_set_cookie("/Cart/checkout?continue=/Other/next", "sid=local", start + seconds{1}));
    ASSERT_TRUE(jar.apply_set_cookie("/Cart/checkout", "sid=parent; Path=/Cart; Domain=example.test", start + seconds{2}));
    ASSERT_TRUE(jar.apply_set_cookie("/Cart/checkout", "sid=slash; Path=/Cart/", start + seconds{3}));
    ASSERT_TRUE(jar.apply_set_cookie("/cart/checkout", "sid=lower; Path=/cart", start + seconds{4}));
    const auto now = start + seconds{5};
    ASSERT_TRUE(jar.apply_set_cookie("/Cart/checkout", "sid=updated; Path=/Cart; Domain=SHOP.EXAMPLE.TEST", now));

    EXPECT_EQ(jar.format_cookie_header("/Cart?continue=/Other/next", true, now), "sid=updated; sid=parent; sid=root");
    EXPECT_EQ(jar.format_cookie_header("/Cart/", true, now), "sid=slash; sid=updated; sid=parent; sid=root");
    EXPECT_EQ(jar.format_cookie_header("/Cart/lines", true, now), "sid=slash; sid=updated; sid=parent; sid=root");
    EXPECT_EQ(jar.format_cookie_header("/Cartoon", true, now), "sid=root");
    EXPECT_EQ(jar.format_cookie_header("/Cart%2Flines", true, now), "sid=root");
    EXPECT_EQ(jar.format_cookie_header("/cart/lines", true, now), "sid=lower; sid=root");
    EXPECT_EQ(jar.format_cookie_header("/Other/next", true, now), "sid=root");

    ASSERT_TRUE(jar.apply_set_cookie("/Cart/checkout", "sid=; Path=/Cart; Domain=EXAMPLE.TEST; Expires=Thu, 01 Jan 1970 00:00:00 GMT", now));
    EXPECT_EQ(jar.format_cookie_header("/Cart/lines", true, now), "sid=slash; sid=updated; sid=root");
}

TEST(RuviaHttpPublicApi, cookie_jar_orders_equal_paths_by_original_session_cookie_creation) {
    using namespace std::chrono;
    const auto start = sys_days{year{2024} / 1 / 1};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/Account/checkout", "theme=dark", start + seconds{1}));
    ASSERT_TRUE(jar.apply_set_cookie("/Account/checkout", "sid=original", start));
    ASSERT_TRUE(jar.apply_set_cookie("/Account/checkout", "layout=grid", start + seconds{1}));
    // The default path ends in '/' here; the query has no effect on it.
    ASSERT_TRUE(jar.apply_set_cookie("/Account//checkout?next=/Other/view", "view=detail; Path=", start + seconds{2}));

    const auto now = start + seconds{3};
    ASSERT_TRUE(jar.apply_set_cookie("/Account/checkout", "sid=updated; Path=/Account", now));
    EXPECT_EQ(jar.format_cookie_header("/Account?next=/Other/view", true, now), "sid=updated; theme=dark; layout=grid");
    EXPECT_EQ(jar.format_cookie_header("/Account/receipt", true, now), "view=detail; sid=updated; theme=dark; layout=grid");
}

TEST(RuviaHttpPublicApi, cookie_jar_orders_and_expires_same_name_cookies_by_path) {
    using namespace std::chrono;
    const auto start = sys_days{year{2024} / January / 1};
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "shop.example.test");
    ASSERT_TRUE(jar.apply_set_cookie("/shop/item", "color=blue; Path=/; Max-Age=12", start));
    ASSERT_TRUE(jar.apply_set_cookie("/shop/?from=/home", "color=green; Max-Age=10", start + seconds{1}));
    ASSERT_TRUE(jar.apply_set_cookie("/shop/item", "layout=grid", start + seconds{2}));
    ASSERT_TRUE(jar.apply_set_cookie("/shop/item", "color=gold; Path=/shop/item; Max-Age=3", start + seconds{3}));
    EXPECT_EQ(jar.format_cookie_header("/shop", true, start + seconds{3}), "color=green; layout=grid; color=blue");

    // RFC 6265 §5.3 preserves creation time on replacement; the jar uses §5.4's recommended header order.
    const auto updated = start + seconds{4};
    ASSERT_TRUE(jar.apply_set_cookie("/shop/item", "color=red; Path=/shop; Max-Age=4", updated));
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, updated), "color=gold; color=red; layout=grid; color=blue");
    EXPECT_EQ(jar.format_cookie_header("/shop/items", true, updated), "color=red; layout=grid; color=blue");
    EXPECT_EQ(jar.format_cookie_header("/shops", true, updated), "color=blue");
    EXPECT_EQ(jar.format_cookie_header("/home", true, updated), "color=blue");

    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, start + seconds{6}), "color=red; layout=grid; color=blue");
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, start + seconds{8}), "layout=grid; color=blue");

    // Recreating the expired path starts a new creation time.
    ASSERT_TRUE(jar.apply_set_cookie("/shop/item", "color=purple", start + seconds{9}));
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, start + seconds{9}), "layout=grid; color=purple; color=blue");
    EXPECT_EQ(jar.format_cookie_header("/shop/item", true, start + seconds{12}), "layout=grid; color=purple");
}

// RFC 6265 section 5.2: nameless cookies are ignored; "Domain=." leaves a
// host-only cookie, an invalid Path selects the default-path, and stored values
// keep their internal whitespace on the way back.
TEST(RuviaHttpPublicApi, cookie_jar_follows_user_agent_set_cookie_algorithm) {
    const auto now = std::chrono::system_clock::from_time_t(1'700'000'000);
    ruvia::http_cookie_jar jar(ruvia::http_scheme::http, "127.0.0.1");
    for (const std::string_view field : {"nameless", "=emptyname", "f=hello world", "h=1; Domain=.", "p=2; Path=/caf\xc3\xa9", "q=3; Path=relative", "d=4; Domain=127.0.0.1; Domain=", "part=insecure; Path=/; Partitioned"}) {
        (void)jar.apply_set_cookie("/set", field, now);
    }
    const auto check = jar.format_cookie_header("/check", true, now);
    EXPECT_TRUE(check.find("=nameless") == std::string::npos);
    EXPECT_TRUE(check.find("=emptyname") == std::string::npos);
    EXPECT_TRUE(check.find("f=hello world") != std::string::npos);
    EXPECT_TRUE(check.find("h=1") != std::string::npos);
    EXPECT_TRUE(check.find("q=3") != std::string::npos);
    EXPECT_TRUE(check.find("d=4") != std::string::npos);
    // Path=/café is stored as given and does not match "/check".
    EXPECT_TRUE(check.find("p=2") == std::string::npos);
    EXPECT_TRUE(check.find("part=insecure") == std::string::npos);
}

// RFC 6265 section 5.3 step 11: a Domain cookie replaces the host-only cookie
// with the same name and path, since a host-only cookie's domain is the host.
TEST(RuviaHttpPublicApi, cookie_jar_replaces_host_only_cookie_with_same_named_domain_cookie) {
    const auto now = std::chrono::system_clock::from_time_t(1'700'000'000);
    ruvia::http_cookie_jar jar(ruvia::http_scheme::http, "127.0.0.1");
    EXPECT_TRUE(jar.apply_set_cookie("/host", "sid=host; Path=/", now));
    EXPECT_EQ(jar.format_cookie_header("/domain", true, now), "sid=host");
    EXPECT_TRUE(jar.apply_set_cookie("/domain", "sid=domain; Domain=127.0.0.1; Path=/", now));
    EXPECT_EQ(jar.format_cookie_header("/check", true, now), "sid=domain");
}

TEST(RuviaHttpPublicApi, cookie_jar_rejects_zero_budgets_and_enforces_quotas_on_configured_cookies) {
    const auto origin = ruvia::http_origin_view::https({.host_ = "example.test"});
    EXPECT_THROW((void)ruvia::http_cookie_jar(origin, {.max_cookies_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_cookie_jar(origin, {.max_cookie_bytes_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_cookie_jar(ruvia::http_scheme::https, std::string_view("example.test"), {.max_cookies_ = 0}), std::invalid_argument);
    EXPECT_THROW((void)ruvia::http_cookie_jar(ruvia::http_scheme::https, std::string("example.test"), {.max_cookie_bytes_ = 0}), std::invalid_argument);

    const auto now = std::chrono::system_clock::from_time_t(1'700'000'000);
    // Entry storage for configured cookie is name.size() + value.size() + strlen("/").
    ruvia::http_cookie_jar jar(ruvia::http_scheme::https, "example.test", {.max_cookies_ = 2, .max_cookie_bytes_ = 16});
    ASSERT_TRUE(jar.apply_set_cookie("/", "r1=1111", now));
    ASSERT_TRUE(jar.apply_set_cookie("/", "r2=2222", now + std::chrono::seconds{1}));
    EXPECT_EQ(jar.size(), std::size_t{2});

    // Configured cookie fits within total budget by evicting oldest received cookie (r1).
    jar.set_cookie("c1", "aaaa");
    EXPECT_EQ(jar.size(), std::size_t{2});
    EXPECT_EQ(jar.format_cookie_header("/", true, now + std::chrono::seconds{2}), "r2=2222; c1=aaaa");

    // Single configured cookie exceeding max_cookie_bytes_ is rejected without mutating jar.
    EXPECT_THROW(jar.set_cookie("c2", "0123456789abcdef"), std::invalid_argument);
    EXPECT_EQ(jar.format_cookie_header("/", true, now + std::chrono::seconds{2}), "r2=2222; c1=aaaa");

    // Second configured cookie evicts r2, reaching configured_count == max_cookies_ == 2.
    jar.set_cookie("c2", "bbbb");
    EXPECT_EQ(jar.format_cookie_header("/", true, now + std::chrono::seconds{2}), "c1=aaaa; c2=bbbb");

    // Third distinct configured cookie exceeds max_cookies_ and throws without losing existing entries.
    EXPECT_THROW(jar.set_cookie("c3", "c"), std::invalid_argument);
    // Replacing an existing configured cookie within byte budget succeeds.
    jar.set_cookie("c1", "zzzz");
    EXPECT_EQ(jar.format_cookie_header("/", true, now + std::chrono::seconds{2}), "c1=zzzz; c2=bbbb");
}
