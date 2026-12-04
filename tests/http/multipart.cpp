#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "content_decoding_fixture.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_server_response.h"
#include "ruvia/http_capsule.h"
#include "ruvia/http_connect_udp.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multipart.h"
#include "ruvia/http_server_sent_events.h"

TEST(Ruvia, multipart_boundary_value_enforces_rfc2046_grammar) {
    const auto throws_on = [](std::string_view value) {
        try {
            (void)ruvia::multipart_boundary(value);
            return false;
        } catch (const std::invalid_argument&) {
            return true;
        }
    };
    const auto rejected = [&throws_on](std::string_view value) {
        return throws_on(value) && !ruvia::multipart_boundary::try_parse(value).has_value();
    };

    const auto spaced = ruvia::multipart_boundary("a b");
    EXPECT_EQ(spaced.value(), std::string_view("a b"));
    const auto maximum = ruvia::multipart_boundary(std::string(70, 'x'));
    EXPECT_EQ(maximum.value().size(), std::size_t{70});
    const auto created = ruvia::multipart_boundary::try_parse("a b");
    EXPECT_TRUE(created.has_value());
    if (created) {
        EXPECT_EQ(created->value(), std::string_view("a b"));
    }
    EXPECT_TRUE(rejected(""));
    EXPECT_TRUE(rejected(std::string(71, 'x')));
    EXPECT_TRUE(rejected("trailing "));
    EXPECT_TRUE(rejected("semi;colon"));
    EXPECT_TRUE(rejected("bad\r\nvalue"));
}

// Boundary extraction owns MIME parameter quoting and returns the same typed
// value consumed by buffered and streaming parsers.
TEST(Ruvia, multipart_boundary_from_content_type) {
    const auto plain = ruvia::parse_multipart_boundary("multipart/form-data; boundary=abc123");
    EXPECT_TRUE(std::get_if<ruvia::multipart_boundary>(&plain) != nullptr);
    EXPECT_TRUE(std::get_if<ruvia::multipart_boundary_error>(&plain) == nullptr);
    EXPECT_EQ(std::get<ruvia::multipart_boundary>(plain).value(), std::string_view("abc123"));

    const auto quoted = ruvia::parse_multipart_boundary(R"(multipart/form-data; boundary="a b")");
    EXPECT_TRUE(std::get_if<ruvia::multipart_boundary>(&quoted) != nullptr);
    EXPECT_EQ(std::get<ruvia::multipart_boundary>(quoted).value(), std::string_view("a b"));

    const auto quoted_special = ruvia::parse_multipart_boundary(R"(multipart/form-data; boundary="a:b")");
    EXPECT_TRUE(std::get_if<ruvia::multipart_boundary>(&quoted_special) != nullptr);
    EXPECT_EQ(std::get<ruvia::multipart_boundary>(quoted_special).value(), std::string_view("a:b"));

    const auto quoted_pair = ruvia::parse_multipart_boundary(R"(multipart/form-data; boundary="a\?b")");
    EXPECT_TRUE(std::get_if<ruvia::multipart_boundary>(&quoted_pair) != nullptr);
    EXPECT_EQ(std::get<ruvia::multipart_boundary>(quoted_pair).value(), std::string_view("a?b"));

    // A different media type is not applicable to the multipart parser.
    const auto wrong_type = ruvia::parse_multipart_boundary("text/plain; boundary=abc");
    EXPECT_TRUE(std::get_if<ruvia::multipart_boundary>(&wrong_type) == nullptr);
    const auto* wrong_type_error = std::get_if<ruvia::multipart_boundary_error>(&wrong_type);
    EXPECT_TRUE(wrong_type_error != nullptr && *wrong_type_error == ruvia::multipart_boundary_error::not_form_data);

    // Once multipart/form-data is declared, an invalid boundary is an HTTP
    // request failure rather than a Web-layer parsing policy decision.
    for (const std::string_view invalid : {"multipart/form-data", "multipart/form-data; charset=utf-8", "multipart/form-data; boundary=", "multipart/form-data; boundary=a:b", R"(multipart/form-data; boundary="a;b")", "multipart/form-data; boundary=one; boundary=two", "multipart/form-data; boundary=abc; charset=utf-8; CHARSET=latin1", "multipart/form-data; boundary=abc; broken", "multipart/form-data; broken; boundary=abc", "multipart/form-data; boundary =abc", "multipart/form-data; boundary= abc", "multipart/form-data; boundary=abc; charset=unquoted value", R"(multipart/form-data; boundary=abc; charset="unterminated)", "multipart/form-data; boundary=abc; =value"}) {
        const auto result_value = ruvia::parse_multipart_boundary(invalid);
        EXPECT_TRUE(std::get_if<ruvia::multipart_boundary>(&result_value) == nullptr);
        const auto* boundary_error = std::get_if<ruvia::multipart_boundary_error>(&result_value);
        EXPECT_TRUE(boundary_error != nullptr && *boundary_error == ruvia::multipart_boundary_error::invalid_boundary);
        if (boundary_error != nullptr) {
            const auto error = ruvia::make_http_protocol_error(*boundary_error);
            EXPECT_EQ(error.status(), ruvia::http_status::bad_request);
            EXPECT_EQ(std::string_view(error.what()), std::string_view("invalid multipart boundary"));
        }
    }

    const auto extension = ruvia::parse_multipart_boundary(R"(multipart/form-data; charset="utf-8"; boundary=abc)");
    const auto* extension_boundary = std::get_if<ruvia::multipart_boundary>(&extension);
    EXPECT_TRUE(extension_boundary != nullptr);
    if (extension_boundary != nullptr) {
        EXPECT_EQ(extension_boundary->value(), std::string_view("abc"));
    }
}

TEST(Ruvia, multipart_boundary_allows_empty_http_parameter_slots_without_relaxing_validation) {
    for (const std::string_view valid : {"multipart/form-data;;boundary=abc;", "multipart/form-data; ; boundary=abc; \t;", R"(multipart/form-data;;charset="utf-8";;boundary="a b";;)"}) {
        const auto result = ruvia::parse_multipart_boundary(valid);
        const auto* boundary = std::get_if<ruvia::multipart_boundary>(&result);
        EXPECT_TRUE(boundary != nullptr);
        if (boundary != nullptr) {
            const auto expected = valid.find("a b") == std::string_view::npos ? "abc" : "a b";
            EXPECT_EQ(boundary->value(), std::string_view(expected));
        }
    }
    for (const std::string_view invalid : {"multipart/form-data; ; ;", "multipart/form-data;;boundary=;", "multipart/form-data;;boundary=abc;;BOUNDARY=abc;", "multipart/form-data;;boundary=abc;;charset=utf-8;;CHARSET=latin1;", "multipart/form-data;;boundary=abc;;broken;", "multipart/form-data;;boundary =abc;", "multipart/form-data;;boundary= abc;"}) {
        const auto result = ruvia::parse_multipart_boundary(invalid);
        const auto* boundary_error = std::get_if<ruvia::multipart_boundary_error>(&result);
        EXPECT_TRUE(boundary_error != nullptr && *boundary_error == ruvia::multipart_boundary_error::invalid_boundary);
    }
}

namespace {

template <typename parser_type>
concept multipart_parser_can_poll = requires(parser_type&& parser) {
    std::forward<parser_type>(parser).poll();
};

static_assert(multipart_parser_can_poll<ruvia::multipart_parser&>);
static_assert(!multipart_parser_can_poll<ruvia::multipart_parser>);

}  // namespace

TEST(Ruvia, multipart_parser_commits_an_eof_close_only_after_finish_input) {
    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
    parser.feed(
        "--BOUNDARY\r\n"
        "Content-Disposition: form-data; name=\"field\"\r\n"
        "\r\n"
        "value\r\n"
        "--BOUNDARY--");

    const auto first = parser.poll();
    const auto* first_part = first.get_if<ruvia::multipart_stream_part>();
    EXPECT_TRUE(first_part != nullptr);
    if (first_part != nullptr) {
        EXPECT_TRUE(first_part->phase() == ruvia::multipart_chunk_phase::first);
        EXPECT_EQ(first_part->body(), std::string_view("value"));
    }

    const auto waiting = parser.poll();
    EXPECT_TRUE(waiting.holds<ruvia::decode_need_input>());
    EXPECT_TRUE(!waiting.holds<ruvia::multipart_stream_part>());
    EXPECT_TRUE(!waiting.holds<ruvia::decode_complete>());

    parser.finish_input();
    const auto last = parser.poll();
    const auto* last_part = last.get_if<ruvia::multipart_stream_part>();
    EXPECT_TRUE(last_part != nullptr);
    if (last_part != nullptr) {
        EXPECT_TRUE(last_part->phase() == ruvia::multipart_chunk_phase::last);
        EXPECT_TRUE(last_part->body().empty());
    }
    const auto done = parser.poll();
    EXPECT_TRUE(done.holds<ruvia::decode_complete>());
    EXPECT_TRUE(!done.holds<ruvia::decode_need_input>());
    EXPECT_TRUE(!done.holds<ruvia::multipart_stream_part>());

    bool feed_after_finish_threw = false;
    try {
        parser.feed("ignored");
    } catch (const std::logic_error&) {
        feed_after_finish_threw = true;
    }
    EXPECT_TRUE(feed_after_finish_threw);
}

TEST(Ruvia, multipart_parser_reports_typed_incomplete_body) {
    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
    parser.feed(
        "--BOUNDARY\r\n"
        "Content-Disposition: form-data; name=\"field\"\r\n"
        "\r\n"
        "truncated");
    parser.finish_input();

    const auto result_value = parser.poll();
    const auto* failure = result_value.get_if<ruvia::multipart_parse_failure>();
    EXPECT_TRUE(failure != nullptr);
    EXPECT_TRUE(!result_value.holds<ruvia::decode_need_input>());
    EXPECT_TRUE(!result_value.holds<ruvia::multipart_stream_part>());
    EXPECT_TRUE(!result_value.holds<ruvia::decode_complete>());
    if (failure != nullptr) {
        const auto error = ruvia::make_http_protocol_error(failure->error());
        EXPECT_EQ(error.status(), ruvia::http_status::bad_request);
        EXPECT_EQ(std::string_view(error.what()), std::string_view("incomplete multipart body"));
    }
}

TEST(Ruvia, multipart_part_preserves_empty_filename_parameter_presence) {
    const std::string body =
        "--BOUNDARY\r\n"
        "Content-Disposition: form-data; name=\"upload\"; filename=\"\"\r\n"
        "\r\n"
        "data\r\n"
        "--BOUNDARY--\r\n";
    const auto parts = std::get<std::vector<ruvia::multipart_part>>(ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")}));
    EXPECT_EQ(parts.size(), std::size_t{1});
    if (!parts.empty()) {
        EXPECT_TRUE(parts[0].has_filename());
        EXPECT_EQ(parts[0].filename(), std::string_view());
    }

    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
    parser.feed(body);
    parser.finish_input();
    const auto streamed = parser.poll();
    const auto* part = streamed.get_if<ruvia::multipart_stream_part>();
    EXPECT_TRUE(part != nullptr);
    if (part != nullptr) {
        EXPECT_TRUE(part->has_filename());
        EXPECT_EQ(part->filename(), std::string_view());
    }
}

TEST(Ruvia, multipart_disposition_decodes_quoted_pairs_across_chunks) {
    // RFC 7578 §4.2 uses disposition parameters for the original names;
    // RFC 9110 §5.6.4 treats a quoted-pair as the byte after the backslash.
    constexpr std::string_view wire =
        "--form\r\n"
        R"(Content-Disposition: form-data; name="upload\";set"; filename="draft\\\";v\;2.txt")"
        "\r\n\r\nsample contents for the uploaded file\r\n"
        "--form\r\n"
        R"(Content-Disposition: form-data; name="empty\\upload"; filename="")"
        "\r\n\r\n\r\n"
        "--form\r\n"
        R"(Content-Disposition: form-data; name="note\\\";\;label")"
        "\r\n\r\n\r\n"
        "--form--\r\n";
    constexpr std::array<std::string_view, 3> names{R"(upload";set)", R"(empty\upload)", R"(note\";;label)"};
    constexpr std::array<std::string_view, 3> filenames{R"(draft\";v;2.txt)", "", ""};
    constexpr std::array<std::string_view, 3> bodies{"sample contents for the uploaded file", "", ""};
    constexpr std::array has_filename{true, true, false};
    const auto check_metadata = [&](const auto& part, std::size_t index) {
        EXPECT_EQ(part.name(), names[index]);
        EXPECT_EQ(part.filename(), filenames[index]);
        EXPECT_EQ(part.has_filename(), has_filename[index]);
    };

    const auto options = ruvia::multipart_parse_options{.boundary_ = ruvia::test::make_multipart_boundary("form")};
    const auto parsed = ruvia::parse_multipart_body(wire, options);
    const auto* parts = std::get_if<std::vector<ruvia::multipart_part>>(&parsed);
    ASSERT_NE(parts, nullptr);
    ASSERT_EQ(parts->size(), names.size());
    for (std::size_t index = 0; index < names.size(); ++index) {
        check_metadata((*parts)[index], index);
        EXPECT_EQ((*parts)[index].body(), bodies[index]);
    }

    ruvia::multipart_parser parser(options);
    std::size_t part_index = 0;
    std::string body;
    for (const char& byte : wire) {
        parser.feed(std::string_view(&byte, 1));
        for (;;) {
            const auto result = parser.poll();
            if (const auto* part = result.get_if<ruvia::multipart_stream_part>()) {
                ASSERT_LT(part_index, names.size());
                check_metadata(*part, part_index);
                body.append(part->body());
                if (part->phase() == ruvia::multipart_chunk_phase::complete || part->phase() == ruvia::multipart_chunk_phase::last) {
                    EXPECT_EQ(body, bodies[part_index]);
                    body.clear();
                    ++part_index;
                }
                continue;
            }
            ASSERT_TRUE(result.holds<ruvia::decode_need_input>() || result.holds<ruvia::decode_complete>());
            break;
        }
    }
    EXPECT_EQ(part_index, names.size());
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
}

TEST(Ruvia, multipart_same_name_files_remain_distinct_in_wire_order) {
    constexpr std::string_view wire =
        "--upload\r\nContent-Disposition: form-data; name=files; filename=z.txt\r\n\r\nfirst\r\n"
        "--upload\r\nContent-Disposition: form-data; name=files; filename=a.txt\r\n\r\n\r\n"
        "--upload\r\nContent-Disposition: form-data; name=files; filename=m.txt\r\n\r\nthird\r\n"
        "--upload--\r\n";
    constexpr std::array filenames{std::string_view("z.txt"), std::string_view("a.txt"), std::string_view("m.txt")};
    constexpr std::array bodies{std::string_view("first"), std::string_view{}, std::string_view("third")};
    const auto check_part = [&](const auto& part, std::size_t index) {
        EXPECT_EQ(part.name(), "files");
        EXPECT_TRUE(part.has_filename());
        EXPECT_EQ(part.filename(), filenames[index]);
        EXPECT_EQ(part.body(), bodies[index]);
    };

    const auto parsed = ruvia::parse_multipart_body(wire, {.boundary_ = ruvia::test::make_multipart_boundary("upload")});
    const auto* parts = std::get_if<std::vector<ruvia::multipart_part>>(&parsed);
    ASSERT_NE(parts, nullptr);
    ASSERT_EQ(parts->size(), filenames.size());
    for (std::size_t index = 0; index < filenames.size(); ++index) {
        check_part((*parts)[index], index);
    }

    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("upload")});
    parser.feed(wire);
    parser.finish_input();
    for (std::size_t index = 0; index < filenames.size(); ++index) {
        const auto result = parser.poll();
        const auto* part = result.get_if<ruvia::multipart_stream_part>();
        ASSERT_NE(part, nullptr);
        EXPECT_EQ(part->phase(), ruvia::multipart_chunk_phase::complete);
        check_part(*part, index);
    }
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
}

TEST(Ruvia, multipart_utf8_text_fields_preserve_interleaved_duplicate_names) {
    constexpr std::string_view wire =
        "--feedback\r\nContent-Disposition: form-data; name=\"留言\"\r\n"
        "Content-Type: text/plain; charset=UTF-8\r\n\r\n"
        "你好，世界\r\n"
        "--feedback\r\nContent-Disposition: form-data; name=language\r\n\r\n"
        "zh\r\n"
        "--feedback\r\nContent-Disposition: form-data; name=\"留言\"\r\n"
        "Content-Type: text/plain; charset=\"utf-8\"\r\n\r\n"
        "再见 🌍\r\n"
        "--feedback--\r\n";
    struct expected_field {
        std::string_view name;
        std::string_view content_type;
        std::string_view body;
    };
    constexpr std::array fields{
        expected_field{"留言", "text/plain; charset=UTF-8", "你好，世界"},
        expected_field{"language", "", "zh"},
        expected_field{"留言", "text/plain; charset=\"utf-8\"", "再见 🌍"},
    };
    const auto check_part = [](const auto& part, const expected_field& expected) {
        EXPECT_EQ(part.name(), expected.name);
        EXPECT_FALSE(part.has_filename());
        EXPECT_EQ(part.content_type(), expected.content_type);
        EXPECT_EQ(part.body(), expected.body);
    };

    const auto boundary = ruvia::test::make_multipart_boundary("feedback");
    const auto parsed = ruvia::parse_multipart_body(wire, {.boundary_ = boundary});
    const auto* parts = std::get_if<std::vector<ruvia::multipart_part>>(&parsed);
    ASSERT_NE(parts, nullptr);
    ASSERT_EQ(parts->size(), fields.size());
    for (std::size_t index = 0; index < fields.size(); ++index) {
        SCOPED_TRACE(index);
        check_part((*parts)[index], fields[index]);
    }

    ruvia::multipart_parser parser({.boundary_ = boundary});
    constexpr auto split = wire.find("留言") + 1;  // Inside the first UTF-8 code point.
    parser.feed(wire.substr(0, split));
    ASSERT_TRUE(parser.poll().holds<ruvia::decode_need_input>());
    parser.feed(wire.substr(split));
    parser.finish_input();
    for (std::size_t index = 0; index < fields.size(); ++index) {
        SCOPED_TRACE(index);
        const auto result = parser.poll();
        const auto* part = result.get_if<ruvia::multipart_stream_part>();
        ASSERT_NE(part, nullptr);
        EXPECT_EQ(part->phase(), ruvia::multipart_chunk_phase::complete);
        check_part(*part, fields[index]);
    }
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
}

TEST(Ruvia, multipart_preserves_field_name_case) {
    constexpr std::string_view wire =
        "--form\r\n"
        "Content-Disposition: form-data; name=Title\r\n\r\n"
        "Draft\r\n"
        "--form\r\n"
        "content-disposition: form-data; name=title\r\n"
        "content-type: text/plain\r\n\r\n"
        "Final\r\n"
        "--form--\r\n";
    constexpr std::array<std::string_view, 2> names{"Title", "title"};
    constexpr std::array<std::string_view, 2> types{"", "text/plain"};
    constexpr std::array<std::string_view, 2> bodies{"Draft", "Final"};
    const auto check_part = [&](const auto& part, std::size_t index) {
        EXPECT_EQ(part.name(), names[index]);
        EXPECT_EQ(part.content_type(), types[index]);
        EXPECT_EQ(part.body(), bodies[index]);
    };

    const ruvia::multipart_parse_options options{.boundary_ = ruvia::test::make_multipart_boundary("form")};
    const auto parsed = ruvia::parse_multipart_body(wire, options);
    const auto* parts = std::get_if<std::vector<ruvia::multipart_part>>(&parsed);
    ASSERT_NE(parts, nullptr);
    ASSERT_EQ(parts->size(), names.size());
    for (std::size_t index = 0; index < names.size(); ++index) {
        check_part((*parts)[index], index);
    }

    ruvia::multipart_parser parser(options);
    parser.feed(wire);
    parser.finish_input();
    for (std::size_t index = 0; index < names.size(); ++index) {
        const auto result = parser.poll();
        const auto* part = result.get_if<ruvia::multipart_stream_part>();
        ASSERT_NE(part, nullptr);
        EXPECT_EQ(part->phase(), ruvia::multipart_chunk_phase::complete);
        check_part(*part, index);
    }
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
}

