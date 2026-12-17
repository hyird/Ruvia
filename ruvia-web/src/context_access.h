#pragma once

#include <array>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "context_services.h"
#include "inbound_buffer_ops.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/http_codec_memory.h"
#include "ruvia/http_content_codec.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/operation_abort.h"
#include "ruvia/server_observation.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "static_root_index.h"

namespace ruvia::detail {

struct request_name_value_list_access final {
    [[nodiscard]] static request_name_value_list make(std::vector<http_header_view> fields = {}) noexcept {
        return request_name_value_list(std::move(fields));
    }
    [[nodiscard]] static request_name_value_list borrow_headers(std::span<const http_header_view> headers) noexcept {
        return request_name_value_list(headers);
    }

    static void reserve(request_name_value_list& list, std::size_t count) {
        list.reserve(count);
    }

    static void push_back(request_name_value_list& list, http_header_view value) {
        list.push_back(value);
    }
};

class decoded_request_body_pipeline;

// Intrusive pre-commit hook node stored on the registering middleware frame.
// Zero heap allocations; unlinks itself on scope exit.
struct context_before_commit_hook final {
    using try_sync_type = bool (*)(void* target, context& context_value);
    using commit_async_type = task<void> (*)(void* target, context& context_value);

    void* target_{nullptr};
    try_sync_type try_sync_{nullptr};
    commit_async_type commit_async_{nullptr};
    context_before_commit_hook* prev_{nullptr};
    context_before_commit_hook* next_{nullptr};
};

// A policy may outlive the middleware invocation. Keep its immutable snapshot
// until another layer or an application edit needs request-local storage.
class response_header_policy final {
public:
    void overlay(std::shared_ptr<const http_response> snapshot);
    [[nodiscard]] http_response& edit();
    // Stage before external work. Publication cannot allocate, and until
    // commit the snapshot (if present) remains authoritative even on failure.
    [[nodiscard]] http_response_headers stage(std::size_t additional_headers);
    void commit(http_response_headers&& staged) noexcept;

    void apply_to(http_response& response, http_response_header_transfer mode) const {
        const auto* source = snapshot_ ? snapshot_.get() : local_.get();
        if (source && !source->headers().empty()) {
            response.transfer_headers_from(*source, mode);
        }
    }

private:
    [[nodiscard]] http_response& ensure_local();
    std::shared_ptr<const http_response> snapshot_;
    std::unique_ptr<http_response> local_;
};

// The staged stream head and the selected response have disjoint ownership.
// Builders never read context state; selecting or replacing a response never
// merges metadata.
class context_response_state final {
public:
    context_response_state() noexcept = default;
    context_response_state(const context_response_state&) = delete;
    context_response_state& operator=(const context_response_state&) = delete;

    [[nodiscard]] http_response take_stream_head() noexcept {
        auto head = std::move(stream_head_);
        return head ? std::move(*head) : http_response{};
    }
    [[nodiscard]] http_response& stream_head() {
        if (!stream_head_) {
            stream_head_ = std::make_unique<http_response>();
        }
        return *stream_head_;
    }
    void set_stream_is_sse(bool value) noexcept {
        stream_is_sse_ = value;
    }
    [[nodiscard]] bool stream_is_sse() const noexcept {
        return stream_is_sse_;
    }
    [[nodiscard]] http_response* final() noexcept {
        return final_ ? &*final_ : nullptr;
    }
    [[nodiscard]] const http_response* final() const noexcept {
        return final_ ? &*final_ : nullptr;
    }
    [[nodiscard]] response_header_policy& policy() noexcept {
        return policy_;
    }
    [[nodiscard]] response_header_policy& defaults() noexcept {
        return defaults_;
    }
    void policy_status(http_status_code status) {
        policy_status_ = status;
    }
    [[nodiscard]] std::optional<http_status_code> policy_status() const noexcept {
        return policy_status_;
    }
    void omit_strict_transport_security() noexcept {
        omit_strict_transport_security_ = true;
    }
    void apply_policy(http_response& response) const {
        defaults_.apply_to(response, http_response_header_transfer::merge);
        policy_.apply_to(response, http_response_header_transfer::apply);
        // RFC 6797 §7.2: a non-secure response must not carry STS, even
        // if the application supplied the field itself.
        if (omit_strict_transport_security_) {
            response.remove_header("Strict-Transport-Security");
        }
        if (policy_status_) {
            response.status(*policy_status_);
        }
    }

