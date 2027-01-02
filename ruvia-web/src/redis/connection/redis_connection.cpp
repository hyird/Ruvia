#include "redis/connection/redis_connection.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <hiredis/hiredis.h>
#include <openssl/crypto.h>

#include "redis/command/redis_codec.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_io_buffer.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] bool valid_hello_reply(const redis_value& reply, redis_protocol_version version) {
    bool found = false;
    const auto accept_property = [&](const redis_value& key, const redis_value& value) {
        if (!key.is_string()) {
            return false;
        }
        if (key.string() != "proto") {
            return true;
        }
        if (found || !value.is_integer() || value.integer() != static_cast<int>(version)) {
            return false;
        }
        found = true;
        return true;
    };
    // HELLO itself uses the selected protocol. RESP2 flattens maps into pairs.
    if (version == redis_protocol_version::resp3 && reply.is_map()) {
        for (const auto& entry : reply.map()) {
            if (!accept_property(entry.key_, entry.value_)) {
                return false;
            }
        }
    } else if (version == redis_protocol_version::resp2 && reply.is_array()) {
        const auto items = reply.array();
        if (items.size() % 2 != 0) {
            return false;
        }
        for (std::size_t i = 0; i < items.size(); i += 2) {
            if (!accept_property(items[i], items[i + 1])) {
                return false;
            }
        }
    }
    return found;
}

// Redis has no ALPN identifier, so the TLS handshake offers none.
[[nodiscard]] client_tcp_endpoint redis_endpoint(const redis_config_storage& config) noexcept {
    return {.host_ = config.host_, .port_ = config.port_, .tls_ = config.tls_.enabled() ? &config.tls_ : nullptr, .tcp_ = config.tcp_, .alpn_ = {}};
}

[[noreturn]] void throw_redis_abort(client_abort_reason reason, std::string_view timeout_message) {
    switch (reason) {
        case client_abort_reason::cancelled:
            throw redis_error(backend_error_code::cancelled, "redis operation cancelled");
        case client_abort_reason::closing:
            throw redis_error(backend_error_code::closing, "redis connection is closing");
        case client_abort_reason::timeout:
        case client_abort_reason::none:
            break;
    }
    throw redis_error(backend_error_code::timeout, timeout_message);
}

[[noreturn]] void throw_redis_connect_error(const client_transport_result& result) {
    switch (result.status_) {
        case client_transport_status::aborted:
            throw_redis_abort(result.abort_, "redis connect timed out");
        case client_transport_status::resolve_failed:
            throw redis_error(backend_error_code::connect_failed, "redis resolve failed: " + error_code_text(result.error_));
        case client_transport_status::tls_failed:
            throw redis_error(backend_error_code::connect_failed, "redis TLS handshake failed: " + error_code_text(result.error_));
        case client_transport_status::ok:
        case client_transport_status::eof:
        case client_transport_status::connect_failed:
        case client_transport_status::io_failed:
            break;
    }
    throw redis_error(backend_error_code::connect_failed, "redis connect failed: " + error_code_text(result.error_));
}

[[noreturn]] void throw_redis_io_error(const client_transport_result& result) {
    if (result.status_ == client_transport_status::aborted) {
        throw_redis_abort(result.abort_, "redis command timed out");
    }
    if (result.status_ == client_transport_status::eof) {
        throw redis_error(backend_error_code::io_error, "redis server closed the connection");
    }
    throw redis_error(backend_error_code::io_error, error_code_text(result.error_));
}

}  // namespace

void redis_reader_deleter::operator()(redisReader* reader_value) const noexcept {
    if (reader_value != nullptr) {
        redisReaderFree(reader_value);
    }
}

redis_connection::redis_connection(asio::io_context& io_context, asio::ssl::context& tls_context, const worker_ref& worker_value, const redis_config_storage& config, client_wire_counters& counters) :
    config_(config),
    transport_(io_context, tls_context, worker_value, redis_endpoint(config), counters),
    write_buffer_() {}

redis_connection::~redis_connection() = default;