TEST(Ruvia, multipart_stream_matches_disposition_parameter_names_without_folding_values) {
    constexpr std::string_view wire =
        "--form\r\n"
        "Content-Disposition: FORM-DATA; FiLeNaMe=\"Résumé + Q&A.TXT\"; NaMe=\"Final Report\"\r\n"
        "Content-Type: Text/Plain; CHARSET=UTF-8\r\n\r\n"
        "quarterly results\r\n"
        "--form\r\n"
        "Content-Disposition: form-data; NAME=ReviewStatus\r\n\r\n"
        "Approved\r\n"
        "--form--\r\n";
    constexpr std::array<std::string_view, 2> names{"Final Report", "ReviewStatus"};
    constexpr std::array<std::string_view, 2> bodies{"quarterly results", "Approved"};

    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("form")});
    std::size_t index = 0;
    std::string body;
    for (const char& byte : wire) {
        parser.feed(std::string_view(&byte, 1));
        for (;;) {
            const auto result = parser.poll();
            const auto* part = result.get_if<ruvia::multipart_stream_part>();
            if (!part) {
                ASSERT_TRUE(result.holds<ruvia::decode_need_input>() || result.holds<ruvia::decode_complete>());
                break;
            }
            ASSERT_LT(index, names.size());
            EXPECT_EQ(part->name(), names[index]);
            EXPECT_EQ(part->has_filename(), index == 0);
            EXPECT_EQ(part->filename(), index == 0 ? "Résumé + Q&A.TXT" : "");
            EXPECT_EQ(part->content_type(), index == 0 ? "Text/Plain; CHARSET=UTF-8" : "");
            body.append(part->body());
            if (part->phase() == ruvia::multipart_chunk_phase::complete || part->phase() == ruvia::multipart_chunk_phase::last) {
                EXPECT_EQ(body, bodies[index]);
                body.clear();
                ++index;
            }
        }
    }
    EXPECT_EQ(index, names.size());
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
}

TEST(Ruvia, multipart_preserves_nested_payload_and_typed_empty_part) {
    // RFC 7578 §4.3: older senders may group files in a nested multipart/mixed
    // part. The outer parser must return the nested entity as a single payload.
    constexpr std::string_view nested =
        "--inner\r\n"
        "Content-Disposition: attachment; filename=one.txt\r\n"
        "Content-Type: text/plain\r\n\r\n"
        "first\r\n"
        "--inner\r\n"
        "Content-Disposition: attachment; filename=two.txt\r\n"
        "Content-Type: text/plain\r\n\r\n"
        "second\r\n"
        "--inner--\r\n";
    std::string body =
        "--outer\r\n"
        "Content-Disposition: form-data; name=files\r\n"
        "Content-Type: multipart/mixed; boundary=inner\r\n\r\n";
    body.append(nested);
    body +=
        "\r\n--outer\r\n"
        "Content-Disposition: form-data; name=note\r\n"
        "Content-Type: text/plain; charset=UTF-8\r\n\r\n"
        "\r\n--outer\r\n"
        "Content-Disposition: form-data; name=label\r\n\r\n"
        "example\r\n"
        "--outer--\r\n";
    constexpr std::array<std::string_view, 3> names{"files", "note", "label"};
    constexpr std::array<std::string_view, 3> types{"multipart/mixed; boundary=inner", "text/plain; charset=UTF-8", ""};
    constexpr std::array<std::string_view, 3> bodies{nested, "", "example"};
    const ruvia::multipart_parse_options options{.boundary_ = ruvia::test::make_multipart_boundary("outer")};

    const auto buffered = ruvia::parse_multipart_body(body, options);
    const auto* parts = std::get_if<std::vector<ruvia::multipart_part>>(&buffered);
    ASSERT_NE(parts, nullptr);
    ASSERT_EQ(parts->size(), names.size());
    for (std::size_t index = 0; index < names.size(); ++index) {
        EXPECT_EQ((*parts)[index].name(), names[index]);
        EXPECT_EQ((*parts)[index].content_type(), types[index]);
        EXPECT_FALSE((*parts)[index].has_filename());
        EXPECT_EQ((*parts)[index].body(), bodies[index]);
    }

    for (const std::size_t step : {std::size_t{1}, std::size_t{13}}) {
        SCOPED_TRACE(step);
        ruvia::multipart_parser parser(options);
        std::array<std::string, names.size()> streamed;
        std::size_t index = 0;
        bool complete = false;
        const std::string_view wire = body;
        for (std::size_t offset = 0; offset < wire.size(); offset += step) {
            ASSERT_FALSE(complete);
            parser.feed(wire.substr(offset, step));
            if (wire.size() - offset <= step) {
                parser.finish_input();
            }
            for (;;) {
                const auto result = parser.poll();
                if (result.holds<ruvia::decode_need_input>()) {
                    break;
                }
                if (result.holds<ruvia::decode_complete>()) {
                    complete = true;
                    break;
                }
                const auto* part = result.get_if<ruvia::multipart_stream_part>();
                ASSERT_NE(part, nullptr);
                ASSERT_LT(index, names.size());
                EXPECT_EQ(part->name(), names[index]);
                EXPECT_EQ(part->content_type(), types[index]);
                EXPECT_FALSE(part->has_filename());
                streamed[index].append(part->body());
                if (index == 1) {
                    EXPECT_EQ(part->phase(), ruvia::multipart_chunk_phase::complete);
                }
                if (part->phase() == ruvia::multipart_chunk_phase::complete || part->phase() == ruvia::multipart_chunk_phase::last) {
                    ++index;
                }
            }
        }
        EXPECT_TRUE(complete);
        EXPECT_EQ(index, names.size());
        for (std::size_t part = 0; part < names.size(); ++part) {
            EXPECT_EQ(streamed[part], bodies[part]);
        }
    }
}

TEST(Ruvia, multipart_part_header_rejects_ambiguous_disposition_parameters) {
    for (const std::string_view invalid :
        {"Content-Disposition: form-data; name=\"unterminated", "Content-Disposition: form-data; name=unquoted value", "Content-Disposition: form-data; name=field; name=shadow", "Content-Disposition: form-data; name=field; filename=a; filename=b", "Content-Disposition: form-data; name=field; x=one; X=two", "Content-Disposition: form-data; name=field; broken",
            "Content-Disposition: form-data; name=field\r\n"
            " filename=shadow.txt",
            "Content-Disposition: form-data; name=field\r\n"
            "Content-Disposition: form-data; name=shadow"}) {
        std::string body = "--BOUNDARY\r\n";
        body.append(invalid);
        body.append("\r\n\r\nvalue\r\n--BOUNDARY--\r\n");
        const auto parsed = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
        const auto* failure = std::get_if<ruvia::multipart_parse_error>(&parsed);
        EXPECT_TRUE(failure != nullptr);
        if (failure != nullptr) {
            const auto error = ruvia::make_http_protocol_error(*failure);
            EXPECT_EQ(error.status(), ruvia::http_status::bad_request);
            EXPECT_EQ(std::string_view(error.what()), std::string_view("invalid multipart content disposition"));
        }
    }
}

TEST(Ruvia, multipart_part_header_rejects_ambiguous_header_blocks) {
    for (const std::string_view invalid :
        {"Broken-Line\r\n"
         "Content-Disposition: form-data; name=field",
            " Content-Disposition: form-data; name=field", "Content-Disposition : form-data; name=field",
            "Content-Disposition: form-data; name=field\r\n"
            "Content-Type: text/plain\r\n"
            "Content-Type: application/json",
            "Content-Disposition: form-data; name=field\r\nContent-Type: text/plain; charset=utf-8 (unterminated",
            "Content-Disposition: form-data; name=field\r\nContent-Type: text/pl (not token text) ain",
            "Content-Disposition: form-data; name=field\r\nContent-Type: text/plain; charset=utf-8 (comment); CHARSET=ascii"}) {
        std::string body = "--BOUNDARY\r\n";
        body.append(invalid);
        body.append("\r\n\r\nvalue\r\n--BOUNDARY--\r\n");
        const auto parsed = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
        const auto* failure = std::get_if<ruvia::multipart_parse_error>(&parsed);
        EXPECT_TRUE(failure != nullptr);
        if (failure != nullptr) {
            const auto error = ruvia::make_http_protocol_error(*failure);
            EXPECT_EQ(error.status(), ruvia::http_status::bad_request);
            EXPECT_EQ(std::string_view(error.what()), std::string_view("invalid multipart part headers"));
        }
    }
}

TEST(Ruvia, multipart_complete_body_parser_returns_borrowed_part_bodies) {
    const std::string body =
        "preamble\r\n"
        "--BOUNDARY\r\n"
        "Content-Disposition: form-data; name = \"field\"\r\n\r\n"
        "value\r\n"
        "--BOUNDARY\r\n"
        "Content-Disposition: form-data; name=\"upload\"; filename=\"a.txt\"\r\n"
        "Content-Type: text/plain\r\n\r\n"
        "file-data\r\n"
        "--BOUNDARY--\r\n";
    const auto parts = std::get<std::vector<ruvia::multipart_part>>(ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")}));
    EXPECT_EQ(parts.size(), std::size_t{2});
    EXPECT_EQ(parts[0].name(), std::string_view("field"));
    EXPECT_EQ(parts[0].body(), std::string_view("value"));
    EXPECT_EQ(parts[1].name(), std::string_view("upload"));
    EXPECT_EQ(parts[1].filename(), std::string_view("a.txt"));
    EXPECT_EQ(parts[1].content_type(), std::string_view("text/plain"));
    EXPECT_EQ(parts[1].body(), std::string_view("file-data"));
    EXPECT_TRUE(parts[0].body().data() >= body.data());
    EXPECT_TRUE(parts[0].body().data() < body.data() + body.size());
    EXPECT_TRUE(parts[0].name().data() >= body.data());
    EXPECT_TRUE(parts[0].name().data() < body.data() + body.size());
    EXPECT_TRUE(parts[1].name().data() >= body.data());
    EXPECT_TRUE(parts[1].name().data() < body.data() + body.size());
    EXPECT_TRUE(parts[1].filename().data() >= body.data());
    EXPECT_TRUE(parts[1].filename().data() < body.data() + body.size());
}

TEST(Ruvia, multipart_complete_body_parser_rejects_malformed_body) {
    constexpr std::string_view truncated = "--BOUNDARY\r\nContent-Disposition: form-data; name=\"x\"\r\n\r\nmissing close";
    const auto parsed = ruvia::parse_multipart_body(truncated, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
    EXPECT_TRUE(std::get_if<std::vector<ruvia::multipart_part>>(&parsed) == nullptr);
    const auto* failure = std::get_if<ruvia::multipart_parse_error>(&parsed);
    EXPECT_TRUE(failure != nullptr);
    if (failure != nullptr) {
        const auto error = ruvia::make_http_protocol_error(*failure);
        EXPECT_EQ(error.status(), ruvia::http_status::bad_request);
        EXPECT_EQ(std::string_view(error.what()), std::string_view("incomplete multipart body"));
    }
    EXPECT_THROW((void)std::get<std::vector<ruvia::multipart_part>>(ruvia::parse_multipart_body(truncated, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")})), std::bad_variant_access);
}

TEST(Ruvia, multipart_complete_body_parser_shares_incremental_limits) {
    std::string oversized_preamble(64 * 1024 + 1, 'x');
    std::string complete_error_message;
    const auto parsed = ruvia::parse_multipart_body(oversized_preamble, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
    const auto* failure = std::get_if<ruvia::multipart_parse_error>(&parsed);
    EXPECT_TRUE(failure != nullptr);
    if (failure != nullptr) {
        const auto error = ruvia::make_http_protocol_error(*failure);
        complete_error_message = error.what();
        EXPECT_EQ(error.status(), ruvia::http_status::content_too_large);
        EXPECT_EQ(std::string_view(error.what()), std::string_view("multipart preamble exceeds limit"));
    }

    ruvia::multipart_parser incremental({.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
    incremental.feed(oversized_preamble);
    const auto streamed = incremental.poll();
    const auto* streamed_failure = streamed.get_if<ruvia::multipart_parse_failure>();
    ASSERT_TRUE(streamed_failure != nullptr);
    EXPECT_EQ(ruvia::make_http_protocol_error(streamed_failure->error()).status(), ruvia::http_status::content_too_large);
    EXPECT_EQ(std::string_view(ruvia::make_http_protocol_error(streamed_failure->error()).what()), std::string_view(complete_error_message));
    const auto repeated = incremental.poll();
    const auto* repeated_failure = repeated.get_if<ruvia::multipart_parse_failure>();
    ASSERT_TRUE(repeated_failure != nullptr);
    EXPECT_EQ(std::string_view(ruvia::make_http_protocol_error(repeated_failure->error()).what()), std::string_view(complete_error_message));
    bool feed_after_failure_threw = false;
    try {
        incremental.feed("--BOUNDARY--");
    } catch (const std::logic_error&) {
        feed_after_failure_threw = true;
    }
    EXPECT_TRUE(feed_after_failure_threw);
}

TEST(Ruvia, multipart_complete_limits_cannot_be_bypassed_by_terminators) {
    const auto parse = [](std::string_view body) {
        return ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
    };
    const auto check_failure = [&parse](const std::string& body, std::string_view message) {
        const auto parsed = parse(body);
        const auto* parsed_failure = std::get_if<ruvia::multipart_parse_error>(&parsed);
        EXPECT_TRUE(parsed_failure != nullptr);
        if (parsed_failure != nullptr) {
            EXPECT_EQ(ruvia::make_http_protocol_error(*parsed_failure).status(), ruvia::http_status::content_too_large);
            EXPECT_EQ(std::string_view(ruvia::make_http_protocol_error(*parsed_failure).what()), message);
        }

        ruvia::multipart_parser incremental({.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
        incremental.feed(body);
        incremental.finish_input();
        const auto streamed = incremental.poll();
        const auto* streamed_failure = streamed.get_if<ruvia::multipart_parse_failure>();
        EXPECT_TRUE(streamed_failure != nullptr);
        if (streamed_failure != nullptr) {
            EXPECT_EQ(ruvia::make_http_protocol_error(streamed_failure->error()).status(), ruvia::http_status::content_too_large);
            EXPECT_EQ(std::string_view(ruvia::make_http_protocol_error(streamed_failure->error()).what()), message);
        }
    };

    // A complete boundary used to skip the preamble cap because the limit was
    // checked only while the parser was still searching for that boundary.
    std::string preamble(64 * 1024 + 1, 'p');
    preamble.append("\r\n--BOUNDARY--\r\n");
    check_failure(preamble, "multipart preamble exceeds limit");

    // Likewise, finding CRLF CRLF in the same input bypassed the part-header
    // check, even when the complete block was already larger than 64 KiB.
    std::string headers =
        "--BOUNDARY\r\n"
        "Content-Disposition: form-data; name=\"field\"\r\n"
        "X-Large: ";
    headers.append(64 * 1024, 'h');
    headers.append(
        "\r\n\r\nvalue\r\n"
        "--BOUNDARY--\r\n");
    check_failure(headers, "multipart part headers exceed limit");

    // A completed delimiter line with excessive transport-padding must be
    // bounded too; the previous check ran only while the line was incomplete.
    std::string delimiter = "--BOUNDARY";
    delimiter.append(64 * 1024, ' ');
    delimiter.append("\r\n");
    check_failure(delimiter, "multipart delimiter line exceeds limit");

    // Exercise the same completed-line check after a part body, where the
    // delimiter is discovered by the streaming body scanner rather than the
    // initial-boundary path.
    std::string body_delimiter =
        "--BOUNDARY\r\n"
        "Content-Disposition: form-data; name=\"field\"\r\n"
        "\r\n"
        "value\r\n"
        "--BOUNDARY--";
    body_delimiter.append(64 * 1024, ' ');
    body_delimiter.append("\r\n");
    check_failure(body_delimiter, "multipart delimiter line exceeds limit");
}

TEST(Ruvia, multipart_part_and_metadata_limits_are_cumulative) {
    constexpr std::string_view header_value = "Content-Disposition: form-data; name=\"field\"\r\n\r\n";
    std::string body;
    for (std::size_t index = 0; index < 3; ++index) {
        body += "--abc\r\n";
        body += header_value;
        body += "value\r\n";
    }
    body += "--abc--\r\n";

    const auto accepted = std::get<std::vector<ruvia::multipart_part>>(ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_parts_ = 3, .max_metadata_bytes_ = 3 * header_value.size()}));
    EXPECT_EQ(accepted.size(), std::size_t{3});
    const auto too_many = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_parts_ = 2});
    const auto* too_many_failure = std::get_if<ruvia::multipart_parse_error>(&too_many);
    EXPECT_TRUE(too_many_failure != nullptr);
    if (too_many_failure != nullptr) {
        EXPECT_EQ(ruvia::make_http_protocol_error(*too_many_failure).status(), ruvia::http_status::content_too_large);
    }
    const auto too_large = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_metadata_bytes_ = 3 * header_value.size() - 1});
    const auto* too_large_failure = std::get_if<ruvia::multipart_parse_error>(&too_large);
    EXPECT_TRUE(too_large_failure != nullptr);
    if (too_large_failure != nullptr) {
        EXPECT_EQ(ruvia::make_http_protocol_error(*too_large_failure).status(), ruvia::http_status::content_too_large);
    }

    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_parts_ = 2});
    parser.feed(body);
    for (std::size_t index = 0; index < 4; ++index) {
        const auto result_value = parser.poll();
        if (index < 2) {
            EXPECT_TRUE(result_value.holds<ruvia::multipart_stream_part>());
        } else {
            EXPECT_TRUE(result_value.holds<ruvia::multipart_parse_failure>());
        }
    }
}

TEST(Ruvia, multipart_streaming_handles_bytewise_long_syntax_and_false_delimiters) {
    std::string body(16 * 1024, 'p');
    body += "\r\n--abc";
    body.append(16 * 1024, ' ');
    body += "\r\nContent-Disposition: form-data; name=\"field\"\r\nX-Long: ";
    body.append(16 * 1024, 'h');
    body += "\r\n\r\nvalue\r\n--ab";
    body.append(16 * 1024, ' ');
    body += "x\r\n--abc--";
    body.append(16 * 1024, '\t');
    body += "\r\n";

    const auto expected = std::get<std::vector<ruvia::multipart_part>>(ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("abc")}));
    EXPECT_TRUE(!expected.empty());
    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("abc")});
    std::string received;
    std::size_t ended = 0;
    bool done = false;
    for (std::size_t offset = 0; offset < body.size(); ++offset) {
        parser.feed(std::string_view(body).substr(offset, 1));
        for (;;) {
            const auto result_value = parser.poll();
            EXPECT_TRUE(!result_value.holds<ruvia::multipart_parse_failure>());
            if (const auto* part = result_value.get_if<ruvia::multipart_stream_part>()) {
                received += part->body();
                if (part->phase() == ruvia::multipart_chunk_phase::complete || part->phase() == ruvia::multipart_chunk_phase::last) {
                    ++ended;
                }
            } else {
                done = result_value.holds<ruvia::decode_complete>();
                break;
            }
        }
    }
    EXPECT_TRUE(done);
    EXPECT_EQ(ended, std::size_t{1});
    if (!expected.empty()) {
        EXPECT_EQ(std::string_view(received), expected[0].body());
    }
}

