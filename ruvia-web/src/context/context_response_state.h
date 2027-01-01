#pragma once

#include <cassert>
#include <cstddef>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

#include "ruvia/context_response.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/task.h"

namespace ruvia::detail {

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

    [[nodiscard]] bool carries_header(std::string_view name) const noexcept {
        const auto* source = snapshot_ ? snapshot_.get() : local_.get();
        return source != nullptr && source->header(name).has_value();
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

    void stage_prepared_head(http_response&& response) {
        stream_head() = std::move(response);
        prepared_ = true;
    }
    [[nodiscard]] http_response take_stream_head() {
        auto head = std::move(stream_head_);
        auto response = head ? std::move(*head) : http_response{};
        if (!std::exchange(prepared_, false)) {
            apply_policy(response);
        }
        return response;
    }
    [[nodiscard]] http_response& stream_head() {
        if (!stream_head_) {
            stream_head_ = std::make_unique<http_response>();
        }
        return *stream_head_;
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
    void omit_strict_transport_security() noexcept {
        omit_strict_transport_security_ = true;
    }
    void default_private_cache_on_success() noexcept {
        private_cache_on_success_ = true;
    }
    void apply_policy(http_response& response) const {
        defaults_.apply_to(response, http_response_header_transfer::merge);
        policy_.apply_to(response, http_response_header_transfer::apply);
        // RFC 6750 §2.3: default successful query Bearer responses to private.
        if (private_cache_on_success_ && response.status().is_successful() && !response.header("Cache-Control")) {
            response.header("Cache-Control", "private");
        }
        // RFC 6797 §7.2: a non-secure response must not carry STS, even
        // if the application supplied the field itself.
        if (omit_strict_transport_security_) {
            response.remove_header("Strict-Transport-Security");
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
    bool prepared_{false};
    bool defer_buffered_policy_{false};
    bool omit_strict_transport_security_{false};
    bool private_cache_on_success_{false};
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

// A fresh response carrying `options`: status, forwarded and generated
// headers, cookies (signed when secret_ is set) and priority. Invalid
// options throw before the response is published.
[[nodiscard]] http_response make_response(const response_options& options, std::optional<http_content_type> default_type = std::nullopt);

[[nodiscard]] inline bool is_default_response_options(const response_options& options) noexcept {
    return !options.status_ && options.headers_.empty() && options.cookies_.empty() && !options.priority_;
}

[[nodiscard]] inline bool response_options_carry_header(const response_options& options, std::string_view name) noexcept {
    return find_first_http_header(options.headers_.view(), name).has_value();
}

}  // namespace ruvia::detail