redis_connection::request_buffer_guard::~request_buffer_guard() noexcept {
    if (content_ == redis_request_content::credential) {
        OPENSSL_cleanse(buffer_.data(), buffer_.size());
    }
    http_clear_string_retaining_small(buffer_, redis_retained_write_buffer_bytes);
}

client_idle_transport_status redis_connection::idle_status() noexcept {
    if (!connected_) {
        return client_idle_transport_status::closed;
    }
    if (reply_in_progress_ || (reader_ != nullptr && reader_->len != reader_->pos)) {
        return client_idle_transport_status::pending_input;
    }
    return transport_.idle_status();
}

bool redis_connection::reusable_idle() noexcept {
    return idle_status() == client_idle_transport_status::reusable;
}

void redis_connection::require_idle() {
    switch (idle_status()) {
        case client_idle_transport_status::reusable:
            return;
        case client_idle_transport_status::closed:
            throw redis_error(backend_error_code::io_error, "redis connection is closed");
        case client_idle_transport_status::pending_input:
            throw redis_error(backend_error_code::protocol_error, "unexpected input between redis commands");
    }
    std::terminate();
}

void redis_connection::close() noexcept {
    transport_.close();
    connected_ = false;
    if (parsing_reply_) {
        // A user container's insertion can synchronously cancel this command.
        // Stop delivering tokens, but hiredis still borrows the reader and builder.
        detach_direct_sink();
        return;
    }
    reset_reader();
}

void redis_connection::reset_reader() noexcept {
    reader_.reset();
    if (reply_builder_.has_value()) {
        reply_builder_->clear();
    }
    reply_bytes_ = 0;
    reply_in_progress_ = false;
}

void redis_connection::abort(client_abort_reason reason) noexcept {
    transport_.abort(reason);
    close();
}

void redis_connection::throw_if_aborted() const {
    const auto reason = transport_.abort_reason();
    if (reason == client_abort_reason::cancelled || reason == client_abort_reason::closing) {
        throw_redis_abort(reason, {});
    }
}

std::array<char, redis_read_buffer_bytes>& redis_connection::ensure_read_buffer() {
    if (!read_buffer_) {
        read_buffer_ = std::make_unique_for_overwrite<std::array<char, redis_read_buffer_bytes>>();
    }
    return *read_buffer_;
}

void redis_connection::ensure_reader() {
    if (!reply_builder_.has_value()) {
        reply_builder_.emplace(config_.max_reply_bytes_, config_.max_array_depth_);
    }
    if (reader_ == nullptr) {
        reader_.reset(reply_builder_->create_reader());
        reply_bytes_ = 0;
        reply_in_progress_ = false;
    }
}

void redis_connection::finish_transport_write(const client_transport_result& written) const {
    throw_if_aborted();
    if (!written.ok()) {
        throw_redis_io_error(written);
    }
}

task<void> redis_connection::write_request(const operation_deadline& timeout) {
    // Closing the socket does not end an in-flight write's borrow. Retire the
    // buffer only after the transport task completes, including on exception.
    const request_buffer_guard release(write_buffer_, redis_request_content::ordinary);
    const auto written = co_await start_transport_write(timeout);
    finish_transport_write(written);
}

