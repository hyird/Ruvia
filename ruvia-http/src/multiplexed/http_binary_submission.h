#pragma once

#include <ctime>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

#include <tl/expected.hpp>

#include "fields/http_field_kind.h"
#include "message/http_message_access.h"
#include "message/http_response_framing.h"
#include "multiplexed/http_binary_message.h"
#include "ruvia/detail/http_stream_submission.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response_head_error.h"
#include "ruvia/http_status.h"
#include "websocket/websocket_negotiation.h"

namespace ruvia::detail {

// Only the protocol submission TUs instantiate these operations. The native
// descriptors and the stream table never cross the connection API boundary.
template <typename connection_type>
auto& http_stream_submission<connection_type>::engine() const noexcept {
    return *static_cast<const connection_type&>(*this).impl_;
}

template <typename engine_type>
[[nodiscard]] auto admit_binary_response(engine_type& engine, http_stream_id id, std::optional<http_status_code> status) noexcept -> decltype(engine.response_submission_stream(id)) {
    if (engine.role_ != http_connection_role::server) {
        return tl::unexpected(http_response_head_error::invalid_state);
    }
    auto stream = engine.response_submission_stream(id);
    if (stream) {
        const auto& message = (*stream)->message_;
        if (status ? !message.can_respond(*status) : !message.can_accept_connect()) {
            return tl::unexpected(http_response_head_error::invalid_state);
        }
    }
    return stream;
}

template <typename connection_type>
tl::expected<void, http_response_head_error> http_stream_submission<connection_type>::submit_interim_response_head(http_stream_id stream_id, const http_interim_response_head& response) {
    const auto stream = admit_binary_response(engine(), stream_id, response.status());
    if (!stream) {
        return tl::unexpected(stream.error());
    }
    typename std::remove_reference_t<decltype(engine())>::outbound_fields fields;
    if (!fields.prepare_interim_response(response, engine().outbound_field_limit())) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return engine().submit_interim_fields(**stream, fields.nv());
}

template <typename engine_type, typename stream_type>
[[nodiscard]] tl::expected<void, http_response_head_error> submit_binary_response(engine_type& engine, stream_type& stream, const http_response& response, const http_binary_response_head_plan& plan, std::optional<std::time_t> generated_date) {
    typename engine_type::outbound_fields fields;
    if (!fields.prepare_response(response, plan.fields_, engine.outbound_field_limit(), generated_date)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    if constexpr (requires { engine.data_length_fits(plan.data_length(), fields.nv().size(), stream.response_wire_budget_); }) {
        if (!engine.data_length_fits(plan.data_length(), fields.nv().size(), stream.response_wire_budget_)) {
            return tl::unexpected(http_response_head_error::invalid_message);
        }
    }
    auto submitted = engine.submit_response_fields(stream, fields.nv(), plan.end_stream_);
    if (submitted) {
        stream.message_.send_response_head(plan, response_has_known_header(response, response_header_etag));
        // Scheduling may retire a completed stream immediately.
        engine.schedule_response(stream, parse_http_binary_response_priority(response.headers()));
    }
    return submitted;
}

template <typename connection_type>
tl::expected<http_buffered_response_write_plan, http_response_head_error> http_stream_submission<connection_type>::submit_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date) {
    const auto stream = admit_binary_response(engine(), stream_id, response.status());
    if (!stream) {
        return tl::unexpected(stream.error());
    }
    const auto prepared = plan_http_binary_buffered_response_head((*stream)->message_.request_method(), response);
    if (!prepared) {
        return tl::unexpected(prepared.error());
    }
    if (const auto submitted = submit_binary_response(engine(), **stream, response, prepared->plan_, generated_date); !submitted) {
        return tl::unexpected(submitted.error());
    }
    return prepared->write_plan_;
}

template <typename connection_type>
tl::expected<http_response_stream_commit_plan, http_response_head_error> http_stream_submission<connection_type>::submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent, std::optional<std::time_t> generated_date) {
    const auto stream = admit_binary_response(engine(), stream_id, response.status());
    if (!stream) {
        return tl::unexpected(stream.error());
    }
    const auto prepared = prepare_http_binary_streaming_response_head((*stream)->message_.request_method(), response, trailer_intent);
    if (!prepared) {
        return tl::unexpected(prepared.error());
    }
    if (const auto submitted = submit_binary_response(engine(), **stream, response, prepared->plan_, generated_date); !submitted) {
        return tl::unexpected(submitted.error());
    }
    return prepared->commit_plan_;
}

