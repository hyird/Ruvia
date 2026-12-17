#include <algorithm>
#include <array>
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

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multipart.h"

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
    ASSERT_TRUE(plain.has_value());
    EXPECT_EQ(plain->value(), std::string_view("abc123"));

    const auto quoted = ruvia::parse_multipart_boundary(R"(multipart/form-data; boundary="a b")");
    ASSERT_TRUE(quoted.has_value());
    EXPECT_EQ(quoted->value(), std::string_view("a b"));

    const auto quoted_special = ruvia::parse_multipart_boundary(R"(multipart/form-data; boundary="a:b")");
    ASSERT_TRUE(quoted_special.has_value());
    EXPECT_EQ(quoted_special->value(), std::string_view("a:b"));

    const auto quoted_pair = ruvia::parse_multipart_boundary(R"(multipart/form-data; boundary="a\?b")");
    ASSERT_TRUE(quoted_pair.has_value());
    EXPECT_EQ(quoted_pair->value(), std::string_view("a?b"));

    // A different media type is not applicable to the multipart parser.
    const auto wrong_type = ruvia::parse_multipart_boundary("text/plain; boundary=abc");
    EXPECT_FALSE(wrong_type.has_value());
    EXPECT_TRUE(!wrong_type && wrong_type.error() == ruvia::multipart_boundary_error::not_form_data);

    // Once multipart/form-data is declared, an invalid boundary is an HTTP
    // request failure rather than a Web-layer parsing policy decision.
    for (const std::string_view invalid : {"multipart/form-data", "multipart/form-data; charset=utf-8", "multipart/form-data; boundary=", "multipart/form-data; boundary=a:b", R"(multipart/form-data; boundary="a;b")", "multipart/form-data; boundary=one; boundary=two", "multipart/form-data; boundary=abc; charset=utf-8; CHARSET=latin1", "multipart/form-data; boundary=abc; broken", "multipart/form-data; broken; boundary=abc", "multipart/form-data; boundary =abc", "multipart/form-data; boundary= abc", "multipart/form-data; boundary=abc; charset=unquoted value", R"(multipart/form-data; boundary=abc; charset="unterminated)", "multipart/form-data; boundary=abc; =value"}) {
        const auto result_value = ruvia::parse_multipart_boundary(invalid);
        EXPECT_FALSE(result_value.has_value());
        EXPECT_TRUE(!result_value && result_value.error() == ruvia::multipart_boundary_error::invalid_boundary);
        if (!result_value) {
            const auto error = ruvia::make_http_protocol_error(result_value.error());
            EXPECT_EQ(error.status(), ruvia::http_status::bad_request);
            EXPECT_EQ(std::string_view(error.what()), std::string_view("invalid multipart boundary"));
        }
    }

    const auto extension = ruvia::parse_multipart_boundary(R"(multipart/form-data; charset="utf-8"; boundary=abc)");
    EXPECT_TRUE(extension.has_value());
    if (extension) {
        EXPECT_EQ(extension->value(), std::string_view("abc"));
    }
}

TEST(Ruvia, multipart_http_parameters_and_mime_part_parameters_have_distinct_token_grammars) {
    for (const std::string_view field : {"multipart/form-data; {x}=a; boundary=b", "multipart/form-data; boundary=b; x={v}", R"(multipart/form-data; boundary="b"extra)"}) {
        const auto result = ruvia::parse_multipart_boundary(field);
        ASSERT_FALSE(result.has_value()) << field;
        EXPECT_EQ(result.error(), ruvia::multipart_boundary_error::invalid_boundary);
    }
    const auto boundary = ruvia::parse_multipart_boundary(R"(multipart/form-data; x="{v};\""; boundary=b)");
    ASSERT_TRUE(boundary.has_value());
    const auto parts = ruvia::parse_multipart_body("--b\r\nContent-Disposition: form-data; name={v}\r\n\r\nx\r\n--b--\r\n", {.boundary_ = *boundary});
    ASSERT_TRUE(parts.has_value());
    ASSERT_EQ(parts->size(), 1U);
    EXPECT_EQ(parts->front().name(), "{v}");
}