bool redis_connection::step_buffered_reply(redis_direct_sink* sink, std::optional<redis_value>* value_out, std::exception_ptr* sink_failure) {
    if (!connected_) {
        throw redis_error(backend_error_code::io_error, "redis connection is closed");
    }
    ensure_reader();
    if (!reply_in_progress_) {
        if (sink_failure != nullptr) {
            reply_builder_->begin_direct(sink);
        } else {
            reply_builder_->begin();
        }
        reply_bytes_ = 0;
        reply_in_progress_ = true;
    }
    const auto unread_before = reader_->len - reader_->pos;
    void* raw_reply = nullptr;
    parsing_reply_ = true;
    const auto status = redisReaderGetReply(reader_.get(), &raw_reply);
    parsing_reply_ = false;
    if (!connected_) {
        reset_reader();
        throw_if_aborted();
        throw redis_error(backend_error_code::io_error, "redis connection is closed");
    }
    if (status != REDIS_OK) {
        reply_in_progress_ = false;
        reply_builder_->throw_if_rejected();
        if (reader_->err == REDIS_ERR_OOM) {
            throw std::bad_alloc();
        }
        throw redis_error(backend_error_code::protocol_error, hiredis_reader_error(*reader_));
    }
    const bool finished = raw_reply != nullptr;
    if (finished && value_out != nullptr) {
        value_out->emplace(redis_reply_builder::take(raw_reply));
    }
    const auto unread_after = reader_->len - reader_->pos;
    const auto consumed = unread_before - unread_after;
    // One socket read can contain multiple replies. Only the bytes parsed for
    // this reply count against its limit; if incomplete, any unread bytes
    // still belong to it and must also stay within the limit.
    if (config_.max_reply_bytes_.has_value()) {
        const auto limit = *config_.max_reply_bytes_;
        if (consumed > limit || reply_bytes_ > limit - consumed || (!finished && unread_after >= limit - (reply_bytes_ + consumed))) {
            reply_in_progress_ = false;
            throw redis_error(backend_error_code::protocol_error, "redis reply exceeds configured limit");
        }
    }
    reply_bytes_ += consumed;
    if (finished) {
        // hiredis normally frees an oversized empty buffer only on the
        // next feed. Release it now, without touching pipelined bytes or
        // changing the successful reply if the shrink allocation fails.
        if (reader_->len == reader_->pos && reader_->maxbuf != 0 && sdsalloc(reader_->buf) > reader_->maxbuf) {
            sdsclear(reader_->buf);
            reader_->len = reader_->pos = 0;
            if (auto* compacted = sdsRemoveFreeSpace(reader_->buf)) {
                reader_->buf = compacted;
            }
        }
        reply_bytes_ = 0;
        reply_in_progress_ = false;
        if (sink_failure != nullptr) {
            *sink_failure = reply_builder_->take_direct_failure();
        }
    }
    return finished;
}

std::optional<redis_value> redis_connection::try_read_buffered_reply() {
    std::optional<redis_value> reply;
    (void)step_buffered_reply(nullptr, &reply, nullptr);
    return reply;
}

bool redis_connection::try_read_buffered_reply_direct(redis_direct_sink* sink, std::exception_ptr& sink_failure) {
    return step_buffered_reply(sink, nullptr, &sink_failure);
}

task<void> redis_connection::finish_reply(const operation_deadline& timeout, std::chrono::steady_clock::time_point* input_time, std::optional<redis_value>* value_out, std::exception_ptr* sink_failure) {
    auto& read_buffer = ensure_read_buffer();
    do {
        auto read_capacity = read_buffer.size();
        if (config_.max_reply_bytes_.has_value()) {
            const auto unread = reader_->len - reader_->pos;
            read_capacity = (std::min)(read_capacity, *config_.max_reply_bytes_ - reply_bytes_ - unread);
        }
        const auto received = co_await transport_.read_some(std::span<char>(read_buffer.data(), read_capacity), timeout);
        // A cancellation or shutdown closed the connection and released its
        // reader; report it before touching the reader again. A close without
        // an owner reason (a failed concurrent write) can still deliver a read
        // that had already completed, so the reader itself is checked too.
        throw_if_aborted();
        if (reader_ == nullptr) {
            throw redis_error(backend_error_code::io_error, "redis connection is closed");
        }
        if (!received.ok()) {
            throw_redis_io_error(received);
        }
        if (input_time != nullptr) {
            *input_time = std::chrono::steady_clock::now();
        }
        if (redisReaderFeed(reader_.get(), read_buffer.data(), received.bytes_) != REDIS_OK) {
            if (reader_->err == REDIS_ERR_OOM) {
                throw std::bad_alloc();
            }
            throw redis_error(backend_error_code::protocol_error, hiredis_reader_error(*reader_));
        }
    } while (!step_buffered_reply(nullptr, value_out, sink_failure));
}

