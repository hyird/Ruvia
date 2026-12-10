#include "ruvia/session.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "context_access.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/json_codec.h"
#include "ruvia/middleware.h"
#include "ruvia/task.h"
#include "ruvia/utf8.h"

namespace ruvia::detail {

class context_session_state final {
public:
    struct untouched_state final {};

    struct unrecognized_state final {
        std::string id_;
    };

    struct loaded_state final {
        std::string id_;
        std::string payload_;
    };

    struct persist_new_state final {
        std::string payload_;
    };

    struct rotate_state final {
        std::string old_id_;
        std::string payload_;
    };

    struct clear_state final {
        std::optional<std::string> old_id_;
    };

    context_session_state(const session_cookie_policy& policy, session_store_resolver resolve_store) noexcept :
        policy_(&policy),
        resolve_store_(std::move(resolve_store)),
        session_(*this) {}

    context_session_state(const context_session_state&) = delete;
    context_session_state& operator=(const context_session_state&) = delete;

    [[nodiscard]] request_session& session() noexcept {
        return session_;
    }
    [[nodiscard]] const session_cookie_policy* policy() const noexcept {
        return policy_;
    }
    [[nodiscard]] session_store& store(context& c) {
        if (cached_store_ == nullptr) {
            cached_store_ = &resolve_store_(c);
        }
        return *cached_store_;
    }
    // The first commit freezes all mutation before any asynchronous storage I/O.
    // A failed commit is terminal: its external writes cannot safely be replayed.
    [[nodiscard]] bool try_commit_sync();
    [[nodiscard]] bool begin_commit();
    void finish_commit() noexcept;
    void fail_commit(std::exception_ptr exception) noexcept;
    [[nodiscard]] bool failure_already_answered(const context& c) const noexcept {
        return phase_ == phase_type::failed && c.exception() == failure_ && context_access::has_response(c);
    }
    void observe_presented_id(std::string_view id);
    void load_recognized(std::string_view payload);
    void load_recognized(std::string&& payload);
    void set(std::string_view payload);
    void set(std::string&& payload);
    void set_entry(std::string_view key, std::string_view value);
    void set_entry(std::string_view key, std::string&& value);
    bool remove_entry(std::string_view key);
    void clear();
    void regenerate();

    [[nodiscard]] std::string_view id() const& noexcept;
    [[nodiscard]] std::optional<std::string_view> get_entry(std::string_view key) const&;
    [[nodiscard]] std::size_t entry_count() const;
    [[nodiscard]] bool is_empty() const noexcept;
    [[nodiscard]] std::string_view payload() const&;
    [[nodiscard]] std::string_view payload() const&& = delete;
    void sync_serialized_payload();

    [[nodiscard]] const untouched_state* untouched() const& noexcept {
        return std::get_if<untouched_state>(&value_);
    }
    [[nodiscard]] const untouched_state* untouched() const&& = delete;

    [[nodiscard]] const unrecognized_state* unrecognized() const& noexcept {
        return std::get_if<unrecognized_state>(&value_);
    }
    [[nodiscard]] const unrecognized_state* unrecognized() const&& = delete;

    [[nodiscard]] const loaded_state* loaded() const& noexcept {
        return std::get_if<loaded_state>(&value_);
    }
    [[nodiscard]] const loaded_state* loaded() const&& = delete;

    [[nodiscard]] const persist_new_state* persist_new() const& noexcept {
        return std::get_if<persist_new_state>(&value_);
    }
    [[nodiscard]] const persist_new_state* persist_new() const&& = delete;

    [[nodiscard]] const rotate_state* rotate() const& noexcept {
        return std::get_if<rotate_state>(&value_);
    }
    [[nodiscard]] const rotate_state* rotate() const&& = delete;

