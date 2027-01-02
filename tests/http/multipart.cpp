#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "content_decoding_fixture.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_multipart.h"

namespace {

using namespace ruvia;

template <typename parser_type>
concept multipart_parser_can_poll = requires(parser_type&& parser) {
    std::forward<parser_type>(parser).poll();
};
static_assert(multipart_parser_can_poll<multipart_parser&> && !multipart_parser_can_poll<multipart_parser>);

struct expected_part final {
    std::string_view name_{};
    std::string_view body_{};
    std::optional<std::string_view> filename_{};
    std::string_view content_type_{};
};

multipart_parse_options make_options(std::string_view boundary) {
    return {.boundary_ = test::make_multipart_boundary(boundary)};
}

template <typename part_type>
void check_part_meta(const part_type& part, const expected_part& expected) {
    EXPECT_EQ(part.name(), expected.name_);
    EXPECT_EQ(part.has_filename(), expected.filename_.has_value());
    EXPECT_EQ(part.filename(), expected.filename_.value_or(std::string_view{}));
    EXPECT_EQ(part.content_type(), expected.content_type_);
}

void expect_buffered(std::string_view wire, const multipart_parse_options& options, std::span<const expected_part> expected) {
    const auto parsed = parse_multipart_body(wire, options);
    ASSERT_TRUE(parsed.has_value());
    ASSERT_EQ(parsed->size(), expected.size());
    for (std::size_t i = 0; i < expected.size(); ++i) {
        SCOPED_TRACE(i);
        check_part_meta((*parsed)[i], expected[i]);
        EXPECT_EQ((*parsed)[i].body(), expected[i].body_);
    }
}

template <typename next_chunk_fn>
void run_streamed(const multipart_parse_options& options, std::span<const expected_part> expected, next_chunk_fn&& next_chunk, bool reuse_buffer = false, std::optional<bool> expect_eof = std::nullopt, bool require_empty_complete = false) {
    multipart_parser parser(options);
    std::string receive_buffer, body;
    std::size_t index = 0;
    bool eof = false, done = false;
    while (!done) {
        if (const auto chunk = next_chunk(); chunk.has_value()) {
            if (reuse_buffer) {
                receive_buffer.assign(*chunk);
                parser.feed(receive_buffer);
                std::ranges::fill(receive_buffer, '\0');
            } else {
                parser.feed(*chunk);
            }
        } else {
            ASSERT_FALSE(eof);
            parser.finish_input();
            eof = true;
        }
        for (;;) {
            const auto result = parser.poll();
            ASSERT_FALSE(result.holds<multipart_parse_failure>());
            if (const auto* part = result.get_if<multipart_stream_part>()) {
                ASSERT_LT(index, expected.size());
                check_part_meta(*part, expected[index]);
                body.append(part->body());
                if (require_empty_complete && expected[index].body_.empty()) {
                    EXPECT_EQ(part->phase(), multipart_chunk_phase::complete);
                }
                if (part->phase() == multipart_chunk_phase::complete || part->phase() == multipart_chunk_phase::last) {
                    EXPECT_EQ(body, expected[index++].body_);
                    body.clear();
                }
                continue;
            }
            done = result.holds<decode_complete>();
            ASSERT_TRUE(done || result.holds<decode_need_input>());
            break;
        }
    }
    if (expect_eof.has_value()) {
        EXPECT_EQ(eof, *expect_eof);
    }
    EXPECT_EQ(index, expected.size());
    EXPECT_TRUE(parser.poll().holds<decode_complete>());
}

void expect_streamed_chunks(std::span<const std::string_view> chunks, const multipart_parse_options& options, std::span<const expected_part> expected, bool reuse_buffer = false, std::optional<bool> expect_eof = std::nullopt) {
    std::size_t next = 0;
    run_streamed(options, expected, [&]() -> std::optional<std::string_view> {
        while (next < chunks.size() && chunks[next].empty()) {
            ++next;
        }
        return next < chunks.size() ? std::optional<std::string_view>(chunks[next++]) : std::nullopt;
    }, reuse_buffer, expect_eof);
}

void expect_streamed_step(std::string_view wire, const multipart_parse_options& options, std::span<const expected_part> expected, std::size_t step, bool require_empty_complete = false) {
    std::size_t offset = 0;
    run_streamed(options, expected, [&]() -> std::optional<std::string_view> {
        if (offset >= wire.size()) {
            return std::nullopt;
        }
        const auto chunk = wire.substr(offset, step);
        offset += chunk.size();
        return chunk;
    }, false, std::nullopt, require_empty_complete);
}

void expect_both_parsers(std::string_view wire, const multipart_parse_options& options, std::span<const expected_part> expected, std::initializer_list<std::size_t> steps = {1}, bool require_empty_complete = false) {
    expect_buffered(wire, options, expected);
    for (const std::size_t step : steps) {
        SCOPED_TRACE(step);
        expect_streamed_step(wire, options, expected, step, require_empty_complete);
    }
}

void expect_both_fail(std::string_view wire, const multipart_parse_options& options, http_status_code status, std::string_view expected_what = {}, std::string_view expected_code = {}, bool bytewise = false) {
    const auto check_err = [&](multipart_parse_error err) {
        const auto proto = make_http_protocol_error(err);
        EXPECT_EQ(proto.status(), status);
        if (!expected_what.empty()) {
            EXPECT_EQ(std::string_view(proto.what()), expected_what);
        }
        if (!expected_code.empty()) {
            EXPECT_EQ(std::string_view(proto.code()), expected_code);
        }
    };
    const auto buffered = parse_multipart_body(wire, options);
    ASSERT_FALSE(buffered.has_value());
    check_err(buffered.error());

    multipart_parser parser(options);
    std::optional<multipart_parse_error> streamed_error;
    const auto poll_step = [&] {
        for (;;) {
            const auto res = parser.poll();
            ASSERT_FALSE(res.holds<decode_complete>());
            if (const auto* fail = res.get_if<multipart_parse_failure>()) {
                streamed_error = fail->error();
                return;
            }
            if (res.holds<decode_need_input>()) {
                return;
            }
        }
    };
    if (bytewise) {
        for (std::size_t i = 0; i < wire.size() && !streamed_error; ++i) {
            parser.feed(wire.substr(i, 1));
            poll_step();
        }
    } else {
        parser.feed(wire);
        poll_step();
    }
    if (!streamed_error) {
        parser.finish_input();
        poll_step();
    }
    ASSERT_TRUE(streamed_error.has_value());
    check_err(*streamed_error);
    const auto repeated = parser.poll();
    ASSERT_TRUE(repeated.holds<multipart_parse_failure>() && repeated.get_if<multipart_parse_failure>()->error() == *streamed_error);
}

}  // namespace

