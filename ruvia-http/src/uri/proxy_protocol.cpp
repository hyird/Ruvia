#include "ruvia/proxy_protocol.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include "ruvia/byte_view.h"
#include "ruvia/http_io_buffer.h"

namespace ruvia {
namespace {

constexpr std::string_view v1_signature = "PROXY ";
// Spec §2.1: the longest line, "PROXY UNKNOWN" with two IPv6 addresses and
// two ports, including CRLF.
constexpr std::size_t v1_max_line_bytes = 107;
constexpr std::string_view v2_signature{"\r\n\r\n\0\r\nQUIT\n", 12};
constexpr std::size_t v2_fixed_bytes = 16;
constexpr std::size_t v2_inet_block_bytes = 12;
constexpr std::size_t v2_inet6_block_bytes = 36;
constexpr std::size_t v2_unix_block_bytes = 216;

constexpr std::uint8_t af_unspec = 0x0;
constexpr std::uint8_t af_inet = 0x1;
constexpr std::uint8_t af_inet6 = 0x2;
constexpr std::uint8_t af_unix = 0x3;

[[nodiscard]] constexpr std::uint8_t byte_value(std::byte value) noexcept {
    return static_cast<std::uint8_t>(value);
}

[[nodiscard]] constexpr std::uint16_t load_big_endian_16(std::span<const std::byte> bytes) noexcept {
    return static_cast<std::uint16_t>((byte_value(bytes[0]) << 8) | byte_value(bytes[1]));
}

// Spec §2.2: the address block that precedes TLVs; AF_UNSPEC has none whose
// size is known.
[[nodiscard]] constexpr std::size_t v2_address_block_bytes(std::uint8_t family) noexcept {
    switch (family) {
        case af_inet:
            return v2_inet_block_bytes;
        case af_inet6:
            return v2_inet6_block_bytes;
        case af_unix:
            return v2_unix_block_bytes;
        default:
            return 0;
    }
}

// Spec §2.1: canonical address text of the announced family, without a zone.
[[nodiscard]] std::optional<ip_address> parse_v1_address(std::string_view text, ip_address_family family) noexcept {
    if (text.find('%') != std::string_view::npos) {
        return std::nullopt;
    }
    const auto address = ip_address::try_parse(text);
    if (!address || address->family() != family) {
        return std::nullopt;
    }
    return address;
}

// Spec §2.1: decimal 0..65535 without heading zeroes.
[[nodiscard]] std::optional<std::uint16_t> parse_v1_port(std::string_view text) noexcept {
    if (text.empty() || text.size() > 5 || (text.size() > 1 && text.front() == '0')) {
        return std::nullopt;
    }
    std::uint32_t value = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint32_t>(digit - '0');
    }
    if (value > 0xFFFF) {
        return std::nullopt;
    }
    return static_cast<std::uint16_t>(value);
}

// Splits "<src> <dst> <sport> <dport>" at single spaces; an empty field or a
// field count other than four rejects.
[[nodiscard]] std::optional<std::array<std::string_view, 4>> split_v1_fields(std::string_view text) noexcept {
    std::array<std::string_view, 4> fields;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const auto space = text.find(' ');
        const bool last = i + 1 == fields.size();
        if (last != (space == std::string_view::npos)) {
            return std::nullopt;
        }
        fields[i] = text.substr(0, space);
        if (fields[i].empty()) {
            return std::nullopt;
        }
        if (!last) {
            text.remove_prefix(space + 1);
        }
    }
    return fields;
}

[[nodiscard]] ip_endpoint load_v2_endpoint(std::span<const std::byte> address, std::span<const std::byte> port, ip_address_family family) noexcept {
    if (family == ip_address_family::ipv4) {
        std::array<std::uint8_t, 4> bytes{};
        std::transform(address.begin(), address.end(), bytes.begin(), byte_value);
        return ip_endpoint(ip_address::ipv4(bytes), load_big_endian_16(port));
    }
    std::array<std::uint8_t, 16> bytes{};
    std::transform(address.begin(), address.end(), bytes.begin(), byte_value);
    return ip_endpoint(ip_address::ipv6(bytes), load_big_endian_16(port));
}