    [[nodiscard]] const clear_state* cleared() const& noexcept {
        return std::get_if<clear_state>(&value_);
    }
    [[nodiscard]] const clear_state* cleared() const&& = delete;

private:
    enum class phase_type : unsigned char {
        active,
        committing,
        committed,
        failed
    };
    void require_mutable() const;
    void ensure_entries_parsed() const;
    void ensure_mutable_write_state();
    [[nodiscard]] std::string_view active_raw_payload() const noexcept;
    void write_serialized_payload() const;

    const session_cookie_policy* policy_{nullptr};
    session_store_resolver resolve_store_;
    session_store* cached_store_{nullptr};
    phase_type phase_{phase_type::active};
    std::exception_ptr failure_;
    mutable std::variant<untouched_state, unrecognized_state, loaded_state, persist_new_state, rotate_state, clear_state> value_;
    mutable std::map<std::string, std::string, std::less<>> entries_;
    mutable bool entries_parsed_{false};
    mutable bool raw_dirty_{false};
    request_session session_;
};

class session_access::binding_guard final {
public:
    binding_guard(context& context_value, context_session_state& state_value);
    binding_guard(const binding_guard&) = delete;
    binding_guard& operator=(const binding_guard&) = delete;
    binding_guard(binding_guard&&) = delete;
    binding_guard& operator=(binding_guard&&) = delete;
    ~binding_guard() = default;

private:
    before_commit_registration before_commit_;
    session_state_binding binding_;
    request_state_binding<session_state_binding> state_guard_;
};

namespace {

void set_session_cookie(http_response_headers& headers, std::string_view cookie_name, std::string_view value, const cookie_options& options) {
    headers.set_cookie(set_cookie_plan(cookie_name, value, options));
}

}  // namespace

void context_session_state::require_mutable() const {
    if (phase_ != phase_type::active) {
        throw std::logic_error("session cannot change after response commit begins");
    }
}

bool context_session_state::try_commit_sync() {
    if (phase_ == phase_type::committed) {
        return true;
    }
    if (phase_ == phase_type::failed) {
        std::rethrow_exception(failure_);
    }
    require_mutable();
    if (untouched() != nullptr || unrecognized() != nullptr || loaded() != nullptr) {
        phase_ = phase_type::committed;
        return true;
    }
    return false;
}

bool context_session_state::begin_commit() {
    if (try_commit_sync()) {
        return false;
    }
    phase_ = phase_type::committing;
    return true;
}

void context_session_state::finish_commit() noexcept {
    phase_ = phase_type::committed;
}

void context_session_state::fail_commit(std::exception_ptr exception) noexcept {
    failure_ = std::move(exception);
    phase_ = phase_type::failed;
}

void context_session_state::observe_presented_id(std::string_view id) {
    require_mutable();
    value_.template emplace<unrecognized_state>(std::string(id));
}

namespace {

template <typename payload_type>
void load_recognized_session(std::variant<context_session_state::untouched_state, context_session_state::unrecognized_state, context_session_state::loaded_state, context_session_state::persist_new_state, context_session_state::rotate_state, context_session_state::clear_state>& value, payload_type&& payload) {
    auto* presented = std::get_if<context_session_state::unrecognized_state>(&value);
    if (presented == nullptr) {
        throw std::logic_error("recognized session requires a presented id");
    }
    std::string owned_payload(std::forward<payload_type>(payload));
    auto id = std::move(presented->id_);
    value.template emplace<context_session_state::loaded_state>(std::move(id), std::move(owned_payload));
}

template <typename payload_type>
void assign_session_payload(std::variant<context_session_state::untouched_state, context_session_state::unrecognized_state, context_session_state::loaded_state, context_session_state::persist_new_state, context_session_state::rotate_state, context_session_state::clear_state>& value, payload_type&& payload) {
    if (auto* loaded_state = std::get_if<context_session_state::loaded_state>(&value)) {
        std::string owned_payload(std::forward<payload_type>(payload));
        auto id = std::move(loaded_state->id_);
        value.template emplace<context_session_state::rotate_state>(std::move(id), std::move(owned_payload));
        return;
    }
    if (auto* rotated = std::get_if<context_session_state::rotate_state>(&value)) {
        if constexpr (std::is_same_v<payload_type&&, std::string&&>) {
            rotated->payload_ = std::move(payload);
        } else {
            rotated->payload_.assign(payload);
        }
        return;
    }
    if (auto* fresh = std::get_if<context_session_state::persist_new_state>(&value)) {
        if constexpr (std::is_same_v<payload_type&&, std::string&&>) {
            fresh->payload_ = std::move(payload);
        } else {
            fresh->payload_.assign(payload);
        }
        return;
    }
    if (auto* cleared = std::get_if<context_session_state::clear_state>(&value)) {
        if (!cleared->old_id_.has_value()) {
            value.template emplace<context_session_state::persist_new_state>(std::string(std::forward<payload_type>(payload)));
            return;
        }
        std::string owned_payload(std::forward<payload_type>(payload));
        auto old_id = std::move(*cleared->old_id_);
        value.template emplace<context_session_state::rotate_state>(std::move(old_id), std::move(owned_payload));
        return;
    }
    value.template emplace<context_session_state::persist_new_state>(std::string(std::forward<payload_type>(payload)));
}

[[nodiscard]] context_response_state& require_unbound_session_response_state(context& context_value) {
    if (try_session(context_value) != nullptr) {
        throw std::logic_error("session middleware is already bound");
    }
    return context_access::response_state(context_value);
}

void serialize_session_entries(const std::map<std::string, std::string, std::less<>>& entries, std::string& output) {
    output.clear();
    output.push_back('{');
    bool first = true;
    for (const auto& [key, value] : entries) {
        if (!first) {
            output.push_back(',');
        }
        first = false;
        append_json_string(output, key);
        output.push_back(':');
        append_json_string(output, value);
    }
    output.push_back('}');
}

}  // namespace

std::string_view context_session_state::active_raw_payload() const noexcept {
    if (const auto* state = std::get_if<loaded_state>(&value_)) {
        return state->payload_;
    }
    if (const auto* state = std::get_if<persist_new_state>(&value_)) {
        return state->payload_;
    }
    if (const auto* state = std::get_if<rotate_state>(&value_)) {
        return state->payload_;
    }
    return {};
}

void context_session_state::ensure_entries_parsed() const {
    if (entries_parsed_) {
        return;
    }
    std::map<std::string, std::string, std::less<>> parsed;
    const auto raw = active_raw_payload();
    if (!raw.empty()) {
        std::string_view input = raw;
        std::string decoded_key;
        std::string decoded_val;
        const bool ok = consume_json_object_members(input, 0, &decoded_key, [&](const json_string_token& key_tok, std::string_view& val_input) {
            const auto key_text = json_string_text(key_tok, decoded_key);
            if (key_text.empty()) {
                return false;
            }
            const auto val_tok = parse_json_string(val_input, &decoded_val);
            if (!val_tok.has_value()) {
                return false;
            }
            const auto val_text = json_string_text(*val_tok, decoded_val);
            if (!parsed.emplace(std::string(key_text), std::string(val_text)).second) {
                return false;
            }
            return true;
        });
        skip_json_whitespace(input);
        if (!ok || !input.empty()) {
            throw std::logic_error("session payload is not a valid JSON string map");
        }
    }
    entries_ = std::move(parsed);
    entries_parsed_ = true;
}

void context_session_state::ensure_mutable_write_state() {
    if (auto* loaded_val = std::get_if<loaded_state>(&value_)) {
        auto id = std::move(loaded_val->id_);
        auto existing_payload = std::move(loaded_val->payload_);
        value_.template emplace<rotate_state>(std::move(id), std::move(existing_payload));
        return;
    }
    if (auto* cleared_val = std::get_if<clear_state>(&value_)) {
        if (cleared_val->old_id_.has_value()) {
            auto old_id = std::move(*cleared_val->old_id_);
            value_.template emplace<rotate_state>(std::move(old_id), std::string{});
        } else {
            value_.template emplace<persist_new_state>(std::string{});
        }
        return;
    }
    if (std::holds_alternative<untouched_state>(value_) || std::holds_alternative<unrecognized_state>(value_)) {
        value_.template emplace<persist_new_state>(std::string{});
    }
}

void context_session_state::write_serialized_payload() const {
    if (!raw_dirty_) {
        return;
    }
    std::string serialized;
    serialize_session_entries(entries_, serialized);
    if (auto* loaded_val = std::get_if<loaded_state>(&value_)) {
        loaded_val->payload_ = std::move(serialized);
    } else if (auto* fresh = std::get_if<persist_new_state>(&value_)) {
        fresh->payload_ = std::move(serialized);
    } else if (auto* rotated = std::get_if<rotate_state>(&value_)) {
        rotated->payload_ = std::move(serialized);
    }
    raw_dirty_ = false;
}

void context_session_state::sync_serialized_payload() {
    write_serialized_payload();
}

void context_session_state::load_recognized(std::string_view payload) {
    require_mutable();
    entries_.clear();
    entries_parsed_ = false;
    raw_dirty_ = false;
    load_recognized_session(value_, payload);
}

void context_session_state::load_recognized(std::string&& payload) {
    require_mutable();
    entries_.clear();
    entries_parsed_ = false;
    raw_dirty_ = false;
    load_recognized_session(value_, std::move(payload));
}

void context_session_state::set(std::string_view payload) {
    require_mutable();
    if (payload.empty()) {
        clear();
        return;
    }
    // payload may be a view into entries_ returned by get().
    assign_session_payload(value_, payload);
    entries_.clear();
    entries_parsed_ = false;
    raw_dirty_ = false;
}

void context_session_state::set(std::string&& payload) {
    require_mutable();
    if (payload.empty()) {
        clear();
        return;
    }
    assign_session_payload(value_, std::move(payload));
    entries_.clear();
    entries_parsed_ = false;
    raw_dirty_ = false;
}

void context_session_state::set_entry(std::string_view key, std::string_view value) {
    require_mutable();
    if (key.empty() || !::ruvia::is_valid_utf8(key)) {
        throw std::invalid_argument("session key must be non-empty valid UTF-8");
    }
    if (!::ruvia::is_valid_utf8(value)) {
        throw std::invalid_argument("session value must be valid UTF-8");
    }
    ensure_entries_parsed();
    if (const auto it = entries_.find(key); it != entries_.end()) {
        it->second.assign(value);
    } else {
        entries_.emplace(std::string(key), std::string(value));
    }
    ensure_mutable_write_state();
    raw_dirty_ = true;
}

void context_session_state::set_entry(std::string_view key, std::string&& value) {
    require_mutable();
    if (key.empty() || !::ruvia::is_valid_utf8(key)) {
        throw std::invalid_argument("session key must be non-empty valid UTF-8");
    }
    if (!::ruvia::is_valid_utf8(value)) {
        throw std::invalid_argument("session value must be valid UTF-8");
    }
    ensure_entries_parsed();
    if (const auto it = entries_.find(key); it != entries_.end()) {
        it->second = std::move(value);
    } else {
        entries_.emplace(std::string(key), std::move(value));
    }
    ensure_mutable_write_state();
    raw_dirty_ = true;
}

bool context_session_state::remove_entry(std::string_view key) {
    require_mutable();
    if (key.empty() || is_empty()) {
        return false;
    }
    ensure_entries_parsed();
    const auto it = entries_.find(key);
    if (it == entries_.end()) {
        return false;
    }
    ensure_mutable_write_state();
    entries_.erase(it);
    if (entries_.empty()) {
        clear();
    } else {
        raw_dirty_ = true;
    }
    return true;
}

void context_session_state::clear() {
    require_mutable();
    entries_.clear();
    entries_parsed_ = false;
    raw_dirty_ = false;
    if (std::get_if<clear_state>(&value_) != nullptr) {
        return;
    }
    if (auto* state = std::get_if<loaded_state>(&value_)) {
        std::optional<std::string> id(std::move(state->id_));
        value_.template emplace<clear_state>(std::move(id));
        return;
    }
    if (auto* rotated = std::get_if<rotate_state>(&value_)) {
        std::optional<std::string> id(std::move(rotated->old_id_));
        value_.template emplace<clear_state>(std::move(id));
        return;
    }
    value_.template emplace<clear_state>(std::nullopt);
}

void context_session_state::regenerate() {
    require_mutable();
    auto* state = std::get_if<loaded_state>(&value_);
    if (state == nullptr) {
        return;
    }
    write_serialized_payload();
    auto old_id = std::move(state->id_);
    auto payload = std::move(state->payload_);
    if (payload.empty()) {
        value_.template emplace<clear_state>(std::optional<std::string>(std::move(old_id)));
    } else {
        value_.template emplace<rotate_state>(std::move(old_id), std::move(payload));
    }
}

std::string_view context_session_state::id() const& noexcept {
    if (const auto* state = std::get_if<loaded_state>(&value_)) {
        return state->id_;
    }
    if (const auto* rotated = std::get_if<rotate_state>(&value_)) {
        return rotated->old_id_;
    }
    return {};
}

std::optional<std::string_view> context_session_state::get_entry(std::string_view key) const& {
    if (key.empty() || is_empty()) {
        return std::nullopt;
    }
    ensure_entries_parsed();
    const auto it = entries_.find(key);
    if (it == entries_.end()) {
        return std::nullopt;
    }
    return std::string_view(it->second);
}

std::size_t context_session_state::entry_count() const {
    if (is_empty()) {
        return 0;
    }
    ensure_entries_parsed();
    return entries_.size();
}

bool context_session_state::is_empty() const noexcept {
    // Even an empty entry map serializes as "{}", not as an empty payload.
    return !raw_dirty_ && active_raw_payload().empty();
}

std::string_view context_session_state::payload() const& {
    write_serialized_payload();
    return active_raw_payload();
}

session_access::binding_guard::binding_guard(context& context_value, context_session_state& state_value) :
    before_commit_(require_unbound_session_response_state(context_value), &state_value, &session_access::try_commit_sync, &session_access::commit),
    binding_{&state_value.session()},
    state_guard_(context_value.state().bind(binding_)) {}

bool session_access::try_commit_sync(void* target, context&) {
    return static_cast<context_session_state*>(target)->try_commit_sync();
}

task<void> session_access::commit(void* target, context& context_value) {
    return commit(context_value, *static_cast<context_session_state*>(target), commit_target::stream_or_upgrade_head);
}

}  // namespace ruvia::detail

