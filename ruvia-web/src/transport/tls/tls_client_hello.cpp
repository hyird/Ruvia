#include "ruvia/tls_client_hello.h"

#include <algorithm>
#include <array>
#include <bitset>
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

#include <openssl/err.h>
#include <openssl/evp.h>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
#include "transport/tls/openssl_raii.h"
#include "transport/tls/tls_client_hello_wire.h"

namespace ruvia {
namespace {

class md5_hasher final {
public:
    md5_hasher() :
        ctx_(EVP_MD_CTX_new()) {
        if (!ctx_) {
            ERR_clear_error();
            throw std::bad_alloc();
        }
        if (EVP_DigestInit_ex(ctx_.get(), EVP_md5(), nullptr) != 1) {
            ERR_clear_error();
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
                ERR_clear_error();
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

    [[nodiscard]] std::array<char, 32> finish_hex() {
        flush_buffer();
        std::array<std::uint8_t, 16> digest{};
        unsigned int written = 0;
        if (EVP_DigestFinal_ex(ctx_.get(), digest.data(), &written) != 1 || written != digest.size()) {
            ERR_clear_error();
            throw std::runtime_error("OpenSSL EVP_DigestFinal_ex failed");
        }
        std::array<char, 32> out{};
        (void)encode_lower_hex(out, as_bytes(std::span<const std::uint8_t>(digest)));
        return out;
    }

private:
    void flush_buffer() {
        if (buffered_ == 0U) {
            return;
        }
        if (EVP_DigestUpdate(ctx_.get(), buffer_.data(), buffered_) != 1) {
            ERR_clear_error();
            throw std::runtime_error("OpenSSL EVP_DigestUpdate failed");
        }
        buffered_ = 0U;
    }

    detail::openssl_md_ctx_ptr ctx_;
    std::array<char, 64> buffer_{};
    std::size_t buffered_{0};
};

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
void sink_decimal(sink_type& out, std::uint16_t value) {
    std::array<char, max_decimal_size> digits;
    sink_append(out, format_decimal(digits, value));
}

template <typename sink_type, typename int_type>
void emit_decimal_list(sink_type& out, std::span<const int_type> items) {
    for (std::size_t index = 0; index < items.size(); ++index) {
        if (index != 0) {
            sink_push(out, '-');
        }
        sink_decimal(out, items[index]);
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

void hash_hex_u16(sha256& hasher, std::uint16_t value) {
    const std::array<char, 4> digits = {
        lower_hex_digit(value >> 12U),
        lower_hex_digit(value >> 8U),
        lower_hex_digit(value >> 4U),
        lower_hex_digit(value)
    };
    hasher.update(std::string_view(digits.data(), digits.size()));
}

void append_sorted_u16_hex_list(sha256& hasher, std::span<const std::uint16_t> items) {
    for (std::size_t index = 0; index < items.size(); ++index) {
        if (index != 0) {
            hasher.update(std::string_view(",", 1));
        }
        hash_hex_u16(hasher, items[index]);
    }
}

void append_sha256_hex_prefix_12(std::string& out, sha256& hasher) {
    constexpr std::size_t prefix_bytes = 6;
    const auto digest = hasher.finish();
    std::array<char, prefix_bytes * 2> hex;
    (void)encode_lower_hex(hex, byte_view(digest).first<prefix_bytes>());
    out.append(hex.data(), hex.size());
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

std::string tls_client_hello::ja4(connection_carrier carrier) const {
    std::string out;
    out.reserve(36);

    out.push_back(carrier == connection_carrier::quic ? 'q' : 't');
    out.append(ja4_version_code(version()));

    // JA4 records the presence of the extension, not the decoded host type.
    out.push_back(std::ranges::find(extensions_, 0x0000U) != extensions_.end() ? 'd' : 'i');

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
            out.push_back(lower_hex_digit(static_cast<unsigned char>(first_char) >> 4U));
            out.push_back(lower_hex_digit(static_cast<unsigned char>(last_char)));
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
        sha256 hasher;
        append_sorted_u16_hex_list(hasher, sorted_ciphers);
        append_sha256_hex_prefix_12(out, hasher);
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
        sha256 hasher;
        append_sorted_u16_hex_list(hasher, filtered_exts);
        if (!signature_algorithms_.empty()) {
            hasher.update(std::string_view("_", 1));
            append_sorted_u16_hex_list(hasher, signature_algorithms_);
        }
        append_sha256_hex_prefix_12(out, hasher);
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

tls_client_hello_fingerprints tls_client_hello::fingerprints(connection_carrier carrier) const {
    tls_client_hello_fingerprints result;
    result.ja3_raw_ = ja3_raw();
    const auto ja3_md5 = md5_hex_lower(result.ja3_raw_);
    result.ja3_.assign(ja3_md5.data(), ja3_md5.size());
    result.ja4_ = ja4(carrier);
    result.peetprint_ = peetprint();
    const auto peet_md5 = md5_hex_lower(result.peetprint_);
    result.peetprint_hash_.assign(peet_md5.data(), peet_md5.size());
    return result;
}

namespace {

[[nodiscard]] std::optional<std::span<const std::byte>> unwrap_client_hello_body(std::span<const std::byte> message) noexcept {
    // Unwrap optional 5-byte TLS record header (ContentType::handshake = 0x16).
    if (message.size() >= 9U && message[0] == std::byte{0x16}) {
        // RFC 9846 §5.1: ignore legacy_record_version; the plaintext
        // fragment limit applies only to the record, not a reassembled hello.
        const std::size_t record_len = detail::read_tls_be16(message.data() + 3U);
        if (record_len > 16384U || record_len != message.size() - 5U) {
            return std::nullopt;
        }
        message = message.subspan(5U);
    }
    // Handshake message header: msg_type == 1 (ClientHello) + 3-byte length.
    if (message.size() < 4U || std::to_integer<std::uint8_t>(message[0]) != 0x01U) {
        return std::nullopt;
    }
    const std::size_t body_len = (static_cast<std::size_t>(std::to_integer<std::uint8_t>(message[1])) << 16U) | (static_cast<std::size_t>(std::to_integer<std::uint8_t>(message[2])) << 8U) | static_cast<std::size_t>(std::to_integer<std::uint8_t>(message[3]));
    if (body_len != message.size() - 4U) {
        return std::nullopt;
    }
    return message.subspan(4U, body_len);
}

// Check only the framing; the handshake verifies the binder data.
[[nodiscard]] bool valid_offered_psks(std::span<const std::byte> bytes) noexcept {
    auto identities = detail::consume_tls_vector(bytes, 2U, 7U);
    auto binders = detail::parse_tls_length_prefixed_list(bytes, 2U, 33U);
    if (!identities || !binders) {
        return false;
    }
    while (!identities->empty()) {
        if (!detail::consume_tls_vector(*identities, 2U, 1U) || identities->size() < 4U || !detail::consume_tls_vector(*binders, 1U, 32U)) {
            return false;
        }
        *identities = identities->subspan(4U);  // obfuscated_ticket_age
    }
    return binders->empty();
}

struct client_hello_extension_sink final {
    std::string& server_name_;
    std::vector<std::uint16_t>& supported_groups_;
    std::vector<std::uint8_t>& ec_point_formats_;
    std::vector<std::uint16_t>& signature_algorithms_;
    std::vector<std::string>& alpn_;
    std::vector<std::uint16_t>& supported_versions_;
};

[[nodiscard]] bool parse_client_hello_extension(std::uint16_t ext_type, std::span<const std::byte> ext_bytes, client_hello_extension_sink& info) {
    const auto read_codes = [ext_bytes](std::size_t prefix, std::vector<std::uint16_t>& values) {
        const auto list = detail::parse_tls_length_prefixed_list(ext_bytes, prefix, 2U);
        return list && detail::for_each_tls_u16(*list, [&values](std::uint16_t value) {
            if (!is_tls_grease_value(value)) {
                values.push_back(value);
            }
        });
    };
    switch (ext_type) {
        case 0x0000U: {  // server_name
            std::string_view host_name;
            if (!detail::parse_tls_server_name_extension(ext_bytes, false, 0U, host_name)) {
                return false;
            }
            if (!host_name.empty()) {
                info.server_name_.assign(host_name);
            }
            return true;
        }
        case 0x000aU:  // supported_groups
            return read_codes(2U, info.supported_groups_);
        case 0x000dU:  // signature_algorithms
            return read_codes(2U, info.signature_algorithms_);
        case 0x002bU:  // supported_versions
            return read_codes(1U, info.supported_versions_);
        case 0x000bU: {  // ec_point_formats
            const auto list = detail::parse_tls_length_prefixed_list(ext_bytes, 1U, 1U);
            if (!list) {
                return false;
            }
            for (const auto byte : *list) {
                info.ec_point_formats_.push_back(std::to_integer<std::uint8_t>(byte));
            }
            return true;
        }
        case 0x0010U: {  // application_layer_protocol_negotiation
            const auto list = detail::parse_tls_length_prefixed_list(ext_bytes, 2U, 1U);
            return list && detail::for_each_tls_alpn(*list, [&info](std::string_view proto) {
                const bool grease_alpn = proto.size() == 2U && is_tls_grease_value(static_cast<std::uint16_t>((static_cast<std::uint16_t>(static_cast<unsigned char>(proto[0])) << 8U) | static_cast<unsigned char>(proto[1])));
                if (!grease_alpn) {
                    info.alpn_.emplace_back(proto);
                }
            });
        }
        case 0x0015U:  // padding (RFC 7685 §3)
            return std::ranges::all_of(ext_bytes, [](std::byte byte) {
                return byte == std::byte{0};
            });
        case 0x001cU:  // record_size_limit (RFC 8449 §4): future versions may allow larger records.
            return ext_bytes.size() == 2U && detail::read_tls_be16(ext_bytes.data()) >= 64U;
        case 0x0029U:  // pre_shared_key
            return valid_offered_psks(ext_bytes);
        case 0x002aU:  // early_data
        case 0x0031U:  // post_handshake_auth
            return ext_bytes.empty();
        case 0x002cU:  // cookie
            return detail::parse_tls_length_prefixed_list(ext_bytes, 2U, 1U).has_value();
        case 0x002dU:  // psk_key_exchange_modes
            return detail::parse_tls_length_prefixed_list(ext_bytes, 1U, 1U).has_value();
        case 0x001bU:    // compress_certificate (RFC 8879 §3)
        case 0x0032U: {  // signature_algorithms_cert, distinct from signature_algorithms
            const auto list = detail::parse_tls_length_prefixed_list(ext_bytes, ext_type == 0x001bU ? 1U : 2U, 2U);
            return list && list->size() % 2U == 0U;
        }
        case 0x002fU:    // certificate_authorities
        case 0x0033U: {  // key_share: an empty list requests a HelloRetryRequest
            const bool shares = ext_type == 0x0033U;
            auto list = detail::parse_tls_length_prefixed_list(ext_bytes, 2U, shares ? 0U : 3U);
            if (!list) {
                return false;
            }
            while (!list->empty()) {
                if (shares) {
                    if (list->size() < 2U) {
                        return false;
                    }
                    *list = list->subspan(2U);  // NamedGroup
                }
                if (!detail::consume_tls_vector(*list, 2U, 1U)) {
                    return false;
                }
            }
            return true;
        }
        default:
            return true;
    }
}

}  // namespace

std::optional<tls_client_hello> parse_tls_client_hello(std::span<const std::byte> message) {
    const auto body_span = unwrap_client_hello_body(message);
    if (!body_span || body_span->size() < 34U) {
        return std::nullopt;
    }
    tls_client_hello info;
    info.legacy_version_ = detail::read_tls_be16(body_span->data());
    auto body = body_span->subspan(34U);  // legacy_version and random
    const auto session = detail::consume_tls_vector(body, 1U);
    const auto suites = detail::consume_tls_vector(body, 2U, 2U);
    const auto compression = detail::consume_tls_vector(body, 1U, 1U);
    if (!session || session->size() > 32U || !suites || suites->size() % 2U != 0U || !compression) {
        return std::nullopt;
    }
    info.cipher_suites_.reserve(suites->size() / 2U);
    (void)detail::for_each_tls_u16(*suites, [&info](std::uint16_t suite) {
        if (!is_tls_grease_value(suite)) {
            info.cipher_suites_.push_back(suite);
        }
    });
    const bool null_compression_only = compression->size() == 1U && compression->front() == std::byte{0};
    if (body.empty()) {
        return info;
    }
    auto extensions = detail::parse_tls_length_prefixed_list(body, 2U);
    if (!extensions) {
        return std::nullopt;
    }

    client_hello_extension_sink extension_sink{
        .server_name_ = info.server_name_,
        .supported_groups_ = info.supported_groups_,
        .ec_point_formats_ = info.ec_point_formats_,
        .signature_algorithms_ = info.signature_algorithms_,
        .alpn_ = info.alpn_,
        .supported_versions_ = info.supported_versions_,
    };
    // RFC 9846 §4.3: each wire type occurs at most once, before GREASE filtering.
    std::bitset<65536> seen_extensions;
    bool valid_fragment_length = true;
    while (!extensions->empty()) {
        if (extensions->size() < 4U) {
            return std::nullopt;
        }
        const auto ext_type = detail::read_tls_be16(extensions->data());
        *extensions = extensions->subspan(2U);
        const auto ext_bytes = detail::consume_tls_vector(*extensions, 2U);
        if (!ext_bytes || seen_extensions[ext_type] || (ext_type == 0x0029U && (!extensions->empty() || !seen_extensions[0x002dU]))) {
            return std::nullopt;
        }
        seen_extensions[ext_type] = true;

        if (is_tls_grease_value(ext_type)) {
            continue;
        }
        info.extensions_.push_back(ext_type);
        if (ext_type == 0x0001U) {
            // RFC 6066 §4, RFC 8449 §5: ignore max_fragment_length if
            // record_size_limit is also offered, in either extension order.
            valid_fragment_length = ext_bytes->size() == 1U && ext_bytes->front() >= std::byte{1} && ext_bytes->front() <= std::byte{4};
        } else if (!parse_client_hello_extension(ext_type, *ext_bytes, extension_sink)) {
            return std::nullopt;
        }
    }

    if (!valid_fragment_length && !seen_extensions[0x001cU]) {
        return std::nullopt;
    }
    if (seen_extensions[0x002aU] && !seen_extensions[0x0029U]) {
        return std::nullopt;
    }
    // RFC 9846 §§4.2.2, 4.3.1: supported_versions may also advertise
    // only older protocols, for which other compression methods are legal.
    if ((info.legacy_version_ != 0x0303U || !null_compression_only) && std::ranges::find(info.supported_versions_, 0x0304U) != info.supported_versions_.end()) {
        return std::nullopt;
    }
    return info;
}

std::optional<tls_client_hello> parse_tls_client_hello(std::string_view message) {
    return parse_tls_client_hello(std::as_bytes(std::span(message)));
}

std::optional<tls_client_hello_fingerprints> compute_tls_client_hello_fingerprints(std::span<const std::byte> message, connection_carrier carrier) {
    const auto parsed = parse_tls_client_hello(message);
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    return parsed->fingerprints(carrier);
}

std::optional<tls_client_hello_fingerprints> compute_tls_client_hello_fingerprints(std::string_view message, connection_carrier carrier) {
    return compute_tls_client_hello_fingerprints(std::as_bytes(std::span(message)), carrier);
}

}  // namespace ruvia
