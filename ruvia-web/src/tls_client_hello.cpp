#include "ruvia/tls_client_hello.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <openssl/evp.h>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/decimal_text.h"
#include "ruvia/ip_address.h"

namespace ruvia {
namespace {

template <std::size_t digest_bytes>
class evp_digest_hasher final {
public:
    evp_digest_hasher() :
        ctx_(EVP_MD_CTX_new(), &EVP_MD_CTX_free) {
        if (!ctx_) {
            throw std::bad_alloc();
        }
        if (EVP_DigestInit_ex(ctx_.get(), algorithm(), nullptr) != 1) {
            throw std::runtime_error("OpenSSL EVP_DigestInit_ex failed");
        }
    }

    void update(std::string_view input) {
        if (input.empty()) {
            return;
        }
        if (buffered_ != 0U && buffered_ + input.size() >= buffer_.size()) {
            flush_buffer();
        }
        if (input.size() >= buffer_.size()) {
            if (EVP_DigestUpdate(ctx_.get(), input.data(), input.size()) != 1) {
                throw std::runtime_error("OpenSSL EVP_DigestUpdate failed");
            }
            return;
        }
        std::memcpy(buffer_.data() + buffered_, input.data(), input.size());
        buffered_ += input.size();
    }

    void update_char(char ch) {
        buffer_[buffered_++] = ch;
        if (buffered_ == buffer_.size()) {
            flush_buffer();
        }
    }

    [[nodiscard]] std::array<char, digest_bytes * 2U> finish_hex() {
        flush_buffer();
        std::array<std::uint8_t, digest_bytes> digest{};
        unsigned int written = 0;
        if (EVP_DigestFinal_ex(ctx_.get(), digest.data(), &written) != 1 || written != digest_bytes) {
            throw std::runtime_error("OpenSSL EVP_DigestFinal_ex failed");
        }
        std::array<char, digest_bytes * 2U> out{};
        (void)encode_lower_hex(out, as_bytes(std::span<const std::uint8_t>(digest)));
        return out;
    }

private:
    [[nodiscard]] static const EVP_MD* algorithm() noexcept {
        if constexpr (digest_bytes == 16U) {
            return EVP_md5();
        } else {
            static_assert(digest_bytes == 32U);
            return EVP_sha256();
        }
    }

