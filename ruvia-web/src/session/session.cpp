#include "ruvia/session.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <openssl/crypto.h>

#include "context/context_access.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/connection_info.h"
#include "ruvia/context.h"
#include "ruvia/cookie_signing.h"
#include "ruvia/crypto.h"
#include "ruvia/decimal_text.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_error.h"
#include "ruvia/http_field_syntax.h"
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
    context_session_state(const session_cookie_policy& policy, session_store_resolver resolve_store) noexcept :
        policy_(policy),
        resolve_store_(std::move(resolve_store)),
        session_(*this) {}

    context_session_state(const context_session_state&) = delete;
    context_session_state& operator=(const context_session_state&) = delete;

    [[nodiscard]] request_session& session() noexcept {
        return session_;
    }
    [[nodiscard]] session_store& store(context& c) {
        if (!cached_store_) {
            cached_store_ = resolve_store_(c);
            if (!cached_store_) {
                throw std::logic_error("session store resolver returned null");
            }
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
    void load_recognized(std::string_view id, std::string&& payload);

    template <typename text_type>
    void set(text_type&& payload);
    template <typename text_type>
    void set_entry(std::string_view key, text_type&& value);
    bool remove_entry(std::string_view key);
    void clear();
    void regenerate();

    [[nodiscard]] std::string_view id() const& noexcept {
        if (change_ == change::clear) {
            return {};
        }
        return !pending_id_.empty() ? std::string_view(pending_id_) : loaded_id_;
    }
    [[nodiscard]] std::optional<std::string_view> get_entry(std::string_view key) const&;
    [[nodiscard]] std::size_t entry_count() const;
    [[nodiscard]] bool is_empty() const noexcept {
        return raw_.empty() && entries_.empty();
    }
    [[nodiscard]] const std::string& payload() const&;
    const std::string& payload() const&& = delete;

private:
    friend struct session_access;

    enum class phase_type : unsigned char {
        active,
        committing,
        committed,
        failed
    };
    enum class change : unsigned char {
        none,
        write,
        clear
    };
    enum class payload_form : unsigned char {
        raw,
        parsed,
        dirty,
        serialized
    };

    // Literal fields borrow raw_. Only escaped or edited fields need stable
    // storage: sorting and inserting other keys must not move their SSO bytes.
    struct owned_text final {
        std::string key_;
        std::string value_;
    };
    struct entry final {
        std::string_view key_;
        std::string_view value_;
        std::unique_ptr<owned_text> owned_;
    };

    void require_mutable() const;
    void ensure_entries_parsed() const;
    void clear_payload() noexcept;
    void prepare_write_identity();

    const session_cookie_policy& policy_;
    session_store_resolver resolve_store_;
    std::shared_ptr<session_store> cached_store_;
    phase_type phase_{phase_type::active};
    std::exception_ptr failure_;
    // Borrows the request cookie for the duration of run_session. Only a
    // successful load grants authority to update, rotate or destroy this ID.
    std::string_view loaded_id_;
    std::string pending_id_;
    bool rotate_requested_{false};
    change change_{change::none};
    std::string raw_;
    mutable payload_form form_{payload_form::raw};
    mutable std::vector<entry> entries_;
    mutable std::string serialized_;
    request_session session_;
};

struct session_access final {
    class binding_guard;
    static void require_policy(const session_cookie_policy& policy) {
        if (!policy.state_) {
            throw std::invalid_argument("session cookie policy must not be empty");
        }
    }
    [[nodiscard]] static bool try_commit_sync(void* target, context& context_value);
    [[nodiscard]] static task<void> commit(void* target, context& context_value);
    enum class commit_target { buffered_response,
        stream_or_upgrade_head };
    [[nodiscard]] static task<void> commit(context& context_value, context_session_state& state_value, commit_target target);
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
    if (change_ == change::none) {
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

void context_session_state::load_recognized(std::string_view id, std::string&& payload) {
    require_mutable();
    if (change_ != change::none) {
        throw std::logic_error("session changed during store load");
    }
    loaded_id_ = id;
    raw_ = std::move(payload);
}

void context_session_state::ensure_entries_parsed() const {
    if (form_ != payload_form::raw) {
        return;
    }
    if (raw_.empty()) {
        form_ = payload_form::parsed;
        return;
    }

    // Publish only a fully validated dictionary. Reuse capacity across raw
    // replacements, but never expose a partial parse after an exception.
    std::vector<entry> parsed;
    parsed.swap(entries_);
    std::string_view input = raw_;
    std::string decoded_key;
    std::string decoded_value;
    bool ordered = true;
    bool valid = consume_json_object_members(input, 0, &decoded_key, [&](const json_string_token& key, std::string_view& remaining) {
        if (key.raw().empty()) {
            return false;
        }
        const auto value = parse_json_string(remaining, &decoded_value);
        if (!value) {
            return false;
        }
        entry item{key.raw(), value->raw(), nullptr};
        if (key.encoding() == json_string_encoding::escaped || value->encoding() == json_string_encoding::escaped) {
            item.owned_ = std::make_unique<owned_text>();
            if (key.encoding() == json_string_encoding::escaped) {
                item.owned_->key_ = std::move(decoded_key);
                item.key_ = item.owned_->key_;
            }
            if (value->encoding() == json_string_encoding::escaped) {
                item.owned_->value_ = std::move(decoded_value);
                item.value_ = item.owned_->value_;
            }
        }
        ordered = ordered && (parsed.empty() || parsed.back().key_ < item.key_);
        parsed.push_back(std::move(item));
        return true;
    });
    skip_json_whitespace(input);
    // Our own serialized maps are already in strict byte order.
    if (valid && !ordered) {
        std::ranges::sort(parsed, {}, &entry::key_);
        valid = std::ranges::adjacent_find(parsed, {}, &entry::key_) == parsed.end();
    }
    if (!valid || !input.empty()) {
        throw std::logic_error("session payload is not a valid JSON string map");
    }
    entries_.swap(parsed);
    form_ = payload_form::parsed;
}

void context_session_state::clear_payload() noexcept {
    // A stream can outlive its response head. Release the old payload now,
    // but retain the loaded ID for destruction or a later replacement.
    std::vector<entry>().swap(entries_);
    std::string().swap(raw_);
    std::string().swap(serialized_);
    pending_id_.clear();
    rotate_requested_ = false;
    form_ = payload_form::raw;
    change_ = change::clear;
}

void context_session_state::prepare_write_identity() {
    if (loaded_id_.empty()) {
        if (pending_id_.empty()) {
            pending_id_ = session_cookie_policy::generate_id();
        }
    } else if (change_ == change::clear || rotate_requested_) {
        rotate_requested_ = true;
        if (pending_id_.empty()) {
            pending_id_ = session_cookie_policy::generate_id();
        }
    }
    change_ = change::write;
}

template <typename text_type>
void context_session_state::set(text_type&& payload) {
    require_mutable();
    if (payload.empty()) {
        clear_payload();
        return;
    }
    // The input can be a slice of raw_, an edited value, or serialized_.
    raw_.assign(std::forward<text_type>(payload));
    entries_.clear();
    serialized_.clear();
    form_ = payload_form::raw;
    prepare_write_identity();
}

template <typename text_type>
void context_session_state::set_entry(std::string_view key, text_type&& value) {
    require_mutable();
    if (key.empty() || !::ruvia::is_valid_utf8(key)) {
        throw std::invalid_argument("session key must be non-empty valid UTF-8");
    }
    if (!::ruvia::is_valid_utf8(value)) {
        throw std::invalid_argument("session value must be valid UTF-8");
    }
    ensure_entries_parsed();
    const auto it = std::ranges::lower_bound(entries_, key, {}, &entry::key_);
    if (it == entries_.end() || it->key_ != key) {
        entry item;
        item.owned_ = std::make_unique<owned_text>();
        // key may borrow the string being transferred as value.
        item.owned_->key_.assign(key);
        item.owned_->value_.assign(std::forward<text_type>(value));
        item.key_ = item.owned_->key_;
        item.value_ = item.owned_->value_;
        entries_.insert(it, std::move(item));
    } else if (it->value_ != value) {
        if (!it->owned_) {
            it->owned_ = std::make_unique<owned_text>();
        }
        it->owned_->value_.assign(std::forward<text_type>(value));
        it->value_ = it->owned_->value_;
    }
    // Even an equal-value write refreshes the session and requests serialization.
    prepare_write_identity();
    form_ = payload_form::dirty;
}

bool context_session_state::remove_entry(std::string_view key) {
    require_mutable();
    if (key.empty() || is_empty()) {
        return false;
    }
    ensure_entries_parsed();
    const auto it = std::ranges::lower_bound(entries_, key, {}, &entry::key_);
    if (it == entries_.end() || it->key_ != key) {
        return false;
    }
    if (entries_.size() == 1) {
        clear_payload();
    } else {
        entries_.erase(it);
        prepare_write_identity();
        form_ = payload_form::dirty;
    }
    return true;
}

void context_session_state::clear() {
    require_mutable();
    clear_payload();
}

void context_session_state::regenerate() {
    require_mutable();
    if (loaded_id_.empty()) {
        if (change_ == change::write) {
            pending_id_ = session_cookie_policy::generate_id();
        }
        return;
    }
    if (change_ == change::clear || is_empty()) {
        pending_id_.clear();
        rotate_requested_ = false;
        change_ = change::clear;
        return;
    }
    pending_id_ = session_cookie_policy::generate_id();
    rotate_requested_ = true;
    change_ = change::write;
}

std::optional<std::string_view> context_session_state::get_entry(std::string_view key) const& {
    if (key.empty() || is_empty()) {
        return std::nullopt;
    }
    ensure_entries_parsed();
    const auto it = std::ranges::lower_bound(entries_, key, {}, &entry::key_);
    if (it == entries_.end() || it->key_ != key) {
        return std::nullopt;
    }
    return it->value_;
}

std::size_t context_session_state::entry_count() const {
    if (is_empty()) {
        return 0;
    }
    ensure_entries_parsed();
    return entries_.size();
}

const std::string& context_session_state::payload() const& {
    if (form_ == payload_form::dirty) {
        // Leave raw_ intact: unchanged keys and values still point into it.
        // Six punctuation bytes per pair, plus the final closing brace.
        std::size_t size = 1;
        for (const auto& item : entries_) {
            size = saturating_add(saturating_add(size, std::size_t{6}), saturating_add(item.key_.size(), item.value_.size()));
        }
        serialized_.clear();
        serialized_.reserve(size);
        serialized_.push_back('{');
        for (const auto& item : entries_) {
            if (serialized_.size() != 1) {
                serialized_.push_back(',');
            }
            append_json_string(serialized_, item.key_);
            serialized_.push_back(':');
            append_json_string(serialized_, item.value_);
        }
        serialized_.push_back('}');
        form_ = payload_form::serialized;
    }
    return form_ == payload_form::serialized ? serialized_ : raw_;
}

namespace {

[[nodiscard]] context_response_state& require_unbound_session_response_state(context& context_value) {
    if (try_session(context_value) != nullptr) {
        throw std::logic_error("session middleware is already bound");
    }
    return context_access::response_state(context_value);
}

}  // namespace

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

request_session* try_session(buffered_context& c) noexcept {
    const auto* binding = c.state().try_get<detail::session_state_binding>();
    return binding != nullptr ? binding->session_ : nullptr;
}

const request_session* try_session(const buffered_context& c) noexcept {
    const auto* binding = c.state().try_get<detail::session_state_binding>();
    return binding != nullptr ? binding->session_ : nullptr;
}

request_session* try_session(stream_context& c) noexcept {
    const auto* binding = c.state().try_get<detail::session_state_binding>();
    return binding != nullptr ? binding->session_ : nullptr;
}

const request_session* try_session(const stream_context& c) noexcept {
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

request_session& session(buffered_context& c) {
    if (auto* const found = try_session(c)) {
        return *found;
    }
    throw std::logic_error("session capability is not bound for this request");
}

const request_session& session(const buffered_context& c) {
    if (const auto* const found = try_session(c)) {
        return *found;
    }
    throw std::logic_error("session capability is not bound for this request");
}

request_session& session(stream_context& c) {
    if (auto* const found = try_session(c)) {
        return *found;
    }
    throw std::logic_error("session capability is not bound for this request");
}

const request_session& session(const stream_context& c) {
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
    if (!source_value.secret_.empty() && (source_value.secret_.size() < min_hmac_sha256_secret_bytes || source_value.secret_.size() > hmac_max_input_size)) {
        throw std::invalid_argument("session secret must be at least 32 bytes and within HMAC input limit");
    }
    if (!source_value.previous_secret_.empty()) {
        if (source_value.secret_.empty()) {
            throw std::invalid_argument("session previous_secret_ requires a primary secret_");
        }
        if (source_value.previous_secret_.size() < min_hmac_sha256_secret_bytes || source_value.previous_secret_.size() > hmac_max_input_size) {
            throw std::invalid_argument("session previous_secret_ must be at least 32 bytes and within HMAC input limit");
        }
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

[[nodiscard]] task<void> run_session_coro(session_cookie_policy policy, session_store_resolver resolve_store, context& c, next& next_value) {
    detail::context_session_state state_value(policy, std::move(resolve_store));
    const detail::session_access::binding_guard binding(c, state_value);
    // A repeated session cookie is treated as absent: loading either occurrence
    // would let an injected cookie fixate or shadow the session.
    const auto cookie = c.request().unique_cookie(policy.cookie_name());
    if (cookie.status_ == unique_lookup_status::found) {
        if (const auto verified_id = policy.verify_cookie_id(cookie.value_)) {
            auto stored = co_await state_value.store(c).load(std::string(*verified_id), {.stop_token_ = c.stop_token()});
            if (stored) {
                state_value.load_recognized(*verified_id, std::move(*stored));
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

std::string session_config::generate_secret() {
    return generate_secret_bytes(min_hmac_sha256_secret_bytes);
}

struct session_cookie_policy::state final {
    explicit state(const session_config& config) :
        cookie_name_(validate_cookie_config(config).cookie_name_),
        ttl_(config.ttl_),
        path_(config.path_),
        domain_(config.domain_),
        same_site_(config.same_site_),
        secure_(config.secure_),
        partitioned_(config.partitioned_),
        secret_(config.secret_),
        previous_secret_(config.previous_secret_) {}

    ~state() {
        if (!secret_.empty()) {
            OPENSSL_cleanse(secret_.data(), secret_.size());
        }
        if (!previous_secret_.empty()) {
            OPENSSL_cleanse(previous_secret_.data(), previous_secret_.size());
        }
    }

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    std::string cookie_name_;
    std::chrono::seconds ttl_;
    std::string path_;
    std::string domain_;
    cookie_same_site same_site_;
    std::optional<bool> secure_;
    cookie_attribute_policy partitioned_;
    std::string secret_;
    std::string previous_secret_;
};

session_cookie_policy::session_cookie_policy(const session_config& config) :
    state_(std::make_shared<const state>(config)) {}

std::string_view session_cookie_policy::cookie_name() const& noexcept {
    return state_->cookie_name_;
}

std::chrono::seconds session_cookie_policy::ttl() const noexcept {
    return state_->ttl_;
}

std::optional<std::string_view> session_cookie_policy::verify_cookie_id(borrowed_text cookie_value_input) const {
    const std::string_view cookie_value = cookie_value_input.view();
    if (state_->secret_.empty()) {
        return is_valid_id(cookie_value) ? std::optional<std::string_view>(cookie_value) : std::nullopt;
    }
    // Only the exact signed shape reaches the HMAC: an oversized or malformed
    // cookie from the peer costs neither an allocation nor a signature.
    if (cookie_value.size() != signed_session_cookie_size || !is_valid_id(cookie_value.substr(0, secure_token_size))) {
        return std::nullopt;
    }
    return verify_signed_cookie_value(state_->secret_, state_->cookie_name_, cookie_value, state_->previous_secret_);
}

std::string session_cookie_policy::format_cookie_value(std::string_view session_id) const {
    if (!is_valid_id(session_id)) {
        throw std::invalid_argument("session ID must be 48 lowercase hexadecimal characters");
    }
    if (state_->secret_.empty()) {
        return std::string(session_id);
    }
    return sign_cookie_value(state_->secret_, state_->cookie_name_, session_id);
}

cookie_options session_cookie_policy::cookie_attributes(http_scheme scheme) const {
    const bool connection_secure = is_secure_scheme(scheme);
    return cookie_options{
        .path_ = state_->path_,
        .domain_ = state_->domain_,
        .same_site_ = state_->same_site_,
        .http_only_ = cookie_attribute_policy::emit,
        .secure_ = state_->secure_.value_or(connection_secure) ? cookie_attribute_policy::emit : cookie_attribute_policy::omit,
        .partitioned_ = state_->partitioned_,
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
        const auto& policy = state_value.policy_;
        const auto loaded_id = state_value.loaded_id_;
        const auto scheme = context_value.transport().connection().scheme();
        const operation_options store_options{.stop_token_ = context_value.stop_token()};
        // Validate the cookie before changing the store. Publish its headers
        // only after the store accepts the write.
        auto& headers = detail::context_access::response_state(context_value).policy();
        auto staged = headers.stage(1);
        const auto cookie_name = policy.cookie_name();
        if (state_value.change_ == context_session_state::change::clear) {
            staged.set_cookie(set_cookie_plan(cookie_name, "", policy.deletion_cookie_attributes(scheme)));
            if (!loaded_id.empty()) {
                (void)(co_await state_value.store(context_value).destroy(std::string(loaded_id), store_options));
            }
        } else {
            const auto& payload = state_value.payload();
            auto& store = state_value.store(context_value);
            std::optional<task<bool>> operation;
            if (loaded_id.empty()) {
                if (state_value.pending_id_.empty()) {
                    state_value.pending_id_ = session_cookie_policy::generate_id();
                }
                const auto cookie = policy.format_cookie_value(state_value.pending_id_);
                staged.set_cookie(set_cookie_plan(cookie_name, cookie, policy.cookie_attributes(scheme)));
                operation.emplace(store.save(std::string(state_value.pending_id_), payload, policy.ttl(), store_options));
            } else if (state_value.rotate_requested_) {
                if (state_value.pending_id_.empty()) {
                    state_value.pending_id_ = session_cookie_policy::generate_id();
                }
                const auto cookie = policy.format_cookie_value(state_value.pending_id_);
                staged.set_cookie(set_cookie_plan(cookie_name, cookie, policy.cookie_attributes(scheme)));
                operation.emplace(store.rotate(std::string(loaded_id), std::string(state_value.pending_id_), payload, policy.ttl(), store_options));
            } else {
                const auto cookie = policy.format_cookie_value(loaded_id);
                staged.set_cookie(set_cookie_plan(cookie_name, cookie, policy.cookie_attributes(scheme)));
                operation.emplace(store.update(std::string(loaded_id), payload, policy.ttl(), store_options));
            }
            if (!(co_await std::move(*operation))) {
                const http_protocol_error conflict(http_status::conflict, static_text{"session_conflict"}, "session expired or was revoked; retry with a new session");
                if (target == commit_target::stream_or_upgrade_head) {
                    // Let the head transaction render the failure before sending bytes.
                    throw conflict;
                }
                co_await context_value.response().respond_error(http_error_view{.status_ = conflict.status(), .code_ = conflict.code(), .message_ = std::string_view(conflict.what())});
                state_value.finish_commit();
                co_return;
            }
        }
        headers.commit(std::move(staged));
        state_value.finish_commit();
    } catch (...) {
        state_value.fail_commit(std::current_exception());
        throw;
    }
    co_return;
}

task<void> run_session(session_cookie_policy policy, session_store_resolver resolve_store, context& c, next& next_value) {
    detail::session_access::require_policy(policy);
    if (!resolve_store) {
        throw std::invalid_argument("session store resolver must not be null");
    }
    return detail::context_access::capability_scope(c).attach(run_session_coro(std::move(policy), std::move(resolve_store), c, next_value));
}

task<void> run_session(session_cookie_policy policy, session_store& store, context& c, next& next_value) {
    std::shared_ptr<session_store> borrowed(std::shared_ptr<void>{}, &store);
    return run_session(std::move(policy), session_store_resolver([borrowed = std::move(borrowed)](context&) noexcept -> std::shared_ptr<session_store> {
        return borrowed;
    }),
        c, next_value);
}

struct session_middleware::state final {
    state(std::shared_ptr<session_store> store, const session_config& config) :
        cookie_policy_(config),
        store_(std::move(store)) {
        if (!store_) {
            throw std::invalid_argument("session store must not be null");
        }
    }

    state(session_store_resolver resolve_store, const session_config& config) :
        cookie_policy_(config),
        resolver_(resolve_store ? std::make_shared<const session_store_resolver>(std::move(resolve_store)) : nullptr) {
        if (!resolver_) {
            throw std::invalid_argument("session store resolver must not be null");
        }
    }

    state(const state&) = delete;
    state& operator=(const state&) = delete;

    session_cookie_policy cookie_policy_;
    std::shared_ptr<session_store> store_;
    std::shared_ptr<const session_store_resolver> resolver_;
};

session_middleware::session_middleware(std::shared_ptr<session_store> store, const session_config& config) :
    state_(std::make_shared<const state>(std::move(store), config)) {}

session_middleware::session_middleware(session_store_resolver resolve_store, const session_config& config) :
    state_(std::make_shared<const state>(std::move(resolve_store), config)) {}

task<void> session_middleware::invoke(context& c, next& next_value) const {
    if (!state_) {
        throw std::logic_error("moved-from session_middleware cannot be invoked");
    }
    if (state_->store_) {
        auto store = state_->store_;
        return run_session(state_->cookie_policy_, session_store_resolver([store = std::move(store)](context&) noexcept -> std::shared_ptr<session_store> {
            return store;
        }),
            c, next_value);
    }
    const auto resolver = state_->resolver_;
    return run_session(state_->cookie_policy_, session_store_resolver([resolver](context& req) -> std::shared_ptr<session_store> {
        return (*resolver)(req);
    }),
        c, next_value);
}

}  // namespace ruvia