TEST(Ruvia, multipart_boundary_grammar_and_content_type_parsing) {
    const multipart_boundary spaced("a b");
    const multipart_boundary maximum(std::string(70, 'x'));
    EXPECT_EQ(spaced.value(), "a b");
    EXPECT_EQ(maximum.value().size(), 70U);
    const auto parsed_val = multipart_boundary::try_parse("a b");
    ASSERT_TRUE(parsed_val.has_value());
    EXPECT_EQ(parsed_val->value(), "a b");

    for (const std::string& bad : {std::string{}, std::string(71, 'x'), std::string("trailing "), std::string("semi;colon"), std::string("bad\r\nvalue")}) {
        EXPECT_THROW((void)multipart_boundary(bad), std::invalid_argument);
        EXPECT_FALSE(multipart_boundary::try_parse(bad).has_value());
    }

    constexpr std::pair<std::string_view, std::string_view> valid_ct[]{
        {"multipart/form-data; boundary=abc123", "abc123"},
        {R"(multipart/form-data; boundary="a b")", "a b"},
        {R"(multipart/form-data; boundary="a:b")", "a:b"},
        {R"(multipart/form-data; boundary="a\?b")", "a?b"},
        {R"(multipart/form-data; charset="utf-8"; boundary=abc)", "abc"},
        {"multipart/form-data;;boundary=abc;", "abc"},
        {"multipart/form-data; ; boundary=abc; \t;", "abc"},
        {R"(multipart/form-data;;charset="utf-8";;boundary="a b";;)", "a b"},
        {R"(multipart/form-data; x="{v};\""; boundary=b)", "b"},
    };
    for (const auto& [header, expected] : valid_ct) {
        SCOPED_TRACE(header);
        const auto result = parse_multipart_boundary(header);
        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(result->value(), expected);
    }

    const auto wrong_type = parse_multipart_boundary("text/plain; boundary=abc");
    ASSERT_FALSE(wrong_type.has_value());
    EXPECT_EQ(wrong_type.error(), multipart_boundary_error::not_form_data);

    for (const std::string_view header : {"multipart/form-data", "multipart/form-data; charset=utf-8", "multipart/form-data; boundary=", "multipart/form-data; boundary=a:b", R"(multipart/form-data; boundary="a;b")", "multipart/form-data; boundary=one; boundary=two", "multipart/form-data; boundary=abc; charset=utf-8; CHARSET=latin1", "multipart/form-data; boundary=abc; broken", "multipart/form-data; broken; boundary=abc", "multipart/form-data; boundary =abc", "multipart/form-data; boundary= abc", "multipart/form-data; boundary=abc; charset=unquoted value", R"(multipart/form-data; boundary=abc; charset="unterminated)", "multipart/form-data; boundary=abc; =value", "multipart/form-data; {x}=a; boundary=b", "multipart/form-data; boundary=b; x={v}", R"(multipart/form-data; boundary="b"extra)", "multipart/form-data; ; ;", "multipart/form-data;;boundary=;", "multipart/form-data;;boundary=abc;;BOUNDARY=abc;", "multipart/form-data;;boundary=abc;;charset=utf-8;;CHARSET=latin1;", "multipart/form-data;;boundary=abc;;broken;", "multipart/form-data;;boundary =abc;", "multipart/form-data;;boundary= abc;"}) {
        SCOPED_TRACE(header);
        const auto result = parse_multipart_boundary(header);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error(), multipart_boundary_error::invalid_boundary);
        const auto error = make_http_protocol_error(result.error());
        EXPECT_EQ(error.status(), http_status::bad_request);
        EXPECT_EQ(std::string_view(error.what()), "invalid multipart boundary");
    }

    // MIME part parameter grammar allows braces in tokens even though HTTP tchar does not.
    const auto parts = parse_multipart_body("--b\r\nContent-Disposition: form-data; name={v}\r\n\r\nx\r\n--b--\r\n", make_options("b"));
    ASSERT_TRUE(parts.has_value() && parts->size() == 1U);
    EXPECT_EQ(parts->front().name(), "{v}");
}

TEST(Ruvia, multipart_parser_eof_close_and_incomplete_bodies) {
    multipart_parser parser(make_options("BOUNDARY"));
    parser.feed("--BOUNDARY\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\nvalue\r\n--BOUNDARY--");

    const auto first = parser.poll();
    const auto* first_part = first.get_if<multipart_stream_part>();
    ASSERT_NE(first_part, nullptr);
    EXPECT_EQ(first_part->phase(), multipart_chunk_phase::first);
    EXPECT_EQ(first_part->body(), "value");
    EXPECT_TRUE(parser.poll().holds<decode_need_input>());

    parser.finish_input();
    const auto last = parser.poll();
    const auto* last_part = last.get_if<multipart_stream_part>();
    ASSERT_NE(last_part, nullptr);
    EXPECT_EQ(last_part->phase(), multipart_chunk_phase::last);
    EXPECT_TRUE(last_part->body().empty());
    EXPECT_TRUE(parser.poll().holds<decode_complete>());
    EXPECT_THROW(parser.feed("ignored"), std::logic_error);

    for (const std::string_view wire : {"--BOUNDA", "--BOUNDARY\r\nContent-Disposition: form-data; name=\"field\"\r\n", "--BOUNDARY\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\ntruncated"}) {
        SCOPED_TRACE(wire);
        multipart_parser inc(make_options("BOUNDARY"));
        inc.feed(wire);
        ASSERT_TRUE(inc.poll().holds<decode_need_input>());
        inc.finish_input();
        const auto res = inc.poll();
        const auto* failure = res.get_if<multipart_parse_failure>();
        ASSERT_NE(failure, nullptr);
        EXPECT_EQ(failure->error(), multipart_parse_error::incomplete_body);
        EXPECT_EQ(make_http_protocol_error(failure->error()).status(), http_status::bad_request);
    }

    constexpr std::string_view truncated = "--BOUNDARY\r\nContent-Disposition: form-data; name=\"x\"\r\n\r\nmissing close";
    expect_both_fail(truncated, make_options("BOUNDARY"), http_status::bad_request, "incomplete multipart body");
}

TEST(Ruvia, multipart_disposition_quoting_case_utf8_and_filename_star) {
    // RFC 7578 §4.2 / RFC 9110 §5.6.4 quoted-pairs across bytewise chunks.
    constexpr std::string_view quoted_wire =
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
        "\r\n\r\nlast\r\n--form--\r\n";
    constexpr std::array quoted_parts{expected_part{R"(upload";set)", "sample contents for the uploaded file", R"(draft\";v;2.txt)"}, expected_part{R"(empty\upload)", "", ""}, expected_part{R"(note\";;label)", ""}, expected_part{" plain ;name ", "last", " annual report.txt "}};
    expect_both_parsers(quoted_wire, make_options("form"), quoted_parts);

    // UTF-8 interleaved duplicate names with mid-codepoint split.
    constexpr std::string_view utf8_wire =
        "--feedback\r\nContent-Disposition: form-data; name=\"留言\"\r\nContent-Type: text/plain; charset=UTF-8\r\n\r\n你好，世界\r\n"
        "--feedback\r\nContent-Disposition: form-data; name=language\r\n\r\nzh\r\n"
        "--feedback\r\nContent-Disposition: form-data; name=\"留言\"\r\nContent-Type: text/plain; charset=\"utf-8\"\r\n\r\n再见 🌍\r\n--feedback--\r\n";
    constexpr std::array utf8_parts{expected_part{"留言", "你好，世界", std::nullopt, "text/plain; charset=UTF-8"}, expected_part{"language", "zh"}, expected_part{"留言", "再见 🌍", std::nullopt, "text/plain; charset=\"utf-8\""}};
    expect_buffered(utf8_wire, make_options("feedback"), utf8_parts);
    constexpr auto split = utf8_wire.find("留言") + 1;
    const std::array utf8_chunks{utf8_wire.substr(0, split), utf8_wire.substr(split)};
    expect_streamed_chunks(utf8_chunks, make_options("feedback"), utf8_parts);

    // Preserves field name case while matching parameter names case-insensitively, and ignores filename*.
    constexpr std::string_view case_wire =
        "--form\r\nContent-Disposition: form-data; name=Title\r\n\r\nDraft\r\n"
        "--form\r\ncontent-disposition: form-data; name=title\r\ncontent-type: text/plain\r\n\r\nFinal\r\n"
        "--form\r\nContent-Disposition: FORM-DATA; FiLeNaMe=\"Résumé + Q&A.TXT\"; NaMe=\"Final Report\"\r\nContent-Type: Text/Plain; CHARSET=UTF-8\r\n\r\nquarterly results\r\n"
        "--form\r\nContent-Disposition: form-data; NAME=ReviewStatus\r\n\r\nApproved\r\n"
        "--form\r\nContent-Disposition: form-data; name=\"upload\"; filename=\"a.txt\"; filename*=UTF-8''b.txt\r\n\r\ndata\r\n--form--\r\n";
    constexpr std::array case_parts{expected_part{"Title", "Draft"}, expected_part{"title", "Final", std::nullopt, "text/plain"}, expected_part{"Final Report", "quarterly results", "Résumé + Q&A.TXT", "Text/Plain; CHARSET=UTF-8"}, expected_part{"ReviewStatus", "Approved"}, expected_part{"upload", "data", "a.txt"}};
    expect_both_parsers(case_wire, make_options("form"), case_parts);
}