template <typename element_type>
void clear_scratch(std::vector<element_type>& buffer) noexcept {
    if (buffer.capacity() > http_retained_string_bytes / sizeof(element_type)) {
        std::vector<element_type>{}.swap(buffer);
    } else {
        buffer.clear();
    }
}

}  // namespace

proxy_protocol_parser::proxy_protocol_parser(proxy_protocol_parser_options options) :
    decoder_(options) {}

proxy_protocol_parse_result proxy_protocol_parser::parse(std::span<const std::byte> input) & {
    return decoder_.parse(input, &tlvs_);
}

void proxy_protocol_parser::reset() noexcept {
    decoder_.reset();
    clear_scratch(tlvs_);
}

namespace detail {

proxy_protocol_decoder::proxy_protocol_decoder(proxy_protocol_parser_options options) :
    max_v2_header_bytes_(options.max_v2_header_bytes_) {
    if (max_v2_header_bytes_ < v2_fixed_bytes + v2_inet6_block_bytes) {
        throw std::invalid_argument("PROXY protocol v2 header limit cannot hold an AF_INET6 address block");
    }
}

proxy_protocol_decoder::proxy_protocol_decoder(proxy_protocol_decoder&& other) noexcept :
    buffer_(std::move(other.buffer_)),
    header_(std::exchange(other.header_, proxy_protocol_header{})),
    max_v2_header_bytes_(other.max_v2_header_bytes_),
    tail_bytes_(other.tail_bytes_),
    tlv_value_left_(other.tlv_value_left_),
    tlv_header_(other.tlv_header_),
    prefix_bytes_(other.prefix_bytes_),
    v2_family_(other.v2_family_),
    phase_(other.phase_),
    state_(std::exchange(other.state_, codec_state::failed)),
    failure_(other.failure_) {}

const proxy_protocol_header& proxy_protocol_decoder::header() const& {
    if (state_ != codec_state::finished) {
        throw std::logic_error("PROXY protocol header is not complete");
    }
    return header_;
}

void proxy_protocol_decoder::reset() noexcept {
    header_ = proxy_protocol_header{};
    clear_scratch(buffer_);
    tail_bytes_ = 0;
    tlv_value_left_ = 0;
    prefix_bytes_ = 0;
    v2_family_ = af_unspec;
    phase_ = parse_phase::signature;
    state_ = codec_state::active;
}

void proxy_protocol_decoder::reject(proxy_protocol_parse_error error) noexcept {
    failure_ = error;
    state_ = codec_state::failed;
}

proxy_protocol_parse_result proxy_protocol_decoder::parse(std::span<const std::byte> input, std::vector<proxy_protocol_tlv>* tlvs) {
    if (state_ != codec_state::active) {
        throw std::logic_error("PROXY protocol parser is not active");
    }
    const auto discard = [&]() noexcept {
        state_ = codec_state::failed;
        if (tlvs != nullptr) {
            clear_scratch(*tlvs);
        }
        clear_scratch(buffer_);
    };
    std::size_t position = 0;
    try {
        while (position < input.size() && state_ == codec_state::active) {
            switch (phase_) {
                case parse_phase::signature:
                    position += consume_signature(input.subspan(position));
                    break;
                case parse_phase::v1_line:
                    position += consume_v1_line(input.subspan(position));
                    break;
                case parse_phase::v2_fixed:
                    consume_v2_fixed(input[position++]);
                    break;
                case parse_phase::v2_address:
                    position += consume_v2_address(input.subspan(position));
                    break;
                case parse_phase::v2_tail:
                    position += consume_v2_tail(input.subspan(position), tlvs);
                    break;
            }
        }
    } catch (...) {
        // The caller cannot know how much of an unbufferable input was taken.
        discard();
        throw;
    }
    if (state_ == codec_state::failed) {
        discard();
        return proxy_protocol_parse_result(0, proxy_protocol_parse_failure(failure_));
    }
    if (state_ == codec_state::finished) {
        if (header_.tlvs_.empty()) {
            clear_scratch(buffer_);
        }
        return proxy_protocol_parse_result(position, decode_complete{});
    }
    return proxy_protocol_parse_result(position, decode_need_input{});
}

std::size_t proxy_protocol_decoder::consume_signature(std::span<const std::byte> input) noexcept {
    // The signatures have distinct first bytes. Retain progress, not a copy.
    if (prefix_bytes_ == 0 && input.front() == std::byte{'\r'}) {
        header_.version_ = proxy_protocol_version::v2;
    }
    const bool v1 = header_.version_ == proxy_protocol_version::v1;
    const auto signature = v1 ? v1_signature : v2_signature;
    const auto part = signature.substr(prefix_bytes_, input.size());
    if (as_chars(input.first(part.size())) != part) {
        reject(proxy_protocol_parse_error::invalid_signature);
        return 0;
    }
    prefix_bytes_ += static_cast<std::uint8_t>(part.size());
    if (prefix_bytes_ == signature.size()) {
        phase_ = v1 ? parse_phase::v1_line : parse_phase::v2_fixed;
    }
    return part.size();
}

std::size_t proxy_protocol_decoder::consume_v1_line(std::span<const std::byte> input) {
    // Only a split line needs storage. A trailing CR belongs to the previous
    // chunk and has already been charged against the 107-byte wire limit.
    if (!buffer_.empty() && buffer_.back() == std::byte{'\r'}) {
        if (input.front() != std::byte{'\n'}) {
            reject(proxy_protocol_parse_error::v1_invalid_line_ending);
            return 0;
        }
        finish_v1(std::span(buffer_).first(buffer_.size() - 1));
        return 1;
    }
    constexpr auto limit = v1_max_line_bytes - v1_signature.size();
    const auto remaining = limit - buffer_.size();
    const auto chunk = input.first((std::min)(input.size(), remaining));
    const auto stop = std::ranges::find_if(chunk, [](std::byte value) noexcept {
        return value == std::byte{'\r'} || value == std::byte{'\n'};
    });
    if (stop != chunk.end() && *stop == std::byte{'\n'}) {
        reject(proxy_protocol_parse_error::v1_invalid_line_ending);
        return 0;
    }
    const auto length = static_cast<std::size_t>(stop - chunk.begin());
    if (length + 1 >= chunk.size()) {
        if (chunk.size() == remaining) {
            reject(proxy_protocol_parse_error::v1_line_too_long);
            return 0;
        }
        if (buffer_.empty()) {
            buffer_.reserve(limit);
        }
        buffer_.insert(buffer_.end(), chunk.begin(), chunk.end());
        return chunk.size();
    }
    if (chunk[length + 1] != std::byte{'\n'}) {
        reject(proxy_protocol_parse_error::v1_invalid_line_ending);
        return 0;
    }
    auto line = chunk.first(length);
    if (!buffer_.empty()) {
        buffer_.insert(buffer_.end(), line.begin(), line.end());
        line = buffer_;
    }
    finish_v1(line);
    return length + 2;
}

void proxy_protocol_decoder::finish_v1(std::span<const std::byte> bytes) noexcept {
    const auto line = as_chars(bytes);
    constexpr std::string_view unknown = "UNKNOWN";
    if (line.starts_with(unknown) && (line.size() == unknown.size() || line[unknown.size()] == ' ')) {
        // Spec §2.1: anything after UNKNOWN is ignored and the real endpoints
        // are used.
        header_.transport_ = proxy_protocol_transport::unspecified;
        state_ = codec_state::finished;
        return;
    }
    const bool tcp4 = line.starts_with("TCP4 ");
    if (!tcp4 && !line.starts_with("TCP6 ")) {
        reject(proxy_protocol_parse_error::v1_unsupported_protocol);
        return;
    }
    const auto family = tcp4 ? ip_address_family::ipv4 : ip_address_family::ipv6;
    const auto fields = split_v1_fields(line.substr(5));
    if (!fields) {
        reject(proxy_protocol_parse_error::v1_invalid_fields);
        return;
    }
    const auto source_address = parse_v1_address((*fields)[0], family);
    const auto destination_address = parse_v1_address((*fields)[1], family);
    if (!source_address || !destination_address) {
        reject(proxy_protocol_parse_error::v1_invalid_address);
        return;
    }
    const auto source_port = parse_v1_port((*fields)[2]);
    const auto destination_port = parse_v1_port((*fields)[3]);
    if (!source_port || !destination_port) {
        reject(proxy_protocol_parse_error::v1_invalid_port);
        return;
    }
    header_.transport_ = proxy_protocol_transport::stream;
    header_.source_ = ip_endpoint(*source_address, *source_port);
    header_.destination_ = ip_endpoint(*destination_address, *destination_port);
    state_ = codec_state::finished;
}

void proxy_protocol_decoder::consume_v2_fixed(std::byte octet) noexcept {
    const auto value = byte_value(octet);
    switch (prefix_bytes_++) {
        case 12:
            if ((value >> 4) != 0x2) {
                reject(proxy_protocol_parse_error::v2_unsupported_version);
            } else if ((value & 0x0F) > 1) {
                reject(proxy_protocol_parse_error::v2_unassigned_command);
            } else if ((value & 0x0F) == 0) {
                header_.command_ = proxy_protocol_command::local;
            }
            return;
        case 13: {
            const auto family = static_cast<std::uint8_t>(value >> 4);
            const auto transport = value & 0x0F;
            if (family > af_unix) {
                reject(proxy_protocol_parse_error::v2_unassigned_address_family);
            } else if (transport > 2) {
                reject(proxy_protocol_parse_error::v2_unassigned_transport);
            } else if (header_.command_ == proxy_protocol_command::proxy) {
                // LOCAL validates the octet but never publishes its metadata.
                v2_family_ = family;
                header_.transport_ = static_cast<proxy_protocol_transport>(transport);
            }
            return;
        }
        case 14:
            tail_bytes_ = static_cast<std::uint16_t>(value << 8);
            return;
        default:
            tail_bytes_ |= value;
            break;
    }
    const auto address_bytes = v2_address_block_bytes(v2_family_);
    if (tail_bytes_ > max_v2_header_bytes_ - v2_fixed_bytes) {
        reject(proxy_protocol_parse_error::v2_header_too_large);
    } else if (tail_bytes_ < address_bytes) {
        reject(proxy_protocol_parse_error::v2_short_address_block);
    } else if (tail_bytes_ == 0) {
        state_ = codec_state::finished;
    } else {
        tail_bytes_ -= static_cast<std::uint16_t>(address_bytes);
        prefix_bytes_ = 0;
        phase_ = address_bytes == 0 ? parse_phase::v2_tail : parse_phase::v2_address;
    }
}

std::size_t proxy_protocol_decoder::consume_v2_address(std::span<const std::byte> input) {
    const auto size = v2_address_block_bytes(v2_family_);
    const auto taken = (std::min)(input.size(), size - prefix_bytes_);
    prefix_bytes_ += static_cast<std::uint8_t>(taken);
    // AF_UNIX and UNSPEC transport have a known TLV boundary but no IP
    // endpoints to publish. Count their address bytes without storing them.
    if (v2_family_ != af_unix && header_.transport_ != proxy_protocol_transport::unspecified) {
        auto block = input.first(taken);
        if (taken != size) {
            if (buffer_.empty()) {
                buffer_.reserve(size);
            }
            buffer_.insert(buffer_.end(), block.begin(), block.end());
            block = buffer_;
        }
        if (prefix_bytes_ == size) {
            const auto family = v2_family_ == af_inet ? ip_address_family::ipv4 : ip_address_family::ipv6;
            const std::size_t address_bytes = family == ip_address_family::ipv4 ? 4 : 16;
            const auto ports = block.subspan(2 * address_bytes, 4);
            header_.source_ = load_v2_endpoint(block.first(address_bytes), ports.first(2), family);
            header_.destination_ = load_v2_endpoint(block.subspan(address_bytes, address_bytes), ports.last(2), family);
            buffer_.clear();
        }
    }
    if (prefix_bytes_ == size) {
        prefix_bytes_ = 0;
        phase_ = parse_phase::v2_tail;
        if (tail_bytes_ == 0) {
            state_ = codec_state::finished;
        }
    }
    return taken;
}

std::size_t proxy_protocol_decoder::consume_v2_tail(std::span<const std::byte> input, std::vector<proxy_protocol_tlv>* tlvs) {
    const auto taken = (std::min)(input.size(), static_cast<std::size_t>(tail_bytes_));
    tail_bytes_ -= static_cast<std::uint16_t>(taken);
    // Spec §2.2: LOCAL and AF_UNSPEC have no known TLV boundary.
    if (v2_family_ == af_unspec) {
        if (tail_bytes_ == 0) {
            state_ = codec_state::finished;
        }
        return taken;
    }
    auto rest = input.first(taken);
    if (tlvs != nullptr) {
        // Collect only the TLV section. Feed the scanner once its backing
        // storage is stable, so even an empty value can borrow it across moves.
        buffer_.insert(buffer_.end(), rest.begin(), rest.end());
        if (tail_bytes_ != 0) {
            return taken;
        }
        rest = buffer_;
    }
    if (tlv_value_left_ != 0) {
        const auto skipped = (std::min)(rest.size(), static_cast<std::size_t>(tlv_value_left_));
        tlv_value_left_ -= static_cast<std::uint16_t>(skipped);
        rest = rest.subspan(skipped);
    }
    while (!rest.empty()) {
        auto header = rest;
        if (prefix_bytes_ == 0 && rest.size() >= tlv_header_.size()) {
            rest = rest.subspan(tlv_header_.size());
        } else {
            // Only framing octets split across reads need joining.
            const auto count = (std::min)(rest.size(), tlv_header_.size() - prefix_bytes_);
            std::ranges::copy(rest.first(count), tlv_header_.begin() + prefix_bytes_);
            prefix_bytes_ += static_cast<std::uint8_t>(count);
            rest = rest.subspan(count);
            if (prefix_bytes_ != tlv_header_.size()) {
                break;
            }
            prefix_bytes_ = 0;
            header = tlv_header_;
        }
        const auto length = load_big_endian_16(header.subspan(1, 2));
        if (length > rest.size()) {
            const auto missing = length - rest.size();
            if (missing > tail_bytes_) {
                reject(proxy_protocol_parse_error::v2_tlv_overrun);
            } else {
                tlv_value_left_ = static_cast<std::uint16_t>(missing);
            }
            return taken;
        }
        if (tlvs != nullptr) {
            tlvs->push_back({.type_ = byte_value(header.front()), .value_ = rest.first(length)});
        }
        rest = rest.subspan(length);
    }
    if (tail_bytes_ == 0) {
        if (prefix_bytes_ != 0) {
            reject(proxy_protocol_parse_error::v2_tlv_overrun);
            return taken;
        }
        if (tlvs != nullptr) {
            header_.tlvs_ = *tlvs;
        }
        state_ = codec_state::finished;
    }
    return taken;
}

}  // namespace detail
}  // namespace ruvia