TEST(Ruvia, multipart_streaming_preserves_inline_boundary_text_with_transport_padding) {
    // RFC 2046 §5.1.1 and RFC 7578 §4.1 reserve the dash-boundary at the
    // start of a part line, not inline. Composers must omit transport padding,
    // but recipients must accept it when added in transit.
    constexpr std::string_view wire =
        "--form-boundary \t\r\n"
        "Content-Disposition: form-data; name=\"notes\"\r\n\r\n"
        "form-boundary is the label.\r\n"
        "Print --form-boundary-- \t\r\n"
        "Keep --form-boundary \t\r\n"
        "--form-boundary\t \r\n"
        "Content-Disposition: form-data; name=\"caption\"\r\n\r\n"
        "Finished.\r\n\r\n"
        "--form-boundary-- \t";
    constexpr std::array<std::string_view, 2> names{"notes", "caption"};
    constexpr std::array<std::string_view, 2> bodies{
        "form-boundary is the label.\r\nPrint --form-boundary-- \t\r\nKeep --form-boundary \t",
        "Finished.\r\n",
    };
    const ruvia::multipart_parse_options options{.boundary_ = ruvia::test::make_multipart_boundary("form-boundary")};

    // Exercise bytewise input (zero) and each two-chunk partition.
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        SCOPED_TRACE(split);
        ruvia::multipart_parser parser(options);
        std::string received;
        std::size_t index = 0;
        std::size_t offset = 0;
        bool eof = false;
        for (;;) {
            const auto result = parser.poll();
            if (const auto* part = result.get_if<ruvia::multipart_stream_part>()) {
                ASSERT_LT(index, bodies.size());
                EXPECT_EQ(part->name(), names[index]);
                received.append(part->body());
                if (part->phase() == ruvia::multipart_chunk_phase::complete || part->phase() == ruvia::multipart_chunk_phase::last) {
                    EXPECT_EQ(received, bodies[index]);
                    received.clear();
                    ++index;
                    if (index == bodies.size()) {
                        EXPECT_TRUE(eof);
                    }
                }
                continue;
            }
            if (result.holds<ruvia::decode_complete>()) {
                break;
            }
            ASSERT_TRUE(result.holds<ruvia::decode_need_input>());
            ASSERT_FALSE(eof);
            if (offset == wire.size()) {
                parser.finish_input();
                eof = true;
            } else {
                const auto chunk_size = offset == 0 ? split : wire.size() - offset;
                const auto bytes = split == 0 ? 1 : chunk_size;
                parser.feed(wire.substr(offset, bytes));
                offset += bytes;
            }
        }
        EXPECT_EQ(index, bodies.size());
    }
}

TEST(Ruvia, multipart_part_may_end_at_its_header_block) {
    // RFC 2046 section 5.1.1: body-part = MIME-part-headers [CRLF *OCTET]. The
    // CRLF after the header block may be the one that starts the next delimiter,
    // and a body line cannot begin with the dash-boundary, so "--b" at the body
    // start is a delimiter rather than content that swallows the next part.
    constexpr std::string_view body =
        "--b\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n"
        "--b \t\r\nContent-Disposition: form-data; name=\"c\"\r\n\r\nv\r\n"
        "--b\r\nContent-Disposition: form-data; name=\"d\"\r\n\r\n--ax\r\n"
        "--b\r\nContent-Disposition: form-data; name=\"e\"\r\n\r\n--b--";

    const auto parts = std::get<std::vector<ruvia::multipart_part>>(ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("b")}));
    EXPECT_EQ(parts.size(), std::size_t{4});
    if (parts.size() == 4) {
        EXPECT_EQ(parts[0].name(), std::string_view("a"));
        EXPECT_EQ(parts[0].body(), std::string_view(""));
        EXPECT_EQ(parts[1].name(), std::string_view("c"));
        EXPECT_EQ(parts[1].body(), std::string_view("v"));
        EXPECT_EQ(parts[2].name(), std::string_view("d"));
        EXPECT_EQ(parts[2].body(), std::string_view("--ax"));
        EXPECT_EQ(parts[3].name(), std::string_view("e"));
        EXPECT_EQ(parts[3].body(), std::string_view(""));
    }

    for (const std::size_t step : {std::size_t{1}, std::size_t{2}, std::size_t{3}, std::size_t{7}}) {
        ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("b")});
        std::string received;
        std::size_t ended = 0;
        bool done = false;
        const auto drain = [&]() {
            for (;;) {
                const auto result_value = parser.poll();
                EXPECT_TRUE(!result_value.holds<ruvia::multipart_parse_failure>());
                if (const auto* part = result_value.get_if<ruvia::multipart_stream_part>()) {
                    if (part->phase() == ruvia::multipart_chunk_phase::first || part->phase() == ruvia::multipart_chunk_phase::complete) {
                        received += '[';
                        received += part->name();
                        received += ':';
                    }
                    received += part->body();
                    if (part->phase() == ruvia::multipart_chunk_phase::complete || part->phase() == ruvia::multipart_chunk_phase::last) {
                        received += ']';
                        ++ended;
                    }
                } else {
                    done = result_value.holds<ruvia::decode_complete>();
                    return;
                }
            }
        };
        for (std::size_t offset = 0; offset < body.size(); offset += step) {
            parser.feed(body.substr(offset, step));
            drain();
        }
        parser.finish_input();
        drain();
        EXPECT_TRUE(done);
        EXPECT_EQ(ended, std::size_t{4});
        EXPECT_EQ(std::string_view(received), std::string_view("[a:][c:v][d:--ax][e:]"));
    }
}

TEST(Ruvia, multipart_preamble_quota_excludes_the_opening_delimiters_crlf) {
    constexpr std::size_t preamble_limit = 64 * 1024;
    constexpr std::string_view preamble_line = "Notes for the upload.\r\n";
    constexpr std::string_view opening = "\r\n--form \t\r\n";
    std::string preamble;
    while (preamble.size() + preamble_line.size() < preamble_limit) {
        preamble += preamble_line;
    }
    preamble.resize(preamble_limit, 'p');

    const ruvia::multipart_parse_options options{.boundary_ = ruvia::test::make_multipart_boundary("form")};
    for (const auto preamble_bytes : {preamble_limit - 1, preamble_limit}) {
        for (const std::string_view epilogue : {"", "\r\nEnd of form.\r\n"}) {
            SCOPED_TRACE(preamble_bytes);
            SCOPED_TRACE(epilogue);
            std::string wire = preamble.substr(0, preamble_bytes);
            // RFC 2046 §5.1.1 separates the preamble from the opening delimiter
            // with a CRLF. The empty form field is still a real part.
            wire += opening;
            wire += "Content-Disposition: form-data; name=field\r\n\r\n\r\n--form--\t ";
            wire += epilogue;
            const auto buffered = ruvia::parse_multipart_body(wire, options);
            const auto* parts = std::get_if<std::vector<ruvia::multipart_part>>(&buffered);
            ASSERT_NE(parts, nullptr);
            ASSERT_EQ(parts->size(), std::size_t{1});
            EXPECT_EQ(parts->front().name(), "field");
            EXPECT_TRUE(parts->front().body().empty());

            const std::string_view input = wire;
            for (std::size_t opening_bytes = 0; opening_bytes <= opening.size(); ++opening_bytes) {
                SCOPED_TRACE(opening_bytes);
                const auto split = preamble_bytes + opening_bytes;
                ruvia::multipart_parser parser(options);
                parser.feed(input.substr(0, split));
                ASSERT_TRUE(parser.poll().holds<ruvia::decode_need_input>());
                parser.feed(input.substr(split));
                if (epilogue.empty()) {
                    ASSERT_TRUE(parser.poll().holds<ruvia::decode_need_input>());
                    parser.finish_input();
                }
                const auto result = parser.poll();
                const auto* part = result.get_if<ruvia::multipart_stream_part>();
                ASSERT_NE(part, nullptr);
                EXPECT_EQ(part->name(), parts->front().name());
                EXPECT_EQ(part->body(), parts->front().body());
                EXPECT_EQ(part->phase(), ruvia::multipart_chunk_phase::complete);
                EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
            }
        }
    }
}

TEST(Ruvia, multipart_preamble_limit_counts_misleading_and_incomplete_marker_bytes) {
    constexpr std::size_t preamble_limit = 64 * 1024;
    for (const std::string_view misleading : {"-x", "--abx\r\n", "-"}) {
        std::string wire(preamble_limit - 2, 'p');
        wire += "\r\n";
        wire += misleading;
        if (misleading != "-") {
            wire += "\r\n--abc\r\nContent-Disposition: form-data; name=field\r\n\r\nvalue\r\n--abc--\r\n";
        }
        const auto buffered = ruvia::parse_multipart_body(wire, {.boundary_ = ruvia::test::make_multipart_boundary("abc")});
        const auto* buffered_failure = std::get_if<ruvia::multipart_parse_error>(&buffered);
        EXPECT_TRUE(buffered_failure != nullptr);
        if (buffered_failure != nullptr) {
            EXPECT_EQ(ruvia::make_http_protocol_error(*buffered_failure).status(), ruvia::http_status::content_too_large);
        }

        ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("abc")});
        bool failed = false;
        for (std::size_t offset = 0; offset < wire.size() && !failed; ++offset) {
            parser.feed(std::string_view(wire).substr(offset, 1));
            const auto result_value = parser.poll();
            EXPECT_TRUE(!result_value.holds<ruvia::multipart_stream_part>());
            EXPECT_TRUE(!result_value.holds<ruvia::decode_complete>());
            if (const auto* failure = result_value.get_if<ruvia::multipart_parse_failure>()) {
                failed = true;
                EXPECT_EQ(ruvia::make_http_protocol_error(failure->error()).status(), ruvia::http_status::content_too_large);
            }
        }
        if (!failed) {
            parser.finish_input();
            const auto result_value = parser.poll();
            failed = result_value.holds<ruvia::multipart_parse_failure>();
            if (const auto* failure = result_value.get_if<ruvia::multipart_parse_failure>()) {
                EXPECT_EQ(ruvia::make_http_protocol_error(failure->error()).status(), ruvia::http_status::content_too_large);
            }
        }
        EXPECT_TRUE(failed);
    }
}

TEST(Ruvia, multipart_truncated_body_at_eof_fails_without_emitting_partial_part) {
    const std::string truncated = "--abc\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\n" + std::string(64, 'x');
    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("abc")});
    parser.feed(truncated);
    parser.finish_input();
    const auto polled = parser.poll();
    EXPECT_TRUE(!polled.holds<ruvia::multipart_stream_part>());
    EXPECT_TRUE(polled.holds<ruvia::multipart_parse_failure>());
}

TEST(Ruvia, multipart_part_ignores_filename_star_parameter) {
    const std::string body =
        "--b\r\n"
        "Content-Disposition: form-data; name=\"upload\"; filename=\"a.txt\"; filename*=UTF-8''b.txt\r\n"
        "\r\n"
        "data\r\n"
        "--b--\r\n";
    const auto parts = std::get<std::vector<ruvia::multipart_part>>(ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("b")}));
    EXPECT_EQ(parts.size(), std::size_t{1});
    if (!parts.empty()) {
        EXPECT_EQ(parts[0].filename(), std::string_view("a.txt"));
        EXPECT_EQ(parts[0].body(), std::string_view("data"));
    }
}

TEST(Ruvia, multipart_rejects_boundary_line_that_is_not_a_delimiter) {
    for (const std::string_view body : {
             std::string_view("--b\r\nContent-Disposition: form-data; name=\"f\"\r\n\r\nX\r\n--bX\r\nY\r\n--b--\r\n"),
             std::string_view("--b\r\nContent-Disposition: form-data; name=\"f\"\r\n\r\nX\r\n--b-x\r\n--b--\r\n"),
             std::string_view("--b\r\nContent-Disposition: form-data; name=\"f\"\r\n\r\nX\r\n--b \rY\r\n--b--\r\n"),
         }) {
        const auto parsed = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("b")});
        const auto* failure = std::get_if<ruvia::multipart_parse_error>(&parsed);
        EXPECT_TRUE(failure != nullptr && std::string_view(ruvia::make_http_protocol_error(*failure).code()) == "multipart_invalid_delimiter");

        ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("b")});
        parser.feed(body);
        parser.finish_input();
        bool failed = false;
        for (int step = 0; step < 8 && !failed; ++step) {
            const auto result_value = parser.poll();
            failed = result_value.holds<ruvia::multipart_parse_failure>();
            if (result_value.holds<ruvia::decode_complete>()) {
                break;
            }
        }
        EXPECT_TRUE(failed);
    }
}

TEST(Ruvia, multipart_ignores_boundary_like_preamble_and_preserves_ordered_files) {
    std::string storage =
        "--form:files notes for readers\r\n"
        "The files follow.\r\n"
        "--form:files2 are listed below\r\n"
        "--form:files \t\r\n"
        "Content-Disposition: FoRm-DaTa; Filename=\"report\\\"final.txt\"; Name=\"file\\;list\"\r\n"
        "Content-Type: text/plain\r\n\r\n"
        "first file ends with a line break\r\n\r\n"
        "--form:files\r\n"
        "Content-Disposition: form-data; name=\"file;list\"; filename=\"\"\r\n\r\n\r\n"
        "--form:files\r\n"
        "Content-Disposition: form-data; name=\"file;list\"\r\n\r\n"
        "last file has no filename\r\n"
        "--form:files--\r\n"
        "--form:files\r\n"
        "This epilogue is not another part.\r\n";
    const std::string_view wire = storage;
    auto boundary = ruvia::parse_multipart_boundary(std::string(R"(multipart/form-data; boundary="form\:files")"));
    const auto* boundary_value = std::get_if<ruvia::multipart_boundary>(&boundary);
    ASSERT_NE(boundary_value, nullptr);
    const ruvia::multipart_parse_options options{.boundary_ = *boundary_value};
    constexpr std::array<std::string_view, 3> filenames{R"(report"final.txt)", "", ""};
    constexpr std::array<std::string_view, 3> bodies{"first file ends with a line break\r\n", "", "last file has no filename"};
    constexpr std::array<bool, 3> has_filenames{true, true, false};

    auto parsed = ruvia::parse_multipart_body(wire, options);
    auto* parts = std::get_if<std::vector<ruvia::multipart_part>>(&parsed);
    ASSERT_NE(parts, nullptr);
    ASSERT_EQ(parts->size(), bodies.size());
    for (std::size_t index = 0; index < bodies.size(); ++index) {
        EXPECT_EQ((*parts)[index].name(), "file;list");
        EXPECT_EQ((*parts)[index].has_filename(), has_filenames[index]);
        EXPECT_EQ((*parts)[index].filename(), filenames[index]);
        EXPECT_EQ((*parts)[index].body(), bodies[index]);
    }

    std::string receive_buffer(wire.size(), '\0');
    for (std::size_t split = 1; split < wire.size(); ++split) {
        SCOPED_TRACE(split);
        ruvia::multipart_parser parser(options);
        std::string received;
        std::size_t index = 0;
        bool done = false;
        for (const auto chunk : {wire.substr(0, split), wire.substr(split)}) {
            if (done) {
                break;
            }
            // Simulate an I/O buffer being reused as soon as feed() returns.
            std::ranges::copy(chunk, receive_buffer.begin());
            parser.feed(std::string_view(receive_buffer).substr(0, chunk.size()));
            std::ranges::fill(receive_buffer, '\0');
            for (;;) {
                const auto result = parser.poll();
                const auto* part = result.get_if<ruvia::multipart_stream_part>();
                if (part == nullptr) {
                    done = result.holds<ruvia::decode_complete>();
                    ASSERT_TRUE(done || result.holds<ruvia::decode_need_input>());
                    break;
                }
                ASSERT_LT(index, bodies.size());
                EXPECT_EQ(part->name(), "file;list");
                EXPECT_EQ(part->has_filename(), has_filenames[index]);
                EXPECT_EQ(part->filename(), filenames[index]);
                received.append(part->body());
                if (part->phase() == ruvia::multipart_chunk_phase::complete || part->phase() == ruvia::multipart_chunk_phase::last) {
                    EXPECT_EQ(received, bodies[index]);
                    received.clear();
                    ++index;
                }
            }
        }
        EXPECT_TRUE(done);
        EXPECT_EQ(index, bodies.size());
    }

    // Unlike the part body, both escaped parameter values belong to the part.
    const auto escaped_part = std::move(parts->front());
    std::ranges::fill(storage, '#');
    EXPECT_EQ(escaped_part.name(), "file;list");
    EXPECT_EQ(escaped_part.filename(), filenames.front());
}

TEST(Ruvia, multipart_preserves_payload_line_endings_between_padded_delimiters) {
    // RFC 2046 §5.1.1: the boundary's spaces and hyphens are significant,
    // transport padding is not, and the CRLF before a delimiter is framing.
    constexpr std::string_view document =
        "-- form  edge-- \t\t  \r\n"
        "Content-Disposition: form-data; name=first\r\n"
        "Content-Type: application/octet-stream\r\n\r\n"
        "First line\r\n-- form  edge-\r\nLast byte is LF\n"
        "\r\n-- form  edge--\t   \t\r\n"
        "Content-Disposition: form-data; name=second\r\n"
        "Content-Type: application/octet-stream\r\n\r\n"
        "Last byte is CR\r"
        "\r\n-- form  edge----  \t \t  ";
    constexpr std::array<std::string_view, 3> preambles{
        "",
        "\r\n",
        "-- form  edge--more \t\r\n"
        "\r\n"
        "-- form  edge---- \t footer\r\n",
    };
    constexpr std::array<std::string_view, 3> endings{
        "",
        "\r\n",
        "\r\n-- form  edge-- \t\r\nAfter the form.",
    };
    constexpr std::array<std::string_view, 2> names{"first", "second"};
    constexpr std::array<std::string_view, 2> bodies{"First line\r\n-- form  edge-\r\nLast byte is LF\n", "Last byte is CR\r"};
    const ruvia::multipart_parse_options options{.boundary_ = ruvia::test::make_multipart_boundary(" form  edge--")};

    for (const auto preamble : preambles) {
        for (const auto ending : endings) {
            SCOPED_TRACE(preamble.size());
            SCOPED_TRACE(ending.size());
            std::string wire(preamble);
            wire.append(document).append(ending);
            const auto buffered = ruvia::parse_multipart_body(wire, options);
            const auto* parts = std::get_if<std::vector<ruvia::multipart_part>>(&buffered);
            ASSERT_NE(parts, nullptr);
            ASSERT_EQ(parts->size(), bodies.size());
            for (std::size_t index = 0; index < bodies.size(); ++index) {
                EXPECT_EQ((*parts)[index].name(), names[index]);
                EXPECT_EQ((*parts)[index].body(), bodies[index]);
            }

            // The closing CRLF can arrive in pieces, or be absent at EOF.
            const std::array chunks{preamble, document, ending.substr(0, 1), ending.substr(ending.empty() ? 0 : 1)};
            ruvia::multipart_parser parser(options);
            std::size_t next_chunk = 0;
            std::size_t part_index = 0;
            bool eof = false;
            std::string received;
            for (;;) {
                const auto result = parser.poll();
                if (const auto* part = result.get_if<ruvia::multipart_stream_part>()) {
                    ASSERT_LT(part_index, bodies.size());
                    EXPECT_EQ(part->name(), names[part_index]);
                    received.append(part->body());
                    if (part->phase() == ruvia::multipart_chunk_phase::complete || part->phase() == ruvia::multipart_chunk_phase::last) {
                        EXPECT_EQ(received, bodies[part_index]);
                        received.clear();
                        ++part_index;
                    }
                } else if (result.holds<ruvia::decode_complete>()) {
                    EXPECT_EQ(next_chunk, chunks.size());
                    EXPECT_EQ(eof, ending.empty());
                    break;
                } else {
                    ASSERT_TRUE(result.holds<ruvia::decode_need_input>());
                    ASSERT_FALSE(eof);
                    while (next_chunk < chunks.size() && chunks[next_chunk].empty()) {
                        ++next_chunk;
                    }
                    if (next_chunk == chunks.size()) {
                        parser.finish_input();
                        eof = true;
                    } else {
                        parser.feed(chunks[next_chunk++]);
                    }
                }
            }
            EXPECT_EQ(part_index, bodies.size());
        }
    }
}