    void defer_buffered_policy(bool defer) noexcept {
        defer_buffered_policy_ = defer;
    }

    void apply_buffered_policy(http_response& response) const {
        if (!defer_buffered_policy_) {
            apply_policy(response);
        }
    }

    void finalize(http_response&& response) noexcept {
        final_.emplace(std::move(response));
    }

    [[nodiscard]] http_response&& take_final() & {
        assert(final_);
        apply_buffered_policy(*final_);
        return std::move(*final_);
    }
    http_response&& take_final() && = delete;

    void register_before_commit(context_before_commit_hook& hook) noexcept {
        hook.prev_ = before_commit_tail_;
        hook.next_ = nullptr;
        if (before_commit_tail_ != nullptr) {
            before_commit_tail_->next_ = &hook;
        } else {
            before_commit_head_ = &hook;
        }
        before_commit_tail_ = &hook;
    }

    void unregister_before_commit(context_before_commit_hook& hook) noexcept {
        if (hook.prev_ != nullptr) {
            hook.prev_->next_ = hook.next_;
        } else if (before_commit_head_ == &hook) {
            before_commit_head_ = hook.next_;
        }
        if (hook.next_ != nullptr) {
            hook.next_->prev_ = hook.prev_;
        } else if (before_commit_tail_ == &hook) {
            before_commit_tail_ = hook.prev_;
        }
        hook.prev_ = nullptr;
        hook.next_ = nullptr;
    }

    [[nodiscard]] bool try_before_commit_sync(context& context_value) {
        for (auto* hook = before_commit_head_; hook != nullptr; hook = hook->next_) {
            if (hook->try_sync_ == nullptr || !hook->try_sync_(hook->target_, context_value)) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] task<void> run_before_commit(context& context_value) {
        for (auto* hook = before_commit_head_; hook != nullptr;) {
            auto* const next = hook->next_;
            if (hook->try_sync_ == nullptr || !hook->try_sync_(hook->target_, context_value)) {
                if (hook->commit_async_ != nullptr) {
                    co_await hook->commit_async_(hook->target_, context_value);
                }
            }
            hook = next;
        }
    }

private:
    std::unique_ptr<http_response> stream_head_;
    response_header_policy policy_;
    response_header_policy defaults_;
    std::optional<http_response> final_;
    std::optional<http_status_code> policy_status_;
    bool defer_buffered_policy_{false};
    bool omit_strict_transport_security_{false};
    bool stream_is_sse_{false};
    context_before_commit_hook* before_commit_head_{nullptr};
    context_before_commit_hook* before_commit_tail_{nullptr};
};

// Address-stable RAII registration for a before_commit hook on a context.
class before_commit_registration final {
public:
    before_commit_registration(context_response_state& state, void* target, context_before_commit_hook::try_sync_type try_sync, context_before_commit_hook::commit_async_type commit_async) noexcept :
        state_(state),
        hook_{.target_ = target, .try_sync_ = try_sync, .commit_async_ = commit_async} {
        state_.register_before_commit(hook_);
    }

    before_commit_registration(const before_commit_registration&) = delete;
    before_commit_registration& operator=(const before_commit_registration&) = delete;
    before_commit_registration(before_commit_registration&&) = delete;
    before_commit_registration& operator=(before_commit_registration&&) = delete;