TEST(Ruvia, multipart_disposition_reassembles_numbered_mime_parameters) {
    constexpr std::string_view wire =
        "--b\r\nContent-Disposition: form-data; NAME*1=\"\\\"s\"; filename*2=.txt;\r\n"
        " name*0=field; filename*0*=utf-8'en'caf%C3; Filename*1*=%A9%20report\r\n\r\nx\r\n"
        "--b\r\nContent-Disposition: form-data; name*=utf-8'zh-Hant-TW'a%2Bb; filename*0=\"\"; filename*1*=\r\n\r\ny\r\n"
        "--b\r\nContent-Disposition: form-data; name=a%2Bb; filename*=UTF-8''ignored\r\n\r\nz\r\n--b--\r\n";
    const auto options = make_options("b");
    expect_both_parsers(wire, options, std::array{expected_part{"field\"s", "x", "café report.txt"}, expected_part{"a+b", "y", ""}, expected_part{"a%2Bb", "z"}});

    for (const auto parameters : {"name=x; name*0=y", "name*0=x; NAME*0*=''y", "name*1=x", "name*00=x", "name*=utf-8'*'x", "name=x; filename=a; filename*0=b", "name=x; filename*0=a; filename*2=b", "name=x; filename*0*=utf-8''bad%2", "name=x; filename*0*=utf-8'en_US'a; filename*1=b"}) {
        SCOPED_TRACE(parameters);
        expect_both_fail("--b\r\nContent-Disposition: form-data; " + std::string(parameters) + "\r\n\r\nx\r\n--b--\r\n", options, http_status::bad_request, {}, "multipart_invalid_content_disposition", true);
    }
}