TEST(Ruvia, multipart_parser_state_and_reset_parse_two_bodies_in_a_row) {
    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("b")});
    EXPECT_EQ(parser.state(), ruvia::decoder_state::active);
    const auto parse_one = [&parser](std::string_view name, std::string_view value) {
        std::string body = "--b\r\nContent-Disposition: form-data; name=\"";
        body.append(name);
        body.append("\"\r\n\r\n");
        body.append(value);
        body.append("\r\n--b--\r\n");
        parser.feed(body);
        parser.finish_input();
        std::string received;
        for (;;) {
            const auto result = parser.poll();
            EXPECT_TRUE(!result.holds<ruvia::multipart_parse_failure>());
            const auto* part = result.get_if<ruvia::multipart_stream_part>();
            if (part == nullptr) {
                EXPECT_TRUE(result.holds<ruvia::decode_complete>());
                break;
            }
            EXPECT_EQ(part->name(), name);
            received += part->body();
        }
        return received;
    };

    EXPECT_EQ(parse_one("first", "one"), std::string("one"));
    EXPECT_EQ(parser.state(), ruvia::decoder_state::finished);
    parser.reset();
    EXPECT_EQ(parser.state(), ruvia::decoder_state::active);
    EXPECT_EQ(parse_one("second", "two"), std::string("two"));
    EXPECT_EQ(parser.state(), ruvia::decoder_state::finished);

    parser.reset();
    parser.feed("--b\r\nContent-Disposition: form-data; name=\"cut\"\r\n\r\ntruncated");
    parser.finish_input();
    const auto failed = parser.poll();
    EXPECT_TRUE(failed.holds<ruvia::multipart_parse_failure>());
    EXPECT_EQ(parser.state(), ruvia::decoder_state::failed);
    parser.reset();
    EXPECT_EQ(parser.state(), ruvia::decoder_state::active);
    EXPECT_EQ(parse_one("third", "three"), std::string("three"));
}

// Quoted names and boundaries in a multipart body, and the delimiter terminator each form requires.

TEST(Ruvia, multipart_boundary_quoted_with_mime_special) {
    const std::string_view content_type_value = R"(multipart/form-data; boundary="a:b")";
    const auto result_value = ruvia::parse_multipart_boundary(content_type_value);
    EXPECT_TRUE(std::get_if<ruvia::multipart_boundary>(&result_value) != nullptr);
    EXPECT_EQ(std::get<ruvia::multipart_boundary>(result_value).value(), std::string_view("a:b"));
}

TEST(Ruvia, multipart_part_fields_unfold_mime_continuations) {
    std::string wire =
        "--abc\r\n"
        "Content-Disposition: form-data;\r\n name=\"first\";\r\n\tfilename=\"first \r\n\tfile.txt\"\r\n"
        "Content-Type:\r\n text/plain\r\n\r\n"
        "one\r\n"
        "--abc\r\n"
        "Content-Disposition: form-data; name=second\r\n"
        "Content-Type: text/plain;\r\n charset=utf-8\r\n\r\n"
        "two\r\n"
        "--abc\r\n"
        "Content-Disposition: form-data; name=third\r\n"
        "Content-Type: application/json\r\n\r\n"
        "three\r\n"
        "--abc--\r\n";
    const std::array<std::string_view, 3> names{"first", "second", "third"};
    const std::array<std::string_view, 3> types{"text/plain", "text/plain; charset=utf-8", "application/json"};
    const std::array<std::string_view, 3> bodies{"one", "two", "three"};

    auto parsed = std::get<std::vector<ruvia::multipart_part>>(ruvia::parse_multipart_body(wire, {.boundary_ = ruvia::test::make_multipart_boundary("abc")}));
    EXPECT_EQ(parsed.size(), names.size());
    for (std::size_t index = 0; index < parsed.size() && index < names.size(); ++index) {
        const auto& part = parsed[index];
        EXPECT_EQ(part.name(), names[index]);
        EXPECT_EQ(part.content_type(), types[index]);
        EXPECT_EQ(part.body(), bodies[index]);
    }
    if (!parsed.empty()) {
        EXPECT_EQ(parsed[0].filename(), std::string_view("first \tfile.txt"));
    }

    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("abc")});
    std::array<std::string, 3> streamed;
    std::size_t part_index = 0;
    bool done = false;
    for (std::size_t offset = 0; offset < wire.size() && !done; ++offset) {
        parser.feed(std::string_view(wire).substr(offset, 1));
        for (;;) {
            const auto result = parser.poll();
            EXPECT_TRUE(!result.holds<ruvia::multipart_parse_failure>());
            if (const auto* part = result.get_if<ruvia::multipart_stream_part>()) {
                EXPECT_TRUE(part_index < names.size());
                if (part_index < names.size()) {
                    EXPECT_EQ(part->name(), names[part_index]);
                    EXPECT_EQ(part->content_type(), types[part_index]);
                    streamed[part_index].append(part->body());
                }
                if (part->phase() == ruvia::multipart_chunk_phase::complete || part->phase() == ruvia::multipart_chunk_phase::last) {
                    ++part_index;
                }
                continue;
            }
            done = result.holds<ruvia::decode_complete>();
            break;
        }
    }
    EXPECT_TRUE(done);
    EXPECT_EQ(part_index, names.size());
    for (std::size_t index = 0; index < streamed.size(); ++index) {
        EXPECT_EQ(std::string_view(streamed[index]), bodies[index]);
    }

    // Folded Content-Type values outlive the parser and survive moves even when
    // their normalized spelling fits the string's small inline buffer.
    auto moved = std::move(parsed);
    wire.assign(wire.size(), '#');
    if (moved.size() == names.size()) {
        EXPECT_EQ(moved[0].content_type(), types[0]);
        EXPECT_EQ(moved[1].content_type(), types[1]);
    }
}

TEST(Ruvia, multipart_part_structured_fields_allow_mime_comments) {
    constexpr std::string_view content_type = R"mime(text (payload; ignored) / plain; charset (nested (comment \))) = "utf-8"; profile="(literal;value)")mime";
    std::string wire =
        "--abc\r\n"
        "Content-Disposition: (start) form-data (separator; comment); name (attribute) = \"note\";\r\n"
        " filename = \"hello (;world).txt\" (end)\r\n"
        "Content-Type: ";
    wire.append(content_type);
    wire.append("\r\n\r\nhello\r\n--abc--\r\n");

    const auto parsed = ruvia::parse_multipart_body(wire, {.boundary_ = ruvia::test::make_multipart_boundary("abc")});
    const auto* parts = std::get_if<std::vector<ruvia::multipart_part>>(&parsed);
    ASSERT_NE(parts, nullptr);
    ASSERT_EQ(parts->size(), 1U);
    EXPECT_EQ(parts->front().name(), "note");
    EXPECT_EQ(parts->front().filename(), "hello (;world).txt");
    EXPECT_EQ(parts->front().content_type(), content_type);
    EXPECT_EQ(parts->front().body(), "hello");

    ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("abc")});
    std::string body;
    for (const char& byte : wire) {
        parser.feed(std::string_view(&byte, 1));
        for (;;) {
            const auto result = parser.poll();
            if (const auto* part = result.get_if<ruvia::multipart_stream_part>()) {
                EXPECT_EQ(part->name(), "note");
                EXPECT_EQ(part->filename(), "hello (;world).txt");
                EXPECT_EQ(part->content_type(), content_type);
                body.append(part->body());
                continue;
            }
            ASSERT_TRUE(result.holds<ruvia::decode_need_input>() || result.holds<ruvia::decode_complete>());
            break;
        }
    }
    EXPECT_TRUE(parser.poll().holds<ruvia::decode_complete>());
    EXPECT_EQ(body, "hello");
}

TEST(Ruvia, multipart_unfolding_preserves_wire_limits_and_field_validation) {
    const std::string headers =
        "Content-Disposition: form-data;\r\n name=field\r\n"
        "Content-Type: text/plain;\r\n charset=utf-8\r\n\r\n";
    const std::string wire = "--abc\r\n" + headers + "value\r\n--abc--\r\n";
    const auto accepted = std::get<std::vector<ruvia::multipart_part>>(ruvia::parse_multipart_body(wire, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_metadata_bytes_ = headers.size()}));
    EXPECT_EQ(accepted.size(), std::size_t{1});
    const auto oversized = ruvia::parse_multipart_body(wire, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_metadata_bytes_ = headers.size() - 1});
    const auto* oversized_failure = std::get_if<ruvia::multipart_parse_error>(&oversized);
    EXPECT_TRUE(oversized_failure != nullptr);
    if (oversized_failure != nullptr) {
        EXPECT_TRUE(ruvia::make_http_protocol_error(*oversized_failure).status() == ruvia::http_status::content_too_large);
    }
    ruvia::multipart_parser limited({.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_metadata_bytes_ = headers.size() - 1});
    limited.feed(wire);
    limited.finish_input();
    const auto limited_result = limited.poll();
    const auto* limited_failure = limited_result.get_if<ruvia::multipart_parse_failure>();
    EXPECT_TRUE(limited_failure != nullptr);
    if (limited_failure != nullptr) {
        EXPECT_TRUE(ruvia::make_http_protocol_error(limited_failure->error()).status() == ruvia::http_status::content_too_large);
    }

    for (const std::string_view invalid : {" Content-Disposition: form-data; name=field", "Content-Disposition: form-data;\n name=field", "Content-Disposition: form-data;\r name=field", "Content-Disposition: form-data; name=field\r\n Content-Type: text/plain", "Content-Disposition: form-data; name=field\r\nContent-Disposition:\r\n form-data; name=other"}) {
        const std::string malformed = "--abc\r\n" + std::string(invalid) + "\r\n\r\nvalue\r\n--abc--\r\n";
        const auto buffered = ruvia::parse_multipart_body(malformed, {.boundary_ = ruvia::test::make_multipart_boundary("abc")});
        EXPECT_TRUE(std::get_if<ruvia::multipart_parse_error>(&buffered) != nullptr);
        ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("abc")});
        parser.feed(malformed);
        parser.finish_input();
        const auto streamed = parser.poll();
        const auto repeated = parser.poll();
        const auto* streamed_failure = streamed.get_if<ruvia::multipart_parse_failure>();
        const auto* repeated_failure = repeated.get_if<ruvia::multipart_parse_failure>();
        EXPECT_TRUE(streamed_failure != nullptr);
        EXPECT_TRUE(repeated_failure != nullptr);
        if (streamed_failure != nullptr && repeated_failure != nullptr) {
            EXPECT_EQ(std::string_view(ruvia::make_http_protocol_error(streamed_failure->error()).what()), std::string_view(ruvia::make_http_protocol_error(repeated_failure->error()).what()));
        }
    }
}

namespace {

using ruvia::http_parse_error;
using ruvia::http_protocol_error;
using ruvia::http_reason_phrase;
using ruvia::make_http_protocol_error;

template <typename value_type>
constexpr bool can_construct_received_status = requires(value_type value) { ruvia::http_received_status::try_from_value(value); };

enum received_status_enum : unsigned { received_ok = 200 };

static_assert(can_construct_received_status<std::int64_t>);
static_assert(can_construct_received_status<std::uint64_t>);
static_assert(can_construct_received_status<char>);
static_assert(can_construct_received_status<bool>);
static_assert(!can_construct_received_status<float>);
static_assert(!can_construct_received_status<double>);
static_assert(!can_construct_received_status<long double>);
static_assert(!can_construct_received_status<received_status_enum>);

}  // namespace

TEST(Ruvia, http_status_code_validates_the_wire_value_boundary) {
    EXPECT_TRUE(ruvia::http_status_code::try_from_value(100) == ruvia::http_status::continue_);
    EXPECT_TRUE(ruvia::http_status_code::try_from_value(599) == ruvia::http_status_code(599));
    EXPECT_TRUE(!ruvia::http_status_code::try_from_value(99).has_value());
    EXPECT_TRUE(!ruvia::http_status_code::try_from_value(600).has_value());

    bool threw = false;
    try {
        (void)ruvia::http_status_code(600);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    EXPECT_TRUE(threw);
}

TEST(Ruvia, http_status_code_rejects_original_integers_before_wire_narrowing) {
    const auto check_rejected = [&](auto input) {
        EXPECT_TRUE(!ruvia::http_status_code::is_valid_value(input));
        EXPECT_TRUE(!ruvia::http_status_code::try_from_value(input).has_value());
        bool threw = false;
        try {
            (void)ruvia::http_status_code(input);
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        EXPECT_TRUE(threw);
    };
    check_rejected(std::int64_t{65736});
    check_rejected(std::int64_t{-65336});
    check_rejected((std::numeric_limits<std::int64_t>::min)());
    check_rejected((std::numeric_limits<std::int64_t>::max)());
    check_rejected(std::uint64_t{65736});
    check_rejected((std::numeric_limits<std::uint64_t>::max)());

    EXPECT_TRUE(ruvia::http_status_code::try_from_value(std::int64_t{100}) == ruvia::http_status::continue_);
    EXPECT_TRUE(ruvia::http_status_code::try_from_value(std::uint64_t{599}) == ruvia::http_status_code(599));
}

TEST(Ruvia, http_received_status_rejects_original_integers_before_wire_narrowing) {
    for (const auto value : {std::int64_t{-1}, std::int64_t{-65336}, std::int64_t{1000}, std::int64_t{65736}, std::int64_t{4'294'967'496}, (std::numeric_limits<std::int64_t>::min)(), (std::numeric_limits<std::int64_t>::max)()}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(ruvia::http_received_status::try_from_value(value).has_value());
    }
    for (const auto value : {std::uint64_t{1000}, std::uint64_t{65736}, std::uint64_t{4'294'967'496}, (std::numeric_limits<std::uint64_t>::max)() - 65'335, (std::numeric_limits<std::uint64_t>::max)()}) {
        SCOPED_TRACE(value);
        EXPECT_FALSE(ruvia::http_received_status::try_from_value(value).has_value());
    }
}

TEST(Ruvia, http_received_status_preserves_every_three_digit_value_and_its_semantics) {
    for (std::uint64_t value = 0; value <= 999; ++value) {
        SCOPED_TRACE(value);
        const auto received = ruvia::http_received_status::try_from_value(value);
        ASSERT_TRUE(received.has_value());
        EXPECT_EQ(received->value(), value);
        const auto expected = value >= 100 && value <= 599 ? ruvia::http_status_code(value) : ruvia::http_status::internal_server_error;
        EXPECT_EQ(received->status(), expected);
    }
}

TEST(Ruvia, http_reason_phrase_is_conventional_http1_presentation) {
    EXPECT_EQ(http_reason_phrase(ruvia::http_status::ok), std::string_view("OK"));
    EXPECT_EQ(http_reason_phrase(ruvia::http_status::not_found), std::string_view("Not Found"));
    EXPECT_EQ(http_reason_phrase(ruvia::http_status::content_too_large), std::string_view("Content Too Large"));
    EXPECT_EQ(http_reason_phrase(ruvia::http_status::internal_server_error), std::string_view("Internal Server Error"));
    EXPECT_EQ(http_reason_phrase(ruvia::http_status::reset_content), std::string_view("Reset Content"));
    EXPECT_EQ(http_reason_phrase(ruvia::http_status::bad_gateway), std::string_view("Bad Gateway"));
    EXPECT_EQ(http_reason_phrase(ruvia::http_status::gateway_timeout), std::string_view("Gateway Timeout"));
}

TEST(Ruvia, http_reason_phrase_does_not_mislabel_extension_statuses) {
    // 104 is still a temporary draft registration, so its unstable name is not
    // promoted into the framework's stable public vocabulary.
    EXPECT_TRUE(http_reason_phrase(ruvia::http_status_code(104)).empty());
    EXPECT_TRUE(http_reason_phrase(ruvia::http_status_code(299)).empty());
    EXPECT_TRUE(http_reason_phrase(ruvia::http_status_code(499)).empty());
    EXPECT_TRUE(http_reason_phrase(ruvia::http_status_code(599)).empty());
}

TEST(Ruvia, http_protocol_error_owns_bounded_diagnostic_without_allocation) {
    std::string source_value(200, 'x');
    const http_protocol_error error(ruvia::http_status::content_too_large, ruvia::static_text{"body_too_large"}, source_value);
    source_value.assign(200, 'y');

    EXPECT_EQ(error.status(), ruvia::http_status::content_too_large);
    EXPECT_EQ(error.code(), std::string_view("body_too_large"));
    const auto diagnostic = std::string_view(error.what());
    EXPECT_EQ(diagnostic.size(), std::size_t{127});
    EXPECT_TRUE(diagnostic.find_first_not_of('x') == std::string_view::npos);
}

TEST(Ruvia, http_protocol_error_truncates_diagnostic_at_utf8_boundaries) {
    constexpr std::string_view character = "\xe4\xb8\xad";
    const std::string fitting_prefix(124, 'x');
    const std::string fitting = fitting_prefix + std::string(character);
    const ruvia::static_text code{"invalid_request"};
    const http_protocol_error exact(ruvia::http_status::bad_request, code, fitting + "x");
    EXPECT_EQ(std::string_view(exact.what()), fitting);

    const std::string crossing_prefix(125, 'x');
    const http_protocol_error crossing(ruvia::http_status::bad_request, code, crossing_prefix + std::string(character));
    EXPECT_EQ(std::string_view(crossing.what()), crossing_prefix);

    const http_protocol_error malformed(ruvia::http_status::bad_request, code, "invalid \xe4\xff suffix");
    EXPECT_EQ(std::string_view(malformed.what()), "invalid ");
}

TEST(Ruvia, parse_error_status_mapping) {
    // Size limits map to their specific statuses.
    EXPECT_EQ(make_http_protocol_error(http_parse_error::header_too_large).status(), ruvia::http_status::request_header_fields_too_large);
    EXPECT_EQ(make_http_protocol_error(http_parse_error::uri_too_long).status(), ruvia::http_status::uri_too_long);
    EXPECT_EQ(make_http_protocol_error(http_parse_error::unsupported_transfer_encoding).status(), ruvia::http_status::not_implemented);
    EXPECT_EQ(make_http_protocol_error(http_parse_error::unsupported_http_version).status(), ruvia::http_status::http_version_not_supported);
    // Everything else is a 400 Bad Request.
    EXPECT_EQ(make_http_protocol_error(http_parse_error::missing_host).status(), ruvia::http_status::bad_request);
    EXPECT_EQ(make_http_protocol_error(http_parse_error::invalid_connection).status(), ruvia::http_status::bad_request);
    EXPECT_EQ(make_http_protocol_error(http_parse_error::invalid_upgrade).status(), ruvia::http_status::bad_request);
    EXPECT_EQ(make_http_protocol_error(http_parse_error::conflicting_content_length).status(), ruvia::http_status::bad_request);
}

TEST(Ruvia, http_connect_udp_default_template_roundtrip_and_target_rejection) {
    for (const auto host : {"example.test", "192.0.2.6", "2001:db8::42"}) {
        const auto path = ruvia::format_http_connect_udp_path({.host_ = host, .port_ = 443});
        EXPECT_TRUE((path.index() == 0));
        const auto target = ruvia::parse_http_connect_udp_path(std::get<0>(path));
        EXPECT_TRUE((target.index() == 0) && std::get<0>(target).host_ == host && std::get<0>(target).port_ == 443);
    }
    EXPECT_TRUE((ruvia::format_http_connect_udp_path({.host_ = "fe80::1%eth0", .port_ = 80}).index() != 0));
    EXPECT_TRUE((ruvia::format_http_connect_udp_path({.host_ = "[::1]", .port_ = 80}).index() != 0));
    EXPECT_TRUE((ruvia::format_http_connect_udp_path({.host_ = "example.test", .port_ = 0}).index() != 0));
    EXPECT_TRUE((ruvia::parse_http_connect_udp_path("/.well-known/masque/udp/2001:db8::42/443/").index() != 0));
    EXPECT_TRUE((ruvia::parse_http_connect_udp_path("/.well-known/masque/udp/host/65536/").index() != 0));
}
TEST(Ruvia, http_connect_udp_default_template_decodes_port_digits_before_validation) {
    const auto target = ruvia::parse_http_connect_udp_path("/.well-known/masque/udp/2001%3Adb8%3A%3A42/%344%33/");
    ASSERT_TRUE(std::holds_alternative<ruvia::http_connect_udp_target>(target));
    EXPECT_EQ(std::get<0>(target).host_, "2001:db8::42");
    EXPECT_EQ(std::get<0>(target).port_, 443);

    for (const auto path : {"/.well-known/masque/udp/example.test/%30/", "/.well-known/masque/udp/example.test/6553%36/"}) {
        const auto rejected = ruvia::parse_http_connect_udp_path(path);
        ASSERT_TRUE(std::holds_alternative<ruvia::http_connect_udp_error>(rejected));
        EXPECT_EQ(std::get<ruvia::http_connect_udp_error>(rejected), ruvia::http_connect_udp_error::invalid_target);
    }
}

TEST(Ruvia, http_connect_udp_default_template_requires_target_segments) {
    constexpr std::string_view prefix = "/.well-known/masque/udp/";
    for (std::size_t size = 0; size <= prefix.size(); ++size) {
        const auto parsed_value = ruvia::parse_http_connect_udp_path(prefix.substr(0, size));
        EXPECT_TRUE(std::get_if<ruvia::http_connect_udp_error>(&parsed_value) != nullptr);
        if (const auto* error = std::get_if<ruvia::http_connect_udp_error>(&parsed_value)) {
            EXPECT_TRUE(*error == ruvia::http_connect_udp_error::invalid_path);
        }
    }
    for (const auto path : {"/.well-known/masque/udp//", "/.well-known/masque/udp/host/", "/.well-known/masque/udp/host/443", "/.well-known/masque/udp/host/443/extra/"}) {
        const auto parsed_value = ruvia::parse_http_connect_udp_path(path);
        EXPECT_TRUE(std::get_if<ruvia::http_connect_udp_error>(&parsed_value) != nullptr);
    }
}
TEST(Ruvia, http_connect_udp_upgrade_handshake_requires_capsule_negotiation) {
    const std::array fields{ruvia::http_header_view{"Host", "example.test"}, ruvia::http_header_view{"Connection", "Upgrade"}, ruvia::http_header_view{"Upgrade", "connect-udp"}, ruvia::http_header_view{"Capsule-Protocol", "?1;version=1"}};
    EXPECT_EQ(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http11, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = fields}), ruvia::http_connect_udp_status::valid);
    EXPECT_EQ(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http11, ruvia::http_status::switching_protocols, fields), ruvia::http_connect_udp_status::valid);
    EXPECT_NE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http10, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = fields}), ruvia::http_connect_udp_status::valid);
    EXPECT_NE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http11, {.method_ = "CONNECT", .authority_ = "example.test", .target_ = "/proxy", .headers_ = fields}), ruvia::http_connect_udp_status::valid);
    EXPECT_NE(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http11, ruvia::http_status::ok, fields), ruvia::http_connect_udp_status::valid);
    EXPECT_TRUE(!ruvia::parse_http_capsule_protocol("?1, ?0").has_value());
    EXPECT_TRUE(!ruvia::parse_http_capsule_protocol("true").has_value());
    const auto disabled = ruvia::parse_http_capsule_protocol("?0");
    EXPECT_TRUE(disabled.has_value() && !*disabled);
    const std::array bad_resp{ruvia::http_header_view{"Upgrade", "websocket"}};
    const auto resp_err = ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http11, ruvia::http_status::switching_protocols, bad_resp);
    EXPECT_EQ(resp_err, ruvia::http_connect_udp_status::invalid_response);
    const auto abs_req = ruvia::make_http_request("GET", "https://example.test/.well-known/masque/udp/192.0.2.1/443/", fields, {});
    EXPECT_EQ(ruvia::validate_http_connect_udp_request(abs_req), ruvia::http_connect_udp_status::valid);
    const auto abs_query_req = ruvia::make_http_request("GET", "https://example.test/.well-known/masque/udp/192.0.2.1/443/?target=1", fields, {});
    EXPECT_EQ(ruvia::validate_http_connect_udp_request(abs_query_req), ruvia::http_connect_udp_status::valid);
}
TEST(Ruvia, http_udp_capsule_session_checks_context_size_and_half_close) {
    ruvia::http_datagram_session session;
    const std::string payload = "udp";
    const auto plan = session.prepare_datagram(ruvia::http_datagram_mode::connect_udp, ruvia::as_bytes(payload));
    EXPECT_TRUE(plan.index() == 0);
    std::string wire(ruvia::as_chars(std::get<0>(plan).prefix()));
    wire.append(payload);
    std::string capsule;
    struct capsule_capture final {
        std::string& bytes_;
        bool datagram_{true};
    } captured{capsule};
    ruvia::http_capsule_decoder decoder;
    const auto status = decoder.feed(ruvia::as_bytes(wire), true, [](void* context, ruvia::http_capsule_event event) {
        auto& capture = *static_cast<capsule_capture*>(context);
        capture.datagram_ = capture.datagram_ && event.type_ == ruvia::http_datagram_capsule_type;
        if (!event.payload_.empty()) {
            capture.bytes_.append(ruvia::as_chars(event.payload_));
        }
    }, &captured);
    EXPECT_TRUE(captured.datagram_);
    EXPECT_TRUE(status.holds<ruvia::decode_complete>());
    const auto value = std::string_view(capsule);
    const auto received = session.receive_datagram(ruvia::http_datagram_mode::connect_udp, ruvia::as_bytes(value));
    EXPECT_TRUE(received.index() == 0 && std::get<0>(received));
    EXPECT_TRUE(ruvia::as_chars(*std::get<0>(received)) == payload);
    capsule[0] = 2;
    const auto dropped = session.receive_datagram(ruvia::http_datagram_mode::connect_udp, ruvia::as_bytes(value));
    EXPECT_TRUE(dropped.index() == 0 && !std::get<0>(dropped));
    const std::string too_large(65528, 'x');
    EXPECT_TRUE(session.prepare_datagram(ruvia::http_datagram_mode::connect_udp, ruvia::as_bytes(too_large)).index() != 0);
    session.close_send();
    session.close_receive();
    EXPECT_TRUE(session.prepare_datagram(ruvia::http_datagram_mode::connect_udp, ruvia::as_bytes(payload)).index() != 0);
    const auto closed = session.receive_datagram(ruvia::http_datagram_mode::connect_udp, ruvia::as_bytes(value));
    EXPECT_TRUE(closed.index() == 0 && !std::get<0>(closed));
}