    ~before_commit_registration() {
        state_.unregister_before_commit(hook_);
    }

private:
    context_response_state& state_;
    context_before_commit_hook hook_;
};

// A fresh response carrying `options`: status, header lines (the first line of
// a name replaces, later ones append), cookies (signed when secret_ is set)
// and priority. Throws for invalid input before anything else is touched.
[[nodiscard]] http_response make_response(const response_options& options, std::optional<http_content_type> default_type = std::nullopt);

[[nodiscard]] inline bool is_default_response_options(const response_options& options) noexcept {
    return !options.status_ && options.headers_.empty() && options.cookies_.empty() && !options.priority_;
}

[[nodiscard]] inline bool response_options_carry_header(const response_options& options, std::string_view name) noexcept {
    for (const auto& field : options.headers_) {
        if (http_ascii_equals_ignore_case(field.name(), name)) {
            return true;
        }
    }
    return false;
}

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
    explicit decoded_request_body_stream(context_request_storage& storage) noexcept;
    ~decoded_request_body_stream();

    decoded_request_body_stream(const decoded_request_body_stream&) = delete;
    decoded_request_body_stream& operator=(const decoded_request_body_stream&) = delete;
    decoded_request_body_stream(decoded_request_body_stream&&) = delete;
    decoded_request_body_stream& operator=(decoded_request_body_stream&&) = delete;

    void bind_request(const http_request& request) noexcept {
        request_ = &request;
    }

    [[nodiscard]] body_reader& facade() noexcept {
        return facade_;
    }

    [[nodiscard]] task<std::optional<std::span<const std::byte>>> read(operation_options operation);
    [[nodiscard]] task<std::string_view> read_all_buffered(operation_options operation);
    [[nodiscard]] task<void> discard(operation_options operation);

private:
    enum class stream_phase : std::uint8_t {
        fresh,
        streaming,
        buffered,
        discarded,
        failed,
    };

    void ensure_initialized();
    [[nodiscard]] task<std::optional<std::span<const std::byte>>> read_chunk_unlocked(const operation_steps& steps);
    [[nodiscard]] task<std::string_view> read_all_uncompressed_fresh(const operation_steps& steps, std::size_t effective_limit);
    [[nodiscard]] task<std::string_view> read_all_encoded_raw(const operation_steps& steps, std::size_t wire_limit);
    [[nodiscard]] task<std::string_view> decode_all_offloaded(const operation_steps& steps, std::size_t effective_limit, std::string_view raw_encoded_view);
    void commit_decoded_body(std::string decoded_value);
    void clear_staged_buffers() noexcept;
    void note_failure(const operation_steps& steps) noexcept;

    context_request_storage& storage_;
    const http_request* request_{nullptr};
    body_reader facade_;
    std::unique_ptr<decoded_request_body_pipeline> pipeline_;
    std::string raw_encoded_;
    inbound_buffer_reservation raw_encoded_reservation_;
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

// Decoded views stay valid through the request, including when a scalar
// lookup is followed by enumeration. Never move the inline bytes.
class request_query_cache final {
public:
    request_query_cache() = default;
    request_query_cache(const request_query_cache&) = delete;
    request_query_cache& operator=(const request_query_cache&) = delete;