    void flush_buffer() {
        if (buffered_ == 0U) {
            return;
        }
        if (EVP_DigestUpdate(ctx_.get(), buffer_.data(), buffered_) != 1) {
            throw std::runtime_error("OpenSSL EVP_DigestUpdate failed");
        }
        buffered_ = 0U;
    }

    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx_;
    std::array<char, 64> buffer_{};
    std::size_t buffered_{0};
};

using md5_hasher = evp_digest_hasher<16>;
using sha256_hasher = evp_digest_hasher<32>;

[[nodiscard]] std::array<char, 32> md5_hex_lower(std::string_view input) {
    md5_hasher hasher;
    hasher.update(input);
    return hasher.finish_hex();
}

void sink_push(std::string& out, char ch) {
    out.push_back(ch);
}

void sink_push(md5_hasher& out, char ch) {
    out.update_char(ch);
}

void sink_append(std::string& out, std::string_view sv) {
    out.append(sv);
}

void sink_append(md5_hasher& out, std::string_view sv) {
    out.update(sv);
}

template <typename sink_type>
void sink_decimal(sink_type& out, std::uint64_t value) {
    std::array<char, 20> buf{};
    std::size_t pos = buf.size();
    do {
        buf[--pos] = static_cast<char>('0' + (value % 10U));
        value /= 10U;
    } while (value != 0U);
    sink_append(out, std::string_view(buf.data() + pos, buf.size() - pos));
}

template <typename sink_type, typename int_type>
void emit_decimal_list(sink_type& out, std::span<const int_type> items) {
    for (std::size_t index = 0; index < items.size(); ++index) {
        if (index != 0) {
            sink_push(out, '-');
        }
        sink_decimal(out, static_cast<std::uint64_t>(items[index]));
    }
}

template <typename sink_type>
void emit_ja3_bytes(sink_type& out, std::uint16_t legacy_version, std::span<const std::uint16_t> cipher_suites, std::span<const std::uint16_t> extensions, std::span<const std::uint16_t> supported_groups, std::span<const std::uint8_t> ec_point_formats) {
    sink_decimal(out, legacy_version);
    sink_push(out, ',');
    emit_decimal_list(out, cipher_suites);
    sink_push(out, ',');
    emit_decimal_list(out, extensions);
    sink_push(out, ',');
    emit_decimal_list(out, supported_groups);
    sink_push(out, ',');
    emit_decimal_list(out, ec_point_formats);
}

template <typename sink_type>
void emit_peetprint_bytes(sink_type& out, std::uint16_t legacy_version, std::span<const std::uint16_t> supported_versions, std::span<const std::uint16_t> cipher_suites, std::span<const std::uint16_t> extensions, std::span<const std::uint16_t> supported_groups, std::span<const std::uint8_t> ec_point_formats, std::span<const std::string> alpn, std::span<const std::uint16_t> signature_algorithms) {
    if (!supported_versions.empty()) {
        emit_decimal_list(out, supported_versions);
    } else {
        sink_decimal(out, legacy_version);
    }
    sink_push(out, '|');
    emit_decimal_list(out, cipher_suites);
    sink_push(out, '|');
    emit_decimal_list(out, extensions);
    sink_push(out, '|');
    emit_decimal_list(out, supported_groups);
    sink_push(out, '|');
    emit_decimal_list(out, ec_point_formats);
    sink_push(out, '|');
    for (std::size_t index = 0; index < alpn.size(); ++index) {
        if (index != 0) {
            sink_push(out, '-');
        }
        sink_append(out, alpn[index]);
    }
    sink_push(out, '|');
    emit_decimal_list(out, signature_algorithms);
}

void hash_hex_u16(sha256_hasher& hasher, std::uint16_t value) {
    const std::array<char, 4> digits = {
        lower_hex_digit(value >> 12U),
        lower_hex_digit(value >> 8U),
        lower_hex_digit(value >> 4U),
        lower_hex_digit(value)
    };
    hasher.update(std::string_view(digits.data(), digits.size()));
}

void append_sorted_u16_hex_list(sha256_hasher& hasher, std::span<const std::uint16_t> items) {
    for (std::size_t index = 0; index < items.size(); ++index) {
        if (index != 0) {
            hasher.update_char(',');
        }
        hash_hex_u16(hasher, items[index]);
    }
}

[[nodiscard]] std::string_view ja4_version_code(std::uint16_t version) noexcept {
    switch (version) {
        case 0x0304U:
            return "13";
        case 0x0303U:
            return "12";
        case 0x0302U:
            return "11";
        case 0x0301U:
            return "10";
        case 0x0300U:
            return "s3";
        case 0x0002U:
            return "s2";
        case 0xfeffU:
            return "d1";
        case 0xfefdU:
            return "d2";
        case 0xfefcU:
            return "d3";
        default:
            return "00";
    }
}

[[nodiscard]] constexpr bool is_ascii_alnum(char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

}  // namespace

std::uint16_t tls_client_hello::version() const noexcept {
    if (!supported_versions_.empty()) {
        std::uint16_t highest = 0;
        for (const auto ver : supported_versions_) {
            if (ver > highest) {
                highest = ver;
            }
        }
        return highest;
    }
    return legacy_version_;
}

std::string tls_client_hello::ja3_raw() const {
    std::string out;
    out.reserve(16U + (cipher_suites_.size() + extensions_.size() + supported_groups_.size() + ec_point_formats_.size()) * 6U);
    emit_ja3_bytes(out, legacy_version_, cipher_suites_, extensions_, supported_groups_, ec_point_formats_);
    return out;
}

std::string tls_client_hello::ja3() const {
    md5_hasher hasher;
    emit_ja3_bytes(hasher, legacy_version_, cipher_suites_, extensions_, supported_groups_, ec_point_formats_);
    const auto digest = hasher.finish_hex();
    return std::string(digest.data(), digest.size());
}

std::string tls_client_hello::ja4(bool quic) const {
    std::string out;
    out.reserve(36);

    out.push_back(quic ? 'q' : 't');
    out.append(ja4_version_code(version()));

    const bool has_domain_sni = !server_name_.empty() && !ip_address::try_parse(server_name_).has_value();
    out.push_back(has_domain_sni ? 'd' : 'i');

    const auto append_two_digits = [&out](std::size_t count) {
        const auto clamped = (std::min)(std::size_t{99}, count);
        out.push_back(static_cast<char>('0' + (clamped / 10U)));
        out.push_back(static_cast<char>('0' + (clamped % 10U)));
    };
    append_two_digits(cipher_suites_.size());
    append_two_digits(extensions_.size());

    if (alpn_.empty() || alpn_.front().empty()) {
        out.append("00");
    } else {
        const std::string_view first_alpn = alpn_.front();
        const char first_char = first_alpn.front();
        const char last_char = first_alpn.back();
        if (is_ascii_alnum(first_char) && is_ascii_alnum(last_char)) {
            out.push_back(first_char);
            out.push_back(last_char);
        } else {
            append_lower_hex(out, first_alpn.substr(0, 1));
        }
    }
    out.push_back('_');

    if (cipher_suites_.empty()) {
        out.append("000000000000");
    } else {
        std::array<std::uint16_t, 64> stack_ciphers{};
        std::vector<std::uint16_t> heap_ciphers;
        std::span<std::uint16_t> sorted_ciphers;
        if (cipher_suites_.size() <= stack_ciphers.size()) {
            std::ranges::copy(cipher_suites_, stack_ciphers.data());
            sorted_ciphers = std::span<std::uint16_t>(stack_ciphers.data(), cipher_suites_.size());
        } else {
            heap_ciphers.assign(cipher_suites_.begin(), cipher_suites_.end());
            sorted_ciphers = heap_ciphers;
        }
        std::ranges::sort(sorted_ciphers);
        sha256_hasher hasher;
        append_sorted_u16_hex_list(hasher, sorted_ciphers);
        const auto hash_b = hasher.finish_hex();
        out.append(hash_b.data(), 12U);
    }
    out.push_back('_');

    std::array<std::uint16_t, 64> stack_exts{};
    std::vector<std::uint16_t> heap_exts;
    std::size_t ext_count = 0;
    for (const auto ext : extensions_) {
        if (ext == 0x0000U || ext == 0x0010U) {
            continue;
        }
        if (heap_exts.empty()) {
            if (ext_count < stack_exts.size()) {
                stack_exts[ext_count++] = ext;
                continue;
            }
            heap_exts.reserve(extensions_.size());
            heap_exts.assign(stack_exts.begin(), stack_exts.end());
        }
        heap_exts.push_back(ext);
    }
    std::span<std::uint16_t> filtered_exts = heap_exts.empty() ? std::span<std::uint16_t>(stack_exts.data(), ext_count) : std::span<std::uint16_t>(heap_exts);
    std::ranges::sort(filtered_exts);

    if (filtered_exts.empty() && signature_algorithms_.empty()) {
        out.append("000000000000");
    } else {
        sha256_hasher hasher;
        append_sorted_u16_hex_list(hasher, filtered_exts);
        if (!signature_algorithms_.empty()) {
            hasher.update_char('_');
            append_sorted_u16_hex_list(hasher, signature_algorithms_);
        }
        const auto hash_c = hasher.finish_hex();
        out.append(hash_c.data(), 12U);
    }

    return out;
}

std::string tls_client_hello::peetprint() const {
    std::string out;
    out.reserve(32U + (supported_versions_.size() + cipher_suites_.size() + extensions_.size() + supported_groups_.size() + ec_point_formats_.size() + signature_algorithms_.size()) * 6U);
    emit_peetprint_bytes(out, legacy_version_, supported_versions_, cipher_suites_, extensions_, supported_groups_, ec_point_formats_, alpn_, signature_algorithms_);
    return out;
}

std::string tls_client_hello::peetprint_hash() const {
    md5_hasher hasher;
    emit_peetprint_bytes(hasher, legacy_version_, supported_versions_, cipher_suites_, extensions_, supported_groups_, ec_point_formats_, alpn_, signature_algorithms_);
    const auto digest = hasher.finish_hex();
    return std::string(digest.data(), digest.size());
}

tls_client_hello_fingerprints tls_client_hello::fingerprints(bool quic) const {
    tls_client_hello_fingerprints result;
    result.ja3_raw_ = ja3_raw();
    const auto ja3_md5 = md5_hex_lower(result.ja3_raw_);
    result.ja3_.assign(ja3_md5.data(), ja3_md5.size());
    result.ja4_ = ja4(quic);
    result.peetprint_ = peetprint();
    const auto peet_md5 = md5_hex_lower(result.peetprint_);
    result.peetprint_hash_.assign(peet_md5.data(), peet_md5.size());
    return result;
}

std::optional<tls_client_hello> parse_tls_client_hello(std::span<const std::byte> message) {
    const auto* data = reinterpret_cast<const std::uint8_t*>(message.data());
    std::size_t size = message.size();

    // Unwrap optional 5-byte TLS record header (ContentType::handshake = 0x16).
    if (size >= 9 && data[0] == 0x16U && data[1] == 0x03U) {
        const std::size_t record_len = (static_cast<std::size_t>(data[3]) << 8U) | static_cast<std::size_t>(data[4]);
        if (record_len == size - 5U && data[5] == 0x01U) {
            data += 5U;
            size -= 5U;
        }
    }

    // Handshake message header: msg_type == 1 (ClientHello) + 3-byte length.
    if (size < 4 || data[0] != 0x01U) {
        return std::nullopt;
    }
    const std::size_t body_len = (static_cast<std::size_t>(data[1]) << 16U) | (static_cast<std::size_t>(data[2]) << 8U) | static_cast<std::size_t>(data[3]);
    if (body_len != size - 4U) {
        return std::nullopt;
    }

    const std::uint8_t* const body = data + 4U;
    std::size_t cursor = 0;
    const auto read_u8 = [&](std::uint8_t& out) noexcept {
        if (cursor + 1U > body_len) {
            return false;
        }
        out = body[cursor++];
        return true;
    };
    const auto read_u16 = [&](std::uint16_t& out) noexcept {
        if (cursor + 2U > body_len) {
            return false;
        }
        out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(body[cursor]) << 8U) | body[cursor + 1U]);
        cursor += 2U;
        return true;
    };