TEST(Ruvia, http_connect_udp_response_preparation_owns_required_fields_and_http1_upgrade_framing) {
    ruvia::http_response response;
    response.status(ruvia::http_status::created);
    response.header("X-Proxy", "test");
    auto prepared = ruvia::prepare_http_connect_udp_response(std::move(response), ruvia::http_protocol_version::http11);
    EXPECT_TRUE((prepared.index() == 0));
    if (prepared.index() == 0) {
        EXPECT_TRUE(std::get<0>(prepared).header("capsule-protocol") == "?1");
        EXPECT_TRUE(std::get<0>(prepared).header("x-proxy") == "test");
        EXPECT_TRUE(std::get<0>(prepared).status() == ruvia::http_status::switching_protocols);
        const auto plan = ruvia::prepare_http1_connect_udp_response_head(std::get<0>(prepared));
        ASSERT_TRUE(std::holds_alternative<ruvia::http1_response_head_plan>(plan));
        ruvia::http_response_head_buffer head;
        ASSERT_TRUE(std::holds_alternative<std::monostate>(ruvia::append_http1_response_head(std::get<0>(prepared), head, std::get<ruvia::http1_response_head_plan>(plan))));
        EXPECT_TRUE(head.view().starts_with("HTTP/1.1 101 "));
        EXPECT_TRUE(head.view().find("Connection: Upgrade\r\n") != std::string_view::npos);
        EXPECT_TRUE(head.view().find("Content-Length:") == std::string_view::npos);
        EXPECT_TRUE(head.view().find("Transfer-Encoding:") == std::string_view::npos);
    }
    ruvia::http_response parameterized;
    parameterized.status(ruvia::http_status::ok);
    parameterized.header("Capsule-Protocol", "?1;version=1");
    auto prepared_param = ruvia::prepare_http_connect_udp_response(std::move(parameterized), ruvia::http_protocol_version::http2);
    EXPECT_TRUE(prepared_param.index() == 0);
    if (prepared_param.index() == 0) {
        EXPECT_EQ(std::get<0>(prepared_param).header("capsule-protocol").value_or(""), "?1;version=1");
    }
    for (const auto field : {"Content-Length", "Transfer-Encoding", "Content-Type", "Content-Encoding", "Connection", "Upgrade", "Trailer"}) {
        ruvia::http_response invalid;
        invalid.header(field, field == std::string_view("Content-Length") ? "0" : (field == std::string_view("Content-Type") ? "application/octet-stream" : "test"));
        EXPECT_TRUE((ruvia::prepare_http_connect_udp_response(std::move(invalid), ruvia::http_protocol_version::http11).index() != 0));
    }
    ruvia::http_response disabled;
    disabled.header("Capsule-Protocol", "?0");
    EXPECT_TRUE((ruvia::prepare_http_connect_udp_response(std::move(disabled), ruvia::http_protocol_version::http11).index() != 0));
    ruvia::http_response content;
    content.body("forbidden");
    EXPECT_TRUE((ruvia::prepare_http_connect_udp_response(std::move(content), ruvia::http_protocol_version::http11).index() != 0));
    // Only the 101 head prepare_http_connect_udp_response() produces has an HTTP/1 plan.
    ruvia::http_response unprepared;
    unprepared.status(ruvia::http_status::ok);
    EXPECT_TRUE(std::holds_alternative<ruvia::http_response_head_error>(ruvia::prepare_http1_connect_udp_response_head(unprepared)));
}

TEST(Ruvia, http_connect_udp_http1_request_preparation_generates_upgrade_without_message_content) {
    std::array<char, 4096> buffer;
    const std::array fields_value{ruvia::http_header_view{"Capsule-Protocol", "?1"}, ruvia::http_header_view{"X-Proxy", "test"}};
    const auto origin = ruvia::http_origin_view::https({.host_ = "[::1]", .port_ = 8443});
    auto result_value = ruvia::prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp", .headers_ = fields_value}, buffer);
    const auto* const prepared = std::get_if<ruvia::prepared_http1_client_request>(&result_value);
    EXPECT_TRUE(prepared != nullptr);
    if (prepared != nullptr) {
        const auto head = prepared->head();
        EXPECT_TRUE(head.starts_with("GET /udp HTTP/1.1\r\n"));
        EXPECT_TRUE(head.find("Host: [::1]:8443\r\n") != std::string_view::npos);
        EXPECT_TRUE(head.find("Upgrade: connect-udp\r\n") != std::string_view::npos);
        EXPECT_TRUE(head.find("Content-Length:") == std::string_view::npos);
        EXPECT_TRUE(head.find("Transfer-Encoding:") == std::string_view::npos);
    }
    auto missing = ruvia::prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp"}, buffer);
    EXPECT_TRUE(std::holds_alternative<ruvia::http1_client_request_prepare_error>(missing));
    const std::array invalid{ruvia::http_header_view{"Capsule-Protocol", "?0"}};
    auto disabled = ruvia::prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp", .headers_ = invalid}, buffer);
    EXPECT_TRUE(std::holds_alternative<ruvia::http1_client_request_prepare_error>(disabled));
    auto bad_target = ruvia::prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "relative", .headers_ = fields_value}, buffer);
    EXPECT_TRUE(std::holds_alternative<ruvia::http1_client_request_prepare_error>(bad_target) && std::get<ruvia::http1_client_request_prepare_error>(bad_target) == ruvia::http1_client_request_prepare_error::invalid_target);
    const std::array with_host{fields_value[0], ruvia::http_header_view{"Host", "[::1]:8443"}};
    auto managed_host = ruvia::prepare_http1_client_request(origin, {.protocol_ = "connect-udp", .target_ = "/udp", .headers_ = with_host}, buffer);
    EXPECT_TRUE(std::holds_alternative<ruvia::http1_client_request_prepare_error>(managed_host) && std::get<ruvia::http1_client_request_prepare_error>(managed_host) == ruvia::http1_client_request_prepare_error::host_header_managed_by_writer);
}

TEST(Ruvia, http_connect_udp_http2_uses_extended_connect_without_upgrade_fields) {
    const std::array fields{ruvia::http_header_view{"capsule-protocol", "?1"}};
    const ruvia::http_request_head_view request{.method_ = "CONNECT", .protocol_ = "connect-udp", .scheme_ = "https", .authority_ = "example.test", .target_ = "/proxy", .headers_ = fields};
    EXPECT_EQ(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, request), ruvia::http_connect_udp_status::valid);
    auto invalid = request;
    invalid.method_ = "GET";
    EXPECT_NE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, invalid), ruvia::http_connect_udp_status::valid);
    invalid = request;
    invalid.protocol_ = "websocket";
    EXPECT_NE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, invalid), ruvia::http_connect_udp_status::valid);
    invalid = request;
    invalid.scheme_ = "";
    EXPECT_NE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, invalid), ruvia::http_connect_udp_status::valid);
    const std::array upgrade_fields{fields[0], ruvia::http_header_view{"connection", "upgrade"}, ruvia::http_header_view{"upgrade", "connect-udp"}};
    invalid = request;
    invalid.headers_ = upgrade_fields;
    EXPECT_NE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, invalid), ruvia::http_connect_udp_status::valid);
    EXPECT_EQ(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::ok, fields), ruvia::http_connect_udp_status::valid);
    EXPECT_NE(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::switching_protocols, fields), ruvia::http_connect_udp_status::valid);
    EXPECT_NE(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::ok, upgrade_fields), ruvia::http_connect_udp_status::valid);

    ruvia::http_response response;
    response.status(ruvia::http_status::created);
    auto prepared = ruvia::prepare_http_connect_udp_response(std::move(response), ruvia::http_protocol_version::http2);
    EXPECT_TRUE(prepared.index() == 0);
    if (prepared.index() == 0) {
        EXPECT_TRUE(std::get<0>(prepared).status() == ruvia::http_status::created);
        EXPECT_TRUE(std::get<0>(prepared).header("capsule-protocol") == "?1");
        EXPECT_TRUE(!std::get<0>(prepared).header("connection").has_value());
        EXPECT_TRUE(!std::get<0>(prepared).header("upgrade").has_value());
    }
}

TEST(Ruvia, http_connect_udp_recipient_treats_capsule_protocol_as_optional) {
    const std::array upgrade{ruvia::http_header_view{"Host", "example.test"}, ruvia::http_header_view{"Connection", "Upgrade"}, ruvia::http_header_view{"Upgrade", "connect-udp"}};
    EXPECT_EQ(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http11, {.authority_ = "example.test", .target_ = "/proxy", .headers_ = upgrade}), ruvia::http_connect_udp_status::valid);
    EXPECT_EQ(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http11, ruvia::http_status::switching_protocols, std::span<const ruvia::http_header_view>(upgrade).subspan(1)), ruvia::http_connect_udp_status::valid);
    for (const auto value : {"1", "?0", "\"yes\""}) {
        const std::array ignored{ruvia::http_header_view{"Capsule-Protocol", value}};
        const ruvia::http_request_head_view request{.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "example.test", .target_ = "/proxy", .headers_ = ignored};
        EXPECT_EQ(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, request), ruvia::http_connect_udp_status::valid);
        EXPECT_EQ(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::ok, ignored), ruvia::http_connect_udp_status::valid);
    }
    const std::array duplicate{ruvia::http_header_view{"Capsule-Protocol", "?1"}, ruvia::http_header_view{"Capsule-Protocol", "?1"}};
    EXPECT_EQ(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::ok, duplicate), ruvia::http_connect_udp_status::valid);
    EXPECT_EQ(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::ok, std::span<const ruvia::http_header_view>{}), ruvia::http_connect_udp_status::valid);
}

TEST(Ruvia, http_connect_udp_rejects_statuses_that_cannot_start_capsule_protocol) {
    const std::array capsule{ruvia::http_header_view{"Capsule-Protocol", "?1"}};
    for (const std::uint16_t status : {std::uint16_t{204}, std::uint16_t{205}, std::uint16_t{206}}) {
        EXPECT_EQ(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status_code(status), capsule), ruvia::http_connect_udp_status::invalid_response);
        ruvia::http_response response;
        response.status(ruvia::http_status_code(status));
        EXPECT_TRUE(ruvia::prepare_http_connect_udp_response(std::move(response), ruvia::http_protocol_version::http2).index() != 0);
    }
}

TEST(Ruvia, http_connect_udp_sender_requires_exactly_one_capsule_protocol_true) {
    const auto check = [](std::span<const ruvia::http_header_view> fields) {
        return ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http2, {.method_ = "CONNECT", .protocol_ = "connect-udp", .authority_ = "example.test", .target_ = "/proxy", .headers_ = fields});
    };
    EXPECT_NE(check({}), ruvia::http_connect_udp_status::valid);
    const std::array false_value{ruvia::http_header_view{"Capsule-Protocol", "?0"}};
    EXPECT_NE(check(false_value), ruvia::http_connect_udp_status::valid);
    const std::array true_value{ruvia::http_header_view{"Capsule-Protocol", "?1"}};
    EXPECT_EQ(check(true_value), ruvia::http_connect_udp_status::valid);
}

