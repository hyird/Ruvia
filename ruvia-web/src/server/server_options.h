#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include "file/static_root_index.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_client_ip.h"
#include "ruvia/http_server.h"
#include "ruvia/ip_address.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_connection.h"
#include "ruvia/server_observation.h"
#include "ruvia/task.h"

namespace ruvia {
class env;
class inbound_buffer_budget;
}  // namespace ruvia

namespace ruvia::detail {

class static_root_publisher;
class worker_codecs;

using access_log_callback_ref = function_ref<void(const access_log_record&) noexcept>;
using connection_failure_callback_ref = function_ref<void(const connection_failure_record&) noexcept>;
using connection_admission_callback_ref = function_ref<bool(const connection_event&) noexcept>;
using connection_open_callback_ref = function_ref<std::shared_ptr<void>(const connection_event&)>;
using connection_close_callback_ref = function_ref<void(const connection_event&, const std::shared_ptr<void>&, const connection_close_info&) noexcept>;
using tls_client_hello_callback_ref = function_ref<void(const tls_client_hello_record&) noexcept>;
#if defined(RUVIA_ENABLE_HTTP2)
using http2_input_callback_ref = function_ref<void(const http2_input_record&) noexcept>;
using http2_frame_callback_ref = function_ref<void(const http2_frame_record&) noexcept>;
using http2_headers_callback_ref = function_ref<void(const http2_headers_record&) noexcept>;
#endif
#if defined(RUVIA_ENABLE_HTTP3)
using http3_frame_callback_ref = function_ref<void(const http3_frame_record&) noexcept>;
using http3_field_callback_ref = function_ref<void(const http3_field_record&) noexcept>;
#endif
using connection_callback_ref = function_ref<task<void>(server_connection&)>;
using request_stream_callback_ref = function_ref<task<void>(request_stream&)>;

struct access_log_sink final {
    access_log_callback_ref callback_;

    void invoke(const access_log_record& record) const noexcept {
        callback_(record);
    }
};

// The one place access-log records are built: from a live request, or from
// fields a pipelined response kept after its request storage was reused.
struct access_log_record_access final {
    using fields_type = access_log_record::fields_type;

    [[nodiscard]] static constexpr access_log_record make(const fields_type& fields) noexcept {
        return access_log_record(fields);
    }

    // Microseconds from `start` to now, clamped at zero.
    [[nodiscard]] static std::uint64_t duration_since(std::chrono::steady_clock::time_point start) noexcept {
        const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
        return micros < 0 ? 0 : static_cast<std::uint64_t>(micros);
    }
};

struct connection_failure_record_access final {
    [[nodiscard]] static connection_failure_record make(ip_address remote_address, std::exception_ptr exception) noexcept {
        return connection_failure_record(remote_address, std::move(exception));
    }
};

// The one place server observation records are built.
struct server_observation_access final {
    using tls_client_hello_fields = tls_client_hello_record::fields_type;

    [[nodiscard]] static tls_client_hello_record tls_client_hello(const tls_client_hello_fields& fields) noexcept {
        return tls_client_hello_record(fields);
    }

#if defined(RUVIA_ENABLE_HTTP2)
    [[nodiscard]] static constexpr http2_input_record http2_input(std::uint64_t connection_id, std::span<const std::byte> bytes) noexcept {
        return http2_input_record(connection_id, bytes);
    }
    [[nodiscard]] static constexpr http2_frame_record http2_frame(std::uint64_t connection_id, const http2_frame_metadata& metadata) noexcept {
        return http2_frame_record(connection_id, metadata);
    }
    [[nodiscard]] static constexpr http2_headers_record http2_headers(std::uint64_t connection_id, const http2_field_metadata& metadata) noexcept {
        return http2_headers_record(connection_id, metadata);
    }
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    [[nodiscard]] static constexpr http3_frame_record http3_frame(std::uint64_t connection_id, const http3_frame_metadata& metadata) noexcept {
        return http3_frame_record(connection_id, metadata);
    }
    [[nodiscard]] static constexpr http3_field_record http3_field(std::uint64_t connection_id, const http3_field_metadata& metadata) noexcept {
        return http3_field_record(connection_id, metadata);
    }
#endif
};

// The connection level's failure outlet. An unset callback still reports: the
// failure goes to the shared last-resort reporter rather than being dropped
// with the connection that produced it.
//
// A connection that ends because the peer reset or closed it, or because this
// server cancelled its I/O (stop, drain, or a timeout that closes the socket),
// is a normal end of connection rather than a failure: browsers close SSE
// tabs with a reset, and drain aborts pending reads. Such endings are neither
// reported nor counted, so the sink stays reserved for real faults. Only an
// inbound_transport_error -- thrown by I/O on the connection's own transport,
// possibly propagated through a handler -- qualifies; any other exception is
// reported whatever error code it carries.
struct connection_failure_sink final {
    connection_failure_callback_ref callback_;
    // Owned by the web_worker_runtime this sink was configured for; null before one
    // claims it. Counting here rather than at each reporting site keeps the
    // count and the callback from drifting apart as new sites are added.
    std::atomic<std::size_t>* counter_{nullptr};

