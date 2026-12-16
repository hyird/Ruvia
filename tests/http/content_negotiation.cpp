#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"

namespace content_negotiation_tests {

using ruvia::http_accept_match;
using ruvia::http_accept_token_match_mode;
using ruvia::http_accepted_encoding_quality;
using ruvia::http_header_view;

[[nodiscard]] std::optional<std::string_view> select_media_type(std::initializer_list<std::string_view> accept_lines, std::initializer_list<std::string_view> offers) {
    if (offers.size() == 0) {
        return std::nullopt;
    }
    if (accept_lines.size() == 0) {
        return *offers.begin();
    }
    std::optional<std::string_view> best;
    int best_quality = 0;
    for (const auto offer : offers) {
        http_accept_match match;
        for (const auto line : accept_lines) {
            match.update_media_type(line, offer);
        }
        const int quality = match.quality();
        if (quality > best_quality) {
            best_quality = quality;
            best = offer;
        }
    }
    return best;
}

[[nodiscard]] std::optional<std::string_view> select_encoding(std::initializer_list<std::string_view> accept_lines, std::initializer_list<std::string_view> offers) {
    if (offers.size() == 0) {
        return std::nullopt;
    }
    if (accept_lines.size() == 0) {
        return *offers.begin();
    }
    bool has_non_empty = false;
    for (const auto line : accept_lines) {
        if (!ruvia::http_trim_ows(line).empty()) {
            has_non_empty = true;
        }
    }
    std::optional<std::string_view> best;
    int best_quality = 0;
    for (const auto offer : offers) {
        const bool is_identity = ruvia::http_ascii_equals_ignore_case(offer, "identity");
        int quality = 0;
        if (!has_non_empty) {
            quality = is_identity ? 1000 : 0;
        } else {
            http_accepted_encoding_quality candidate;
            for (const auto line : accept_lines) {
                candidate.update(line, offer);
            }
            quality = candidate.quality(is_identity);
        }
        if (quality > best_quality) {
            best_quality = quality;
            best = offer;
        }
    }
    return best;
}

[[nodiscard]] std::optional<std::string_view> select_token(std::initializer_list<std::string_view> accept_lines, std::initializer_list<std::string_view> offers, http_accept_token_match_mode mode) {
    if (offers.size() == 0) {
        return std::nullopt;
    }
    if (accept_lines.size() == 0) {
        return *offers.begin();
    }
    std::optional<std::string_view> best;
    int best_quality = 0;
    for (const auto offer : offers) {
        http_accept_match match;
        for (const auto line : accept_lines) {
            match.update_token(line, offer, mode);
        }
        const int quality = match.quality();
        if (quality > best_quality) {
            best_quality = quality;
            best = offer;
        }
    }
    return best;
}

TEST(Ruvia, http_content_negotiation_merges_multiple_accept_field_lines) {
    const auto accepts = [](std::initializer_list<std::string_view> accept_lines, std::string_view media_type) {
        return select_media_type(accept_lines, {media_type}).has_value();
    };

    // Absent Accept accepts anything; present empty Accept rejects everything.
    EXPECT_TRUE(accepts({}, "text/html"));
    EXPECT_FALSE(accepts({""}, "text/html"));
    EXPECT_TRUE(accepts({"", "text/html"}, "text/html"));
    EXPECT_TRUE(accepts({"text/html"}, "text/html"));
    EXPECT_FALSE(accepts({"text/html"}, "application/json"));

    // RFC 9110 §5.3: multiple Accept lines combine as comma-joined.
    EXPECT_TRUE(accepts({"text/html", "application/json"}, "application/json"));
    EXPECT_TRUE(accepts({"text/html", "application/json"}, "text/html"));
    EXPECT_FALSE(accepts({"text/html", "application/json"}, "image/png"));

    // More-specific q=0 exclusion overrides broader wildcard on an earlier line.
    EXPECT_FALSE(accepts({"text/*", "text/html;q=0"}, "text/html"));
    EXPECT_TRUE(accepts({"text/*", "text/html;q=0"}, "text/plain"));

    // Exclusions match media type defaults as well as explicit parameters.
    EXPECT_FALSE(accepts({"text/*", "text/plain;charset=us-ascii;format=fixed;q=0"}, "text/plain"));
    EXPECT_TRUE(accepts({"text/*", "text/plain;charset=us-ascii;format=fixed;q=0"}, "text/plain;charset=utf-8"));
    EXPECT_TRUE(accepts({"text/plain;format=flowed;delsp=no"}, "text/plain;format=flowed"));
}

TEST(Ruvia, http_content_negotiation_encoding_preserves_identity_defaults) {
    EXPECT_EQ(select_encoding({}, {"gzip", "identity"}).value_or("missing"), std::string_view("gzip"));
    EXPECT_EQ(select_encoding({""}, {"gzip", "identity"}).value_or("missing"), std::string_view("identity"));
    EXPECT_EQ(select_encoding({"gzip"}, {"identity"}).value_or("missing"), std::string_view("identity"));
    EXPECT_EQ(select_encoding({"gzip;q=0.5, *;q=0.2"}, {"gzip", "identity"}).value_or("missing"), std::string_view("identity"));
    EXPECT_EQ(select_encoding({"gzip;q=0.5, identity;q=0.1"}, {"identity", "gzip"}).value_or("missing"), std::string_view("gzip"));
    EXPECT_EQ(select_encoding({"gzip;q=0.5", "identity;q=0"}, {"identity", "gzip"}).value_or("missing"), std::string_view("gzip"));
    EXPECT_EQ(select_encoding({"*;q=0", "identity;q=0.7"}, {"gzip", "identity"}).value_or("missing"), std::string_view("identity"));
    EXPECT_FALSE(select_encoding({"*;q=0"}, {"identity"}).has_value());
    EXPECT_FALSE(select_encoding({""}, {"gzip"}).has_value());
    EXPECT_EQ(select_encoding({"extension;q=0.8, identity;q=0.2"}, {"identity", "extension"}).value_or("missing"), std::string_view("extension"));
    EXPECT_EQ(select_encoding({"gzip, identity"}, {"identity", "gzip"}).value_or("missing"), std::string_view("identity"));
}

TEST(Ruvia, http_content_negotiation_picks_client_preferred_media_type_and_reports_unacceptable) {
    const auto chosen = select_media_type({"text/html;q=0.3, application/json;q=0.9"}, {"text/html", "application/json"});
    ASSERT_TRUE(chosen.has_value());
    EXPECT_EQ(*chosen, std::string_view("application/json"));
    EXPECT_TRUE(select_media_type({"text/html;q=0.3, application/json;q=0.9"}, {"text/html"}).has_value());
    EXPECT_FALSE(select_media_type({"image/png"}, {"text/html", "application/json"}).has_value());
    EXPECT_EQ(select_media_type({}, {"application/json", "text/html"}), std::optional<std::string_view>("application/json"));
}

TEST(Ruvia, http_content_negotiation_applies_late_media_range_exclusion_and_parameter_limit) {
    EXPECT_EQ(select_media_type({"text/*;q=0.9", "text/plain;q=0;format=flowed", "application/json;q=0.6"}, {"text/plain;format=flowed", "application/json", "text/plain"}), "text/plain");
    EXPECT_EQ(select_media_type({"text/*;q=0.9", "text/plain;q=0;format=flowed", "application/json;q=0.6"}, {"text/plain;format=flowed", "application/json"}), "application/json");
    EXPECT_EQ(select_media_type({"text/*;q=0.9", "text/plain;q=0;format=flowed", "application/json;q=0.6"}, {"text/plain;format=flowed"}), std::nullopt);

    std::string full = "text/plain";
    for (int i = 0; i < 64; ++i) {
        full.append(";p").append(std::to_string(i)).append("=v");
    }
    const auto excessive = full + ";extra=v";
    EXPECT_EQ(select_media_type({"text/plain;p63=v, */*;q=0.2"}, {"text/plain;a=b", excessive, full}), full);
    EXPECT_EQ(select_media_type({"text/plain;p63=v, */*;q=0.2"}, {excessive, "text/plain;a=b", full}), full);
}

TEST(Ruvia, http_content_negotiation_language_subtags_and_charset_aliases) {
    // Subtag boundaries and server-order tie-breaking.
    EXPECT_EQ(select_token({"de-DE, ES-419;q=1."}, {"de-Deva", "de-Latn-DE", "es-419", "de-DE-1996"}, http_accept_token_match_mode::language_prefix), "es-419");
    EXPECT_EQ(select_token({"de-DE, ES-419;q=1."}, {"de-DE-1996", "es-419"}, http_accept_token_match_mode::language_prefix), "de-DE-1996");

    // Late offers after explicit exclusions.
    EXPECT_EQ(select_encoding({"*;q=0.9, br;q=0.4, zstd;q=0.8", "x-gzip;q=0, compress;q=0, identity;q=0"}, {"GZIP", "br", "x-compress", "identity", "x-gzip", "compress", "gzip", "BR", "ZSTD"}), "ZSTD");
    EXPECT_EQ(select_token({"en;q=0.9, fr;q=0.7, de;q=0.7", "en-GB;q=0"}, {"en-GB", "en-GB-x-local", "it", "nl", "zh", "pl", "sv", "fr-CA", "de-DE"}, http_accept_token_match_mode::language_prefix), "fr-CA");
    EXPECT_EQ(select_token({"en;q=0.9, fr;q=0.7, de;q=0.7", "en-GB;q=0"}, {"en-GB", "en-GB-x-local", "it", "nl", "zh", "pl", "sv", "fr-CA", "en-US"}, http_accept_token_match_mode::language_prefix), "en-US");

    // IANA charset alias exclusions.
    EXPECT_EQ(select_token({"*;q=0.8", "latin1;q=0, csUTF8;q=0.5"}, {"ISO-8859-1", "UTF-8", "US-ASCII"}, http_accept_token_match_mode::charset), "US-ASCII");
    EXPECT_EQ(select_token({"*;q=0.8", "latin1;q=0, csUTF8;q=0.5"}, {"ISO-8859-1", "UTF-8"}, http_accept_token_match_mode::charset), "UTF-8");
    EXPECT_FALSE(select_token({"*;q=0.8", "latin1;q=0, csUTF8;q=0.5"}, {"ISO-8859-1"}, http_accept_token_match_mode::charset).has_value());
}

}  // namespace content_negotiation_tests