    tls_client_hello info;
    if (!read_u16(info.legacy_version_)) {
        return std::nullopt;
    }
    // 32-byte ClientHello random.
    if (cursor + 32U > body_len) {
        return std::nullopt;
    }
    cursor += 32U;

    // Session ID (0..32 bytes).
    std::uint8_t session_id_len = 0;
    if (!read_u8(session_id_len) || session_id_len > 32U || cursor + session_id_len > body_len) {
        return std::nullopt;
    }
    cursor += session_id_len;

    // Cipher suites (2-byte byte length, non-empty, even).
    std::uint16_t cipher_bytes = 0;
    if (!read_u16(cipher_bytes) || cipher_bytes < 2U || (cipher_bytes % 2U) != 0 || cursor + cipher_bytes > body_len) {
        return std::nullopt;
    }
    const std::size_t cipher_count = cipher_bytes / 2U;
    info.cipher_suites_.reserve(cipher_count);
    for (std::size_t i = 0; i < cipher_count; ++i) {
        std::uint16_t suite = 0;
        (void)read_u16(suite);
        if (!is_tls_grease_value(suite)) {
            info.cipher_suites_.push_back(suite);
        }
    }

    // Compression methods (1-byte length, non-empty).
    std::uint8_t comp_len = 0;
    if (!read_u8(comp_len) || comp_len == 0 || cursor + comp_len > body_len) {
        return std::nullopt;
    }
    cursor += comp_len;