    [[nodiscard]] const request_name_value_list* materialized() const& noexcept RUVIA_LIFETIMEBOUND {
        const auto* expanded = std::get_if<expanded_fields>(&fields_);
        return expanded ? &expanded->list_ : nullptr;
    }
    const request_name_value_list* materialized() const&& = delete;
    // nullopt needs a lookup; an empty indexed range is a known miss.
    [[nodiscard]] std::optional<std::span<const std::string_view>> cached_values(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::span<const std::string_view>> cached_values(std::string_view) const&& = delete;
    [[nodiscard]] std::string_view decode_value(std::string_view raw_query, std::size_t index, std::string_view value, std::size_t bytes) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const request_name_value_list& fields(std::string_view raw_query) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::string_view> values(std::string_view raw_query, std::string_view name) & RUVIA_LIFETIMEBOUND;

private:
    // A scalar and either group can overlap. Count only newly decoded bytes.
    struct sparse_fields final {
        std::size_t decoded_index_{std::string_view::npos};
        std::string_view decoded_value_;
        std::string_view first_name_;
        std::size_t inline_used_{0};
        std::size_t group_bytes_{0};
    };
    struct expanded_fields final {
        std::unique_ptr<char[]> bytes_;
        request_name_value_list list_;
    };

    using value_pair = std::array<std::string_view, 2>;
    struct value_group final {
        std::size_t first_field_{std::string_view::npos};
        std::unique_ptr<char[]> bytes_;
        std::variant<std::monostate, std::string_view, value_pair, std::vector<std::string_view>> items_;

        [[nodiscard]] std::span<const std::string_view> view() const& noexcept RUVIA_LIFETIMEBOUND;
        std::span<const std::string_view> view() const&& = delete;
    };

    struct single_field final {
        std::size_t index_;
        std::string_view value_;
    };
    struct value_index final {
        std::unique_ptr<std::size_t[]> order_;
        std::unique_ptr<std::string_view[]> values_;
    };
    // The second wire name is needed only before enumeration. Reuse its
    // slot for the remaining selection without growing every request.
    struct additional_groups final {
        value_group second_;
        std::variant<std::string_view, single_field, value_index> remaining_;
    };

    std::array<char, 16> inline_bytes_;
    std::unique_ptr<char[]> scalar_bytes_;
    std::variant<sparse_fields, expanded_fields> fields_{sparse_fields{}};
    value_group first_;
    std::unique_ptr<additional_groups> more_;

    [[nodiscard]] char* reserve_decoded(std::size_t size, std::unique_ptr<char[]>& spill);
    [[nodiscard]] std::span<const std::string_view> collect_group(std::string_view raw_query, std::string_view name) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const value_index& index_remaining_values(std::span<const http_header_view> fields, std::size_t remaining) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::string_view> indexed_values(const value_index& index, std::span<const http_header_view> fields, std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::span<const std::string_view> indexed_values(const value_index&, std::span<const http_header_view>, std::string_view) const&& = delete;
};

enum class route_param_status : std::uint8_t { unread,
    invalid };

// Owns every request-local context value that is not a borrowed pointer: lazy
// caches, response state, typed bindings, and incremental decoded request body.
// Synchronous construction borrows the input view, then retains one services
// value here before returning; no reference to the input survives.
class context_request_storage final {
public:
    explicit context_request_storage(const context_services& service_view) noexcept :
        services_(service_view),
        state_(request_bindings_),
        body_stream_(*this),
        decoded_body_reservation_(services_.inbound_buffers()) {}

    context_request_storage(const context_request_storage&) = delete;
    context_request_storage& operator=(const context_request_storage&) = delete;

    context_services services_;
    context_response_state response_state_;
    request_bindings request_bindings_;
    request_state state_;
    decoded_request_body_stream body_stream_;

    std::string decoded_body_;
    inbound_buffer_reservation decoded_body_reservation_;
    std::optional<request_name_value_list> headers_;
    std::optional<request_query_cache> query_;
    std::optional<request_name_value_list> cookies_;
    std::string decoded_route_params_;
    // A scalar cache stores the sole decoded index, or the end index for
    // literal captures. A list borrows the same bytes and the original path.
    std::variant<route_param_status, std::size_t, request_name_value_list> route_params_;
    upgraded_context* active_websocket_context_{nullptr};
    upgraded_context* active_tunnel_context_{nullptr};
};

class context_websocket_binding;
class context_tunnel_binding;

struct context_access final {
    // An interrupted output operation cannot withdraw what it wrote, so it
    // resets the request: the HTTP/2 or HTTP/3 stream, or the HTTP/1 connection.
    static void reset_interrupted_request(void* raw_context) noexcept {
        auto& request_services = static_cast<context*>(raw_context)->runtime_services();
        try {
            request_services.reset_request({});
        } catch (...) {
            request_services.abort_connection();
        }
    }

    // A request-stream router borrows the already-bound transport context.
    // Restore every borrowed route view before its resolution frame retires;
    // retain the output state, since a stream may have committed in that scope.
    class route_binding final {
    public:
        route_binding(context& value, std::string_view path, std::span<const std::string_view> names, std::span<const std::string_view> values, std::uintptr_t scope) noexcept :
            context_(value),
            routing_overlay_(value.runtime_services().save_routing_overlay()),
            path_(value.route_path_),
            names_(value.param_names_),
            values_(value.param_values_),
            count_(value.param_count_),
            scope_(value.route_rate_limit_scope_) {
            value.route_path_ = path;
            value.param_names_ = names.data();
            value.param_values_ = values.data();
            value.param_count_ = values.size();
            value.route_rate_limit_scope_ = scope;
            // A buffered response selected here still belongs to the listener
            // callback; its policy stays editable until the callback returns.
            value.response_state().defer_buffered_policy(true);
        }
        route_binding(const route_binding&) = delete;
        route_binding& operator=(const route_binding&) = delete;
        ~route_binding() {
            context_.response_state().defer_buffered_policy(false);
            context_.runtime_services().restore_routing_overlay(routing_overlay_);
            context_.route_path_ = path_;
            context_.param_names_ = names_;
            context_.param_values_ = values_;
            context_.param_count_ = count_;
            context_.route_rate_limit_scope_ = scope_;
        }

    private:
        context& context_;
        context_routing_overlay routing_overlay_;
        std::string_view path_;
        const std::string_view* names_;
        const std::string_view* values_;
        std::size_t count_;
        std::uintptr_t scope_;
    };

    [[nodiscard]] static context make_borrowed(const http_request& request, context_request_storage& borrowed_storage) {
        return context(request, {}, nullptr, nullptr, 0, 0, borrowed_storage);
    }

    [[nodiscard]] static context make_borrowed(const http_request& request, std::string_view route_path, const std::string_view* param_names, const std::string_view* param_values, std::size_t param_count, std::uintptr_t route_rate_limit_scope, context_request_storage& borrowed_storage) {
        return context(request, route_path, param_names, param_values, param_count, route_rate_limit_scope, borrowed_storage);
    }

    [[nodiscard]] static upgraded_context make_upgraded_context(context& context_value) noexcept {
        return upgraded_context(context_value);
    }

    [[nodiscard]] static ::ruvia::capability_scope& capability_scope(context& context_value) noexcept {
        return context_value.operation_scope_;
    }

    [[nodiscard]] static websocket* active_websocket(context& context_value) noexcept {
        const auto* output = context_value.response_output().get_websocket();
        return output == nullptr ? nullptr : &output->get_websocket();
    }

    [[nodiscard]] static http_tunnel* active_tunnel(context& context_value) noexcept {
        const auto* output = context_value.response_output().tunnel();
        return output == nullptr ? nullptr : &output->tunnel();
    }

    [[nodiscard]] static upgraded_context* bind_websocket_context(context& context_value, upgraded_context* next_context) noexcept {
        return std::exchange(context_value.request_storage().active_websocket_context_, next_context);
    }

    [[nodiscard]] static upgraded_context* bind_tunnel_context(context& context_value, upgraded_context* next_context) noexcept {
        return std::exchange(context_value.request_storage().active_tunnel_context_, next_context);
    }

    [[nodiscard]] static upgraded_context& require_websocket_context(context& context_value) {
        auto* active = context_value.request_storage().active_websocket_context_;
        if (active == nullptr) {
            throw std::logic_error("route is not an established websocket session");
        }
        return *active;
    }

    [[nodiscard]] static upgraded_context& require_tunnel_context(context& context_value) {
        auto* active = context_value.request_storage().active_tunnel_context_;
        if (active == nullptr) {
            throw std::logic_error("route is not an established tunnel session");
        }
        return *active;
    }

    [[nodiscard]] static task<http_response> make_error_response(context& context_value, http_error_view info);
    [[nodiscard]] static task<void> respond_error(context& context_value, http_error_view info, response_options extra = {});
    [[nodiscard]] static task<bool> respond_error_outcome(context& context_value, http_error_view info);

    // request_exchange::file() and static_file() once the host's request
    // scope is chosen; the options are owned before the task is returned.
    [[nodiscard]] static task<http_response> file(context& context_value, file_response_options options, response_options head);
    [[nodiscard]] static task<http_response> static_file(context& context_value, const static_root_snapshot& root, static_file_response_options options, response_options head);

    // `base_entry` belongs to `root`. Select synchronously, pinning its
    // snapshot and owning the override before returning a file-backed task.
    [[nodiscard]] static task<http_response> static_file_resolved(context& context_value, const static_root_snapshot& root, const static_root_entry& base_entry, std::string_view content_type_value, static_file_selection_mode mode, http_response head);

    [[nodiscard]] static http_response make_static_json_response(static_text json_body, const response_options& options) {
        auto response = make_response(options, http_content_type::application_json);
        response.static_body(json_body);
        return response;
    }

    [[nodiscard]] static http_interim_response_output* interim_output(context& context_value) noexcept {
        return context_value.runtime_services().interim_output();
    }

    [[nodiscard]] static const http_request& request(const context& context_value) noexcept {
        return context_value.request_;
    }

    [[nodiscard]] static decoded_request_body_stream& request_body_stream(const context& context_value) noexcept {
        return context_value.request_storage().body_stream_;
    }

    [[nodiscard]] static context_services& services(context& context_value) noexcept {
        return context_value.runtime_services();
    }

    [[nodiscard]] static const context_services& services(const context& context_value) noexcept {
        return context_value.runtime_services();
    }

    [[nodiscard]] static http_response& editor_target(context_response_editor& editor) {
        return editor.target();
    }

    [[nodiscard]] static std::optional<http_status_code> editor_effective_status(const context_response_editor& editor) noexcept {
        const auto& state = editor.owner_->response_state();
        if (state.policy_status().has_value()) {
            return state.policy_status();
        }
        if (const auto* selected = state.final()) {
            return selected->status();
        }
        return std::nullopt;
    }

    [[nodiscard]] static context_response_state& response_state(context& context_value) noexcept {
        return context_value.response_state();
    }

    [[nodiscard]] static bool try_before_commit_sync(context& context_value) {
        return context_value.response_state().try_before_commit_sync(context_value);
    }

    [[nodiscard]] static task<void> run_before_commit(context& context_value) {
        return context_value.response_state().run_before_commit(context_value);
    }

    [[nodiscard]] static detail::rate_limiter* rate_limiter(context& context_value) noexcept {
        return context_value.runtime_services().rate_limiter();
    }

    [[nodiscard]] static const std::optional<std::chrono::steady_clock::time_point>& rate_limit_arrival(context& context_value) noexcept {
        return context_value.runtime_services().pinned_arrival();
    }

    [[nodiscard]] static std::uintptr_t route_rate_limit_scope(const context& context_value) noexcept {
        return context_value.route_rate_limit_scope_;
    }

    static void set_response(context& context_value, http_response&& response) {
        context_value.store_response(std::move(response));
    }

    [[nodiscard]] static const http_response_headers& handshake_headers(context& context_value) {
        auto& state = context_value.response_state();
        auto& head = state.stream_head();
        state.apply_policy(head);
        return head.headers();
    }
    [[nodiscard]] static http_response& stream_head(context& context_value) {
        return context_value.stream_head();
    }
    static void apply_response_policy(context& context_value, http_response& response) {
        context_value.response_state().apply_buffered_policy(response);
    }

    // Called by a driver right before it hands the upgrade/CONNECT handshake
    // head to the transport: from here on no HTTP response can follow, and no
    // 1xx head either -- the stream now carries the upgraded protocol. Throws,
    // before anything is written, while an interim head is still being written.
    static void commit_upgrade(context& context_value) {
        if (auto* interim = context_value.runtime_services().interim_output()) {
            interim->commit_final();
        }
        context_value.response_output() = context_response_output::upgraded();
    }

    [[nodiscard]] static bool output_committed(const context& context_value) noexcept {
        return context_value.response_output().committed();
    }

    static void set_error(context& context_value, std::exception_ptr exception) noexcept {
        context_value.store_error(std::move(exception));
    }

    [[nodiscard]] static bool has_response(const context& context_value) noexcept {
        return context_value.has_response();
    }

    [[nodiscard]] static http_response& response(context& context_value) {
        auto* selected = context_value.response_state().final();
        if (selected == nullptr) {
            throw std::logic_error("no selected response");
        }
        return *selected;
    }

    // The final response, for the dispatcher to return; see
    // context_response_state::take_final.
    [[nodiscard]] static http_response&& take_response(context& context_value) {
        return context_value.response_state().take_final();
    }

    [[nodiscard]] static http_response streaming_head(context& context_value) {
        return context_value.streaming_head();
    }

    // Runs pre-commit hooks, then builds the head a response stream sends before its first byte.
    [[nodiscard]] static task<http_response> commit_streaming_head(context& context_value);

private:
    friend class context_websocket_binding;
    friend class context_tunnel_binding;
    [[nodiscard]] static context_response_output bind_tunnel(context& context_value, http_tunnel& tunnel) noexcept {
        auto previous = context_value.response_output();
        context_value.response_output() = context_response_output::tunnel(tunnel);
        return previous;
    }

    [[nodiscard]] static context_response_output bind_websocket(context& context_value, websocket& websocket_value) noexcept {
        auto previous = context_value.response_output();
        context_value.response_output() = context_response_output::websocket_value(websocket_value);
        return previous;
    }

    static void restore_response_output(context& context_value, context_response_output output) noexcept {
        context_value.response_output() = output;
    }
};

class context_tunnel_binding final {
public:
    context_tunnel_binding(context& context_value, http_tunnel& tunnel) noexcept :
        context_(context_value),
        previous_(context_access::bind_tunnel(context_value, tunnel)),
        tunnel_context_(context_access::make_upgraded_context(context_value)),
        previous_tunnel_context_(context_access::bind_tunnel_context(context_value, &tunnel_context_)) {}
    context_tunnel_binding(const context_tunnel_binding&) = delete;
    context_tunnel_binding& operator=(const context_tunnel_binding&) = delete;
    ~context_tunnel_binding() {
        (void)context_access::bind_tunnel_context(context_, previous_tunnel_context_);
        context_access::restore_response_output(context_, previous_);
    }

private:
    context& context_;
    context_response_output previous_;
    upgraded_context tunnel_context_;
    upgraded_context* previous_tunnel_context_;
};

// The facade borrowed by context is valid only while the established session
// owns its connection. Restoring the previous output capability on every exit
// prevents onion middleware post-processing from observing a dangling facade.
class context_websocket_binding final {
public:
    context_websocket_binding(context& context_value, websocket& websocket_value) noexcept :
        context_(context_value),
        previous_(context_access::bind_websocket(context_value, websocket_value)),
        websocket_context_(context_access::make_upgraded_context(context_value)),
        previous_websocket_context_(context_access::bind_websocket_context(context_value, &websocket_context_)) {}

    context_websocket_binding(const context_websocket_binding&) = delete;
    context_websocket_binding& operator=(const context_websocket_binding&) = delete;
    context_websocket_binding(context_websocket_binding&&) = delete;
    context_websocket_binding& operator=(context_websocket_binding&&) = delete;

    ~context_websocket_binding() {
        (void)context_access::bind_websocket_context(context_, previous_websocket_context_);
        context_access::restore_response_output(context_, previous_);
    }

private:
    context& context_;
    context_response_output previous_;
    upgraded_context websocket_context_;
    upgraded_context* previous_websocket_context_;
};

[[nodiscard]] http_response make_default_error_response(http_error_view error);

// The default 404 answer for a request no route matched.
[[nodiscard]] http_response make_route_not_found_response();

// The framework's own answer to a failed request. Inbound transport failures
// propagate instead; an unmapped failure is a fault for the caller to report.
struct default_exception_response final {
    http_response response_;
    bool unexpected_;
};
[[nodiscard]] default_exception_response make_default_exception_response(const std::exception_ptr& exception);

struct error_handler_outcome final {
    http_response response_;
    bool handler_failed_{false};
};

[[nodiscard]] task<error_handler_outcome> invoke_error_handler_outcome(context& context_value, std::variant<http_error_view, std::exception_ptr> failure, http_error_handler_ref handler);
[[nodiscard]] task<http_response> invoke_error_handler(context& context_value, std::variant<http_error_view, std::exception_ptr> failure, http_error_handler_ref handler);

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
