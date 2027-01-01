#include "ruvia/websocket_client_handshake.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "fields/http_field_kind.h"
#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "http1/http1_client_request_fields.h"
#include "message/http_connection_fields.h"
#include "message/http_message_access.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/detail/http1_client_output.h"
#include "ruvia/http1_client_request.h"
#include "ruvia/http1_client_response.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_status.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/websocket_protocol.h"
#include "websocket/websocket_negotiation.h"

namespace ruvia {

namespace {
using error_type = websocket_client_handshake_error;
std::optional<websocket_compression> parse_response_extension(std::string_view text, const websocket_client_deflate_offer& deflate) {
    const auto& offer = deflate.compression_;
    if (!offer.enabled_) {
        return {};
    }
    const auto params = parse_permessage_deflate_params(text);
    if (!params.has_value()) {
        return {};
    }
    // A response must give client_max_window_bits a value, and may only send it
    // when the offer included it (RFC 7692 section 7.1.2.2).
    if (params->client_max_window_bits_present_ && (!params->client_max_window_bits_.has_value() || (!deflate.offer_client_max_window_bits_ && !offer.client_max_window_bits_))) {
        return {};
    }
    websocket_compression result_value{
        .enabled_ = true,
        .server_no_context_takeover_ = params->server_no_context_takeover_,
        // Keep the local opt-out even if the server ignores the hint (RFC 7692 §7.2.1).
        .client_no_context_takeover_ = offer.client_no_context_takeover_ || params->client_no_context_takeover_,
        .server_max_window_bits_ = params->server_max_window_bits_,
        .client_max_window_bits_ = params->client_max_window_bits_
    };
    if (offer.server_no_context_takeover_ && !result_value.server_no_context_takeover_) {
        return {};
    }
    if (offer.server_max_window_bits_ && (!result_value.server_max_window_bits_ || *result_value.server_max_window_bits_ > *offer.server_max_window_bits_)) {
        return {};
    }
    // The offer is only a hint on the wire. Keep our local compressor's
    // smaller window even if the peer allows a larger one (RFC 7692 §7.2.1).
    if (offer.client_max_window_bits_ && (!result_value.client_max_window_bits_ || *result_value.client_max_window_bits_ > *offer.client_max_window_bits_)) {
        result_value.client_max_window_bits_ = offer.client_max_window_bits_;
    }

    return result_value;
}
[[nodiscard]] bool subprotocol_offered(std::string_view offered_list, std::string_view selected) noexcept {
    if (selected.empty()) {
        return false;
    }
    return !http_find_header_token(offered_list, [selected](std::string_view token) noexcept {
        return token == selected;
    }).empty();
}

template <typename fields_range>
tl::expected<websocket_client_negotiation_result_view, error_type> validate(const fields_range& fields_value, std::string_view offered_subprotocols, const websocket_client_deflate_offer& offer, bool extended) {
    websocket_client_negotiation_result_view result;
    std::size_t selected = 0;
    bool extensions_present = false;
    for (const auto& field : fields_value) {
        const auto& classification = detail::classify_http_field_name(field.name());
        const auto kind = classification.kind_;
        if (kind == detail::http_field_kind::sec_websocket_protocol) {
            ++selected;
            result.selected_subprotocol_ = http_trim_ows(field.value());
            if (selected > 1 || !subprotocol_offered(offered_subprotocols, result.selected_subprotocol_)) {
                return tl::unexpected(error_type::subprotocol);
            }
        } else if (kind == detail::http_field_kind::sec_websocket_extensions) {
            // RFC 6455 §§9.1, 11.3.2 (erratum 3433): all response lines
            // form one list. Only one permessage-deflate can be selected.
            extensions_present = true;
            const auto status = http_visit_list_members(field.value(), http_field_list_role::recipient, [&result, &offer](std::string_view member) {
                if (result.compression_.enabled_) {
                    return http_field_list_parse_status::rejected;
                }
                const auto negotiation = parse_response_extension(member, offer);
                if (!negotiation) {
                    return http_field_list_parse_status::rejected;
                }
                result.compression_ = *negotiation;
                return http_field_list_parse_status::ok;
            });
            if (status != http_field_list_parse_status::ok) {
                return tl::unexpected(error_type::extensions);
            }
        } else if (extended && classification.forbidden_in_binary_response()) {
            // Connection-specific fields are malformed in HTTP/2 (RFC 9113
            // section 8.2.2). Sec-WebSocket-Accept is superseded by :protocol
            // and therefore not processed (RFC 8441 section 5).
            return tl::unexpected(error_type::forbidden_field);
        }
    }
    if (extensions_present && !result.compression_.enabled_) {
        return tl::unexpected(error_type::extensions);
    }
    return result;
}

inline constexpr std::string_view version_header_name = "sec-websocket-version";
inline constexpr std::string_view version_storage = "sec-websocket-version13";
inline constexpr std::string_view protocol_header_name = "sec-websocket-protocol";
inline constexpr std::string_view extensions_header_name = "sec-websocket-extensions";
inline constexpr std::string_view client_window_bits_suffix = "; client_max_window_bits";

[[nodiscard]] const std::string_view* static_deflate_extension_storage(const websocket_client_deflate_offer& deflate) noexcept {
    const auto& offer = deflate.compression_;
    if (!offer.enabled_ || offer.server_max_window_bits_.has_value() || offer.client_max_window_bits_.has_value()) {
        return nullptr;
    }
    static constexpr std::array<std::string_view, 8> table{
        "sec-websocket-extensionspermessage-deflate",
        "sec-websocket-extensionspermessage-deflate; client_max_window_bits",
        "sec-websocket-extensionspermessage-deflate; client_no_context_takeover",
        "sec-websocket-extensionspermessage-deflate; client_no_context_takeover; "
        "client_max_window_bits",
        "sec-websocket-extensionspermessage-deflate; server_no_context_takeover",
        "sec-websocket-extensionspermessage-deflate; server_no_context_takeover; "
        "client_max_window_bits",
        "sec-websocket-extensionspermessage-deflate; server_no_context_takeover; "
        "client_no_context_takeover",
        "sec-websocket-extensionspermessage-deflate; server_no_context_takeover; "
        "client_no_context_takeover; client_max_window_bits",
    };
    const std::size_t index = (offer.server_no_context_takeover_ ? 4U : 0U) | (offer.client_no_context_takeover_ ? 2U : 0U) | (deflate.offer_client_max_window_bits_ ? 1U : 0U);
    return &table[index];
}

// The validated request-field plan of one client configuration.
struct client_offer_plan final {
    // Bytes of the comma-joined Sec-WebSocket-Protocol value; zero without subprotocols.
    std::size_t subprotocol_bytes_{0};
    // Name-prefixed static storage of a parameterless deflate offer.
    const std::string_view* static_extension_{nullptr};
    // A deflate offer carrying window parameters.
    std::optional<detail::websocket_compression_extension> encoded_extension_;
    // The offer lists client_max_window_bits without a value after encoded_extension_.
    bool client_window_bits_suffix_{false};
};

[[nodiscard]] client_offer_plan make_client_offer_plan(const websocket_client_negotiation_config_view& config) {
    const auto& offer = config.deflate_.compression_;
    auto valid_window = [](std::optional<int> window_bits) {
        return !window_bits || (*window_bits >= 8 && *window_bits <= 15);
    };
    if (!valid_window(offer.server_max_window_bits_) || !valid_window(offer.client_max_window_bits_) || (offer.client_max_window_bits_ && !config.deflate_.offer_client_max_window_bits_)) {
        throw std::invalid_argument("invalid WebSocket client deflate offer");
    }
    validate_websocket_zlib_options(config.deflate_.deflater_);
    client_offer_plan plan;
    websocket_subprotocol_set seen;
    for (const auto protocol_view : config.subprotocols_) {
        if (!seen.append(protocol_view)) {
            throw std::invalid_argument("invalid WebSocket subprotocol");
        }
        if (plan.subprotocol_bytes_ != 0) {
            if (plan.subprotocol_bytes_ > max_http_header_bytes - 2) {
                throw std::invalid_argument("WebSocket subprotocol field too large");
            }
            plan.subprotocol_bytes_ += 2;
        }
        if (protocol_view.size() > max_http_header_bytes - plan.subprotocol_bytes_) {
            throw std::invalid_argument("WebSocket subprotocol field too large");
        }
        plan.subprotocol_bytes_ += protocol_view.size();
    }
    // The generated Sec-WebSocket-* fields alone must fit the field section;
    // the handshake owner budgets the application headers it accepts.
    http_field_section_budget budget;
    auto add = [&budget](std::string_view name, std::size_t value_bytes) {
        if (!budget.add_field(name.size(), value_bytes)) {
            throw std::invalid_argument("WebSocket client fields too large");
        }
    };
    add(version_header_name, 2);
    if (plan.subprotocol_bytes_ != 0) {
        add(protocol_header_name, plan.subprotocol_bytes_);
    }
    if (offer.enabled_) {
        plan.static_extension_ = static_deflate_extension_storage(config.deflate_);
        if (plan.static_extension_ != nullptr) {
            add(extensions_header_name, plan.static_extension_->size() - extensions_header_name.size());
        } else {
            const auto& encoded = plan.encoded_extension_.emplace(offer);
            plan.client_window_bits_suffix_ = config.deflate_.offer_client_max_window_bits_ && !offer.client_max_window_bits_;
            add(extensions_header_name, encoded.view().size() + (plan.client_window_bits_suffix_ ? client_window_bits_suffix.size() : 0));
        }
    }
    return plan;
}

// The static offer (a private, storage-borrowing http_header) is built by the
// constructor; this handles the encoded offers that need owned storage.
[[nodiscard]] http_header make_extension_field(const client_offer_plan& plan) {
    const auto encoded = plan.encoded_extension_->view();
    if (!plan.client_window_bits_suffix_) {
        return http_header(extensions_header_name, encoded);
    }
    std::array<char, 128> offer_buffer;
    std::memcpy(offer_buffer.data(), encoded.data(), encoded.size());
    std::memcpy(offer_buffer.data() + encoded.size(), client_window_bits_suffix.data(), client_window_bits_suffix.size());
    return http_header(extensions_header_name, std::string_view(offer_buffer.data(), encoded.size() + client_window_bits_suffix.size()));
}
}  // namespace
void websocket_client_negotiation::validate_configuration(websocket_client_negotiation_config_view config) {
    (void)make_client_offer_plan(config);
}
websocket_client_negotiation::websocket_client_negotiation(websocket_client_negotiation_config_view config) :
    deflate_(config.deflate_),
    fields_{detail::http_header_access::make_empty(), detail::http_header_access::make_empty(), detail::http_header_access::make_empty()} {
    const auto plan = make_client_offer_plan(config);
    fields_[field_count_++] = detail::http_header_access::make_static(version_storage.data(), version_header_name.size(), 2);
    if (plan.subprotocol_bytes_ != 0) {
        fields_[field_count_] = detail::http_header_access::make_filled(protocol_header_name, plan.subprotocol_bytes_, [protocols = config.subprotocols_](char* start) noexcept {
            auto* output = start;
            for (const auto protocol : protocols) {
                if (output != start) {
                    *output++ = ',';
                    *output++ = ' ';
                }
                std::memcpy(output, protocol.data(), protocol.size());
                output += protocol.size();
            }
        });
        offered_subprotocols_ = fields_[field_count_++].value();
    }
    if (config.deflate_.compression_.enabled_) {
        fields_[field_count_++] = plan.static_extension_ != nullptr ? detail::http_header_access::make_static(plan.static_extension_->data(), extensions_header_name.size(), plan.static_extension_->size() - extensions_header_name.size()) : make_extension_field(plan);
    }
}
tl::expected<websocket_client_negotiation_result_view, error_type> websocket_client_negotiation::validate_fields(std::span<const http_header> fields_value) const {
    return detail::validate_websocket_client_selection(*this, fields_value, false);
}

tl::expected<websocket_client_negotiation_result_view, error_type> websocket_client_negotiation::validate_fields(const http_header_block& fields_value) const {
    return detail::validate_websocket_client_selection(*this, fields_value, false);
}

tl::expected<websocket_client_negotiation_result_view, error_type> validate_extended_connect_websocket_client_response(const websocket_client_negotiation& negotiation, const http_client_response_head& head, http_stream_end end_stream) {
    if (end_stream != http_stream_end::keep_open && end_stream != http_stream_end::end_stream) {
        throw std::invalid_argument("invalid HTTP stream end");
    }
    if (!head.status().is_successful()) {
        return tl::unexpected(error_type::response_status);
    }
    if (http_stream_ends(end_stream)) {
        return tl::unexpected(error_type::stream_closed);
    }
    return detail::validate_websocket_client_selection(negotiation, head.headers(), true);
}

namespace detail {
tl::expected<websocket_client_negotiation_result_view, error_type> validate_websocket_client_selection(const websocket_client_negotiation& negotiation, std::span<const http_header> fields, bool extended) {
    return validate(fields, negotiation.offered_subprotocols_, negotiation.deflate_, extended);
}

tl::expected<websocket_client_negotiation_result_view, error_type> validate_websocket_client_selection(const websocket_client_negotiation& negotiation, const http_header_block& fields, bool extended) {
    return validate(fields, negotiation.offered_subprotocols_, negotiation.deflate_, extended);
}
}  // namespace detail

namespace {
// The one application-header policy of the client handshake: the request
// writer owns every protocol-managed field (Host, framing, Expect and the
// Upgrade/Connection pair) and the handshake generates every Sec-WebSocket-*
// field.
bool is_reserved_handshake_header(std::string_view name, const detail::http_field_classification& field) noexcept {
    return field.managed_by_request_writer() || detail::is_sec_websocket_header(name);
}
}  // namespace

void validate_websocket_client_handshake_headers(argument_list<http_header_view> headers) {
    detail::http1_client_request_field_facts facts(http_request_field_source::generated);
    http1_client_request_prepare_error error{};
    for (const auto& header : headers.span()) {
        const auto& field = detail::classify_http_field_name(header.name());
        if (is_reserved_handshake_header(header.name(), field)) {
            throw std::invalid_argument("invalid or reserved WebSocket handshake header");
        }
        if (!detail::analyze_http1_client_request_field(header, field, facts, error)) {
            throw std::invalid_argument(std::string(http1_client_request_prepare_error_message(error)));
        }
    }
    if (!detail::finish_http1_client_request_fields(facts, headers.span(), error)) {
        throw std::invalid_argument(std::string(http1_client_request_prepare_error_message(error)));
    }
}

http1_client_request_prepare_result prepare_http1_websocket_client_request(const http_origin_view& origin, std::string_view target, std::span<const char, 24> encoded_key, const websocket_client_negotiation& negotiation, borrowed_http_headers headers, std::span<char> head_buffer, http_request_field_source source, http_request_target_policy target_policy) {
    if (!detail::is_valid_websocket_key({encoded_key.data(), encoded_key.size()})) {
        return http1_client_request_prepare_error::invalid_header;
    }
    // Unlike the generic HTTP writer, the handshake owns the entire offer.
    for (const auto& header : headers) {
        if (is_reserved_handshake_header(header.name(), detail::classify_http_field_name(header.name()))) {
            return http1_client_request_prepare_error::invalid_header;
        }
    }
    return detail::encode_http1_websocket_request(origin, target, encoded_key, negotiation, headers, head_buffer, source, target_policy);
}

http1_client_request_prepare_result detail::encode_http1_websocket_request(const http_origin_view& origin, std::string_view target, std::span<const char, 24> encoded_key, const websocket_client_negotiation& negotiation, borrowed_http_headers headers, const http1_client_head_output& output, http_request_field_source source, http_request_target_policy target_policy) {
    // RFC 6455 §§3, 4.1: the resource name includes '?' only for a nonempty
    // query. A proxy preserves the received target instead (RFC 9110 §7.7).
    if (source == http_request_field_source::generated && target.ends_with('?') && target.find('?') == target.size() - 1) {
        target.remove_suffix(1);
    }
    const auto negotiation_fields = negotiation.request_fields();
    detail::http_header_descriptor_storage<http_header_view> staged_headers;
    staged_headers.reserve(headers.size() + 3U + negotiation_fields.size());
    for (const auto& header : headers) {
        staged_headers.append(header);
    }
    staged_headers.append(http_header_view{"Upgrade", "websocket"});
    staged_headers.append(http_header_view{detail::http_connection_field_name, detail::http_connection_upgrade_option});
    staged_headers.append(http_header_view{"Sec-WebSocket-Key", std::string_view(encoded_key.data(), encoded_key.size())});
    for (const auto& field : negotiation_fields) {
        staged_headers.append(http_header_view{field.name(), field.value()});
    }
    return encode_http1_client_request(origin, {.method_ = "GET", .target_ = target, .headers_ = staged_headers.view(), .field_source_ = source}, output, {.request_target_policy_ = target_policy});
}

tl::expected<websocket_client_negotiation_result_view, websocket_client_handshake_error> validate_http1_websocket_client_response(std::span<const char, 24> encoded_key, const websocket_client_negotiation& negotiation, const http1_parsed_client_response_head& response) {
    if (!response.plan().protocol_upgrade() || response.head().status() != http_status::switching_protocols) {
        return tl::unexpected(websocket_client_handshake_error::response_status);
    }
    websocket_accept_key expected{};
    encode_websocket_accept(expected, std::string_view(encoded_key.data(), encoded_key.size()));
    std::size_t accepts = 0;
    bool accept_matches = false;
    detail::http_upgrade_protocol_matcher upgrade_matcher({.name_ = "websocket", .version_ = {}}, detail::http_upgrade_match_mode::single_target);
    detail::http_connection_options connection_options;
    for (const auto& header : response.head().headers()) {
        switch (detail::classify_http_field_name(header.name()).kind_) {
            case detail::http_field_kind::upgrade:
                if (upgrade_matcher.observe(header.value(), http_field_list_role::recipient) != http_field_list_parse_status::ok) {
                    return tl::unexpected(websocket_client_handshake_error::upgrade);
                }
                break;
            case detail::http_field_kind::connection:
                if (connection_options.parse_field(header.value(), detail::http_connection_field_role::response_recipient) != http_field_list_parse_status::ok) {
                    return tl::unexpected(websocket_client_handshake_error::connection);
                }
                break;
            case detail::http_field_kind::other:
                if (http_ascii_equals_ignore_case(header.name(), "Sec-WebSocket-Accept")) {
                    ++accepts;
                    accept_matches = http_trim_ows(header.value()) == std::string_view(expected.data(), expected.size());
                }
                break;
            default:
                break;
        }
    }
    if (accepts != 1 || !accept_matches) {
        return tl::unexpected(websocket_client_handshake_error::accept);
    }
    if (!upgrade_matcher.matched()) {
        return tl::unexpected(websocket_client_handshake_error::upgrade);
    }
    if (!connection_options.contains(detail::http_connection_option::upgrade)) {
        return tl::unexpected(websocket_client_handshake_error::connection);
    }

    return detail::validate_websocket_client_selection(negotiation, response.head().headers(), false);
}
}  // namespace ruvia