TEST(Ruvia, multipart_boundary_allows_empty_http_parameter_slots_without_relaxing_validation) {
    for (const std::string_view valid : {"multipart/form-data;;boundary=abc;", "multipart/form-data; ; boundary=abc; \t;", R"(multipart/form-data;;charset="utf-8";;boundary="a b";;)"}) {
        const auto result = ruvia::parse_multipart_boundary(valid);
        EXPECT_TRUE(result.has_value());
        if (result) {
            const auto expected = valid.find("a b") == std::string_view::npos ? "abc" : "a b";
            EXPECT_EQ(result->value(), std::string_view(expected));
        }
    }
    for (const std::string_view invalid : {"multipart/form-data; ; ;", "multipart/form-data;;boundary=;", "multipart/form-data;;boundary=abc;;BOUNDARY=abc;", "multipart/form-data;;boundary=abc;;charset=utf-8;;CHARSET=latin1;", "multipart/form-data;;boundary=abc;;broken;", "multipart/form-data;;boundary =abc;", "multipart/form-data;;boundary= abc;"}) {
        const auto result = ruvia::parse_multipart_boundary(invalid);
        EXPECT_TRUE(!result && result.error() == ruvia::multipart_boundary_error::invalid_boundary);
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
    for (const std::string_view wire : {
             "--BOUNDA",
             "--BOUNDARY\r\nContent-Disposition: form-data; name=\"field\"\r\n",
             "--BOUNDARY\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\ntruncated",
         }) {
        SCOPED_TRACE(wire);
        ruvia::multipart_parser parser({.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
        parser.feed(wire);
        ASSERT_TRUE(parser.poll().holds<ruvia::decode_need_input>());
        parser.finish_input();

        const auto result = parser.poll();
        const auto* failure = result.get_if<ruvia::multipart_parse_failure>();
        ASSERT_NE(failure, nullptr);
        EXPECT_EQ(failure->error(), ruvia::multipart_parse_error::incomplete_body);
        EXPECT_EQ(ruvia::make_http_protocol_error(failure->error()).status(), ruvia::http_status::bad_request);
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
        "--form\r\n"
        R"(Content-Disposition: form-data; name=" plain ;name "; filename=" annual report.txt ")"
        "\r\n\r\nlast\r\n"
        "--form--\r\n";
    constexpr std::array<std::string_view, 4> names{R"(upload";set)", R"(empty\upload)", R"(note\";;label)", " plain ;name "};
    constexpr std::array<std::string_view, 4> filenames{R"(draft\";v;2.txt)", "", "", " annual report.txt "};
    constexpr std::array<std::string_view, 4> bodies{"sample contents for the uploaded file", "", "", "last"};
    constexpr std::array has_filename{true, true, false, true};
    const auto check_metadata = [&](const auto& part, std::size_t index) {
        EXPECT_EQ(part.name(), names[index]);
        EXPECT_EQ(part.filename(), filenames[index]);
        EXPECT_EQ(part.has_filename(), has_filename[index]);
    };

    const auto options = ruvia::multipart_parse_options{.boundary_ = ruvia::test::make_multipart_boundary("form")};
    const auto parsed = ruvia::parse_multipart_body(wire, options);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->size(), names.size());
    for (std::size_t index = 0; index < names.size(); ++index) {
        check_metadata((*parsed)[index], index);
        EXPECT_EQ((*parsed)[index].body(), bodies[index]);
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
    struct expected_field final {
        std::string_view name_{};
        std::string_view content_type_{};
        std::string_view body_{};
    };
    constexpr std::array fields{
        expected_field{"留言", "text/plain; charset=UTF-8", "你好，世界"},
        expected_field{"language", "", "zh"},
        expected_field{"留言", "text/plain; charset=\"utf-8\"", "再见 🌍"},
    };
    const auto check_part = [](const auto& part, const expected_field& expected) {
        EXPECT_EQ(part.name(), expected.name_);
        EXPECT_FALSE(part.has_filename());
        EXPECT_EQ(part.content_type(), expected.content_type_);
        EXPECT_EQ(part.body(), expected.body_);
    };

    const auto boundary = ruvia::test::make_multipart_boundary("feedback");
    const auto parsed = ruvia::parse_multipart_body(wire, {.boundary_ = boundary});
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->size(), fields.size());
    for (std::size_t index = 0; index < fields.size(); ++index) {
        SCOPED_TRACE(index);
        check_part((*parsed)[index], fields[index]);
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
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->size(), names.size());
    for (std::size_t index = 0; index < names.size(); ++index) {
        check_part((*parsed)[index], index);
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
    ASSERT_TRUE(buffered.has_value());
    ASSERT_EQ(buffered->size(), names.size());
    for (std::size_t index = 0; index < names.size(); ++index) {
        EXPECT_EQ((*buffered)[index].name(), names[index]);
        EXPECT_EQ((*buffered)[index].content_type(), types[index]);
        EXPECT_FALSE((*buffered)[index].has_filename());
        EXPECT_EQ((*buffered)[index].body(), bodies[index]);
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
        EXPECT_FALSE(parsed.has_value());
        if (!parsed) {
            const auto error = ruvia::make_http_protocol_error(parsed.error());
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
        EXPECT_FALSE(parsed.has_value());
        if (!parsed) {
            const auto error = ruvia::make_http_protocol_error(parsed.error());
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
    const auto parsed_parts = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
    ASSERT_TRUE(parsed_parts.has_value());
    const auto& parts = *parsed_parts;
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
    EXPECT_FALSE(parsed.has_value());
    if (!parsed) {
        const auto error = ruvia::make_http_protocol_error(parsed.error());
        EXPECT_EQ(error.status(), ruvia::http_status::bad_request);
        EXPECT_EQ(std::string_view(error.what()), std::string_view("incomplete multipart body"));
    }
    EXPECT_THROW((void)ruvia::parse_multipart_body(truncated, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")}).value(), tl::bad_expected_access<ruvia::multipart_parse_error>);
}

TEST(Ruvia, multipart_complete_body_parser_shares_incremental_limits) {
    std::string oversized_preamble(64 * 1024 + 1, 'x');
    std::string complete_error_message;
    const auto parsed = ruvia::parse_multipart_body(oversized_preamble, {.boundary_ = ruvia::test::make_multipart_boundary("BOUNDARY")});
    EXPECT_FALSE(parsed.has_value());
    if (!parsed) {
        const auto error = ruvia::make_http_protocol_error(parsed.error());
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
        EXPECT_FALSE(parsed.has_value());
        if (!parsed) {
            EXPECT_EQ(ruvia::make_http_protocol_error(parsed.error()).status(), ruvia::http_status::content_too_large);
            EXPECT_EQ(std::string_view(ruvia::make_http_protocol_error(parsed.error()).what()), message);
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

    const auto accepted = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_parts_ = 3, .max_metadata_bytes_ = 3 * header_value.size()});
    ASSERT_TRUE(accepted.has_value());
    EXPECT_EQ(accepted->size(), std::size_t{3});
    const auto too_many = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_parts_ = 2});
    EXPECT_FALSE(too_many.has_value());
    if (!too_many) {
        EXPECT_EQ(ruvia::make_http_protocol_error(too_many.error()).status(), ruvia::http_status::content_too_large);
    }
    const auto too_large = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_metadata_bytes_ = 3 * header_value.size() - 1});
    EXPECT_FALSE(too_large.has_value());
    if (!too_large) {
        EXPECT_EQ(ruvia::make_http_protocol_error(too_large.error()).status(), ruvia::http_status::content_too_large);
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

    const auto expected_result = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("abc")});
    ASSERT_TRUE(expected_result.has_value());
    const auto& expected = *expected_result;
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

    const auto parsed_parts = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("b")});
    ASSERT_TRUE(parsed_parts.has_value());
    const auto& parts = *parsed_parts;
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
            ASSERT_TRUE(buffered.has_value());
            ASSERT_EQ(buffered->size(), std::size_t{1});
            EXPECT_EQ(buffered->front().name(), "field");
            EXPECT_TRUE(buffered->front().body().empty());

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
                EXPECT_EQ(part->name(), buffered->front().name());
                EXPECT_EQ(part->body(), buffered->front().body());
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
        EXPECT_FALSE(buffered.has_value());
        if (!buffered) {
            EXPECT_EQ(ruvia::make_http_protocol_error(buffered.error()).status(), ruvia::http_status::content_too_large);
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

TEST(Ruvia, multipart_part_ignores_filename_star_parameter) {
    const std::string body =
        "--b\r\n"
        "Content-Disposition: form-data; name=\"upload\"; filename=\"a.txt\"; filename*=UTF-8''b.txt\r\n"
        "\r\n"
        "data\r\n"
        "--b--\r\n";
    const auto parsed_parts = ruvia::parse_multipart_body(body, {.boundary_ = ruvia::test::make_multipart_boundary("b")});
    ASSERT_TRUE(parsed_parts.has_value());
    const auto& parts = *parsed_parts;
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
        EXPECT_TRUE(!parsed && std::string_view(ruvia::make_http_protocol_error(parsed.error()).code()) == "multipart_invalid_delimiter");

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
    ASSERT_TRUE(boundary.has_value());
    const ruvia::multipart_parse_options options{.boundary_ = *boundary};
    constexpr std::array<std::string_view, 3> filenames{R"(report"final.txt)", "", ""};
    constexpr std::array<std::string_view, 3> bodies{"first file ends with a line break\r\n", "", "last file has no filename"};
    constexpr std::array<bool, 3> has_filenames{true, true, false};

    auto parsed = ruvia::parse_multipart_body(wire, options);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->size(), bodies.size());
    for (std::size_t index = 0; index < bodies.size(); ++index) {
        EXPECT_EQ((*parsed)[index].name(), "file;list");
        EXPECT_EQ((*parsed)[index].has_filename(), has_filenames[index]);
        EXPECT_EQ((*parsed)[index].filename(), filenames[index]);
        EXPECT_EQ((*parsed)[index].body(), bodies[index]);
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
    const auto escaped_part = std::move(parsed->front());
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
            ASSERT_TRUE(buffered.has_value());
            ASSERT_EQ(buffered->size(), bodies.size());
            for (std::size_t index = 0; index < bodies.size(); ++index) {
                EXPECT_EQ((*buffered)[index].name(), names[index]);
                EXPECT_EQ((*buffered)[index].body(), bodies[index]);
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
    EXPECT_EQ(parser.state(), ruvia::codec_state::active);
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
    EXPECT_EQ(parser.state(), ruvia::codec_state::finished);
    parser.reset();
    EXPECT_EQ(parser.state(), ruvia::codec_state::active);
    EXPECT_EQ(parse_one("second", "two"), std::string("two"));
    EXPECT_EQ(parser.state(), ruvia::codec_state::finished);

    parser.reset();
    parser.feed("--b\r\nContent-Disposition: form-data; name=\"cut\"\r\n\r\ntruncated");
    parser.finish_input();
    const auto failed = parser.poll();
    EXPECT_TRUE(failed.holds<ruvia::multipart_parse_failure>());
    EXPECT_EQ(parser.state(), ruvia::codec_state::failed);
    parser.reset();
    EXPECT_EQ(parser.state(), ruvia::codec_state::active);
    EXPECT_EQ(parse_one("third", "three"), std::string("three"));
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

    auto parsed_result = ruvia::parse_multipart_body(wire, {.boundary_ = ruvia::test::make_multipart_boundary("abc")});
    ASSERT_TRUE(parsed_result.has_value());
    auto parsed = std::move(*parsed_result);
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
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->size(), 1U);
    EXPECT_EQ(parsed->front().name(), "note");
    EXPECT_EQ(parsed->front().filename(), "hello (;world).txt");
    EXPECT_EQ(parsed->front().content_type(), content_type);
    EXPECT_EQ(parsed->front().body(), "hello");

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
    const auto accepted = ruvia::parse_multipart_body(wire, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_metadata_bytes_ = headers.size()});
    ASSERT_TRUE(accepted.has_value());
    EXPECT_EQ(accepted->size(), std::size_t{1});
    const auto oversized = ruvia::parse_multipart_body(wire, {.boundary_ = ruvia::test::make_multipart_boundary("abc"), .max_metadata_bytes_ = headers.size() - 1});
    EXPECT_FALSE(oversized.has_value());
    if (!oversized) {
        EXPECT_TRUE(ruvia::make_http_protocol_error(oversized.error()).status() == ruvia::http_status::content_too_large);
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
        EXPECT_FALSE(buffered.has_value());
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