TEST(Ruvia, http_connect_udp_sender_and_recipient_field_validation) {
    // Sender rejects empty Connection list members and end-to-end field names (RFC 9110 5.6.1.1, 7.6.1).
    const std::array sender_bad_connection{
        ruvia::http_header_view{"Host", "example.test"},
        ruvia::http_header_view{"Connection", ", Upgrade, Cache-Control, Accept"},
        ruvia::http_header_view{"Upgrade", "connect-udp"},
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
    };
    EXPECT_NE(ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http11, {.method_ = "GET", .authority_ = "example.test", .target_ = "/.well-known/masque/udp/192.0.2.1/443/", .headers_ = sender_bad_connection}), ruvia::http_connect_udp_status::valid);

    // Sender validates Host syntax and authority match.
    const std::array bad_host_h1{
        ruvia::http_header_view{"Host", "invalid@host:99999"},
        ruvia::http_header_view{"Connection", "Upgrade"},
        ruvia::http_header_view{"Upgrade", "connect-udp"},
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
    };
    EXPECT_NE(ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http11, {.method_ = "GET", .authority_ = "example.test", .target_ = "/proxy", .headers_ = bad_host_h1}), ruvia::http_connect_udp_status::valid);

    const std::array mismatched_host_h1{
        ruvia::http_header_view{"Host", "other.test"},
        ruvia::http_header_view{"Connection", "Upgrade"},
        ruvia::http_header_view{"Upgrade", "connect-udp"},
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
    };
    EXPECT_NE(ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http11, {.method_ = "GET", .authority_ = "example.test", .target_ = "/proxy", .headers_ = mismatched_host_h1}), ruvia::http_connect_udp_status::valid);

    // HTTP/2 rejects connection-specific headers (Keep-Alive, Proxy-Connection, TE) and non-http(s) schemes.
    const std::array h2_keep_alive{
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
        ruvia::http_header_view{"Keep-Alive", "timeout=5"},
    };
    EXPECT_NE(ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http2, {.method_ = "CONNECT", .protocol_ = "connect-udp", .scheme_ = "https", .authority_ = "example.test", .target_ = "/proxy", .headers_ = h2_keep_alive}), ruvia::http_connect_udp_status::valid);
    const std::array valid_capsule{ruvia::http_header_view{"Capsule-Protocol", "?1"}};
    EXPECT_NE(ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http2, {.method_ = "CONNECT", .protocol_ = "connect-udp", .scheme_ = "not a valid scheme!", .authority_ = "example.test", .target_ = "/proxy", .headers_ = valid_capsule}), ruvia::http_connect_udp_status::valid);
    EXPECT_NE(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::ok, h2_keep_alive), ruvia::http_connect_udp_status::valid);
    ruvia::http_response h2_resp;
    h2_resp.status(ruvia::http_status::ok);
    h2_resp.header("Keep-Alive", "timeout=5");
    EXPECT_TRUE(ruvia::prepare_http_connect_udp_response(std::move(h2_resp), ruvia::http_protocol_version::http2).index() != 0);

    // Recipient parses Upgrade = #protocol (ignoring empty elements and allowing additional tokens on requests).
    const std::array list_fields{
        ruvia::http_header_view{"Host", "example.test"},
        ruvia::http_header_view{"Connection", "Upgrade"},
        ruvia::http_header_view{"Upgrade", ", connect-udp, fallback"},
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
    };
    const auto parsed_req = ruvia::make_http_request("GET", "/.well-known/masque/udp/192.0.2.1/443/", list_fields, {});
    EXPECT_TRUE(ruvia::is_http_connect_udp_upgrade_request(parsed_req));
    EXPECT_EQ(ruvia::validate_http_connect_udp_request(parsed_req), ruvia::http_connect_udp_status::valid);

    const std::array empty_elem_resp{
        ruvia::http_header_view{"Connection", "Upgrade"},
        ruvia::http_header_view{"Upgrade", ", connect-udp,"},
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
    };
    EXPECT_EQ(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http11, ruvia::http_status::switching_protocols, empty_elem_resp), ruvia::http_connect_udp_status::valid);

    // RFC 9297 3.2: a Capsule Protocol message that carries Content-Length is
    // malformed regardless of its value.
    const std::array cl0_req{
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
        ruvia::http_header_view{"Content-Length", "0"},
    };
    EXPECT_NE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, {.method_ = "CONNECT", .protocol_ = "connect-udp", .scheme_ = "https", .authority_ = "example.test", .target_ = "/proxy", .headers_ = cl0_req}), ruvia::http_connect_udp_status::valid);
    const std::array cl5_req{
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
        ruvia::http_header_view{"Content-Length", "5"},
    };
    EXPECT_NE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, {.method_ = "CONNECT", .protocol_ = "connect-udp", .scheme_ = "https", .authority_ = "example.test", .target_ = "/proxy", .headers_ = cl5_req}), ruvia::http_connect_udp_status::valid);
    EXPECT_NE(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::ok, cl0_req), ruvia::http_connect_udp_status::valid);

    // RFC 9110 7.8: Upgrade is ignored on HTTP/1.0 requests.
    ruvia::http1_server_request_parser h10_parser;
    constexpr std::string_view raw_h10 =
        "GET /.well-known/masque/udp/192.0.2.1/443/ HTTP/1.0\r\n"
        "Host: example.test\r\n"
        "Upgrade: connect-udp\r\n\r\n";
    const auto h10_head = h10_parser.parse(raw_h10);
    EXPECT_TRUE(h10_head.holds<ruvia::decode_complete>());
    EXPECT_TRUE(!ruvia::is_http_connect_udp_upgrade_request(h10_parser.request()));

    // RFC 9113 8.2.2: TE: trailers is allowed on HTTP/2 requests, while other TE
    // values and TE on responses are forbidden.
    const std::array h2_te_trailers{
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
        ruvia::http_header_view{"te", "trailers"},
    };
    const ruvia::http_request_head_view h2_te_req{
        .method_ = "CONNECT",
        .protocol_ = "connect-udp",
        .scheme_ = "https",
        .authority_ = "example.test",
        .target_ = "/.well-known/masque/udp/192.0.2.1/443/",
        .headers_ = h2_te_trailers,
    };
    EXPECT_EQ(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, h2_te_req), ruvia::http_connect_udp_status::valid);
    EXPECT_EQ(ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http2, h2_te_req), ruvia::http_connect_udp_status::valid);
    EXPECT_NE(ruvia::validate_http_connect_udp_response(ruvia::http_protocol_version::http2, ruvia::http_status::ok, h2_te_trailers), ruvia::http_connect_udp_status::valid);
    const std::array h2_te_gzip{
        ruvia::http_header_view{"Capsule-Protocol", "?1"},
        ruvia::http_header_view{"te", "gzip"},
    };
    auto h2_bad_te_req = h2_te_req;
    h2_bad_te_req.headers_ = h2_te_gzip;
    EXPECT_NE(ruvia::validate_http_connect_udp_request(ruvia::http_protocol_version::http2, h2_bad_te_req), ruvia::http_connect_udp_status::valid);
    EXPECT_NE(ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http2, h2_bad_te_req), ruvia::http_connect_udp_status::valid);
}

TEST(Ruvia, http_connect_udp_views_accept_named_owners_and_preserve_addresses) {
    std::string host("example.test");
    std::string method("CONNECT");
    std::string protocol("connect-udp");
    std::string scheme("https");
    std::string authority("example.test");
    std::string path("/.well-known/masque/udp/192.0.2.1/443/");
    const ruvia::http_connect_udp_target_view target_view{.host_ = host, .port_ = 443};
    const ruvia::http_request_head_view tunnel_view{.target_ = path};
    const std::array fields{ruvia::http_header_view{"Capsule-Protocol", "?1"}};
    const ruvia::http_request_head_view request_view{
        .method_ = method,
        .protocol_ = protocol,
        .scheme_ = scheme,
        .authority_ = authority,
        .target_ = path,
        .headers_ = fields,
    };
    EXPECT_TRUE(target_view.host_.data() == host.data());
    EXPECT_TRUE(tunnel_view.target_.data() == path.data());
    EXPECT_TRUE(request_view.method_.data() == method.data());
    EXPECT_TRUE(request_view.protocol_.has_value() && request_view.protocol_->data() == protocol.data());
    EXPECT_TRUE(request_view.scheme_.data() == scheme.data());
    EXPECT_TRUE(request_view.authority_.has_value() && request_view.authority_->data() == authority.data());
    EXPECT_TRUE(request_view.target_.data() == path.data());
    const auto encoded = ruvia::format_http_connect_udp_path(target_view);
    EXPECT_TRUE(std::holds_alternative<std::string>(encoded));
    EXPECT_EQ(ruvia::validate_http_connect_udp_request_to_send(ruvia::http_protocol_version::http2, request_view), ruvia::http_connect_udp_status::valid);
}

namespace {
struct capture {
    std::string body_;
    std::uint64_t type_{0};
    std::size_t ends_{0};
};
void capsule(void* context_value, ruvia::http_capsule_event event) {
    auto& capture_value = *static_cast<capture*>(context_value);
    capture_value.type_ = event.type_;
    if (!event.payload_.empty()) {
        capture_value.body_.append(ruvia::as_chars(event.payload_));
    }
    capture_value.ends_ += event.end_capsule_;
}
}  // namespace
TEST(Ruvia, http_capsule_protocol_byte_parameters_accept_optional_padding_and_validate_quartets) {
    for (const auto value : {"?1;bytes=:YQ=:", "?1;bytes=:YQ==:", "?1;bytes=:YQ:", "?1;bytes=:YWJj:", "?1;bytes=:YWJ:", "?1;bytes=:YWJ=:", "?1;bytes=:YR==:", "?1;bytes=::"}) {
        const auto parsed_value = ruvia::parse_http_capsule_protocol(value);
        EXPECT_TRUE(parsed_value.has_value());
        if (parsed_value.has_value()) {
            EXPECT_TRUE(*parsed_value);
        }
    }
    const auto disabled = ruvia::parse_http_capsule_protocol("?0;bytes=:YQ=:");
    EXPECT_TRUE(disabled.has_value());
    if (disabled.has_value()) {
        EXPECT_TRUE(!*disabled);
    }
    // RFC 8941 4.2 discards only SP around a top-level Item.
    for (const auto value : {"?1;bytes=:Y:", "?1;bytes=:Y=:", "?1;bytes=:YWJj=:", "?1;bytes=:YWJ==:", "?1;bytes=:YQ===:", "?1;bytes=:Y=Q:", "?1;bytes=:YQ$:", "?1;bytes=:YQ\n:", "?1;bytes=:YQ", "?1\t", "?1 \t", "\t?1"}) {
        EXPECT_TRUE(!ruvia::parse_http_capsule_protocol(value).has_value());
    }
    const auto padded = ruvia::parse_http_capsule_protocol(" ?1  ");
    EXPECT_TRUE(padded.has_value() && *padded);
}

namespace {

template <typename input_type>
concept decodes_udp_datagram = requires(input_type&& input) { ruvia::decode_http_udp_datagram(std::forward<input_type>(input)); };

template <typename input_type>
concept prepares_datagram = requires(const ruvia::http_datagram_session& session, input_type&& input) {
    session.prepare_datagram(ruvia::http_datagram_mode::raw, std::forward<input_type>(input));
};

template <typename input_type>
concept receives_datagram = requires(const ruvia::http_datagram_session& session, input_type&& input) {
    session.receive_datagram(ruvia::http_datagram_mode::raw, std::forward<input_type>(input));
};

using datagram_list_ref = const std::initializer_list<std::byte>&;
static_assert(!decodes_udp_datagram<datagram_list_ref>);
static_assert(!prepares_datagram<datagram_list_ref>);
static_assert(!receives_datagram<datagram_list_ref>);

}  // namespace

TEST(Ruvia, http_udp_datagram_context_prefix_roundtrips) {
    std::array<std::byte, 8> prefix{};
    for (const auto id : {std::uint64_t{0}, std::uint64_t{63}, std::uint64_t{64}, std::uint64_t{16384}, (std::uint64_t{1} << 30), (std::uint64_t{1} << 62) - 1}) {
        const auto encoded = ruvia::encode_http_udp_datagram_prefix(prefix, id);
        EXPECT_TRUE(encoded.index() == 0);
        const auto decoded = ruvia::decode_http_udp_datagram(std::span<const std::byte>(prefix).first(std::get<0>(encoded)));
        EXPECT_TRUE(decoded.has_value());
        EXPECT_EQ(decoded->context_id_, id);
        EXPECT_TRUE(decoded->payload_.empty());
    }
    EXPECT_TRUE(!ruvia::decode_http_udp_datagram(ruvia::byte_view{}).has_value());
    EXPECT_TRUE(ruvia::encode_http_udp_datagram_prefix(prefix, std::uint64_t{1} << 62).index() != 0);
}
TEST(Ruvia, http_capsule_incremental_unknown_empty_and_datagram) {
    std::array<char, 16> prefix{};
    auto count = ruvia::encode_http_capsule_header(ruvia::as_mutable_bytes(std::span(prefix)), 0x1234, 5);
    std::string wire(prefix.data(), std::get<0>(count));
    wire += "hello";
    auto empty = ruvia::encode_http_capsule_header(ruvia::as_mutable_bytes(std::span(prefix)), 0, 0);
    wire.append(prefix.data(), std::get<0>(empty));
    ruvia::http_capsule_decoder decoder;
    capture capture_state;
    for (const char& byte : wire) {
        EXPECT_TRUE(decoder.feed(ruvia::as_bytes(std::string_view(&byte, 1)), false, capsule, &capture_state).holds<ruvia::decode_need_input>());
    }
    EXPECT_EQ(capture_state.body_, std::string("hello"));
    EXPECT_EQ(capture_state.ends_, 2u);
    EXPECT_TRUE(decoder.feed(ruvia::byte_view{}, true, capsule, &capture_state).holds<ruvia::decode_complete>());
    ruvia::http_capsule_decoder lambda_decoder;
    capture lambda_capture;
    EXPECT_TRUE(lambda_decoder.feed(ruvia::as_bytes(wire), true, [&](ruvia::http_capsule_event event) {
        capsule(&lambda_capture, event);
    }).holds<ruvia::decode_complete>());
    EXPECT_EQ(lambda_capture.body_, std::string("hello"));
    EXPECT_EQ(lambda_capture.ends_, 2u);
    ruvia::http_capsule_decoder pull_lambda_decoder;
    capture pull_lambda_capture;
    const auto pull_first = pull_lambda_decoder.feed_one(ruvia::as_bytes(wire), true, [&](ruvia::http_capsule_event event) {
        capsule(&pull_lambda_capture, event);
    });
    EXPECT_TRUE(pull_first.holds<ruvia::http_capsule_boundary>());
    EXPECT_EQ(pull_lambda_capture.body_, std::string("hello"));
}
TEST(Ruvia, http_capsule_truncated_and_length_limit_are_terminal) {
    const std::array prefix{std::byte{0}, std::byte{3}};
    ruvia::http_capsule_decoder limit({.max_capsule_bytes_ = 2});
    const auto limit_result = limit.feed(prefix, false, nullptr, nullptr);
    const auto* limit_failure = limit_result.get_if<ruvia::http_capsule_decode_failure>();
    EXPECT_TRUE(limit_failure != nullptr && limit_failure->error() == ruvia::http_capsule_decode_error::limit_exceeded);
    ruvia::http_capsule_decoder truncated;
    const auto truncated_result = truncated.feed(prefix, true, nullptr, nullptr);
    const auto* truncated_failure = truncated_result.get_if<ruvia::http_capsule_decode_failure>();
    EXPECT_TRUE(truncated_failure != nullptr && truncated_failure->error() == ruvia::http_capsule_decode_error::truncated);
}

TEST(Ruvia, http_capsule_decoder_state_and_reset) {
    std::array<char, 16> prefix{};
    const auto count = ruvia::encode_http_capsule_header(ruvia::as_mutable_bytes(std::span(prefix)), 0x1234, 5);
    std::string wire(prefix.data(), std::get<0>(count));
    wire += "hello";

    ruvia::http_capsule_decoder decoder;
    EXPECT_TRUE(decoder.state() == ruvia::decoder_state::active);
    capture first;
    EXPECT_TRUE(decoder.feed(ruvia::as_bytes(wire), true, capsule, &first).holds<ruvia::decode_complete>());
    EXPECT_TRUE(decoder.state() == ruvia::decoder_state::finished);
    EXPECT_EQ(first.body_, std::string("hello"));
    // A finished decoder replays its terminal result without consuming input.
    const auto replayed = decoder.feed(ruvia::as_bytes(wire), true, capsule, &first);
    EXPECT_TRUE(replayed.holds<ruvia::decode_complete>() && replayed.consumed_bytes() == 0);
    EXPECT_EQ(first.body_, std::string("hello"));

    decoder.reset();
    EXPECT_TRUE(decoder.state() == ruvia::decoder_state::active);
    const auto cut = decoder.feed(ruvia::as_bytes(wire).first(wire.size() - 1), true, nullptr, nullptr);
    const auto* cut_failure = cut.get_if<ruvia::http_capsule_decode_failure>();
    EXPECT_TRUE(cut_failure != nullptr && cut_failure->error() == ruvia::http_capsule_decode_error::truncated);
    EXPECT_TRUE(decoder.state() == ruvia::decoder_state::failed);

    decoder.reset();
    EXPECT_TRUE(decoder.state() == ruvia::decoder_state::active);
    capture second;
    EXPECT_TRUE(decoder.feed(ruvia::as_bytes(wire), true, capsule, &second).holds<ruvia::decode_complete>());
    EXPECT_TRUE(decoder.state() == ruvia::decoder_state::finished);
    EXPECT_EQ(second.body_, std::string("hello"));
}

TEST(Ruvia, http_capsule_pull_decoder_stops_at_each_capsule_and_commits_fin_after_the_suffix) {
    std::array<char, 16> header;
    std::string wire;
    for (const auto& item : std::array<std::pair<std::uint64_t, std::string_view>, 3>{{{0x123456789ULL, "first"}, {0, ""}, {7, "last"}}}) {
        const auto encoded = ruvia::encode_http_capsule_header(ruvia::as_mutable_bytes(std::span(header)), item.first, item.second.size());
        wire.append(header.data(), std::get<0>(encoded));
        wire.append(item.second);
    }
    for (std::size_t block : {std::size_t{1}, std::size_t{3}, wire.size()}) {
        ruvia::http_capsule_decoder decoder;
        capture captured;
        std::size_t offset{}, complete_value{};
        std::string all_payload;
        while (offset != wire.size()) {
            const auto count = std::min(block, wire.size() - offset);
            const auto result_value = decoder.feed_one(ruvia::as_bytes(wire).subspan(offset, count), offset + count == wire.size(), capsule, &captured);
            EXPECT_TRUE(result_value.consumed_bytes() > 0 && result_value.consumed_bytes() <= count);
            offset += result_value.consumed_bytes();
            if (result_value.holds<ruvia::http_capsule_boundary>()) {
                const std::array<std::uint64_t, 3> expected_types{0x123456789ULL, 0, 7};
                const std::array<std::string_view, 3> expected_payloads{"first", "", "last"};
                EXPECT_TRUE(captured.type_ == expected_types[complete_value]);
                EXPECT_TRUE(captured.body_ == expected_payloads[complete_value]);
                captured.body_.clear();
                ++complete_value;
            }
            EXPECT_TRUE(result_value.holds<ruvia::http_capsule_boundary>() || result_value.holds<ruvia::decode_need_input>());
            EXPECT_TRUE(decoder.state() == (offset == wire.size() ? ruvia::decoder_state::finished : ruvia::decoder_state::active));
        }
        EXPECT_EQ(complete_value, std::size_t{3});
        EXPECT_EQ(captured.ends_, std::size_t{3});
        const auto ended = decoder.feed_one(ruvia::byte_view{}, true, capsule, &captured);
        EXPECT_TRUE(ended.holds<ruvia::decode_complete>() && ended.consumed_bytes() == 0);
    }
    ruvia::http_capsule_decoder truncated;
    const std::array partial{std::byte{0}, std::byte{3}, std::byte{'a'}};
    const auto result_value = truncated.feed_one(partial, true, nullptr, nullptr);
    const auto* truncated_failure = result_value.get_if<ruvia::http_capsule_decode_failure>();
    EXPECT_TRUE(truncated_failure != nullptr && truncated_failure->error() == ruvia::http_capsule_decode_error::truncated && result_value.consumed_bytes() == partial.size());
}

// RFC 9297 section 3.2: capsules the reader does not keep are skipped at any
// length; max_capsule_bytes_ bounds only kept capsules (for CONNECT-UDP, after
// the RFC 9298 Context ID shows the datagram is kept).
TEST(Ruvia, http_capsule_retention_skips_dropped_capsules_beyond_the_length_limit) {
    std::array<char, 16> header;
    const auto append_capsule = [&](std::string& wire, std::uint64_t type, std::string_view value) {
        const auto encoded = ruvia::encode_http_capsule_header(ruvia::as_mutable_bytes(std::span(header)), type, value.size());
        wire.append(header.data(), std::get<0>(encoded));
        wire.append(value);
    };
    std::string wire;
    append_capsule(wire, 0x17, std::string(200, 'u'));
    append_capsule(wire, 0, std::string("\x03", 1) + std::string(200, 'c'));
    append_capsule(wire, 0, std::string("\x40\x00", 2) + "two-byte-zero");
    append_capsule(wire, 0, std::string("\0", 1) + "after");
    append_capsule(wire, 0, std::string("\x41", 1));
    for (const std::size_t block : {std::size_t{1}, std::size_t{7}, wire.size()}) {
        ruvia::http_capsule_decoder decoder({.max_capsule_bytes_ = 100});
        capture captured;
        std::vector<std::string> kept;
        std::size_t offset{};
        while (offset != wire.size()) {
            const auto count = std::min(block, wire.size() - offset);
            const auto result_value = decoder.feed_one(ruvia::as_bytes(wire).subspan(offset, count), offset + count == wire.size(), capsule, &captured, ruvia::http_capsule_retention::udp_payloads);
            EXPECT_TRUE(!result_value.holds<ruvia::http_capsule_decode_failure>());
            if (result_value.holds<ruvia::http_capsule_decode_failure>()) {
                break;
            }
            offset += result_value.consumed_bytes();
            if (result_value.holds<ruvia::http_capsule_boundary>()) {
                EXPECT_EQ(captured.type_, std::uint64_t{0});
                kept.push_back(std::exchange(captured.body_, {}));
            }
        }
        EXPECT_TRUE(decoder.state() == ruvia::decoder_state::finished);
        // Context ID 0 in either encoding, and a value too short for its
        // Context ID (left to the reader as malformed), are kept.
        EXPECT_TRUE(kept == (std::vector<std::string>{std::string("\x40\x00", 2) + "two-byte-zero", std::string("\0", 1) + "after", std::string("\x41", 1)}));
        EXPECT_EQ(captured.ends_, std::size_t{3});
    }

    std::string datagrams;
    append_capsule(datagrams, 0x17, std::string(200, 'u'));
    append_capsule(datagrams, 0, "\x03kept");
    ruvia::http_capsule_decoder decoder({.max_capsule_bytes_ = 100});
    capture captured;
    EXPECT_TRUE(decoder.feed(ruvia::as_bytes(datagrams), true, capsule, &captured, ruvia::http_capsule_retention::datagrams).holds<ruvia::decode_complete>());
    EXPECT_EQ(captured.body_, std::string("\x03kept"));
    EXPECT_EQ(captured.ends_, std::size_t{1});

    // Kept capsules over the limit stay terminal: every type for a generic
    // reader, and a CONNECT-UDP payload once its Context ID is known.
    for (const auto retention : {ruvia::http_capsule_retention::all, ruvia::http_capsule_retention::udp_payloads}) {
        std::string oversized;
        append_capsule(oversized, retention == ruvia::http_capsule_retention::all ? 0x17 : 0, std::string("\0", 1) + std::string(200, 'o'));
        ruvia::http_capsule_decoder limited({.max_capsule_bytes_ = 100});
        const auto limited_result = limited.feed(ruvia::as_bytes(oversized), false, nullptr, nullptr, retention);
        const auto* limited_failure = limited_result.get_if<ruvia::http_capsule_decode_failure>();
        EXPECT_TRUE(limited_failure != nullptr && limited_failure->error() == ruvia::http_capsule_decode_error::limit_exceeded);
    }
}