namespace ruvia {

std::string_view request_session::id() const& noexcept {
    return state_->id();
}

std::optional<std::string_view> request_session::get(std::string_view key) const& {
    return state_->get_entry(key);
}

bool request_session::contains(std::string_view key) const {
    return state_->get_entry(key).has_value();
}

std::size_t request_session::size() const {
    return state_->entry_count();
}

void request_session::set(std::string_view key, std::string_view value) {
    state_->set_entry(key, value);
}

void request_session::set_entry_owned(std::string_view key, std::string&& value) {
    state_->set_entry(key, std::move(value));
}

bool request_session::remove(std::string_view key) {
    return state_->remove_entry(key);
}

std::string_view request_session::payload() const& {
    return state_->payload();
}

bool request_session::empty() const noexcept {
    return state_->is_empty();
}

void request_session::set_raw_payload(std::string_view payload) {
    state_->set(payload);
}

void request_session::set_raw_payload(byte_view payload) {
    state_->set(as_chars(payload));
}

void request_session::set_raw_payload_owned(std::string&& payload) {
    state_->set(std::move(payload));
}

void request_session::clear() {
    state_->clear();
}

void request_session::regenerate() {
    state_->regenerate();
}

request_session* try_session(context& c) noexcept {
    const auto* binding = c.state().try_get<detail::session_state_binding>();
    return binding != nullptr ? binding->session_ : nullptr;
}

const request_session* try_session(const context& c) noexcept {
    const auto* binding = c.state().try_get<detail::session_state_binding>();
    return binding != nullptr ? binding->session_ : nullptr;
}

request_session* try_session(upgraded_context& c) noexcept {
    const auto* binding = c.state().try_get<detail::session_state_binding>();
    return binding != nullptr ? binding->session_ : nullptr;
}

const request_session* try_session(const upgraded_context& c) noexcept {
    const auto* binding = c.state().try_get<detail::session_state_binding>();
    return binding != nullptr ? binding->session_ : nullptr;
}

request_session& session(context& c) {
    if (auto* const found = try_session(c)) {
        return *found;
    }
    throw std::logic_error("session capability is not bound for this request");
}

const request_session& session(const context& c) {
    if (const auto* const found = try_session(c)) {
        return *found;
    }
    throw std::logic_error("session capability is not bound for this request");
}

request_session& session(upgraded_context& c) {
    if (auto* const found = try_session(c)) {
        return *found;
    }
    throw std::logic_error("session capability is not bound for this request");
}

const request_session& session(const upgraded_context& c) {
    if (const auto* const found = try_session(c)) {
        return *found;
    }
    throw std::logic_error("session capability is not bound for this request");
}

namespace {

void validate_session_ttl(std::chrono::seconds ttl) {
    if (ttl.count() <= 0) {
        throw std::invalid_argument("session TTL must be greater than zero");
    }
    if (ttl > std::chrono::duration_cast<std::chrono::seconds>((std::chrono::milliseconds::max)())) {
        throw std::invalid_argument("session TTL must be representable in milliseconds");
    }
}

[[nodiscard]] bool is_secure_scheme(http_scheme scheme) {
    switch (scheme) {
        case http_scheme::http:
            return false;
        case http_scheme::https:
            return true;
    }
    throw std::invalid_argument("invalid HTTP scheme");
}

constexpr std::size_t signed_session_cookie_size = secure_token_size + 1 + cookie_signature_size;

const session_config& validate_cookie_config(const session_config& source_value) {
    if (!is_valid_http_header_name(source_value.cookie_name_)) {
        throw std::invalid_argument("session cookie name must be a valid HTTP token");
    }
    if (!source_value.secret_.empty() && (source_value.secret_.size() < min_session_secret_bytes || source_value.secret_.size() > hmac_max_input_size)) {
        throw std::invalid_argument("session secret must be at least 32 bytes and within HMAC input limit");
    }
    validate_session_ttl(source_value.ttl_);
    std::array<char, signed_session_cookie_size> sample_value{};
    sample_value.fill('0');
    const std::string_view sample(sample_value.data(), source_value.secret_.empty() ? secure_token_size : signed_session_cookie_size);
    const auto validate_with_secure = [&](bool secure_flag) {
        const cookie_options check_attrs{
            .path_ = source_value.path_,
            .domain_ = source_value.domain_,
            .same_site_ = source_value.same_site_,
            .http_only_ = cookie_attribute_policy::emit,
            .secure_ = secure_flag ? cookie_attribute_policy::emit : cookie_attribute_policy::omit,
            .partitioned_ = source_value.partitioned_,
        };
        (void)set_cookie_plan(source_value.cookie_name_, sample, check_attrs);
    };
    validate_with_secure(source_value.secure_.value_or(false));
    if (!source_value.secure_.has_value()) {
        validate_with_secure(true);
    }
    return source_value;
}

[[nodiscard]] std::shared_ptr<session_store> invoke_session_store_factory(const session_store_factory& factory) {
    if (!factory) {
        throw std::invalid_argument("session store factory must not be null");
    }
    return factory();
}

[[nodiscard]] task<void> run_session_coro(const session_cookie_policy& policy, session_store_resolver resolve_store, context& c, next& next_value) {
    detail::context_session_state state_value(policy, std::move(resolve_store));
    const detail::session_access::binding_guard binding(c, state_value);
    // A repeated session cookie is treated as absent: loading either occurrence
    // would let an injected cookie fixate or shadow the session.
    const auto cookie = c.request().unique_cookie(policy.cookie_name());
    if (cookie.status_ == unique_lookup_status::found) {
        if (const auto verified_id = policy.verify_cookie_id(cookie.value_)) {
            state_value.observe_presented_id(*verified_id);
            auto stored = co_await state_value.store(c).load(std::string(*verified_id), {.stop_token_ = c.stop_token()});
            if (stored) {
                state_value.load_recognized(std::move(*stored));
            }
        }
    }

    co_await next_value();
    // The chain may have rendered a pre-head failure while unwinding next().
    // Preserve that exact response (including a custom error handler's result).
    if (!state_value.failure_already_answered(c) && !state_value.try_commit_sync()) {
        co_await detail::session_access::commit(c, state_value, detail::session_access::commit_target::buffered_response);
    }
}

}  // namespace

session_cookie_policy::session_cookie_policy(const session_config& config) :
    cookie_name_(validate_cookie_config(config).cookie_name_),
    ttl_(config.ttl_),
    path_(config.path_),
    domain_(config.domain_),
    same_site_(config.same_site_),
    secure_(config.secure_),
    partitioned_(config.partitioned_),
    secret_(config.secret_) {}

std::optional<std::string_view> session_cookie_policy::verify_cookie_id(borrowed_text cookie_value_input) const {
    const std::string_view cookie_value = cookie_value_input.view();
    if (secret_.empty()) {
        return is_valid_id(cookie_value) ? std::optional<std::string_view>(cookie_value) : std::nullopt;
    }
    // Only the exact signed shape reaches the HMAC: an oversized or malformed
    // cookie from the peer costs neither an allocation nor a signature.
    if (cookie_value.size() != signed_session_cookie_size || !is_valid_id(cookie_value.substr(0, secure_token_size))) {
        return std::nullopt;
    }
    return verify_signed_cookie_value(secret_, cookie_name_, cookie_value);
}

std::string session_cookie_policy::format_cookie_value(std::string_view session_id) const {
    if (!is_valid_id(session_id)) {
        throw std::invalid_argument("session ID must be 48 lowercase hexadecimal characters");
    }
    if (secret_.empty()) {
        return std::string(session_id);
    }
    return sign_cookie_value(secret_, cookie_name_, session_id);
}

cookie_options session_cookie_policy::cookie_attributes(http_scheme scheme) const {
    const bool connection_secure = is_secure_scheme(scheme);
    return cookie_options{
        .path_ = path_,
        .domain_ = domain_,
        .same_site_ = same_site_,
        .http_only_ = cookie_attribute_policy::emit,
        .secure_ = secure_.value_or(connection_secure) ? cookie_attribute_policy::emit : cookie_attribute_policy::omit,
        .partitioned_ = partitioned_,
    };
}

cookie_options session_cookie_policy::deletion_cookie_attributes(http_scheme scheme) const {
    auto attrs = cookie_attributes(scheme);
    attrs.expires_ = cookie_deletion_expires;
    return attrs;
}

std::string session_cookie_policy::generate_id() {
    std::array<char, secure_token_size> id_buffer;
    return std::string(generate_secure_token(id_buffer));
}

bool session_cookie_policy::is_valid_id(std::string_view session_id) noexcept {
    if (session_id.size() != secure_token_size) {
        return false;
    }
    for (const char ch : session_id) {
        const bool hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!hex) {
            return false;
        }
    }
    return true;
}