TEST(Ruvia, multipart_extended_parameters_check_charset_before_decoding) {
    const auto options = make_options("b");
    constexpr std::string_view wire =
        "--b\r\nContent-Disposition: form-data; name*=ANSI_X3.4-1968''a%2Bb; filename*0*=''a; filename*1*=%7Cb\r\n\r\nx\r\n--b--\r\n";
    expect_both_parsers(wire, options, std::array{expected_part{"a+b", "x", "a|b"}});

    for (const auto charset : {"*", "utf|8", "utf{8", "utf}8"}) {
        SCOPED_TRACE(charset);
        const auto suffix = std::string(charset) + "''file\r\n\r\nx\r\n--b--\r\n";
        expect_both_fail("--b\r\nContent-Disposition: form-data; name*=" + suffix, options, http_status::bad_request, {}, "multipart_invalid_content_disposition", true);
        expect_both_fail("--b\r\nContent-Disposition: form-data; name=file\r\nContent-Type: text/plain; title*0*=" + suffix, options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
}

TEST(Ruvia, multipart_ignored_parameters_allow_empty_encoded_continuations) {
    constexpr std::string_view wire =
        "--b\r\nContent-Disposition: form-data; x*1*=; name=file; x*0=a\r\n"
        "Content-Type: text/plain; title*0*=utf-8''a; title*1*=\r\n\r\nx\r\n--b--\r\n";
    const auto options = make_options("b");
    expect_both_parsers(wire, options, std::array{expected_part{"file", "x", std::nullopt, "text/plain; title*0*=utf-8''a; title*1*="}});
    for (const auto parameter : {"x=", "x*=", "x*0*=", "x*01*=", "x*1=", "x*a*=", "*1*=", "x*01=v", "x%y=v", "x'y=v", "x**=v", "x*a=v", "x*=missing", "x*0*=utf-8''bad%2", "x*1*=bad%GG", "x*1*=\"quoted\"", "x*1=b", "x*0=a; X*2=c", "x*0=a; X*0*=''b", "x*0=a; x=b", "x=a; X*0=b", "x*0=a; y*1=b", "x*64=a", "x*18446744073709551616=a"}) {
        SCOPED_TRACE(parameter);
        expect_both_fail("--b\r\nContent-Disposition: form-data; name=file; " + std::string(parameter) + "\r\n\r\nx\r\n--b--\r\n", options, http_status::bad_request, {}, "multipart_invalid_content_disposition", true);
        expect_both_fail("--b\r\nContent-Disposition: form-data; name=file\r\nContent-Type: text/plain; " + std::string(parameter) + "\r\n\r\nx\r\n--b--\r\n", options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
}

TEST(Ruvia, multipart_counts_wire_sections_even_when_they_share_an_attribute) {
    const auto options = make_options("b");
    std::string fields = "--b\r\nContent-Disposition: form-data";
    std::string name;
    for (int i = 63; i >= 0; --i) {
        const char letter = static_cast<char>('a' + i % 26);
        fields += "; name*" + std::to_string(i) + "=" + letter;
        name.insert(name.begin(), letter);
    }
    constexpr auto tail = "\r\n\r\nx\r\n--b--\r\n";
    expect_both_parsers(fields + tail, options, std::array{expected_part{name, "x"}});
    expect_both_fail(fields + "; extra=x" + tail, options, http_status::bad_request, {}, "multipart_invalid_content_disposition", true);
}

TEST(Ruvia, multipart_calendar_allows_repeated_components_and_optional_information) {
    const auto options = make_options("b");
    const auto wire = [](std::string_view type) {
        return "--b\r\nContent-Disposition: form-data; name=file\r\nContent-Type: " + std::string(type) + "\r\n\r\ndata\r\n--b--\r\n";
    };
    constexpr std::string_view type = R"(Text/Calendar; component=VEVENT; Component="VTODO"; optinfo=accepted; OPTINFO=declined)";
    expect_both_parsers(wire(type), options, std::array{expected_part{"file", "data", std::nullopt, type}});
    constexpr std::string_view split = "text/calendar; method*1=LY; method*0*=utf-8''RE%50; component=VEVENT; component*0=VT; component*1=ODO";
    expect_both_parsers(wire(split), options, std::array{expected_part{"file", "data", std::nullopt, split}});
    for (const auto invalid : {"text/calendar; method=REQUEST; Method=REPLY", "text/plain; component=VEVENT; Component=VTODO", "text/calendar; component=VEVENT; component=V.TODO", "text/calendar; method*1=REPLY", "text/calendar; optinfo*0=ok; optinfo*1*=%20bad", R"(text/calendar; component="")"}) {
        expect_both_fail(wire(invalid), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
}

TEST(Ruvia, multipart_transfer_encoding_requires_one_mechanism_and_preserves_wire_bytes) {
    const auto options = make_options("b");
    constexpr std::string_view wire =
        "--b\r\nContent-Disposition: form-data;\r\n name=file\r\nContent-Type: text/plain;\r\n charset=utf-8\r\nContent-Transfer-Encoding: (legacy)\r\n Base64 (data)\r\n\r\naGk=\r\n"
        "--b\r\nContent-Disposition: form-data; name=other\r\nContent-Transfer-Encoding: x-custom\r\n\r\nraw\r\n"
        "--b\r\nContent-Disposition: form-data; name=opaque\r\nContent-Transfer-Encoding: (custom) X-Pack\r\nContent-Type: text/plain;\r\n charset=utf-8\r\n\r\nbytes\r\n--b--\r\n";
    expect_both_parsers(wire, options, std::array{expected_part{"file", "aGk=", std::nullopt, "text/plain; charset=utf-8"}, expected_part{"other", "raw", std::nullopt, "application/octet-stream"}, expected_part{"opaque", "bytes", std::nullopt, "application/octet-stream"}});

    for (const std::string_view value : {"", "(comment)", "binary, 8bit", "base64; x=1", "quoted-\r\n printable", "binary\r\ncontent-transfer-encoding: 7bit"}) {
        SCOPED_TRACE(value);
        expect_both_fail("--b\r\nContent-Disposition: form-data; name=file\r\nContent-Transfer-Encoding: " + std::string(value) + "\r\n\r\nraw\r\n--b--\r\n", options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
}

TEST(Ruvia, multipart_unknown_transfer_encoding_ignores_nested_boundary_semantics) {
    const auto options = make_options("outer");
    constexpr std::string_view wire =
        "--outer\r\nContent-Disposition: form-data; name=one\r\nContent-Type: multipart/mixed\r\nContent-Transfer-Encoding: x-pack\r\n\r\nencoded\r\n"
        "--outer\r\nContent-Disposition: form-data; name=two\r\nContent-Transfer-Encoding: x-pack\r\nContent-Type: multipart/mixed;\r\n boundary=outer\r\n\r\nbytes\r\n--outer--\r\n";
    expect_both_parsers(wire, options, std::array{expected_part{"one", "encoded", std::nullopt, "application/octet-stream"}, expected_part{"two", "bytes", std::nullopt, "application/octet-stream"}});

    expect_both_fail("--outer\r\nContent-Disposition: form-data; name=file\r\nContent-Transfer-Encoding: x-pack\r\nContent-Type: multipart/mixed; boundary=\r\n\r\nbytes\r\n--outer--\r\n", options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
}

TEST(Ruvia, multipart_opaque_parts_still_require_complete_parameter_sequences) {
    const auto options = make_options("b");
    const auto wire = [](std::string_view parameters) {
        return "--b\r\nContent-Disposition: form-data; name=file\r\nContent-Transfer-Encoding: x-pack\r\nContent-Type: message/partial; " + std::string(parameters) + "\r\n\r\nraw\r\n--b--\r\n";
    };
    // Validate numbering, not the numeric meaning of message/partial's number.
    expect_both_parsers(wire("number*1=bc; NUMBER*0*=utf-8''a"), options, std::array{expected_part{"file", "raw", std::nullopt, "application/octet-stream"}});
    for (const auto parameters : {"x*1=b", "x*0=a; X*0*=''b", "x=a; x*0=b", "x*64=a"}) {
        SCOPED_TRACE(parameters);
        expect_both_fail(wire(parameters), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
}

TEST(Ruvia, multipart_composite_media_types_constrain_transfer_encoding) {
    const auto options = make_options("outer");
    for (const std::string_view headers : {"Content-Transfer-Encoding: base64\r\nContent-Type: MultiPart (files) /\r\n mixed; boundary=inner", "Content-Type: message/rfc822\r\nContent-Transfer-Encoding: quoted-printable", "Content-Type: message/partial; id=x; number=1; total=2\r\nContent-Transfer-Encoding: binary", "Content-Type: message/external-body; access-type=local-file; name=x\r\nContent-Transfer-Encoding: 8bit"}) {
        SCOPED_TRACE(headers);
        expect_both_fail("--outer\r\nContent-Disposition: form-data; name=file\r\n" + std::string(headers) + "\r\n\r\ndata\r\n--outer--\r\n", options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }

    constexpr std::string_view wire =
        "--outer\r\nContent-Disposition: form-data; name=files\r\nContent-Transfer-Encoding: (raw)\r\n BiNaRy\r\nContent-Type: multipart/mixed; boundary=inner\r\n\r\n"
        "--inner\r\n\r\ndata\r\n--inner--\r\n"
        "--outer\r\nContent-Disposition: form-data; name=mail\r\nContent-Type: message/global\r\nContent-Transfer-Encoding: base64\r\n\r\naGk=\r\n--outer--\r\n";
    expect_both_parsers(wire, options, std::array{expected_part{"files", "--inner\r\n\r\ndata\r\n--inner--", std::nullopt, "multipart/mixed; boundary=inner"}, expected_part{"mail", "aGk=", std::nullopt, "message/global"}});
}

TEST(Ruvia, multipart_message_transfer_encoding_depends_on_subtype) {
    const auto options = make_options("b");
    const auto wire = [](std::string_view type, std::string_view encoding) {
        std::string result = "--b\r\nContent-Disposition: form-data; name=message\r\nContent-Type: ";
        result.append(type).append("\r\nContent-Transfer-Encoding: ").append(encoding).append("\r\n\r\ndata\r\n--b--\r\n");
        return result;
    };
    const auto check = [&](std::string_view type, std::string_view allowed, std::string_view forbidden) {
        SCOPED_TRACE(type);
        expect_both_parsers(wire(type, allowed), options, std::array{expected_part{"message", "data", std::nullopt, type}});
        expect_both_fail(wire(type, forbidden), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    };
    check("Message (request) / HTTP; version=1.1", "7bit", "base64");
    check("message/http; version*1=1; version*0=1.; msgtype*=us-ascii''re%71uest", "binary", "base64");
    for (const auto encoding : {"binary", "x-custom"}) {
        expect_both_fail(wire("application/http; msgtype*0=re; msgtype*2=quest", encoding), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
    for (const auto type : {"message/http; version*=us-ascii''1%2E10", "application/http; msgtype=reply"}) {
        SCOPED_TRACE(type);
        expect_both_fail(wire(type, "binary"), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
        expect_both_parsers(wire(type, "x-custom"), options, std::array{expected_part{"message", "data", std::nullopt, "application/octet-stream"}});
    }
    check("Message/SIP; version=2.0", "binary", "base64");
    check("message/sipfrag; version*0=2.; version*1=0", "binary", "quoted-printable");
    check("message/bhttp", "8bit", "7bit");
    check("message/bhttp", "binary", "quoted-printable");
    for (const auto type : {"message/delivery-status", "message/tracking-status", "message/feedback-report", "message/disposition-notification"}) {
        check(type, "7bit", "8bit");
    }
    check("message/global-delivery-status", "8bit", "7bit");
    check("message/global-disposition-notification", "quoted-printable", "binary");
    expect_both_parsers(wire("message/global-headers", "8bit"), options, std::array{expected_part{"message", "data", std::nullopt, "message/global-headers"}});
    for (const auto type : {"Message/Global-Headers; CHARSET=UTF-8", "message/global-headers; charset*=us-ascii''utf-8", "message/global-headers; charset*1=8; charset*0=utf-"}) {
        SCOPED_TRACE(type);
        expect_both_fail(wire(type, "8bit"), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
        expect_both_parsers(wire(type, "x-custom"), options, std::array{expected_part{"message", "data", std::nullopt, "application/octet-stream"}});
    }
    expect_both_parsers(wire("application/http", "base64"), options, std::array{expected_part{"message", "data", std::nullopt, "application/http"}});
    expect_both_parsers(wire("message/http", "x-custom"), options, std::array{expected_part{"message", "data", std::nullopt, "application/octet-stream"}});
}

TEST(Ruvia, multipart_message_parts_require_their_mime_parameters) {
    const auto options = make_options("b");
    for (const std::string_view type : {
             "message/partial; number=1; total=2", "message/partial; id=x; total=2", "message/partial; id*1=x; number=2", "message/partial; id=\"\"; number=1",
             "message/partial; id=x; number=0", "message/partial; id=x; number=\"\\0\"", "message/partial; id=x; number=1a", "message/partial; id=x; number=1; total=0",
             "message/partial; id=x; number=3; total=\"02\"", "message/partial; id=x; number=18446744073709551617; total=18446744073709551616",
             "message/partial; id=x; number*=us-ascii''%30", "message/partial; id=x; number*0=1; number*2=2", "message/partial; id=x; number*0=1; number*0*=''2",
             "message/partial; id=x; number*0=1; number*1*=%32; total=11", "message/partial; id=x; number=1; total*0=2; total*01=0",
             "message/external-body; name=x", "message/external-body; access-type=\"\"", "message/external-body; access-type*=utf-8''%4",
             "message/external-body; access-type*1=tp; access-type*0*=us-ascii''%46; name=x",
             "message/external-body; mode*=us-ascii''%49mage; access-type=tftp; site=example.org; name=x",
             "message/external-body; access-type=ftp; site*1=.org; site*0*=us-ascii''example%2E; name=x",
             "message/external-body; permission*0=read; permission*2=-write; access-type=local-file; name=x",
             "message/external-body; permission*=us-ascii''%77rite; access-type=x-custom",
             "message/external-body; size*0=1; size*2=2; access-type=x-custom",
             "message/external-body; size*0=1; size*1*=%41; access-type=x-custom",
             "message/external-body; size*=us-ascii''; access-type=x-custom",
             "message/external-body; access-type=url; url*0=relative; url*1=path",
             "message/external-body; access-type=url; url*=us-ascii''https%3A%2F%2Fexample.org%2F%00",
             "message/external-body; server*1=example.org; server*0=list; access-type=mail-server",
             "message/external-body; server*=us-ascii''list%00%40example.org; access-type=mail-server",
             "message/external-body; server*1=x; access-type=mail-server", "message/external-body; access-type=local-file; name*=utf-8''"
         }) {
        SCOPED_TRACE(type);
        expect_both_fail("--b\r\nContent-Disposition: form-data; name=file\r\nContent-Type: " + std::string(type) + "\r\n\r\nbytes\r\n--b--\r\n", options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }

    constexpr std::string_view wire =
        "--b\r\nContent-Disposition: form-data; name=fragment\r\nContent-Type: Message/Partial; ID*1=end;\r\n NUMBER=1; id*0=start\r\n\r\nfirst\r\n"
        "--b\r\nContent-Disposition: form-data; name=last\r\nContent-Type: message/partial; id=x; total=12; number=\"01\\2\"\r\n\r\nlast\r\n"
        "--b\r\nContent-Disposition: form-data; name=split\r\nContent-Type: message/partial; id*=utf-8''ab%40c; number*1*=2; total*=us-ascii''%31%32; number*0=1\r\n\r\nsplit\r\n"
        "--b\r\nContent-Disposition: form-data; name=external\r\nContent-Type: message/external-body; Access-Type=local-file; name=x; size*1*=%32; size*0=1\r\n\r\nContent-ID: <x@example.test>\r\n\r\n"
        "--b\r\nContent-Disposition: form-data; name=ftp\r\nContent-Type: message/external-body; site*1=org; site*0*=us-ascii''example%2E; name*1=b; name*0=a; mode*1*=%38; mode*0=LOCAL; permission*=us-ascii''read%2Dwrite; access-type*=us-ascii''%46tp\r\n\r\nfile\r\n"
        "--b\r\nContent-Disposition: form-data; name=mail\r\nContent-Type: message/external-body; server*1=example.org; server*0*=us-ascii''list%40; access-type=mail-server\r\n\r\nmail\r\n"
        "--b\r\nContent-Disposition: form-data; name=url\r\nContent-Type: message/external-body; access-type=url; url*1=\"s://example.org/%2 0\"; url*0=http\r\n\r\nlink\r\n"
        "--b\r\nContent-Disposition: form-data; name=opaque\r\nContent-Type: message/partial\r\nContent-Transfer-Encoding: x-pack\r\n\r\nbytes\r\n--b--\r\n";
    constexpr std::array parts{
        expected_part{"fragment", "first", std::nullopt, "Message/Partial; ID*1=end; NUMBER=1; id*0=start"},
        expected_part{"last", "last", std::nullopt, "message/partial; id=x; total=12; number=\"01\\2\""},
        expected_part{"split", "split", std::nullopt, "message/partial; id*=utf-8''ab%40c; number*1*=2; total*=us-ascii''%31%32; number*0=1"},
        expected_part{"external", "Content-ID: <x@example.test>\r\n", std::nullopt, "message/external-body; Access-Type=local-file; name=x; size*1*=%32; size*0=1"},
        expected_part{"ftp", "file", std::nullopt, "message/external-body; site*1=org; site*0*=us-ascii''example%2E; name*1=b; name*0=a; mode*1*=%38; mode*0=LOCAL; permission*=us-ascii''read%2Dwrite; access-type*=us-ascii''%46tp"},
        expected_part{"mail", "mail", std::nullopt, "message/external-body; server*1=example.org; server*0*=us-ascii''list%40; access-type=mail-server"},
        expected_part{"url", "link", std::nullopt, "message/external-body; access-type=url; url*1=\"s://example.org/%2 0\"; url*0=http"},
        expected_part{"opaque", "bytes", std::nullopt, "application/octet-stream"}
    };
    expect_both_parsers(wire, options, parts);
}

TEST(Ruvia, multipart_nested_media_type_requires_a_distinct_valid_boundary) {
    const auto options = make_options("outer");
    constexpr std::string_view start = "--outer\r\nContent-Disposition: form-data; name=files\r\nContent-Type: ";
    for (const std::string_view type : {"multipart/mixed", "multipart/alternative; charset=utf-8", "multipart/mixed; boundary=\"\"", "multipart/mixed; boundary=\"inner \"", "multipart/mixed; boundary={inner}", "multipart/mixed; boundary=outer", "multipart/mixed; boundary=\"out\\er:child\"", "multipart/mixed; boundary=01234567890123456789012345678901234567890123456789012345678901234567890"}) {
        SCOPED_TRACE(type);
        std::string wire(start);
        wire.append(type).append("\r\n\r\nopaque\r\n--outer--\r\n");
        expect_both_fail(wire, options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }

    // MIME comments and folds are allowed, and boundary comparison is case-sensitive.
    constexpr std::string_view nested = "--Outer:child\r\n\r\nbytes\r\n--Outer:child--";
    std::string wire(start);
    wire.append("MultiPart (files) / mixed;\r\n BoUnDaRy (id) = \"Outer\\:child\"\r\n\r\n").append(nested).append("\r\n--outer--\r\n");
    expect_both_parsers(wire, options, std::array{expected_part{"files", nested, std::nullopt, "MultiPart (files) / mixed; BoUnDaRy (id) = \"Outer\\:child\""}});
}

TEST(Ruvia, multipart_subtype_parameters_are_checked_after_decoding) {
    const auto options = make_options("outer");
    const auto wire = [](std::string_view type) {
        return "--outer\r\nContent-Disposition: form-data; name=file\r\nContent-Type: " + std::string(type) + "\r\n\r\ndata\r\n--outer--\r\n";
    };
    for (const std::string_view type : {"application/atom+xml", "Application/Atom+XML; TYPE*1=Ry; type*0*=us-ascii''En%54", "text/csv", "Text/CSV; header*1=ent; HEADER*0*=us-ascii''pr%65s", R"(text/csv;header="abs\ent")"}) {
        expect_both_parsers(wire(type), options, std::array{expected_part{"file", "data", std::nullopt, type}});
    }
    for (const auto type : {"application/atom+xml;type=article", "application/atom+xml;type*1=feed", "text/csv;header=yes", "text/csv;header*1=present", "text/csv;header*0=absent;header*1=x", R"(text/csv;header="")"}) {
        expect_both_fail(wire(type), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
    constexpr std::string_view csv = "text/csv; charset*1=UTF-8; charset*0*=us-ascii''; header=present";
    expect_both_parsers(wire(csv), options, std::array{expected_part{"file", "data", std::nullopt, csv}});
    for (const auto type : {R"(text/plain;charset="")", "text/csv;charset*=us-ascii''", "text/calendar;charset*1*=%208;charset*0=utf", "text/markdown;charset*=us-ascii''utf%008"}) {
        expect_both_fail(wire(type), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
    constexpr std::string_view sip = "message/sipfrag; version*1=10; VERSION*0*=us-ascii''2%2E";
    expect_both_parsers(wire(sip), options, std::array{expected_part{"file", "data", std::nullopt, sip}});
    expect_both_fail(wire("message/sip; version*0=2.; version*1=x"), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    constexpr std::string_view markdown = "text/markdown; charset*1=8; charset*0*=us-ascii''UTF%2D; variant*1=Mark; variant*0*=us-ascii''Comm%6Fn";
    expect_both_parsers(wire(markdown), options, std::array{expected_part{"file", "data", std::nullopt, markdown}});
    for (const auto type : {"text/markdown;charset=utf-8;variant*=utf-8''a%C3%A9", "text/markdown;charset=utf-8;variant*1=Mark", R"(text/markdown;charset=utf-8;variant="")"}) {
        expect_both_fail(wire(type), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
    for (const std::string_view type : {"text/vcard", "Text/VCard; charset*1=8; CHARSET*0*=us-ascii''UtF%2D"}) {
        expect_both_parsers(wire(type), options, std::array{expected_part{"file", "data", std::nullopt, type}});
    }
    for (const auto type : {"text/markdown", R"(text/markdown; charset="")", "text/markdown; charset*1=utf-8", "text/vcard; charset=ascii", R"(text/vcard; charset="")", "text/vcard; charset*1=utf-8", "text/vcard; charset*0=utf-; charset*1=16"}) {
        expect_both_fail(wire(type), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
    constexpr std::string_view escaped = R"(multipart/signed; boundary=b; protocol="application\/example"; micalg="a\, b")";
    EXPECT_TRUE(is_valid_http_content_type_field_value(escaped));
    EXPECT_FALSE(is_valid_http_content_type_field_value(R"(multipart/signed; boundary=b; protocol="a/b"; micalg="a\,\,b")"));
    for (const std::string_view type : std::array<std::string_view, 4>{escaped, "multipart/related; boundary=b; TYPE*1=html; type*0*=us-ascii''text%2F", "multipart/signed; boundary=b; protocol*=us-ascii''a%2Fb; micalg*0=a; micalg*1*=%2Cb", "multipart/report; boundary=b; REPORT-TYPE*1=status; report-type*0*=us-ascii''delivery%2D"}) {
        SCOPED_TRACE(type);
        expect_both_parsers(wire(type), options, std::array{expected_part{"file", "data", std::nullopt, type}});
    }
    for (const auto type : {"multipart/report; boundary=b", "multipart/report; boundary=b; report-type*=us-ascii''message%2Fdelivery-status", "multipart/related; boundary=b", "multipart/related; boundary=b; type=\"text/*\"", "multipart/encrypted; boundary=b", "multipart/encrypted; boundary=b; protocol*1=\"a/b\"", "multipart/signed; boundary=b; protocol=\"a/b\"", "multipart/signed; boundary=b; micalg=a", "multipart/signed; boundary=b; protocol=\"a/b\"; micalg*=us-ascii''a%2C%2Cb"}) {
        SCOPED_TRACE(type);
        expect_both_fail(wire(type), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
}

TEST(Ruvia, multipart_nested_boundary_compares_the_complete_mime_parameter) {
    const auto options = make_options("outer");
    const auto wire = [](std::string_view parameters) {
        return "--outer\r\nContent-Disposition: form-data; name=files\r\nContent-Type: multipart/mixed; " + std::string(parameters) + "\r\n\r\n--in:ner\r\n\r\ndata\r\n--in:ner--\r\n--outer--\r\n";
    };
    constexpr auto sections = R"(boundary*2="n\er"; boundary*1*=; BOUNDARY*0*=us-ascii''in%3A)";
    const auto type = std::string("multipart/mixed; ") + sections;
    expect_both_parsers(wire(sections), options, std::array{expected_part{"files", "--in:ner\r\n\r\ndata\r\n--in:ner--", std::nullopt, type}});
    for (const auto parameters : {"boundary=ok; boundary*0=other", "boundary=ok; boundary*=utf-8''other", "boundary*0=out; boundary*1*=%65r2", "boundary*0=in; boundary*2=ner", "boundary*=us-ascii''inner%20"}) {
        SCOPED_TRACE(parameters);
        expect_both_fail(wire(parameters), options, http_status::bad_request, {}, "multipart_invalid_part_headers", true);
    }
}

TEST(Ruvia, multipart_preserves_nested_payload_and_borrowed_views) {
    constexpr std::string_view nested =
        "--inner\r\nContent-Disposition: attachment; filename=one.txt\r\nContent-Type: text/plain\r\n\r\nfirst\r\n"
        "--inner\r\nContent-Disposition: attachment; filename=two.txt\r\nContent-Type: text/plain\r\n\r\nsecond\r\n--inner--\r\n";
    const std::string outer =
        "--outer\r\nContent-Disposition: form-data; name=files\r\nContent-Type: multipart/mixed; boundary=inner\r\n\r\n" + std::string(nested) +
        "\r\n--outer\r\nContent-Disposition: form-data; name=note\r\nContent-Type: text/plain; charset=UTF-8\r\n\r\n"
        "\r\n--outer\r\nContent-Disposition: form-data; name=label\r\n\r\nexample\r\n--outer--\r\n";
    const std::array nested_parts{expected_part{"files", nested, std::nullopt, "multipart/mixed; boundary=inner"}, expected_part{"note", "", std::nullopt, "text/plain; charset=UTF-8"}, expected_part{"label", "example"}};
    expect_both_parsers(outer, make_options("outer"), nested_parts, {1, 13}, true);

    const std::string borrowed =
        "preamble\r\n--BOUNDARY\r\nContent-Disposition: form-data; name = \"field\"\r\n\r\nvalue\r\n"
        "--BOUNDARY\r\nContent-Disposition: form-data; name=\"upload\"; filename=\"a.txt\"\r\nContent-Type: text/plain\r\n\r\nfile-data\r\n--BOUNDARY--\r\n";
    const auto parsed = parse_multipart_body(borrowed, make_options("BOUNDARY"));
    ASSERT_TRUE(parsed.has_value() && parsed->size() == 2U);
    const auto in_range = [&borrowed](std::string_view sv) {
        return sv.data() >= borrowed.data() && sv.data() < borrowed.data() + borrowed.size();
    };
    check_part_meta((*parsed)[0], {"field", "value"});
    EXPECT_EQ((*parsed)[0].body(), "value");
    check_part_meta((*parsed)[1], {"upload", "file-data", "a.txt", "text/plain"});
    EXPECT_EQ((*parsed)[1].body(), "file-data");
    EXPECT_TRUE(in_range((*parsed)[0].body()) && in_range((*parsed)[0].name()) && in_range((*parsed)[1].name()) && in_range((*parsed)[1].filename()));
}

TEST(Ruvia, multipart_rejects_malformed_headers_and_invalid_delimiters) {
    expect_both_fail("--b\r\n\r\nvalue\r\n--b--\r\n", make_options("b"), http_status::bad_request, {}, "multipart_invalid_content_disposition", true);
    for (const std::string_view header : {"Content-Disposition: form-data; name=\"unterminated", "Content-Disposition: form-data; name=unquoted value", "Content-Disposition: form-data; name=field; name=shadow", "Content-Disposition: form-data; name=field; filename=a; filename=b", "Content-Disposition: form-data; name=field; x=one; X=two", "Content-Disposition: form-data; name=field; broken", "Content-Disposition: form-data; name=field\r\n filename=shadow.txt", "Content-Disposition: form-data; name=field\r\nContent-Disposition: form-data; name=shadow"}) {
        SCOPED_TRACE(header);
        expect_both_fail("--BOUNDARY\r\n" + std::string(header) + "\r\n\r\nvalue\r\n--BOUNDARY--\r\n", make_options("BOUNDARY"), http_status::bad_request, "invalid multipart content disposition");
    }
    for (const std::string_view header : {"Broken-Line\r\nContent-Disposition: form-data; name=field", " Content-Disposition: form-data; name=field", "Content- Disposition: form-data; name=field", "Content-Disposition: form-data; name=field\r\nContent-Type: text/plain\r\nContent-Type \t: application/json", "Content-Disposition: form-data; name=field\r\nContent-Type: text/plain; charset=utf-8 (unterminated", "Content-Disposition: form-data; name=field\r\nContent-Type: text/pl (not token text) ain", "Content-Disposition: form-data; name=field\r\nContent-Type: text/plain; charset=utf-8 (comment); CHARSET=ascii"}) {
        SCOPED_TRACE(header);
        expect_both_fail("--BOUNDARY\r\n" + std::string(header) + "\r\n\r\nvalue\r\n--BOUNDARY--\r\n", make_options("BOUNDARY"), http_status::bad_request, "invalid multipart part headers");
    }
    for (const std::string_view bad_delim : {"--b\r\nContent-Disposition: form-data; name=\"f\"\r\n\r\nX\r\n--bX\r\nY\r\n--b--\r\n", "--b\r\nContent-Disposition: form-data; name=\"f\"\r\n\r\nX\r\n--b-x\r\n--b--\r\n", "--b\r\nContent-Disposition: form-data; name=\"f\"\r\n\r\nX\r\n--b \rY\r\n--b--\r\n"}) {
        SCOPED_TRACE(bad_delim);
        expect_both_fail(bad_delim, make_options("b"), http_status::bad_request, {}, "multipart_invalid_delimiter");
    }
}

TEST(Ruvia, multipart_requires_a_part_and_reserves_boundary_prefixes_in_headers) {
    const auto options = make_options("b");
    for (const std::string_view wire : {"--b--", "preamble\r\n--b-- \t\r\n", "--b\r\n--b--", "--b\r\nContent-Disposition: form-data; name=x\r\n--b--\r\n", "--b\r\nContent-Disposition: form-data; name=x\r\n--b-extra: ignored\r\n\r\nvalue\r\n--b--\r\n"}) {
        SCOPED_TRACE(wire);
        expect_both_fail(wire, options, http_status::bad_request, {}, "multipart_invalid_delimiter", true);
    }
    // An early closing boundary ends the header scan even without a blank
    // line. The epilogue cannot turn this into a header budget error.
    const std::string malformed = "--boundary\r\nContent-Disposition: form-data; name=x\r\n--boundary--\r\n" + std::string(64 * 1024, 'e');
    expect_both_fail(malformed, make_options("boundary"), http_status::bad_request, {}, "multipart_invalid_delimiter", true);
    expect_both_parsers("--b\r\n--B-extra: ignored\r\nContent-Disposition: form-data; name=x\r\n\r\n\r\n--b--\r\n", options, std::array{expected_part{"x", ""}});
}

TEST(Ruvia, multipart_limits_cannot_be_bypassed_and_are_cumulative) {
    const auto opts = make_options("BOUNDARY");
    const std::string raw_preamble(64 * 1024 + 1, 'x');
    expect_both_fail(raw_preamble, opts, http_status::content_too_large, "multipart preamble exceeds limit");

    multipart_parser failed(opts);
    failed.feed(raw_preamble);
    ASSERT_TRUE(failed.poll().holds<multipart_parse_failure>());
    EXPECT_THROW(failed.feed("--BOUNDARY--"), std::logic_error);

    expect_both_fail(std::string(64 * 1024 + 1, 'p') + "\r\n--BOUNDARY--\r\n", opts, http_status::content_too_large, "multipart preamble exceeds limit");
    expect_both_fail("--BOUNDARY\r\nContent-Disposition: form-data; name=\"field\"\r\nX-Large: " + std::string(64 * 1024, 'h') + "\r\n\r\nvalue\r\n--BOUNDARY--\r\n", opts, http_status::content_too_large, "multipart part headers exceed limit");
    expect_both_fail("--BOUNDARY" + std::string(64 * 1024, ' ') + "\r\n", opts, http_status::content_too_large, "multipart delimiter line exceeds limit");
    expect_both_fail("--BOUNDARY\r\nContent-Disposition: form-data; name=\"field\"\r\n\r\nvalue\r\n--BOUNDARY--" + std::string(64 * 1024, ' ') + "\r\n", opts, http_status::content_too_large, "multipart delimiter line exceeds limit");

    constexpr std::string_view header = "Content-Disposition: form-data; name=\"field\"\r\n\r\n";
    std::string body;
    for (std::size_t i = 0; i < 3; ++i) {
        body.append("--abc\r\n").append(header).append("value\r\n");
    }
    body.append("--abc--\r\n");
    const auto boundary = test::make_multipart_boundary("abc");
    const auto accepted = parse_multipart_body(body, {.boundary_ = boundary, .max_parts_ = 3, .max_metadata_bytes_ = 3 * header.size()});
    ASSERT_TRUE(accepted.has_value() && accepted->size() == 3U);
    expect_both_fail(body, {.boundary_ = boundary, .max_parts_ = 2}, http_status::content_too_large);
    expect_both_fail(body, {.boundary_ = boundary, .max_metadata_bytes_ = 3 * header.size() - 1}, http_status::content_too_large);

    multipart_parser limited({.boundary_ = boundary, .max_parts_ = 2});
    limited.feed(body);
    for (std::size_t i = 0; i < 4; ++i) {
        const auto res = limited.poll();
        EXPECT_TRUE(i < 2 ? res.holds<multipart_stream_part>() : res.holds<multipart_parse_failure>());
    }
}

TEST(Ruvia, multipart_delimiter_budget_at_eof_and_across_chunks) {
    constexpr std::size_t limit = 64 * 1024;
    const auto options = make_options("b");
    const std::string wire = "--b\r\nContent-Disposition: form-data; name=x\r\n\r\nv\r\n--b--" + std::string(limit - 5, ' ');
    expect_both_parsers(wire, options, std::array{expected_part{"x", "v"}}, {4096});
    for (const std::string_view suffix : {"\r", "\tx"}) {
        expect_both_fail(wire + std::string(suffix), options, http_status::content_too_large, {}, "multipart_delimiter_line_too_large", true);
    }
}

TEST(Ruvia, multipart_streaming_delimiters_padding_and_empty_bodies) {
    std::string long_body(16 * 1024, 'p');
    long_body.append("\r\n--abc").append(16 * 1024, ' ').append("\r\nContent-Disposition: form-data; name=\"field\"\r\nX-Long: ").append(16 * 1024, 'h').append("\r\n\r\nvalue\r\n--ab").append(16 * 1024, ' ').append("x\r\n--abc--").append(16 * 1024, '\t').append("\r\n");
    const std::string long_expected = "value\r\n--ab" + std::string(16 * 1024, ' ') + "x";
    expect_both_parsers(long_body, make_options("abc"), std::array{expected_part{"field", long_expected}});

    constexpr std::string_view inline_wire =
        "--form-boundary \t\r\nContent-Disposition: form-data; name=\"notes\"\r\n\r\n"
        "form-boundary is the label.\r\nPrint --form-boundary-- \t\r\nKeep --form-boundary \t\r\n"
        "--form-boundary\t \r\nContent-Disposition: form-data; name=\"caption\"\r\n\r\nFinished.\r\n\r\n--form-boundary-- \t";
    constexpr std::array inline_parts{expected_part{"notes", "form-boundary is the label.\r\nPrint --form-boundary-- \t\r\nKeep --form-boundary \t"}, expected_part{"caption", "Finished.\r\n"}};
    const auto inline_opts = make_options("form-boundary");
    expect_streamed_step(inline_wire, inline_opts, inline_parts, 1);
    for (std::size_t split = 1; split <= inline_wire.size(); ++split) {
        const std::array chunks{inline_wire.substr(0, split), inline_wire.substr(split)};
        expect_streamed_chunks(chunks, inline_opts, inline_parts, false, true);
    }

    constexpr std::string_view empty_header_wire =
        "--b\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\n"
        "--b \t\r\nContent-Disposition: form-data; name=\"c\"\r\n\r\nv\r\n"
        "--b\r\nContent-Disposition: form-data; name=\"d\"\r\n\r\n--ax\r\n"
        "--b\r\nContent-Disposition: form-data; name=\"e\"\r\n\r\n--b--";
    constexpr std::array empty_header_parts{expected_part{"a", ""}, expected_part{"c", "v"}, expected_part{"d", "--ax"}, expected_part{"e", ""}};
    expect_both_parsers(empty_header_wire, make_options("b"), empty_header_parts, {1, 2, 3, 7});
}

TEST(Ruvia, multipart_preamble_quota_and_misleading_markers) {
    constexpr std::size_t limit = 64 * 1024;
    constexpr std::string_view opening = "\r\n--form \t\r\n";
    std::string preamble;
    while (preamble.size() + 23 < limit) {
        preamble.append("Notes for the upload.\r\n");
    }
    preamble.resize(limit, 'p');

    const auto opts = make_options("form");
    constexpr std::array expected{expected_part{"field", ""}};
    for (const auto preamble_bytes : {limit - 1, limit}) {
        for (const std::string_view epilogue : {"", "\r\nEnd of form.\r\n"}) {
            const std::string wire = preamble.substr(0, preamble_bytes) + std::string(opening) + "Content-Disposition: form-data; name=field\r\n\r\n\r\n--form--\t " + std::string(epilogue);
            expect_buffered(wire, opts, expected);
            const std::string_view view = wire;
            for (std::size_t opening_bytes = 0; opening_bytes <= opening.size(); ++opening_bytes) {
                const auto split = preamble_bytes + opening_bytes;
                multipart_parser parser(opts);
                parser.feed(view.substr(0, split));
                ASSERT_TRUE(parser.poll().holds<decode_need_input>());
                parser.feed(view.substr(split));
                if (epilogue.empty()) {
                    ASSERT_TRUE(parser.poll().holds<decode_need_input>());
                    parser.finish_input();
                }
                const auto res = parser.poll();
                const auto* part = res.get_if<multipart_stream_part>();
                ASSERT_NE(part, nullptr);
                EXPECT_EQ(part->name(), "field");
                EXPECT_TRUE(part->body().empty() && part->phase() == multipart_chunk_phase::complete);
                EXPECT_TRUE(parser.poll().holds<decode_complete>());
            }
        }
    }

    for (const std::string_view misleading : {"-x", "--abx\r\n", "-"}) {
        std::string wire = std::string(limit - 2, 'p') + "\r\n" + std::string(misleading);
        if (misleading != "-") {
            wire.append("\r\n--abc\r\nContent-Disposition: form-data; name=field\r\n\r\nvalue\r\n--abc--\r\n");
        }
        expect_both_fail(wire, make_options("abc"), http_status::content_too_large, {}, {}, true);
    }
}

TEST(Ruvia, multipart_boundary_like_preamble_buffer_reuse_and_padded_line_endings) {
    std::string storage =
        "--form:files notes for readers\r\nThe files follow.\r\n--form:files2 are listed below\r\n--form:files \t\r\n"
        "Content-Disposition: FoRm-DaTa; Filename=\"report\\\"final.txt\"; Name=\"file\\;list\"\r\nContent-Type: text/plain\r\n\r\nfirst file ends with a line break\r\n\r\n"
        "--form:files\r\nContent-Disposition: form-data; name=\"file;list\"; filename=\"\"\r\n\r\n\r\n"
        "--form:files\r\nContent-Disposition: form-data; name=\"file;list\"\r\n\r\nlast file has no filename\r\n"
        "--form:files--\r\n--form:files\r\nThis epilogue is not another part.\r\n";
    const auto boundary = parse_multipart_boundary(std::string(R"(multipart/form-data; boundary="form\:files")"));
    ASSERT_TRUE(boundary.has_value());
    const multipart_parse_options opts{.boundary_ = *boundary};
    constexpr std::array files{expected_part{"file;list", "first file ends with a line break\r\n", R"(report"final.txt)", "text/plain"}, expected_part{"file;list", "", ""}, expected_part{"file;list", "last file has no filename"}};
    auto parsed = parse_multipart_body(storage, opts);
    ASSERT_TRUE(parsed.has_value());
    expect_buffered(storage, opts, files);
    const std::string_view wire = storage;
    for (std::size_t split = 1; split < wire.size(); ++split) {
        const std::array chunks{wire.substr(0, split), wire.substr(split)};
        expect_streamed_chunks(chunks, opts, files, true);
    }
    const auto escaped_part = std::move(parsed->front());
    std::ranges::fill(storage, '#');
    EXPECT_EQ(escaped_part.name(), "file;list");
    EXPECT_EQ(escaped_part.filename(), R"(report"final.txt)");

    constexpr std::string_view doc =
        "-- form  edge-- \t\t  \r\nContent-Disposition: form-data; name=first\r\nContent-Type: application/octet-stream\r\n\r\nFirst line\r\n-- form  edge-\r\nLast byte is LF\n\r\n"
        "-- form  edge--\t   \t\r\nContent-Disposition: form-data; name=second\r\nContent-Type: application/octet-stream\r\n\r\nLast byte is CR\r\r\n-- form  edge----  \t \t  ";
    constexpr std::array<std::string_view, 3> preambles{"", "\r\n", "-- form  edge--more \t\r\n\r\n-- form  edge---- \t footer\r\n"};
    constexpr std::array<std::string_view, 3> endings{"", "\r\n", "\r\n-- form  edge-- \t\r\nAfter the form."};
    constexpr std::array doc_parts{expected_part{"first", "First line\r\n-- form  edge-\r\nLast byte is LF\n", std::nullopt, "application/octet-stream"}, expected_part{"second", "Last byte is CR\r", std::nullopt, "application/octet-stream"}};
    const auto edge_opts = make_options(" form  edge--");
    for (const auto pre : preambles) {
        for (const auto end : endings) {
            expect_buffered(std::string(pre) + std::string(doc) + std::string(end), edge_opts, doc_parts);
            const std::array chunks{pre, doc, end.substr(0, 1), end.substr(end.empty() ? 0 : 1)};
            expect_streamed_chunks(chunks, edge_opts, doc_parts, false, end.empty());
        }
    }
}

TEST(Ruvia, multipart_parser_state_and_reset_reuses_parser) {
    multipart_parser parser(make_options("b"));
    EXPECT_EQ(parser.state(), codec_state::active);
    const auto parse_one = [&parser](std::string_view name, std::string_view value) {
        parser.feed("--b\r\nContent-Disposition: form-data; name=\"" + std::string(name) + "\"\r\n\r\n" + std::string(value) + "\r\n--b--\r\n");
        parser.finish_input();
        std::string received;
        for (;;) {
            const auto res = parser.poll();
            if (const auto* part = res.get_if<multipart_stream_part>()) {
                EXPECT_EQ(part->name(), name);
                received.append(part->body());
                continue;
            }
            EXPECT_TRUE(res.holds<decode_complete>());
            return received;
        }
    };
    EXPECT_EQ(parse_one("first", "one"), "one");
    EXPECT_EQ(parser.state(), codec_state::finished);
    parser.reset();
    EXPECT_EQ(parser.state(), codec_state::active);
    EXPECT_EQ(parse_one("second", "two"), "two");
    parser.reset();
    parser.feed("--b\r\nContent-Disposition: form-data; name=\"cut\"\r\n\r\ntruncated");
    parser.finish_input();
    EXPECT_TRUE(parser.poll().holds<multipart_parse_failure>() && parser.state() == codec_state::failed);
    parser.reset();
    EXPECT_EQ(parser.state(), codec_state::active);
    EXPECT_EQ(parse_one("third", "three"), "three");
}

TEST(Ruvia, multipart_mime_continuations_comments_and_unfolding_validation) {
    constexpr std::string_view legacy =
        "--abc\r\nContent-Disposition \t: form-data; name=legacy\r\nContent-Type\t: text/plain\r\nX-Extra : ignored\r\n\r\ntext\r\n--abc--\r\n";
    expect_both_parsers(legacy, make_options("abc"), std::array{expected_part{"legacy", "text", std::nullopt, "text/plain"}});

    std::string folded =
        "--abc\r\nContent-Disposition: form-data;\r\n name=\"first\";\r\n\tfilename=\"first \r\n\tfile.txt\"\r\nContent-Type:\r\n text/plain\r\n\r\none\r\n"
        "--abc\r\nContent-Disposition: form-data; name=second\r\nContent-Type: text/plain;\r\n charset=utf-8\r\n\r\ntwo\r\n"
        "--abc\r\nContent-Disposition: form-data; name=third\r\nContent-Type: application/json\r\n\r\nthree\r\n--abc--\r\n";
    constexpr std::array folded_parts{expected_part{"first", "one", "first \tfile.txt", "text/plain"}, expected_part{"second", "two", std::nullopt, "text/plain; charset=utf-8"}, expected_part{"third", "three", std::nullopt, "application/json"}};
    const auto opts = make_options("abc");
    auto parsed = parse_multipart_body(folded, opts);
    ASSERT_TRUE(parsed.has_value());
    expect_both_parsers(folded, opts, folded_parts);

    const auto moved = std::move(*parsed);
    folded.assign(folded.size(), '#');
    ASSERT_EQ(moved.size(), 3U);
    EXPECT_EQ(moved[0].content_type(), "text/plain");
    EXPECT_EQ(moved[1].content_type(), "text/plain; charset=utf-8");

    constexpr std::string_view comment_ct = R"mime(text (payload; ignored) / plain; charset (nested (comment \))) = "utf-8"; profile="(literal;value)")mime";
    const std::string comment_wire = "--abc\r\nContent-Disposition: (start) form-data (separator; comment); name (attribute) = \"note\";\r\n filename = \"hello (;world).txt\" (end)\r\nContent-Type: " + std::string(comment_ct) + "\r\n\r\nhello\r\n--abc--\r\n";
    expect_both_parsers(comment_wire, opts, std::array{expected_part{"note", "hello", "hello (;world).txt", comment_ct}});

    const std::string hdr = "Content-Disposition: form-data;\r\n name=field\r\nContent-Type: text/plain;\r\n charset=utf-8\r\n\r\n";
    const std::string wire = "--abc\r\n" + hdr + "value\r\n--abc--\r\n";
    const auto boundary = test::make_multipart_boundary("abc");
    ASSERT_TRUE(parse_multipart_body(wire, {.boundary_ = boundary, .max_metadata_bytes_ = hdr.size()}).has_value());
    expect_both_fail(wire, {.boundary_ = boundary, .max_metadata_bytes_ = hdr.size() - 1}, http_status::content_too_large);

    for (const std::string_view bad : {" Content-Disposition: form-data; name=field", "Content-Disposition: form-data;\n name=field", "Content-Disposition: form-data;\r name=field", "Content-Disposition: form-data; name=field\r\n Content-Type: text/plain", "Content-Disposition: form-data; name=field\r\nContent-Disposition:\r\n form-data; name=other"}) {
        expect_both_fail("--abc\r\n" + std::string(bad) + "\r\n\r\nvalue\r\n--abc--\r\n", opts, http_status::bad_request);
    }
}