TEST(Ruvia, http_capsule_datagram_reader_skips_extensions_and_honors_fin) {
    // RFC 9297 sections 3.2 and 5.4: GREASE value "pad", DATAGRAM "one",
    // two adjacent empty GREASE capsules, then an optional DATAGRAM "two".
    constexpr char stream[] = "\x17\x03pad\x00\x03one\x40\x40\x00\x40\x69\x00\x00\x03two";
    const auto wire = ruvia::as_bytes(std::string_view(stream, sizeof(stream) - 1));
    const auto prefix = wire.first(3);  // Ends inside "pad", without FIN.
    constexpr auto retention = ruvia::http_capsule_retention::datagrams;
    for (const bool fin_on_datagram : {false, true}) {
        SCOPED_TRACE(fin_on_datagram);
        const auto suffix = wire.subspan(prefix.size(), wire.size() - prefix.size() - (fin_on_datagram ? 0 : 5));
        ruvia::http_capsule_decoder decoder;
        capture captured;
        const auto collect = [&](ruvia::http_capsule_event event) {
            EXPECT_EQ(event.type_, ruvia::http_datagram_capsule_type);
            capsule(&captured, event);
        };

        const auto partial = decoder.feed_one(prefix, false, collect, retention);
        ASSERT_TRUE(partial.holds<ruvia::decode_need_input>());
        EXPECT_EQ(partial.consumed_bytes(), prefix.size());

        const auto first = decoder.feed_one(suffix, true, collect, retention);
        ASSERT_TRUE(first.holds<ruvia::http_capsule_boundary>());
        ASSERT_EQ(first.consumed_bytes(), std::size_t{7});  // Rest of "pad" and DATAGRAM "one".
        EXPECT_EQ(captured.body_, "one");
        EXPECT_EQ(captured.ends_, std::size_t{1});
        EXPECT_EQ(decoder.state(), ruvia::decoder_state::active);  // FIN still belongs to the suffix.

        const auto tail = suffix.subspan(first.consumed_bytes());
        const auto last = decoder.feed_one(tail, true, collect, retention);
        EXPECT_EQ(last.consumed_bytes(), tail.size());
        EXPECT_EQ(decoder.state(), ruvia::decoder_state::finished);
        if (fin_on_datagram) {
            EXPECT_TRUE(last.holds<ruvia::http_capsule_boundary>());
            EXPECT_EQ(captured.body_, "onetwo");
            EXPECT_EQ(captured.ends_, std::size_t{2});
        } else {
            EXPECT_TRUE(last.holds<ruvia::decode_complete>());
            EXPECT_EQ(captured.body_, "one");
            EXPECT_EQ(captured.ends_, std::size_t{1});
        }
        EXPECT_TRUE(decoder.feed_one({}, false, collect, retention).holds<ruvia::decode_complete>());
    }
}

TEST(Ruvia, http_udp_capsule_delivers_fragmented_empty_datagram_in_order) {
    // A GREASE capsule, "up", then half of the empty packet's two-byte Context ID 0.
    constexpr char first[] = "\x17\x00\x00\x03\x00up\x00\x02\x40";
    // Finish the empty packet, skip a GREASE capsule and Context ID 66, then deliver "z".
    constexpr char second[] = "\x00\x36\x02ok\x00\x02\x40\x42\x00\x02\x00z";
    const auto prefix = ruvia::as_bytes(std::string_view(first, sizeof(first) - 1));
    const auto suffix = ruvia::as_bytes(std::string_view(second, sizeof(second) - 1));
    constexpr auto mode = ruvia::http_datagram_mode::connect_udp;
    constexpr auto retention = ruvia::http_capsule_retention::udp_payloads;
    ruvia::http_capsule_decoder decoder;
    ruvia::http_datagram_session session;
    std::string value;
    std::vector<std::string> received;
    const auto collect = [&](ruvia::http_capsule_event&& event) {
        EXPECT_EQ(event.type_, ruvia::http_datagram_capsule_type);
        if (!event.payload_.empty()) {
            value.append(ruvia::as_chars(event.payload_));
        }
        if (event.end_capsule_) {
            const auto result_value = session.receive_datagram(mode, ruvia::as_bytes(std::string_view(value)));
            ASSERT_EQ(result_value.index(), 0u);
            const auto& payload = std::get<0>(result_value);
            ASSERT_TRUE(payload.has_value());
            received.emplace_back(ruvia::as_chars(*payload));
            value.clear();
        }
    };

    const auto initial = decoder.feed(prefix, false, collect, retention);
    ASSERT_TRUE(initial.holds<ruvia::decode_need_input>());
    EXPECT_EQ(initial.consumed_bytes(), prefix.size());
    EXPECT_EQ(received, (std::vector<std::string>{"up"}));

    const auto empty = decoder.feed_one(suffix, true, collect, retention);
    ASSERT_TRUE(empty.holds<ruvia::http_capsule_boundary>());
    ASSERT_EQ(empty.consumed_bytes(), std::size_t{1});
    EXPECT_EQ(decoder.state(), ruvia::decoder_state::active);
    EXPECT_EQ(received, (std::vector<std::string>{"up", ""}));

    const auto last = decoder.feed_one(suffix.subspan(empty.consumed_bytes()), true, collect, retention);
    ASSERT_TRUE(last.holds<ruvia::http_capsule_boundary>());
    EXPECT_EQ(last.consumed_bytes(), suffix.size() - empty.consumed_bytes());
    EXPECT_EQ(decoder.state(), ruvia::decoder_state::finished);
    EXPECT_EQ(received, (std::vector<std::string>{"up", "", "z"}));
}

TEST(Ruvia, http_datagram_capsule_channel_frames_opaque_payloads_and_obeys_half_close) {
    ruvia::http_datagram_session session;
    const std::string_view opaque("\1\0\xff", 3);
    const auto plan = session.prepare_datagram(ruvia::http_datagram_mode::raw, ruvia::as_bytes(opaque));
    EXPECT_TRUE(plan.index() == 0);
    const auto received = session.receive_datagram(ruvia::http_datagram_mode::raw, std::get<0>(plan).payload());
    EXPECT_TRUE(received.index() == 0 && std::get<0>(received).has_value());
    EXPECT_TRUE(ruvia::as_chars(*std::get<0>(received)) == opaque);
    const auto empty = session.prepare_datagram(ruvia::http_datagram_mode::raw, ruvia::byte_view{});
    EXPECT_TRUE(empty.index() == 0);
    const auto empty_received = session.receive_datagram(ruvia::http_datagram_mode::raw, std::get<0>(empty).payload());
    EXPECT_TRUE(empty_received.index() == 0 && std::get<0>(empty_received).has_value() && std::get<0>(empty_received)->empty());
    session.close_receive();
    const auto closed = session.receive_datagram(ruvia::http_datagram_mode::raw, ruvia::as_bytes(opaque));
    EXPECT_TRUE(closed.index() == 0 && !std::get<0>(closed).has_value());
    session.close_send();
    EXPECT_TRUE(session.prepare_datagram(ruvia::http_datagram_mode::raw, ruvia::byte_view{}).index() != 0);
}

TEST(Ruvia, http_capsule_datagram_retention_is_decided_when_the_context_id_completes) {
    using enum ruvia::http_capsule_retention;
    constexpr std::string_view prefix("\0\x03\x40", 3);
    constexpr std::string_view suffix("\x02x\x17\0\0\x01\0", 7);
    for (const auto retention : {all, datagrams}) {
        ruvia::http_capsule_decoder decoder;
        capture captured;
        const auto first = decoder.feed_one(ruvia::as_bytes(prefix), false, capsule, &captured, udp_payloads);
        ASSERT_TRUE(first.holds<ruvia::decode_need_input>());
        EXPECT_EQ(first.consumed_bytes(), prefix.size());
        EXPECT_TRUE(captured.body_.empty());

        // A generic reader keeps the entire DATAGRAM value, including the
        // Context ID bytes read before this call changed the retention.
        const auto second = decoder.feed_one(ruvia::as_bytes(suffix), true, capsule, &captured, retention);
        ASSERT_TRUE(second.holds<ruvia::http_capsule_boundary>());
        ASSERT_EQ(second.consumed_bytes(), 2u);
        EXPECT_EQ(captured.body_, std::string_view("\x40\x02x", 3));
        EXPECT_EQ(captured.ends_, 1u);

        // An ordinary UDP reader skips the following unknown capsule and keeps
        // the Context ID zero DATAGRAM, even though it carries no UDP bytes.
        captured.body_.clear();
        const auto third = decoder.feed_one(ruvia::as_bytes(suffix).subspan(second.consumed_bytes()), true, capsule, &captured, udp_payloads);
        EXPECT_TRUE(third.holds<ruvia::http_capsule_boundary>());
        EXPECT_EQ(third.consumed_bytes(), suffix.size() - second.consumed_bytes());
        EXPECT_EQ(captured.body_, std::string_view("\0", 1));
        EXPECT_EQ(captured.ends_, 2u);
        EXPECT_EQ(decoder.state(), ruvia::decoder_state::finished);
    }
}

TEST(Ruvia, http_capsule_push_skips_unknown_values_and_streams_a_partial_datagram) {
    using namespace std::string_view_literals;
    using enum ruvia::http_capsule_retention;
    // A GREASE capsule has a seven-byte value. Its type and length use non-minimal widths.
    constexpr auto first =
        "\x40\x17\x80\0\0\x07"
        "abc"sv;
    // Finish skipping, then read the wide DATAGRAM header and the first payload byte.
    constexpr auto second =
        "defg"
        "\xc0\0\0\0\0\0\0\0\x40\x03"
        "x"sv;
    // Finish the DATAGRAM, then skip a final nonempty GREASE capsule at FIN.
    constexpr auto last =
        "yz"
        "\x40\x36\x40\x02"
        "ok"sv;
    ruvia::http_capsule_decoder decoder({.max_capsule_bytes_ = 3});
    capture captured;
    const auto collect = [&](ruvia::http_capsule_event event) {
        EXPECT_EQ(event.type_, ruvia::http_datagram_capsule_type);
        capsule(&captured, event);
    };

    const auto skipped = decoder.feed(ruvia::as_bytes(first), false, [](ruvia::http_capsule_event) {
        ADD_FAILURE() << "Skipped capsule emitted an event";
    }, datagrams);
    ASSERT_TRUE(skipped.holds<ruvia::decode_need_input>());
    EXPECT_EQ(skipped.consumed_bytes(), first.size());

    const auto partial = decoder.feed(ruvia::as_bytes(second), false, collect, datagrams);
    ASSERT_TRUE(partial.holds<ruvia::decode_need_input>());
    EXPECT_EQ(partial.consumed_bytes(), second.size());
    EXPECT_EQ(captured.body_, "x");
    EXPECT_EQ(captured.ends_, 0u);

    const auto complete = decoder.feed(ruvia::as_bytes(last), true, collect, datagrams);
    ASSERT_TRUE(complete.holds<ruvia::decode_complete>());
    EXPECT_EQ(complete.consumed_bytes(), last.size());
    EXPECT_EQ(captured.body_, "xyz");
    EXPECT_EQ(captured.ends_, 1u);
}

TEST(Ruvia, http_udp_capsule_reads_all_legal_varint_widths_at_every_split) {
    // RFC 9297 section 1.1 permits non-minimal integer encodings. The small
    // fixture values fit in one byte, so construct the wider forms explicitly.
    const auto append_varint = [](std::string& wire, std::size_t value, unsigned tag) {
        const auto width = std::size_t{1} << tag;
        if (width == 1) {
            wire.push_back(static_cast<char>(value));
        } else {
            wire.push_back(static_cast<char>(tag << 6));
            wire.append(width - 2, '\0');
            wire.push_back(static_cast<char>(value));
        }
    };
    const std::string payload("x\0y", 3);
    for (unsigned type_tag = 0; type_tag != 4; ++type_tag) {
        for (unsigned length_tag = 0; length_tag != 4; ++length_tag) {
            for (unsigned context_tag = 0; context_tag != 4; ++context_tag) {
                std::string wire;
                const auto append_capsule = [&](std::size_t type, std::string_view value) {
                    append_varint(wire, type, type_tag);
                    append_varint(wire, value.size(), length_tag);
                    wire.append(value);
                };
                std::string context;
                append_varint(context, 0, context_tag);
                append_capsule(0x17, std::string_view("\0\x01\0", 3));
                append_capsule(0, context);
                const auto empty_end = wire.size();
                std::string unknown_context;
                append_varint(unknown_context, 2, context_tag);
                // An unknown context bypasses the kept-value limit by one byte.
                unknown_context.append(payload.size() + 1, 'u');
                append_capsule(0, unknown_context);
                append_capsule(0, context + payload);
                const auto payload_end = wire.size();
                append_capsule(0x36, "");

                const auto bytes = ruvia::as_bytes(wire);
                for (std::size_t split = 0; split <= bytes.size(); ++split) {
                    SCOPED_TRACE(::testing::Message() << type_tag << ',' << length_tag << ',' << context_tag << " split " << split);
                    ruvia::http_capsule_decoder decoder({.max_capsule_bytes_ = context.size() + payload.size()});
                    const ruvia::http_datagram_session session;
                    std::string value;
                    std::vector<std::string> received;
                    const auto collect = [&](ruvia::http_capsule_event event) {
                        EXPECT_EQ(event.type_, ruvia::http_datagram_capsule_type);
                        value.append(ruvia::as_chars(event.payload_));
                        if (event.end_capsule_) {
                            const auto result = session.receive_datagram(ruvia::http_datagram_mode::connect_udp, ruvia::as_bytes(value));
                            const auto* packet = std::get_if<std::optional<ruvia::byte_view>>(&result);
                            ASSERT_TRUE(packet && packet->has_value());
                            received.emplace_back(ruvia::as_chars(**packet));
                            value.clear();
                        }
                    };
                    std::size_t offset{};
                    std::vector<std::size_t> boundaries;
                    const auto feed_input = [&](ruvia::byte_view part, bool fin) {
                        do {
                            const auto step = decoder.feed_one(part, fin, collect, ruvia::http_capsule_retention::udp_payloads);
                            ASSERT_LE(step.consumed_bytes(), part.size());
                            ASSERT_TRUE(part.empty() || step.consumed_bytes() != 0);
                            offset += step.consumed_bytes();
                            part = part.subspan(step.consumed_bytes());
                            if (step.holds<ruvia::http_capsule_boundary>()) {
                                boundaries.push_back(offset);
                            } else {
                                ASSERT_TRUE(part.empty());
                                ASSERT_TRUE(fin ? step.holds<ruvia::decode_complete>() : step.holds<ruvia::decode_need_input>());
                            }
                        } while (!part.empty());
                    };
                    feed_input(bytes.first(split), false);
                    feed_input(bytes.subspan(split), true);
                    EXPECT_EQ(boundaries, (std::vector<std::size_t>{empty_end, payload_end}));
                    EXPECT_EQ(received, (std::vector<std::string>{"", payload}));
                    EXPECT_EQ(decoder.state(), ruvia::decoder_state::finished);
                }
            }
        }
    }
}

TEST(Ruvia, http_udp_capsule_write_plan_roundtrips_across_length_boundaries) {
    constexpr auto mode = ruvia::http_datagram_mode::connect_udp;
    constexpr auto retention = ruvia::http_capsule_retention::udp_payloads;
    const ruvia::http_datagram_session session;
    // The one-byte Context ID is included in the Capsule Length.
    for (const std::size_t size : {0, 62, 63, 16382, 16383, 65527}) {
        SCOPED_TRACE(size);
        std::string payload(size, '\xff');
        if (!payload.empty()) {
            payload[size / 2] = '\0';
        }
        const auto planned = session.prepare_datagram(mode, ruvia::as_bytes(payload));
        const auto* plan = std::get_if<ruvia::http_datagram_write_plan>(&planned);
        ASSERT_NE(plan, nullptr);
        const auto prefix = plan->prefix();
        const auto content = plan->payload();
        ruvia::http_capsule_decoder decoder;
        std::string value;
        const auto collect = [&](ruvia::http_capsule_event event) {
            value.append(ruvia::as_chars(event.payload_));
            if (event.end_capsule_) {
                const auto result = session.receive_datagram(mode, ruvia::as_bytes(value));
                const auto* packet = std::get_if<std::optional<ruvia::byte_view>>(&result);
                ASSERT_TRUE(packet && packet->has_value());
                EXPECT_EQ(ruvia::as_chars(**packet), payload);
            }
        };
        for (std::size_t i = 0; i < prefix.size(); ++i) {
            const bool last = i + 1 == prefix.size() && content.empty();
            const auto step = decoder.feed_one(prefix.subspan(i, 1), last, collect, retention);
            ASSERT_EQ(step.consumed_bytes(), 1u);
            ASSERT_TRUE(last ? step.holds<ruvia::http_capsule_boundary>() : step.holds<ruvia::decode_need_input>());
        }
        if (!content.empty()) {
            const auto first = decoder.feed_one(content.first(size / 2), false, collect, retention);
            ASSERT_TRUE(first.holds<ruvia::decode_need_input>());
            EXPECT_EQ(first.consumed_bytes(), size / 2);
            const auto rest = content.subspan(size / 2);
            const auto last = decoder.feed_one(rest, true, collect, retention);
            ASSERT_TRUE(last.holds<ruvia::http_capsule_boundary>());
            EXPECT_EQ(last.consumed_bytes(), rest.size());
        }
        EXPECT_EQ(decoder.state(), ruvia::decoder_state::finished);
    }
}

namespace {

std::string render(const ruvia::sse_message& message) {
    const auto frame = ruvia::format_sse_message(message);
    return std::string(frame.data(), frame.size());
}

struct parsed_event final {
    std::string type_;
    std::string data_;
    std::string id_;

    bool operator==(const parsed_event&) const = default;
};

// Feeds every chunk, re-offering each unconsumed suffix, until the parser
// leaves the active state.
std::vector<parsed_event> parse_chunks(ruvia::sse_parser& parser, std::initializer_list<std::string_view> chunks) {
    std::vector<parsed_event> events;
    for (auto chunk : chunks) {
        while (!chunk.empty() && parser.state() == ruvia::decoder_state::active) {
            const auto result = parser.parse(chunk);
            EXPECT_LE(result.consumed_bytes(), chunk.size());
            chunk.remove_prefix(result.consumed_bytes());
            if (const auto* event = result.get_if<ruvia::sse_event>()) {
                events.push_back({std::string(event->type()), std::string(event->data()), std::string(event->last_event_id())});
            } else if (parser.state() == ruvia::decoder_state::active) {
                EXPECT_TRUE(chunk.empty());
            }
        }
    }
    return events;
}

std::vector<parsed_event> parse_stream(std::initializer_list<std::string_view> chunks) {
    ruvia::sse_parser parser;
    return parse_chunks(parser, chunks);
}

constexpr std::string_view whatwg_stream =
    ": comment\n"
    "event: update\n"
    "id: 7\n"
    "data: first\n"
    "data:second\n"
    "data\n"
    "unknown: x\n"
    "\n"
    "data: next\n"
    "\n"
    "id\n"
    "data:  spaced\n"
    "\n";

const std::vector<parsed_event> whatwg_events{
    {"update", "first\nsecond\n", "7"},
    {"message", "next", "7"},
    {"message", " spaced", ""},
};

}  // namespace