    if (cursor == body_len) {
        return info;
    }

    std::uint16_t extensions_len = 0;
    if (!read_u16(extensions_len) || cursor + extensions_len != body_len) {
        return std::nullopt;
    }

    while (cursor < body_len) {
        std::uint16_t ext_type = 0;
        std::uint16_t ext_len = 0;
        if (!read_u16(ext_type) || !read_u16(ext_len) || cursor + ext_len > body_len) {
            return std::nullopt;
        }
        const std::uint8_t* const ext_data = body + cursor;
        cursor += ext_len;

        if (is_tls_grease_value(ext_type)) {
            continue;
        }
        info.extensions_.push_back(ext_type);

        switch (ext_type) {
            case 0x0000U: {  // server_name
                if (ext_len < 2U) {
                    return std::nullopt;
                }
                const std::size_t list_len = (static_cast<std::size_t>(ext_data[0]) << 8U) | ext_data[1];
                if (list_len != ext_len - 2U) {
                    return std::nullopt;
                }
                std::size_t pos = 2U;
                while (pos < ext_len) {
                    if (pos + 3U > ext_len) {
                        return std::nullopt;
                    }
                    const std::uint8_t name_type = ext_data[pos];
                    const std::size_t name_len = (static_cast<std::size_t>(ext_data[pos + 1U]) << 8U) | ext_data[pos + 2U];
                    pos += 3U;
                    if (name_len == 0 || pos + name_len > ext_len) {
                        return std::nullopt;
                    }
                    if (name_type == 0 && info.server_name_.empty()) {
                        info.server_name_.assign(reinterpret_cast<const char*>(ext_data + pos), name_len);
                    }
                    pos += name_len;
                }
                break;
            }
            case 0x000aU: {  // supported_groups
                if (ext_len < 2U) {
                    return std::nullopt;
                }
                const std::size_t list_len = (static_cast<std::size_t>(ext_data[0]) << 8U) | ext_data[1];
                if (list_len != ext_len - 2U || (list_len % 2U) != 0) {
                    return std::nullopt;
                }
                for (std::size_t pos = 2U; pos < ext_len; pos += 2U) {
                    const auto group = static_cast<std::uint16_t>((static_cast<std::uint16_t>(ext_data[pos]) << 8U) | ext_data[pos + 1U]);
                    if (!is_tls_grease_value(group)) {
                        info.supported_groups_.push_back(group);
                    }
                }
                break;
            }
            case 0x000bU: {  // ec_point_formats
                if (ext_len < 1U) {
                    return std::nullopt;
                }
                const std::size_t list_len = ext_data[0];
                if (list_len == 0 || list_len != ext_len - 1U) {
                    return std::nullopt;
                }
                for (std::size_t pos = 1U; pos < ext_len; ++pos) {
                    info.ec_point_formats_.push_back(ext_data[pos]);
                }
                break;
            }
            case 0x000dU: {  // signature_algorithms
                if (ext_len < 2U) {
                    return std::nullopt;
                }
                const std::size_t list_len = (static_cast<std::size_t>(ext_data[0]) << 8U) | ext_data[1];
                if (list_len != ext_len - 2U || (list_len % 2U) != 0) {
                    return std::nullopt;
                }
                for (std::size_t pos = 2U; pos < ext_len; pos += 2U) {
                    const auto scheme = static_cast<std::uint16_t>((static_cast<std::uint16_t>(ext_data[pos]) << 8U) | ext_data[pos + 1U]);
                    if (!is_tls_grease_value(scheme)) {
                        info.signature_algorithms_.push_back(scheme);
                    }
                }
                break;
            }
            case 0x0010U: {  // application_layer_protocol_negotiation
                if (ext_len < 2U) {
                    return std::nullopt;
                }
                const std::size_t list_len = (static_cast<std::size_t>(ext_data[0]) << 8U) | ext_data[1];
                if (list_len == 0 || list_len != ext_len - 2U) {
                    return std::nullopt;
                }
                std::size_t pos = 2U;
                while (pos < ext_len) {
                    const std::size_t proto_len = ext_data[pos++];
                    if (proto_len == 0 || pos + proto_len > ext_len) {
                        return std::nullopt;
                    }
                    const bool grease_alpn = proto_len == 2U && is_tls_grease_value(static_cast<std::uint16_t>((static_cast<std::uint16_t>(ext_data[pos]) << 8U) | ext_data[pos + 1U]));
                    if (!grease_alpn) {
                        info.alpn_.emplace_back(reinterpret_cast<const char*>(ext_data + pos), proto_len);
                    }
                    pos += proto_len;
                }
                break;
            }
            case 0x002bU: {  // supported_versions
                if (ext_len < 1U) {
                    return std::nullopt;
                }
                const std::size_t list_len = ext_data[0];
                if (list_len < 2U || list_len != ext_len - 1U || (list_len % 2U) != 0) {
                    return std::nullopt;
                }
                for (std::size_t pos = 1U; pos < ext_len; pos += 2U) {
                    const auto ver = static_cast<std::uint16_t>((static_cast<std::uint16_t>(ext_data[pos]) << 8U) | ext_data[pos + 1U]);
                    if (!is_tls_grease_value(ver)) {
                        info.supported_versions_.push_back(ver);
                    }
                }
                break;
            }
            default:
                break;
        }
    }

    return info;
}

std::optional<tls_client_hello> parse_tls_client_hello(std::string_view message) {
    return parse_tls_client_hello(std::span<const std::byte>(reinterpret_cast<const std::byte*>(message.data()), message.size()));
}

std::optional<tls_client_hello_fingerprints> compute_tls_client_hello_fingerprints(std::span<const std::byte> message, bool quic) {
    const auto parsed = parse_tls_client_hello(message);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    return parsed->fingerprints(quic);
}

std::optional<tls_client_hello_fingerprints> compute_tls_client_hello_fingerprints(std::string_view message, bool quic) {
    const auto parsed = parse_tls_client_hello(message);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    return parsed->fingerprints(quic);
}

}  // namespace ruvia