template <typename engine_type, typename stream_type>
[[nodiscard]] tl::expected<void, http_response_head_error> accept_binary_connect(engine_type& engine, http_stream_id id, stream_type& stream, const typename engine_type::outbound_fields& fields, binary_connect_protocol protocol, const std::optional<http_priority_fields>& priority) {
    // A FIN received before the handshake needs a tunnel-end event after the
    // optimistic DATA. Reserve its slot before irreversible native submission.
    engine.events_.reserve_connect_acceptance(stream.message_);
    auto submitted = engine.submit_response_fields(stream, fields.nv(), http_stream_end::keep_open);
    if (submitted) {
        engine.events_.accept_connect(id, stream.message_, protocol);
        engine.schedule_response(stream, priority);
    }
    return submitted;
}

template <typename connection_type>
tl::expected<void, http_response_head_error> http_stream_submission<connection_type>::submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date) {
    const auto stream = admit_binary_response(engine(), stream_id, std::nullopt);
    if (!stream) {
        return tl::unexpected(stream.error());
    }
    const auto plan = plan_http_binary_connect_response_head(response);
    const auto protocol = (*stream)->message_.connect_response_protocol(response.status(), response.headers());
    typename std::remove_reference_t<decltype(engine())>::outbound_fields fields;
    if (!plan || protocol == binary_connect_protocol::invalid || !fields.prepare_response(response, *plan, engine().outbound_field_limit(), generated_date)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    return accept_binary_connect(engine(), stream_id, **stream, fields, protocol, parse_http_binary_response_priority(response.headers()));
}

template <typename connection_type>
websocket_handshake_validation_result http_stream_submission<connection_type>::validate_websocket_handshake(http_stream_id stream_id, const http_request& request, websocket_handshake_validation_options options) const noexcept {
    const auto* stream = engine().find_outbound_stream(stream_id);
    if (stream == nullptr || !stream->message_.websocket_connect_ready()) {
        return tl::unexpected(websocket_handshake_error::invalid_request);
    }
    return validate_extended_connect_websocket_headers(request, options);
}

template <typename connection_type>
tl::expected<websocket_extended_connect_negotiation, http_response_head_error> http_stream_submission<connection_type>::submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options, std::optional<std::time_t> generated_date) {
    const auto stream = admit_binary_response(engine(), stream_id, std::nullopt);
    if (!stream) {
        return tl::unexpected(stream.error());
    }
    if (!validation || !(*stream)->message_.websocket_connect_ready()) {
        return tl::unexpected(http_response_head_error::invalid_state);
    }
    const binary_websocket_response_preparation preparation(request, options);
    typename std::remove_reference_t<decltype(engine())>::outbound_fields fields;
    if (!fields.prepare_websocket_response(preparation, engine().outbound_field_limit(), generated_date)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    std::string subprotocol(preparation.subprotocol());
    if (const auto submitted = accept_binary_connect(engine(), stream_id, **stream, fields, binary_connect_protocol::websocket, std::nullopt); !submitted) {
        return tl::unexpected(submitted.error());
    }
    return websocket_extended_connect_negotiation(std::move(subprotocol), preparation.compression());
}

template <typename connection_type>
http_request_content_release_status http_stream_submission<connection_type>::release_request_content(http_stream_id stream_id) noexcept {
    auto* stream = engine().find_outbound_stream(stream_id);
    return stream == nullptr ? http_request_content_release_status::closed : stream->message_.release_request_content();
}

template <bool allow_connect, typename engine_type, typename trailers_type>
[[nodiscard]] http_finish_status finish_binary_stream(engine_type& engine, http_stream_id id, const trailers_type& trailers) {
    auto* stream = engine.find_outbound_stream(id);
    if (stream == nullptr) {
        return http_finish_status::closed;
    }
    if constexpr (!allow_connect) {
        if (stream->message_.tunnel_established()) {
            throw std::logic_error("HTTP tunnel stream must be finished with finish_stream");
        }
    }
    if (const auto status = stream->message_.check_finish(!trailers.empty()); status != http_finish_status::accepted) {
        return status;
    }
    if (trailers.empty()) {
        return engine.end_body_stream(*stream);
    }
    typename engine_type::outbound_fields fields;
    if (!fields.prepare_trailers(trailers, engine.outbound_field_limit(), stream->message_.sent_etag())) {
        return http_finish_status::invalid_message;
    }
    return engine.end_body_stream(*stream, fields.nv());
}

template <typename connection_type>
http_finish_status http_stream_submission<connection_type>::finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers) {
    if (engine().role_ != http_connection_role::client) {
        throw std::logic_error("server stream has no request to finish");
    }
    return finish_binary_stream<false>(engine(), stream_id, trailers.span());
}

template <typename connection_type>
http_finish_status http_stream_submission<connection_type>::finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers) {
    if (engine().role_ != http_connection_role::server) {
        throw std::logic_error("client stream has no response to finish");
    }
    return finish_binary_stream<false>(engine(), stream_id, trailers);
}

template <typename connection_type>
http_finish_status http_stream_submission<connection_type>::finish_stream(http_stream_id stream_id) {
    return finish_binary_stream<true>(engine(), stream_id, std::span<const http_header_view>{});
}

}  // namespace ruvia::detail