TEST(Ruvia, sse_formats_event_id_retry_and_multiline_data) {
    EXPECT_EQ(render({.data_ = "line1\nline2", .event_ = "update", .id_ = "7", .retry_ = std::chrono::milliseconds{3000}}), std::string("event: update\nid: 7\nretry: 3000\ndata: line1\ndata: line2\n\n"));
}

TEST(Ruvia, sse_distinguishes_absent_and_empty_data) {
    EXPECT_EQ(render({.retry_ = std::chrono::milliseconds{3000}}), std::string("retry: 3000\n\n"));
    EXPECT_EQ(render({.event_ = "ping"}), std::string("event: ping\n\n"));
    EXPECT_EQ(render({}), std::string("\n"));
    EXPECT_EQ(render({.data_ = ""}), std::string("data: \n\n"));
    EXPECT_EQ(render({.id_ = std::string_view{}}), std::string("id:\n\n"));
    EXPECT_EQ(render({.data_ = "hi"}), std::string("data: hi\n\n"));
    EXPECT_TRUE(render({.retry_ = std::chrono::milliseconds{1}}).find("data:") == std::string::npos);
}

TEST(Ruvia, sse_splits_data_on_cr_crlf_and_lf_never_emitting_raw_cr) {
    EXPECT_EQ(render({.data_ = "a\rb"}), std::string("data: a\ndata: b\n\n"));
    EXPECT_EQ(render({.data_ = "a\nb"}), std::string("data: a\ndata: b\n\n"));
    EXPECT_EQ(render({.data_ = "a\r\nb"}), std::string("data: a\ndata: b\n\n"));
    EXPECT_EQ(render({.data_ = "a\r\rb"}), std::string("data: a\ndata: \ndata: b\n\n"));
    EXPECT_TRUE(!(render({.data_ = "x\ry\r\rz"}).find('\r') != std::string_view::npos));
    EXPECT_EQ(render({.data_ = "caf\xc3\xa9\r\n\xf0\x9f\x98\x80\r\n"}), "data: caf\xc3\xa9\ndata: \xf0\x9f\x98\x80\ndata: \n\n");
}

TEST(Ruvia, sse_round_trips_utf8_and_preserves_field_spaces_and_empty_data_lines) {
    using namespace std::string_view_literals;
    const auto frame = ruvia::format_sse_message({
        .data_ = "\xef\xbb\xbf  caf\xc3\xa9: \r\n\0\xf0\x9f\x98\x80\r"sv,
        .event_ = " \xe2\x82\xac: update ",
        .id_ = " \xf0\x9f\x98\x80 ",
        .retry_ = std::chrono::milliseconds{120},
    });
    const std::string_view wire = frame;
    const std::vector<parsed_event> expected{{
        " \xe2\x82\xac: update ",
        std::string("\xef\xbb\xbf  caf\xc3\xa9: \n\0\xf0\x9f\x98\x80\n"sv),
        " \xf0\x9f\x98\x80 ",
    }};
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        SCOPED_TRACE(split);
        ruvia::sse_parser parser;
        EXPECT_EQ(parse_chunks(parser, {wire.substr(0, split), wire.substr(split)}), expected);
        EXPECT_EQ(parser.reconnection_time(), std::chrono::milliseconds{120});
    }
}

TEST(Ruvia, sse_rejects_newline_in_event_or_id_and_nul_in_id) {
    const auto throws_for = [](ruvia::sse_message message) {
        try {
            (void)ruvia::format_sse_message(message);
            return false;
        } catch (const std::invalid_argument&) {
            return true;
        }
    };

    EXPECT_TRUE(throws_for({.data_ = "x", .event_ = "a\nb"}));
    EXPECT_TRUE(throws_for({.data_ = "x", .event_ = "a\rb"}));
    EXPECT_TRUE(throws_for({.id_ = "1\n2"}));
    EXPECT_TRUE(throws_for({.id_ = std::string_view{"a\0b", 3}}));
    EXPECT_TRUE(throws_for({.retry_ = std::chrono::milliseconds{-1}}));

    // Every textual field is UTF-8; a stray byte or a surrogate never reaches the stream.
    EXPECT_TRUE(throws_for({.data_ = std::string_view("\xff", 1)}));
    EXPECT_TRUE(throws_for({.data_ = "ok\r\n\xc3\r\nnext"}));
    EXPECT_TRUE(throws_for({.event_ = std::string_view("\xc3", 1)}));
    EXPECT_TRUE(throws_for({.id_ = std::string_view("\xed\xa0\x80", 3)}));
    EXPECT_EQ(render({.data_ = "caf\xc3\xa9", .event_ = "\xe2\x82\xac", .id_ = "\xf0\x9f\x98\x80"}), std::string("event: \xe2\x82\xac\nid: \xf0\x9f\x98\x80\ndata: caf\xc3\xa9\n\n"));
}

// WHATWG HTML "Interpreting an event stream": one optional space after the
// colon, a colon-less line names a field with an empty value, the event type
// resets after each dispatch while the last event ID persists, and comments and
// unknown fields are ignored.
TEST(Ruvia, sse_parser_interprets_fields_per_whatwg) {
    ruvia::sse_parser parser;
    EXPECT_EQ(parse_chunks(parser, {whatwg_stream}), whatwg_events);
    EXPECT_EQ(parser.state(), ruvia::decoder_state::active);
    EXPECT_EQ(parser.last_event_id(), "");

    // A block without data dispatches nothing but still commits its id.
    EXPECT_TRUE(parse_chunks(parser, {"id: 9\nevent: ignored\n\n"}).empty());
    EXPECT_EQ(parser.last_event_id(), "9");
    EXPECT_EQ(parse_chunks(parser, {"data:\n\n"}), (std::vector<parsed_event>{{"message", "", "9"}}));
}

TEST(Ruvia, sse_parser_is_independent_of_chunk_boundaries) {
    for (std::size_t split = 0; split <= whatwg_stream.size(); ++split) {
        EXPECT_EQ(parse_stream({whatwg_stream.substr(0, split), whatwg_stream.substr(split)}), whatwg_events) << "split at " << split;
    }
    ruvia::sse_parser parser;
    std::vector<parsed_event> events;
    for (std::size_t index = 0; index < whatwg_stream.size(); ++index) {
        const auto chunk_events = parse_chunks(parser, {whatwg_stream.substr(index, 1)});
        events.insert(events.end(), chunk_events.begin(), chunk_events.end());
    }
    EXPECT_EQ(events, whatwg_events);
}

TEST(Ruvia, sse_parser_move_transfers_partial_event_and_requires_source_reset) {
    ruvia::sse_parser parser;
    const auto partial = parser.parse("id: previous\nretry: 30\n\nevent: update\nid: next\ndata: pre");
    ASSERT_TRUE(partial.holds<ruvia::decode_need_input>());

    ruvia::sse_parser moved(std::move(parser));
    EXPECT_EQ(moved.last_event_id(), "previous");
    EXPECT_EQ(moved.reconnection_time(), std::chrono::milliseconds{30});
    EXPECT_EQ(parse_chunks(moved, {"fix\n\n"}), (std::vector<parsed_event>{{"update", "prefix", "next"}}));

    EXPECT_EQ(parser.state(), ruvia::decoder_state::failed);
    EXPECT_TRUE(parser.last_event_id().empty());
    EXPECT_FALSE(parser.reconnection_time().has_value());
    EXPECT_THROW((void)parser.parse("data: fresh\n\n"), std::logic_error);
    parser.reset();
    EXPECT_EQ(parse_chunks(parser, {"data: fresh\n\n"}), (std::vector<parsed_event>{{"message", "fresh", ""}}));
}

TEST(Ruvia, sse_parser_returns_one_event_per_call_with_consumed_bytes) {
    ruvia::sse_parser parser;
    constexpr std::string_view input = "data: a\n\ndata: b\n\n: tail";
    const auto first = parser.parse(input);
    const auto* first_event = first.get_if<ruvia::sse_event>();
    ASSERT_TRUE(first_event != nullptr);
    EXPECT_EQ(first.consumed_bytes(), std::size_t{9});
    EXPECT_EQ(first_event->data(), "a");
    const auto second = parser.parse(input.substr(first.consumed_bytes()));
    const auto* second_event = second.get_if<ruvia::sse_event>();
    ASSERT_TRUE(second_event != nullptr);
    EXPECT_EQ(second.consumed_bytes(), std::size_t{9});
    EXPECT_EQ(second_event->data(), "b");
    const auto rest = parser.parse(input.substr(18));
    EXPECT_FALSE(rest.holds<ruvia::sse_event>());
    EXPECT_EQ(rest.consumed_bytes(), std::size_t{6});
}

TEST(Ruvia, sse_parser_consumes_a_complete_crlf_blank_line_before_returning) {
    constexpr std::string_view wire = "data: first\r\n\r\ndata: second\n\n";
    constexpr auto first_size = std::string_view("data: first\r\n\r\n").size();
    for (const auto chunk : {wire, wire.substr(0, first_size - 1)}) {
        SCOPED_TRACE(chunk.size());
        ruvia::sse_parser parser;
        const auto first = parser.parse(chunk);
        const auto* event = first.get_if<ruvia::sse_event>();
        ASSERT_NE(event, nullptr);
        EXPECT_EQ(event->data(), "first");
        EXPECT_EQ(first.consumed_bytes(), std::min(first_size, chunk.size()));
        EXPECT_EQ(parse_chunks(parser, {wire.substr(first.consumed_bytes())}), (std::vector<parsed_event>{{"message", "second", ""}}));
    }
}

TEST(Ruvia, sse_parser_ends_lines_at_crlf_lf_and_cr_across_chunks) {
    EXPECT_EQ(parse_stream({"data: a\r\ndata: b\rdata: c\n\r\n"}), (std::vector<parsed_event>{{"message", "a\nb\nc", ""}}));
    // An LF opening the next chunk completes the CRLF the previous one began;
    // it is not a blank line that would dispatch early.
    EXPECT_EQ(parse_stream({"data: a\r", "\ndata: b\r", "\n\r", "\n"}), (std::vector<parsed_event>{{"message", "a\nb", ""}}));
    EXPECT_EQ(parse_stream({"data: a\r", "data: b\r\r"}), (std::vector<parsed_event>{{"message", "a\nb", ""}}));
    EXPECT_EQ(parse_stream({"data: a\r", "\r"}), (std::vector<parsed_event>{{"message", "a", ""}}));
}

TEST(Ruvia, sse_parser_skips_one_leading_bom) {
    EXPECT_EQ(parse_stream({"\xEF", "\xBB", "\xBF", "data: x\n\n"}), (std::vector<parsed_event>{{"message", "x", ""}}));
    // Only one BOM is stripped; a second one starts the first field name.
    EXPECT_EQ(parse_stream({"\xEF\xBB\xBF\xEF\xBB\xBF"
                            "data: y\n\ndata: z\n\n"}),
        (std::vector<parsed_event>{{"message", "z", ""}}));
    // A partial BOM is ordinary input.
    EXPECT_EQ(parse_stream({"\xEF\xBB", "data: y\n\ndata: z\n\n"}), (std::vector<parsed_event>{{"message", "z", ""}}));
    EXPECT_EQ(parse_stream({"\xEF", "\n\ndata: z\n\n"}), (std::vector<parsed_event>{{"message", "z", ""}}));
}

TEST(Ruvia, sse_parser_accepts_only_ascii_digit_retry_values) {
    ruvia::sse_parser parser;
    EXPECT_EQ(parser.reconnection_time(), std::nullopt);
    EXPECT_TRUE(parse_chunks(parser, {"retry: 3000\n"}).empty());
    EXPECT_EQ(parser.reconnection_time(), std::chrono::milliseconds{3000});
    for (const std::string_view invalid : {"retry: 12a\n", "retry:\n", "retry\n", "retry: -5\n", "retry:  7\n", "retry: 1.5\n", "retry: +1\n"}) {
        EXPECT_TRUE(parse_chunks(parser, {invalid}).empty());
        EXPECT_EQ(parser.reconnection_time(), std::chrono::milliseconds{3000}) << invalid;
    }
    EXPECT_TRUE(parse_chunks(parser, {"retry: 12", "34\r\n"}).empty());
    EXPECT_EQ(parser.reconnection_time(), std::chrono::milliseconds{1234});
    EXPECT_TRUE(parse_chunks(parser, {"retry: 0\n"}).empty());
    EXPECT_EQ(parser.reconnection_time(), std::chrono::milliseconds{0});
    EXPECT_TRUE(parse_chunks(parser, {"retry: 99999999999999999999999999\n"}).empty());
    EXPECT_EQ(parser.reconnection_time(), std::chrono::milliseconds::max());
}

TEST(Ruvia, sse_parser_replaces_ill_formed_utf8_and_ignores_ids_with_nul) {
    constexpr std::string_view input("id: a\0b\nevent: \xE2\x82\ndata: \xFF\xC3\ndata: caf\xC3\xA9\n\n", 40);
    EXPECT_EQ(parse_stream({input}), (std::vector<parsed_event>{{"\xEF\xBF\xBD", "\xEF\xBF\xBD\xEF\xBF\xBD\ncaf\xC3\xA9", ""}}));
    // A truncated sequence at a line end is replaced; the LF stays a separator.
    EXPECT_EQ(parse_stream({"data: \xE2\x82\ndata: \xAC\n\n"}), (std::vector<parsed_event>{{"message", "\xEF\xBF\xBD\n\xEF\xBF\xBD", ""}}));
}

TEST(Ruvia, sse_parser_stops_buffering_an_id_at_nul_regardless_of_input_split) {
    using namespace std::string_view_literals;
    constexpr auto input = "id: old\r\nid: 12345678\0ignored-suffix\r\ndata: ok\r\n\r\n"sv;
    const std::vector<parsed_event> expected{{"message", "ok", "old"}};
    for (std::size_t split = 0; split <= input.size(); ++split) {
        SCOPED_TRACE(split);
        ruvia::sse_parser parser({.event_limit_ = ruvia::protocol_byte_limit::limited(8)});
        EXPECT_EQ(parse_chunks(parser, {input.substr(0, split), input.substr(split)}), expected);
    }

    ruvia::sse_parser parser({.event_limit_ = ruvia::protocol_byte_limit::limited(8)});
    const auto over_limit = parser.parse("id: 123456789\0ignored-suffix\n"sv);
    ASSERT_TRUE(over_limit.holds<ruvia::sse_parse_failure>());
    EXPECT_EQ(over_limit.get_if<ruvia::sse_parse_failure>()->error(), ruvia::sse_parse_error::event_limit_exceeded);
}

TEST(Ruvia, sse_parser_fails_an_event_over_its_limit_and_reset_reuses_it) {
    ruvia::sse_parser parser({.event_limit_ = ruvia::protocol_byte_limit::limited(8)});
    // Seven data bytes and their LF fill the limit exactly.
    EXPECT_EQ(parse_chunks(parser, {"id: 1\ndata: 1234567\n\n"}), (std::vector<parsed_event>{{"message", "1234567", "1"}}));
    // Comments and ignored fields buffer nothing, whatever their length.
    EXPECT_TRUE(parse_chunks(parser, {": " + std::string(1000, 'c') + "\nignored: " + std::string(1000, 'i') + "\n"}).empty());
    EXPECT_EQ(parser.state(), ruvia::decoder_state::active);

    const auto failed = parser.parse("data: 1234\ndata: 567\n\n");
    EXPECT_FALSE(failed.holds<ruvia::sse_event>());
    const auto* failure = failed.get_if<ruvia::sse_parse_failure>();
    EXPECT_TRUE(failure != nullptr && failure->error() == ruvia::sse_parse_error::event_limit_exceeded);
    EXPECT_EQ(parser.state(), ruvia::decoder_state::failed);
    EXPECT_THROW((void)parser.parse("data: x\n\n"), std::logic_error);
    parser.finish_input();
    EXPECT_EQ(parser.state(), ruvia::decoder_state::failed);

    parser.reset();
    EXPECT_EQ(parser.state(), ruvia::decoder_state::active);
    EXPECT_EQ(parser.last_event_id(), "");
    EXPECT_EQ(parse_chunks(parser,
                  {"\xEF\xBB\xBF"
                   "data: ok\n\n"}),
        (std::vector<parsed_event>{{"message", "ok", ""}}));

    // A pending event type counts too.
    EXPECT_TRUE(parse_chunks(parser, {"event: 123456789\n"}).empty());
    EXPECT_EQ(parser.state(), ruvia::decoder_state::failed);
}

TEST(Ruvia, sse_parser_reports_the_same_limit_failure_offset_across_splits) {
    constexpr std::string_view wire = "data: caf\xc3\xa9 au lait\r\n\r\n";
    constexpr auto failure_end = std::string_view("data: caf\xc3\xa9 au").size();
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        SCOPED_TRACE(split);
        ruvia::sse_parser parser({.event_limit_ = ruvia::protocol_byte_limit::limited(7)});
        const auto first = parser.parse(wire.substr(0, split));
        if (split >= failure_end) {
            ASSERT_TRUE(first.holds<ruvia::sse_parse_failure>());
            EXPECT_EQ(first.consumed_bytes(), failure_end);
        } else {
            ASSERT_TRUE(first.holds<ruvia::decode_need_input>());
            ASSERT_EQ(first.consumed_bytes(), split);
            const auto second = parser.parse(wire.substr(split));
            ASSERT_TRUE(second.holds<ruvia::sse_parse_failure>());
            EXPECT_EQ(first.consumed_bytes() + second.consumed_bytes(), failure_end);
        }
    }
}

TEST(Ruvia, sse_parser_bounds_utf8_replacement_in_buffered_fields) {
    ruvia::sse_parser parser({.event_limit_ = ruvia::protocol_byte_limit::limited(4)});
    for (const std::string_view input : {"data: \xFF\xFF\n\n", "data: \377ab\n\n", "event: e\ndata: \xFF\n\n", "event: \xFF\xFF\n", "id: \xFF\xFF\n\n"}) {
        SCOPED_TRACE(input);
        const auto failed = parser.parse(input);
        const auto* failure = failed.get_if<ruvia::sse_parse_failure>();
        ASSERT_NE(failure, nullptr);
        EXPECT_EQ(failure->error(), ruvia::sse_parse_error::event_limit_exceeded);
        EXPECT_EQ(parser.state(), ruvia::decoder_state::failed);
        EXPECT_TRUE(parser.last_event_id().empty());
        parser.reset();
    }
    EXPECT_EQ(parse_chunks(parser, {"data: \xFF\n\n"}), (std::vector<parsed_event>{{"message", "\xEF\xBF\xBD", ""}}));
}

TEST(Ruvia, sse_parser_finish_discards_an_incomplete_event) {
    ruvia::sse_parser parser;
    EXPECT_EQ(parse_chunks(parser, {"id: 9\n\nretry: 50\ndata: pending\n", "id: 10\nretry: 60"}), std::vector<parsed_event>{});
    parser.finish_input();
    EXPECT_EQ(parser.state(), ruvia::decoder_state::finished);
    EXPECT_EQ(parser.last_event_id(), "9");
    EXPECT_EQ(parser.reconnection_time(), std::chrono::milliseconds{50});
    EXPECT_THROW((void)parser.parse("\n"), std::logic_error);

    parser.reset();
    EXPECT_EQ(parser.reconnection_time(), std::nullopt);
    EXPECT_EQ(parse_chunks(parser, {"data: fresh\n\n"}), (std::vector<parsed_event>{{"message", "fresh", ""}}));
}
