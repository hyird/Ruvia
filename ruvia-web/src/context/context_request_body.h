#pragma once

#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "context/context_transport.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_request.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "transport/inbound_buffer.h"

namespace ruvia::detail {

class context_services;
class decoded_request_body_pipeline;

template <typename reader_type>
[[nodiscard]] task<std::optional<std::span<const std::byte>>> body_reader_read_thunk(void* target, operation_options&& operation) {
    return static_cast<reader_type*>(target)->read(std::move(operation));
}

template <typename reader_type>
[[nodiscard]] body_reader make_body_reader_facade(const worker_ref& worker_value, reader_type& reader_value) noexcept {
    return streaming_access::make_body_reader(worker_value, &reader_value, &body_reader_read_thunk<reader_type>);
}

template <typename reader_type>
class body_reader_binding final {
public:
    template <typename... args_type>
    explicit body_reader_binding(const worker_ref& worker_value, args_type&&... args) :
        reader_(std::forward<args_type>(args)...),
        facade_(make_body_reader_facade(worker_value, reader_)) {}

    body_reader_binding(const body_reader_binding&) = delete;
    body_reader_binding& operator=(const body_reader_binding&) = delete;
    body_reader_binding(body_reader_binding&&) = delete;
    body_reader_binding& operator=(body_reader_binding&&) = delete;

    [[nodiscard]] reader_type& reader() noexcept {
        return reader_;
    }
    [[nodiscard]] body_reader& facade() noexcept {
        return facade_;
    }

private:
    reader_type reader_;
    body_reader facade_;
};

// Pull-based decoded request-body stream owned by context_request_storage.
// Performs zero-copy passthrough for identity bodies and incremental stack
// decoding for Content-Encoding (bounding both codec/scratch allocations via
// inbound_buffer_account and cumulative decoded bytes against max_decoded).
class decoded_request_body_stream final {
public:
    decoded_request_body_stream(const http_request& request, const context_services& services) noexcept;
    ~decoded_request_body_stream();

    decoded_request_body_stream(const decoded_request_body_stream&) = delete;
    decoded_request_body_stream& operator=(const decoded_request_body_stream&) = delete;
    decoded_request_body_stream(decoded_request_body_stream&&) = delete;
    decoded_request_body_stream& operator=(decoded_request_body_stream&&) = delete;

    [[nodiscard]] body_reader& facade() noexcept {
        return facade_;
    }

    // A request_stream callback may consume bytes before selecting a router.
    [[nodiscard]] bool exceeds_limit(std::size_t limit) const noexcept {
        return wire_bytes_consumed_ > limit || total_decoded_bytes_ > limit;
    }

    [[nodiscard]] task<std::optional<std::span<const std::byte>>> read(operation_options operation);
    [[nodiscard]] task<std::string_view> read_all_buffered(operation_options operation);
    [[nodiscard]] task<void> discard(operation_options operation);

private:
    enum class stream_phase : std::uint8_t {
        fresh,
        streaming,
        prefix_delivered,
        buffered,
        discarded,
        failed,
    };

    void release_delivered_prefix() noexcept;
    void ensure_initialized();
    [[nodiscard]] task<std::optional<std::span<const std::byte>>> read_chunk_unlocked(const operation_steps& steps);
    [[nodiscard]] task<std::string_view> read_all_uncompressed_fresh(const operation_steps& steps, std::size_t effective_limit);
    [[nodiscard]] task<std::string_view> read_all_encoded_raw(const operation_steps& steps, std::size_t wire_limit);
    [[nodiscard]] task<std::string_view> decode_all_offloaded(const operation_steps& steps, std::size_t effective_limit, std::string_view raw_encoded_view);
    void commit_decoded_body(std::string decoded_value);
    void clear_staged_buffers() noexcept;
    void note_failure(const operation_steps& steps) noexcept;

    const http_request& request_;
    const context_services& services_;
    body_reader facade_;
    std::unique_ptr<decoded_request_body_pipeline> pipeline_;
    inbound_buffer_reservation decoded_body_reservation_;
    std::string decoded_body_;
    inbound_buffer_reservation raw_encoded_reservation_;
    std::string raw_encoded_;
    std::optional<http_content_coding_field_result> content_coding_;
    std::optional<std::string_view> borrowed_body_;
    std::size_t wire_bytes_consumed_{0};
    std::size_t total_decoded_bytes_{0};
    stream_phase phase_{stream_phase::fresh};
    bool operation_active_{false};
    bool eof_reached_{false};
    bool raw_encoded_eof_{false};
    bool offload_needed_{false};
};

// Web-runtime signal for an otherwise valid request whose complete
// Content-Encoding stack cannot be decoded. The 415 response advertises
// what the failed read accepts: a streaming read decodes nothing.
class unsupported_request_content_coding final : public std::exception {
public:
    enum class read_type : std::uint8_t { decoded,
        streaming };

    explicit unsupported_request_content_coding(read_type read) noexcept :
        read_(read) {}

    [[nodiscard]] const char* what() const noexcept override {
        return "request Content-Encoding is not supported";
    }

    // An Accept-Encoding field value with static storage.
    [[nodiscard]] std::string_view accepted_codings() const noexcept {
        return read_ == read_type::decoded ? http_supported_request_content_codings() : "identity";
    }

private:
    read_type read_;
};

[[nodiscard]] multipart_reader make_request_multipart_reader(const http_request& request, body_reader& body_stream);

}  // namespace ruvia::detail