task<redis_value> redis_connection::read_reply(const operation_deadline& timeout, std::chrono::steady_clock::time_point* input_time) {
    std::optional<redis_value> reply;
    if (reply_in_progress_ || !step_buffered_reply(nullptr, &reply, nullptr)) {
        co_await finish_reply(timeout, input_time, &reply, nullptr);
    }
    co_return std::move(*reply);
}

task<void> redis_connection::finish_direct_reply(const operation_deadline& timeout, std::exception_ptr& sink_failure) {
    return finish_reply(timeout, nullptr, nullptr, &sink_failure);
}

task<void> redis_connection::connect(const operation_deadline* operation_timeout_value, std::optional<timeout_duration> command_timeout) {
    if (connected_) {
        // A peer that closed the idle connection or sent unsolicited bytes
        // would desynchronize the next reply; reconnect instead.
        if (reusable_idle()) {
            co_return;
        }
        close();
    }
    const auto deadline_value = operation_timeout_value != nullptr ? operation_timeout_value->constrained_by(config_.connect_timeout_) : operation_deadline(config_.connect_timeout_);
    try {
        // An expired deadline of the retired connection must not abort this one.
        transport_.reset_abort();
        const auto connected = co_await transport_.connect(deadline_value);
        throw_if_aborted();
        if (!connected.ok()) {
            throw_redis_connect_error(connected);
        }
        connected_ = true;
        (void)ensure_read_buffer();
        ensure_reader();
        const auto control_deadline = deadline_value.constrained_by(command_timeout);
        // An ACL user must authenticate by name even without a password (a
        // nopass user accepts any); skipping AUTH would connect as "default".
        if (!config_.username_.empty() || !config_.password_.empty()) {
            const std::string_view password(config_.password_);
            const std::array<std::string_view, 3> user_args{"AUTH", std::string_view(config_.username_), password};
            const std::array<std::string_view, 2> password_args{"AUTH", password};
            const auto auth_args = config_.username_.empty() ? std::span<const std::string_view>(password_args) : std::span<const std::string_view>(user_args);
            co_await exchange_control_command(auth_args, control_deadline, redis_request_content::credential);
        }
        if (config_.protocol_version_.has_value()) {
            const std::array<std::string_view, 2> args{"HELLO", *config_.protocol_version_ == redis_protocol_version::resp3 ? "3" : "2"};
            co_await exchange_control_command(args, control_deadline, redis_request_content::ordinary, config_.protocol_version_);
        }
        if (config_.database_ != 0) {
            std::array<char, max_decimal_size> database_digits;
            const std::array<std::string_view, 2> args{"SELECT", format_decimal(database_digits, config_.database_)};
            co_await exchange_control_command(args, control_deadline, redis_request_content::ordinary);
        }
    } catch (const redis_error& error) {
        close();
        if (error.code() == backend_error_code::io_error) {
            throw redis_error(backend_error_code::connect_failed, error.what());
        }
        throw;
    } catch (...) {
        close();
        throw;
    }
}

task<void> redis_connection::exchange_control_command(std::span<const std::string_view> args, operation_deadline deadline, redis_request_content content, std::optional<redis_protocol_version> hello) {
    {
        const request_buffer_guard release(write_buffer_, content);
        write_buffer_.clear();
        append_resp_command(write_buffer_, args);
        const auto written = co_await start_transport_write(deadline);
        finish_transport_write(written);
    }
    auto reply = co_await read_reply(deadline);
    if (reply.is_error()) {
        throw redis_error(backend_error_code::connect_failed, "Redis connection setup command was rejected");
    }
    if (hello) {
        if (!valid_hello_reply(reply, *hello)) {
            throw redis_error(backend_error_code::protocol_error, "unexpected Redis HELLO reply");
        }
    } else {
        decode_redis_ok(std::move(reply));
    }
    require_idle();
}

}  // namespace ruvia::detail
