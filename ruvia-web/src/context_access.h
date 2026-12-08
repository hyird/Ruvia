#pragma once

#include <algorithm>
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
#include "ruvia/context.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/server_observation.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "static_root_index.h"

namespace ruvia::detail {

class context_session_state;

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

// The staged stream head and the selected response have disjoint ownership.
// Builders never read context state; selecting or replacing a response never
// merges metadata.
class context_response_state final {
public:
    context_response_state() noexcept = default;
    context_response_state(const context_response_state&) = delete;
    context_response_state& operator=(const context_response_state&) = delete;

    [[nodiscard]] http_response take_stream_head() noexcept {
        if (!staging_ || !staging_->stream_head_) {
            return http_response{};
        }
        auto response = std::move(*staging_->stream_head_);
        staging_->stream_head_.reset();
        return response;
    }
    [[nodiscard]] http_response& stream_head() {
        auto& s = ensure_staging();
        if (!s.stream_head_) {
            s.stream_head_.emplace();
        }
        return *s.stream_head_;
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
    [[nodiscard]] http_response& policy() {
        auto& s = ensure_staging();
        if (!s.policy_) {
            s.policy_.emplace();
        }
        return *s.policy_;
    }
    [[nodiscard]] http_response& defaults() {
        auto& s = ensure_staging();
        if (!s.defaults_) {
            s.defaults_.emplace();
        }
        return *s.defaults_;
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
        if (staging_) {
            if (staging_->defaults_ && !staging_->defaults_->headers().empty()) {
                response.transfer_headers_from(*staging_->defaults_, http_response_header_transfer::merge);
            }
            if (staging_->policy_ && !staging_->policy_->headers().empty()) {
                response.transfer_headers_from(*staging_->policy_, http_response_header_transfer::apply);
            }
        }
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
    struct staging_state final {
        std::optional<http_response> stream_head_;
        std::optional<http_response> policy_;
        std::optional<http_response> defaults_;
    };

    [[nodiscard]] staging_state& ensure_staging() {
        if (!staging_) {
            staging_ = std::make_unique<staging_state>();
        }
        return *staging_;
    }

    std::unique_ptr<staging_state> staging_;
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
[[nodiscard]] http_response make_response(const response_options& options);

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

class request_body_loader final {
public:
    // `operation` bounds the wait for body bytes; an interrupted call keeps what
    // arrived so far and a later call resumes it.
    using read_all_type = task<std::string_view> (*)(void*, operation_options);
    using discard_type = task<void> (*)(void*, operation_options);

    struct preread_tag final {};

    constexpr request_body_loader(void* target, read_all_type read_all, discard_type discard) noexcept :
        target_(target),
        read_all_(read_all),
        discard_(discard) {}

    constexpr request_body_loader(preread_tag, std::string_view preread_bytes) noexcept :
        buffered_body_(preread_bytes),
        state_(state_type::preread) {}

    request_body_loader(const request_body_loader&) = delete;
    request_body_loader& operator=(const request_body_loader&) = delete;

    [[nodiscard]] constexpr bool can_read_sync() const noexcept {
        return state_ != state_type::available;
    }

    [[nodiscard]] std::string_view read_sync() {
        switch (state_) {
            case state_type::preread:
                state_ = state_type::buffered;
                return buffered_body_;
            case state_type::buffered:
                return buffered_body_;
            case state_type::consuming:
                throw std::logic_error("request body consumption is already in progress");
            case state_type::discarded:
                throw std::logic_error("request body was discarded");
            case state_type::failed:
                throw std::logic_error("request body consumption previously failed");
            case state_type::available:
                break;
        }
        throw std::logic_error("request body requires asynchronous read");
    }

    [[nodiscard]] constexpr bool can_discard_sync() const noexcept {
        return state_ != state_type::available;
    }

    void discard_sync() {
        switch (state_) {
            case state_type::preread:
                state_ = state_type::discarded;
                return;
            case state_type::buffered:
            case state_type::discarded:
                return;
            case state_type::consuming:
                throw std::logic_error("request body consumption is already in progress");
            case state_type::failed:
                throw std::logic_error("request body consumption previously failed");
            case state_type::available:
                break;
        }
        throw std::logic_error("request body requires asynchronous discard");
    }

    [[nodiscard]] task<std::string_view> read_all(operation_options operation) {
        if (state_ != state_type::available) {
            co_return read_sync();
        }
        state_ = state_type::consuming;
        const operation_steps steps(operation);
        try {
            buffered_body_ = co_await read_all_(target_, std::move(operation));
        } catch (...) {
            settle_failure(steps);
            throw;
        }
        state_ = state_type::buffered;
        co_return buffered_body_;
    }

    task<void> discard(operation_options operation) {
        if (state_ != state_type::available) {
            discard_sync();
            co_return;
        }
        state_ = state_type::consuming;
        const operation_steps steps(operation);
        try {
            co_await discard_(target_, std::move(operation));
        } catch (...) {
            settle_failure(steps);
            throw;
        }
        state_ = state_type::discarded;
    }

private:
    enum class state_type : std::uint8_t {
        available,
        preread,
        consuming,
        buffered,
        discarded,
        failed,
    };

    // Called while handling a consumption failure: an interruption by the
    // operation's own bound returns the body to `available`, so a later call
    // resumes it; any other failure is final.
    void settle_failure(const operation_steps& steps) noexcept {
        state_ = state_type::failed;
        try {
            throw;
        } catch (const std::system_error& error) {
            if (steps.interrupted(error)) {
                state_ = state_type::available;
            }
        } catch (...) {
        }
    }

    void* target_;
    read_all_type read_all_;
    discard_type discard_;
    std::string_view buffered_body_;
    state_type state_{state_type::available};
};

template <typename reader_type>
[[nodiscard]] task<std::optional<std::span<const std::byte>>> body_reader_read_thunk(void* target, operation_options&& operation) {
    return static_cast<reader_type*>(target)->read(std::move(operation));
}

template <typename reader_type>
[[nodiscard]] body_reader make_body_reader_facade(reader_type& reader_value) noexcept {
    return streaming_access::make_body_reader(&reader_value, &body_reader_read_thunk<reader_type>);
}

template <typename reader_type>
class body_reader_binding final {
public:
    template <typename... args_type>
    explicit body_reader_binding(args_type&&... args) :
        reader_(std::forward<args_type>(args)...),
        facade_(make_body_reader_facade(reader_)) {}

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

template <typename loader_type>
[[nodiscard]] task<std::string_view> request_body_loader_read_all_thunk(void* target, operation_options operation) {
    return static_cast<loader_type*>(target)->read_all(std::move(operation));
}

template <typename loader_type>
task<void> request_body_loader_discard_thunk(void* target, operation_options operation) {
    return static_cast<loader_type*>(target)->discard(std::move(operation));
}

template <typename loader_type>
[[nodiscard]] request_body_loader make_request_body_loader_facade(loader_type& loader) noexcept {
    return request_body_loader(&loader, &request_body_loader_read_all_thunk<loader_type>, &request_body_loader_discard_thunk<loader_type>);
}

template <typename loader_type>
class request_body_loader_binding final {
public:
    template <typename... args_type>
    explicit request_body_loader_binding(args_type&&... args) :
        loader_(std::forward<args_type>(args)...),
        facade_(make_request_body_loader_facade(loader_)) {}

    request_body_loader_binding(const request_body_loader_binding&) = delete;
    request_body_loader_binding& operator=(const request_body_loader_binding&) = delete;
    request_body_loader_binding(request_body_loader_binding&&) = delete;
    request_body_loader_binding& operator=(request_body_loader_binding&&) = delete;

    [[nodiscard]] loader_type& loader() noexcept {
        return loader_;
    }
    [[nodiscard]] const loader_type& loader() const noexcept {
        return loader_;
    }
    [[nodiscard]] request_body_loader& facade() noexcept {
        return facade_;
    }

private:
    loader_type loader_;
    request_body_loader facade_;
};

// A lazily built index for queries(name). Values stay in request order within
// each name; groups are sorted only for lookup and are never exposed publicly.
class request_query_values final {
public:
    explicit request_query_values(const request_name_value_list& fields) {
        if (fields.empty()) {
            return;
        }
        static constexpr std::size_t inline_order_capacity = 32;
        std::array<std::size_t, inline_order_capacity> inline_order;
        std::vector<std::size_t> heap_order;
        std::span<std::size_t> order;
        if (fields.size() <= inline_order_capacity) {
            order = std::span<std::size_t>(inline_order.data(), fields.size());
        } else {
            heap_order.resize(fields.size());
            order = heap_order;
        }
        for (std::size_t i = 0; i < fields.size(); ++i) {
            order[i] = i;
        }
        std::ranges::sort(order, [&fields](std::size_t left, std::size_t right) noexcept {
            const auto left_name = fields[left].name();
            const auto right_name = fields[right].name();
            return left_name == right_name ? left < right : left_name < right_name;
        });
        std::size_t group_count = 1;
        for (std::size_t i = 1; i < order.size(); ++i) {
            if (fields[order[i]].name() != fields[order[i - 1]].name()) {
                ++group_count;
            }
        }
        groups_.reserve(group_count);
        values_.reserve(fields.size());
        for (const auto index : order) {
            const auto name = fields[index].name();
            if (groups_.empty() || groups_.back().name_ != name) {
                groups_.push_back({name, values_.size(), 0});
            }
            values_.push_back(fields[index].value());
            ++groups_.back().count_;
        }
    }

    [[nodiscard]] std::span<const std::string_view> values(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND {
        const auto group = std::ranges::lower_bound(groups_, name, {}, &group_type::name_);
        if (group == groups_.end() || group->name_ != name) {
            return {};
        }
        return std::span<const std::string_view>(values_).subspan(group->begin_, group->count_);
    }
    std::span<const std::string_view> values(std::string_view) const&& = delete;

private:
    struct group_type final {
        std::string_view name_;
        std::size_t begin_;
        std::size_t count_;
    };
    std::vector<group_type> groups_;
    std::vector<std::string_view> values_;
};

// Field views borrow the request query string or decoded_bytes_, so neither
// moves once published.
class request_query_cache final {
public:
    request_query_cache() noexcept :
        fields_(request_name_value_list_access::make()) {}

    [[nodiscard]] std::string& decoded_bytes() noexcept {
        return decoded_bytes_;
    }
    [[nodiscard]] request_name_value_list& mutable_fields() noexcept {
        return fields_;
    }

    [[nodiscard]] const request_name_value_list& fields() const& noexcept {
        return fields_;
    }
    const request_name_value_list& fields() const&& = delete;

    [[nodiscard]] const request_query_values& values() & {
        if (!values_) {
            values_.emplace(fields_);
        }
        return *values_;
    }
    const request_query_values& values() && = delete;

private:
    std::string decoded_bytes_;
    request_name_value_list fields_;
    std::optional<request_query_values> values_;
};

struct next_access final {
    struct hop_slot final {
        next_state::control_type control_{};
        next next_;

        hop_slot(const middleware_chain& chain, context& context_value, std::size_t index, next_invoke_type invoke) noexcept :
            control_{},
            next_(next_state{.chain_ = &chain, .context_ = &context_value, .control_ = &control_, .index_ = index}, invoke) {}
        hop_slot(const hop_slot&) = delete;
        hop_slot& operator=(const hop_slot&) = delete;
    };
};

// Owns every request-local context value that is not a borrowed pointer: lazy
// caches, response state, typed bindings, and middleware next() hop storage.
// Synchronous construction borrows the input view, then retains one services
// value here before returning; no reference to the input survives.
class context_request_storage final {
public:
    explicit context_request_storage(const context_services& service_view) noexcept :
        services_(service_view),
        decoded_body_reservation_(services_.inbound_buffers()) {}

    context_request_storage(const context_request_storage&) = delete;
    context_request_storage& operator=(const context_request_storage&) = delete;

    [[nodiscard]] next_access::hop_slot& emplace_next_hop(const middleware_chain& chain, context& context_value, std::size_t index, next_invoke_type invoke) {
        if (inline_next_hops_used_ < inline_next_hops_.size()) {
            return inline_next_hops_[inline_next_hops_used_++].emplace(chain, context_value, index, invoke);
        }
        auto slot = std::make_unique<next_access::hop_slot>(chain, context_value, index, invoke);
        auto& ref = *slot;
        overflow_next_hops_.push_back(std::move(slot));
        return ref;
    }

    static constexpr std::size_t inline_next_hop_capacity = 4;
    context_services services_;
    context_response_state response_state_;
    context_session_state* session_state_{nullptr};
    request_bindings request_bindings_;

    std::optional<std::string> decoded_body_;
    inbound_buffer_reservation decoded_body_reservation_;
    bool buffered_body_active_{false};
    // A completed read whose valid coding stack requires blocking-pool decoding.
    std::optional<http_content_coding_field_result> body_offload_coding_;
    std::optional<request_name_value_list> headers_;
    std::optional<request_query_cache> query_;
    std::optional<request_name_value_list> cookies_;
    std::string decoded_route_params_;
    // Views borrow route storage, the request path, or decoded_route_params_.
    std::optional<request_name_value_list> route_params_;
    std::array<std::optional<next_access::hop_slot>, inline_next_hop_capacity> inline_next_hops_{};
    std::size_t inline_next_hops_used_{0};
    std::vector<std::unique_ptr<next_access::hop_slot>> overflow_next_hops_{};
    bool route_params_invalid_{false};
    bool route_params_unencoded_{false};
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
        route_binding(context& value, std::string_view path, std::span<const std::string_view> names, std::span<const std::string_view> values, std::uintptr_t scope) :
            context_(value),
            services_(value.runtime_services()),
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
            const auto output = context_.runtime_services().response_output();
            context_.runtime_services() = services_;
            context_.runtime_services().response_output() = output;
            context_.route_path_ = path_;
            context_.param_names_ = names_;
            context_.param_values_ = values_;
            context_.param_count_ = count_;
            context_.route_rate_limit_scope_ = scope_;
        }

    private:
        context& context_;
        context_services services_;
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

    [[nodiscard]] static next_access::hop_slot& emplace_next_hop(context& context_value, const middleware_chain& chain, std::size_t index, next_invoke_type invoke) {
        return context_value.request_storage().emplace_next_hop(chain, context_value, index, invoke);
    }

    // request_exchange::file() and static_file() once the host's request
    // scope is chosen; the options are owned before the task is returned.
    [[nodiscard]] static task<http_response> file(context& context_value, file_response_options options, response_options head);
    [[nodiscard]] static task<http_response> static_file(context& context_value, const static_root& root, static_file_response_options options, response_options head);

    // The response for an indexed entry already resolved below `root`. The
    // representation is selected and the content type copied before the task
    // is returned, so `relative` and `content_type_value` are read only by
    // this call; `root` and `base_entry` (a view into it) must outlive the
    // task, which opens a file-backed entry on the blocking pool. `head`
    // carries the caller's response_options (see make_response).
    [[nodiscard]] static task<http_response> static_file_resolved(context& context_value, const static_root& root, std::string_view relative, std::string_view content_type_value, static_root_entry_view base_entry, static_file_selection_mode mode, http_response head);

    [[nodiscard]] static http_response make_static_json_response(static_text json_body, const response_options& options) {
        auto response = make_response(options);
        http_response_default_headers_access::set_content_type(response, http_content_type::application_json);
        response.static_body(json_body);
        return response;
    }

    [[nodiscard]] static http_interim_response_output* interim_output(context& context_value) noexcept {
        return context_value.runtime_services().interim_output();
    }

    [[nodiscard]] static const http_request& request(const context& context_value) noexcept {
        return context_value.request_;
    }

    [[nodiscard]] static const context_request_body_source& request_body_source(const context& context_value) noexcept {
        return context_value.request_body_source();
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

    [[nodiscard]] static operation_lane_lease claim_buffered_body(const context& context_value) {
        return claim_operation_lane(context_value.request_storage().buffered_body_active_, "buffered request body operation is already active");
    }

    [[nodiscard]] static std::optional<std::string_view> decoded_body(const context& context_value) noexcept {
        if (!context_value.body_decoded_) {
            return std::nullopt;
        }
        return std::string_view(*context_value.request_storage_.decoded_body_);
    }

    [[nodiscard]] static bool body_identity(const context& context_value) noexcept {
        return context_value.body_identity_;
    }

    static void mark_body_identity(const context& context_value) noexcept {
        context_value.body_identity_ = true;
    }

    [[nodiscard]] static std::optional<http_content_coding_field_result>& body_offload_coding(const context& context_value) noexcept {
        return context_value.request_storage().body_offload_coding_;
    }

    [[nodiscard]] static std::string_view store_decoded_body(const context& context_value, std::string&& decoded_content) {
        auto& storage = context_value.request_storage();
        storage.decoded_body_reservation_.resize_to(inbound_string_heap_bytes(decoded_content));
        auto& decoded = context_value.decoded_body();
        decoded = std::move(decoded_content);
        storage.decoded_body_reservation_.resize_to(inbound_string_heap_bytes(decoded));
        context_value.body_decoded_ = true;
        return std::string_view(decoded);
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
        state.apply_policy(state.stream_head());
        return state.stream_head().headers();
    }
    [[nodiscard]] static http_response& stream_head(context& context_value) {
        return context_value.stream_head();
    }
    [[nodiscard]] static http_response& response_policy(context& context_value) {
        return context_value.response_state().policy();
    }
    static void apply_response_policy(context& context_value, http_response& response) {
        context_value.response_state().apply_buffered_policy(response);
    }
    static void security_header(context& context_value, std::string_view name, std::string_view value, bool replace) {
        auto& state = context_value.response_state();
        auto& response = replace ? state.policy() : state.defaults();
        response.header(name, value);
    }
    static void omit_strict_transport_security(context& context_value) noexcept {
        context_value.response_state().omit_strict_transport_security();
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
        previous_(context_access::bind_tunnel(context_value, tunnel)) {}
    context_tunnel_binding(const context_tunnel_binding&) = delete;
    context_tunnel_binding& operator=(const context_tunnel_binding&) = delete;
    ~context_tunnel_binding() {
        context_access::restore_response_output(context_, previous_);
    }

private:
    context& context_;
    context_response_output previous_;
};

// The facade borrowed by context is valid only while the established session
// owns its connection. Restoring the previous output capability on every exit
// prevents onion middleware post-processing from observing a dangling facade.
class context_websocket_binding final {
public:
    context_websocket_binding(context& context_value, websocket& websocket_value) noexcept :
        context_(context_value),
        previous_(context_access::bind_websocket(context_value, websocket_value)) {}

    context_websocket_binding(const context_websocket_binding&) = delete;
    context_websocket_binding& operator=(const context_websocket_binding&) = delete;
    context_websocket_binding(context_websocket_binding&&) = delete;
    context_websocket_binding& operator=(context_websocket_binding&&) = delete;

    ~context_websocket_binding() {
        context_access::restore_response_output(context_, previous_);
    }

private:
    context& context_;
    context_response_output previous_;
};

[[nodiscard]] http_response make_default_error_response(http_error_info error);

// The default 404 answer for a request no route matched.
[[nodiscard]] http_response make_route_not_found_response();

// The framework's own answer to a failed request. Inbound transport failures
// propagate instead; an unmapped failure is a fault for the caller to report.
struct default_exception_response final {
    http_response response_;
    bool unexpected_;
};
[[nodiscard]] default_exception_response make_default_exception_response(const std::exception_ptr& exception);

[[nodiscard]] task<http_response> invoke_error_handler(context& context_value, std::variant<http_error_info, std::exception_ptr> failure, http_error_handler_ref handler);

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

}  // namespace ruvia::detail