task<void> detail::session_access::commit(context& context_value, context_session_state& state_value, commit_target target) {
    if (!state_value.begin_commit()) {
        co_return;
    }
    try {
        if (const auto* policy_ptr = state_value.policy()) {
            const auto& policy = *policy_ptr;
            const auto scheme = context_value.connection().scheme();
            const operation_options store_options{.stop_token_ = context_value.stop_token()};
            // Session Cookie 属于明确的跨替换响应策略，只在最终交付/流提交时应用。
            // 存储成功后通过无分配移动发布完整字段，既有 commit guard 保证只持久化一次。
            auto& response = detail::context_access::response_policy(context_value);
            auto staged = response.headers().clone(1);
            // Build and validate the cookie for this transport before changing the store.
            // A failed cookie plan (e.g. SameSite=None over plain HTTP) must not revoke the old ID.
            const auto cookie_name = policy.cookie_name();
            state_value.sync_serialized_payload();
            if (const auto* cleared = state_value.cleared()) {
                detail::set_session_cookie(staged, cookie_name, "", policy.deletion_cookie_attributes(scheme));
                if (cleared->old_id_.has_value()) {
                    (void)(co_await state_value.store(context_value).destroy(*cleared->old_id_, store_options));
                }
            } else {
                auto new_id = session_cookie_policy::generate_id();
                detail::set_session_cookie(staged, cookie_name, policy.format_cookie_value(new_id), policy.cookie_attributes(scheme));
                const auto* rotated = state_value.rotate();
                auto& store = state_value.store(context_value);
                auto operation = rotated != nullptr ? store.rotate(rotated->old_id_, std::move(new_id), rotated->payload_, policy.ttl(), store_options) : store.save(std::move(new_id), state_value.persist_new()->payload_, policy.ttl(), store_options);
                if (!(co_await std::move(operation))) {
                    const http_protocol_error conflict(http_status::conflict, static_text{"session_conflict"}, "session expired or was revoked; retry with a new session");
                    if (target == commit_target::stream_or_upgrade_head) {
                        // The head transaction may proceed only on success. Its
                        // dispatch boundary renders the error before any bytes go out.
                        throw conflict;
                    }
                    co_await context_value.respond_error(http_error_view{.status_ = conflict.status(), .code_ = conflict.code(), .message_ = std::string_view(conflict.what())});
                    state_value.finish_commit();
                    co_return;
                }
            }
            response.commit_headers(std::move(staged));
        }
        state_value.finish_commit();
    } catch (...) {
        state_value.fail_commit(std::current_exception());
        throw;
    }
    co_return;
}

task<void> run_session(const session_cookie_policy& policy, session_store_resolver resolve_store, context& c, next& next_value) {
    if (!resolve_store) {
        throw std::invalid_argument("session store resolver must not be null");
    }
    return detail::context_access::operation_scope(c).attach(run_session_coro(policy, std::move(resolve_store), c, next_value));
}

task<void> run_session(const session_cookie_policy& policy, session_store& store, context& c, next& next_value) {
    return run_session(policy, session_store_resolver([&store](context&) noexcept -> session_store& {
        return store;
    }),
        c, next_value);
}

session_middleware::session_middleware(std::shared_ptr<session_store> store, const session_config& config) :
    cookie_policy_(config),
    store_(std::move(store)) {
    if (!store_) {
        throw std::invalid_argument("session store must not be null");
    }
}

session_middleware::session_middleware(const session_store_factory& store_factory, const session_config& config) :
    session_middleware(invoke_session_store_factory(store_factory), config) {}

task<void> session_middleware::invoke(context& c, next& next_value) {
    return run_session(cookie_policy_, *store_, c, next_value);
}

}  // namespace ruvia