    void invoke(ip_address remote_address, std::exception_ptr exception) const noexcept;
    void invoke(std::string_view remote_address, std::exception_ptr exception) const noexcept;
};

struct worker_failure_sink final {
    using invoke_type = void (*)(void*, const std::exception_ptr&) noexcept;

    void* target_{nullptr};
    invoke_type invoke_{nullptr};

    void notify(const std::exception_ptr& failure) const noexcept {
        if (invoke_ != nullptr) {
            invoke_(target_, failure);
        }
    }
};

// Fully normalized, worker-owned runtime options. Public callers configure application
// with http_server.h values; only the Web runtime constructs this state.
struct http_server_options final {
    // The application's document root: one app-scoped publisher shared by
    // every worker, plus this worker's current generation. Validated
    // configuration carries only the publisher; each worker's
    // static_root_runtime publishes its own generation before serving.
    class document_root_state final {
    public:
        document_root_state() noexcept = default;

        [[nodiscard]] static document_root_state refreshing(static_root_publisher& publisher) noexcept {
            return document_root_state(&publisher);
        }

        [[nodiscard]] static_root_publisher* publisher() const noexcept {
            return publisher_;
        }

        // Points new request bindings at the worker's adopted generation. Only
        // the owning worker calls this; earlier bindings keep their own lease.
        void publish(document_root_generation& generation) noexcept {
            if (publisher_ == nullptr) {
                std::terminate();
            }
            current_ = &generation;
        }

        void bind_standalone(void* target, document_root_binding (*bind)(void*)) noexcept {
            standalone_target_ = target;
            standalone_bind_ = bind;
        }

        [[nodiscard]] document_root_binding binding() const {
            if (standalone_bind_ != nullptr) {
                return standalone_bind_(standalone_target_);
            }
            return current_ == nullptr ? document_root_binding::none() : document_root_binding::configured(*current_);
        }

    private:
        explicit document_root_state(static_root_publisher* publisher) noexcept :
            publisher_(publisher) {}

        static_root_publisher* publisher_{nullptr};
        document_root_generation* current_{nullptr};
        void* standalone_target_{nullptr};
        document_root_binding (*standalone_bind_)(void*){nullptr};
    };

    // The validated host configuration, one copy per worker.
    server_config server_{};
    // Workers sharing each listener: the application's worker count, or the
    // loop count of a standalone host.
    std::size_t worker_count_{1};
    // Bound of each application worker's cross-thread job queue; standalone
    // hosts run on caller-owned loops and never read it.
    std::size_t worker_queue_capacity_{0};
    // Borrowed from the worker runtime, whose shutdown joins every connection;
    // each connection charges its inbound_buffer_account against it.
    inbound_buffer_budget* inbound_budget_{nullptr};
    // Borrowed from the worker runtime, which always sets it and outlives every
    // request and connection. Inline response compression and server WebSocket
    // connections (shared no-context-takeover deflate) borrow it; worker-thread
    // synchronous use only.
    worker_codecs* codecs_{nullptr};
    document_root_state document_root_{};
    // Peers whose forwarding headers may be believed. Empty by default, so an
    // unconfigured server treats every direct peer as the client.
    http_client_ip_extractor trusted_proxies_{};
    access_log_sink access_log_{};
    const env* env_{nullptr};
    worker_failure_sink failure_{};
    connection_failure_sink connection_failure_{};
    // Empty observers keep the connection paths free of observation work.
    tls_client_hello_callback_ref tls_client_hello_{};
#if defined(RUVIA_ENABLE_HTTP2)
    http2_input_callback_ref http2_input_{};
    http2_frame_callback_ref http2_frame_{};
    http2_headers_callback_ref http2_headers_{};
#endif
#if defined(RUVIA_ENABLE_HTTP3)
    http3_frame_callback_ref http3_frame_{};
    http3_field_callback_ref http3_field_{};
#endif
    connection_admission_callback_ref connection_admission_{};
    connection_open_callback_ref connection_open_{};
    connection_close_callback_ref connection_close_{};
    // Serves every connection_service; run() requires it
    // when one exists.
    connection_callback_ref connection_{};
    // Serves every http_dispatch::request_stream listener; run() requires
    // it when one exists.
    request_stream_callback_ref request_stream_{};
    std::optional<rate_limit_config> rate_limit_{};

    // Validates the whole aggregate, including its compression policy, before
    // publishing any of it.
    void set_server(server_config config);
    [[nodiscard]] const compression_config* compression() const noexcept {
        return server_.compression_ ? &*server_.compression_ : nullptr;
    }
    void set_trusted_proxies(const trusted_proxy_config& config);
    void clear_trusted_proxies() noexcept {
        trusted_proxies_ = http_client_ip_extractor();
    }
    // The one mapping from a host's owned callbacks to these borrowed refs;
    // `callbacks` must outlive every worker that uses these options.
    void use_callbacks(const http_server_callbacks& callbacks) noexcept;
};

// One bit per http_server_callbacks member that is set (presence, not targets).
[[nodiscard]] std::uint32_t callbacks_presence(const http_server_callbacks& callbacks) noexcept;

}  // namespace ruvia::detail
