#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include <tl/expected.hpp>

#include "context/context_access.h"
#include "context/response_coding_policy.h"
#include "file/response_file.h"
#include "file/static_root_index.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/detail/http_digest_fields.h"
#include "ruvia/detail/http_multipart_ranges.h"
#include "ruvia/detail/parsed_http_date.h"
#include "ruvia/detail/response_header_batch.h"
#include "ruvia/http_cache.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_date.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_range.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/static_root.h"
#include "ruvia/task.h"
#include "ruvia/utf8.h"
#include "server/connection/connection_lifecycle.h"
#include "server/server_options.h"

namespace ruvia {

namespace {

// Copies the file a borrowed path names into `output` in NUL-terminated
// native form: a borrowed std::filesystem::path's native string as is, text
// terminated and, on Windows, widened. Reject empty paths, embedded NULs and
// malformed UTF-8 in the text form.
[[nodiscard]] bool assign_native_file_path(borrowed_file_path path, http_native_path_string& output) {
    if (const auto native = path.native(); !native.empty()) {
        if (native.find(http_native_path_char{}) != http_native_path_view::npos) {
            return false;
        }
        output.assign(native);
        return true;
    }
    const auto text = path.text();
    if (text.empty()) {
        return false;
    }
#if defined(_WIN32)
    if (text.find('\0') != std::string_view::npos || !std::in_range<int>(text.size())) {
        return false;
    }
    const auto text_length = static_cast<int>(text.size());
    const auto wide_length = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), text_length, nullptr, 0);
    if (wide_length <= 0) {
        return false;
    }
    output.resize(static_cast<std::size_t>(wide_length));
    if (::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), text_length, output.data(), wide_length) != wide_length) {
        return false;
    }
#else
    for (std::size_t index = 0; index < text.size();) {
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte == 0) {
            return false;
        }
        if (byte < 0x80) {
            ++index;
            continue;
        }
        const auto sequence = scan_utf8_sequence(text, index);
        if (!sequence.well_formed_) {
            return false;
        }
        index += sequence.length_;
    }
    output.assign(text.data(), text.size());
#endif
    return true;
}

inline constexpr std::size_t file_response_header_reserve = 7;

[[nodiscard]] constexpr http_error_view static_file_changed_error() noexcept {
    return {.status_ = ruvia::http_status::internal_server_error, .code_ = "static_file_changed", .message_ = "static file changed since its index was built"};
}

[[nodiscard]] constexpr http_error_view invalid_static_file_path_error() noexcept {
    return {.status_ = ruvia::http_status::forbidden, .code_ = "invalid_path", .message_ = "invalid static file path"};
}

// context::file's open, run on the blocking pool. The path travels with it in
// the synchronized process resource -- an abandoned open frees it on the pool
// thread -- and comes back with the opened file, so the response is framed
// from the same copy.
struct opened_file_path final {
    http_native_path_string path_;
    detail::opened_response_file file_{};
    std::error_code error_{};
};

// Runs a file response's open (and, for an indexed file, its identity check)
// on the worker's blocking pool, never on the worker. The wait is bounded like
// the body reads the transport waits on later: the server write_timeout_ and
// the request's stop token. An abandoned open keeps running on the pool and
// frees what it owns there.
template <typename open_type>
[[nodiscard]] task<blocking_result<std::invoke_result_t<open_type&>>> run_file_open(context& context_value, open_type open) {
    return run_blocking(context_value.worker(), std::move(open), {.timeout_ = detail::context_access::services(context_value).file_io_timeout(), .stop_token_ = context_value.stop_token()});
}

// The open's value, or a typed error info when the open could not complete
// after logging a real fault (missing blocking pool, stalled open) to the
// connection failure outlet. Callable exceptions rethrow unchanged.
template <typename value_type>
[[nodiscard]] tl::expected<value_type, http_error_view> take_file_open(context& context_value, blocking_result<value_type>&& result) {
    if (!result.completed() && !result.failed()) {
        const auto failure = detail::response_file_failure::read_not_completed(result.status());
        detail::context_access::services(context_value).connection_failure().invoke(detail::context_access::services(context_value).remote_address(), failure.fault());
        const auto err = failure.response_error();
        return tl::unexpected(http_error_view{.status_ = err.status(), .code_ = err.code(), .message_ = err.message()});
    }
    return std::move(result).take_value();
}

// Both direct and indexed opens transfer their path with the opened handle.
class file_response_path final {
public:
    file_response_path(http_native_path_string path, http_response_file_identity identity, http_response_file_descriptor opened) :
        path_(std::move(path)),
        identity_(identity),
        opened_(std::move(opened)) {
        if (!opened_) {
            throw std::logic_error("file response has no opened handle");
        }
    }

    void set_body(http_response& response, std::uint64_t size, std::uint64_t offset, std::uint64_t length) {
        response.external_body(detail::make_response_file_external_body(std::move(path_), http_file_slice{.size_ = size, .offset_ = offset, .length_ = length}, identity_, std::move(opened_)));
    }

    void set_multipart_body(http_response& response, std::uint64_t size, http_multipart_byte_range_plan&& plan) {
        response.body(detail::make_multipart_file_body_sequence(std::move(path_), size, identity_, std::move(plan), std::move(opened_)));
    }

private:
    http_native_path_string path_;
    http_response_file_identity identity_;
    http_response_file_descriptor opened_;
};

class file_response_body_source final {
public:
    [[nodiscard]] static file_response_body_source file(file_response_path path) {
        return file_response_body_source(std::move(path));
    }

    [[nodiscard]] static file_response_body_source bytes_value(const std::shared_ptr<const std::string>& bytes_value) noexcept {
        return file_response_body_source(bytes_value);
    }

    void set_body(http_response& response, std::uint64_t size, std::uint64_t offset, std::uint64_t length) {
        if (auto* path = std::get_if<file_response_path>(&value_)) {
            path->set_body(response, size, offset, length);
            return;
        }
        const auto& owner = *std::get<const std::shared_ptr<const std::string>*>(value_);
        const std::string_view bytes_value(*owner);
        if (offset > bytes_value.size() || length > bytes_value.size() - offset) {
            throw std::logic_error("static memory response slice is out of range");
        }
        if (offset == 0 && length == bytes_value.size()) {
            response.fixed_representation_body(owner);
        } else {
            // Do not pin an entire old file version to serve a small range.
            response.fixed_representation_body(std::string(bytes_value.substr(static_cast<std::size_t>(offset), static_cast<std::size_t>(length))));
        }
    }

    void set_full_body(http_response& response, std::uint64_t size) {
        set_body(response, size, 0, size);
    }

    void set_multipart_body(http_response& response, std::uint64_t size, const detail::http_multipart_ranges& input) {
        if (auto* path = std::get_if<file_response_path>(&value_)) {
            auto plan = make_http_multipart_byte_range_plan(input.ranges_, size, input.media_type_, input.boundary_);
            response.header("Content-Type", plan.content_type());
            path->set_multipart_body(response, size, std::move(plan));
            return;
        }
        const auto& bytes = **std::get<const std::shared_ptr<const std::string>*>(value_);
        detail::set_buffered_multipart_ranges(response, bytes, input);
    }

private:
    explicit file_response_body_source(file_response_path path) noexcept :
        value_(std::move(path)) {}

    explicit file_response_body_source(const std::shared_ptr<const std::string>& bytes_value) noexcept :
        value_(&bytes_value) {}

    std::variant<file_response_path, const std::shared_ptr<const std::string>*> value_;
};

// What one file response describes: which bytes, when they last changed, and
// the policy the serving route attached to them. Fifteen positional arguments
// at a call site said none of that; designated initializers do. It is known
// before any file is opened, so the response plan is too.
struct file_response_source final {
    std::uint64_t size_{0};
    std::uint64_t modified_token_{0};
    std::time_t modified_seconds_{0};
    // What a computed ETag digests when none was precomputed.
    http_response_file_identity identity_{http_response_file_identity::unchecked()};
    // Never empty: the caller's type, the index entry's, or the one guessed
    // from the path.
    std::string_view content_type_;
    std::string_view cache_control_;
    static_range_request_policy range_requests_{static_range_request_policy::ignore};
    static_response_validator_policy response_validators_{static_response_validator_policy::omit};
    std::string_view precomputed_etag_;
    std::string_view precomputed_last_modified_;
    http_content_coding content_coding_{http_content_coding::identity};
    bool negotiates_encoding_{false};
};

// The selected representation's effective validators and the defaults to
// add to the response. Explicit validators are forwarded with the caller's
// other headers and are not generated a second time.
struct file_validators final {
    std::string_view etag_;
    std::optional<detail::parsed_http_date> modified_;
    std::string_view generated_etag_;
    std::string_view generated_last_modified_;
};

[[nodiscard]] file_validators compute_file_validators(const file_response_source& source_value, http_response& head, std::optional<std::time_t> clock_reference, std::array<char, detail::static_file_etag_size>& etag_storage, std::array<char, http_imf_fixdate_size>& last_modified_storage) {
    file_validators validators;
    const bool emit = source_value.response_validators_ == static_response_validator_policy::emit;
    // RFC 9110 §8.8.2.1: cap both the advertised and effective validator
    // at the exact origination date, even when it is a leap second.
    const auto date = head.header("Date");
    auto origin = date ? detail::parse_http_date_fields(*date, clock_reference) : std::nullopt;
    const bool use_date_field = origin && date->size() == http_imf_fixdate_size;
    if (!origin && clock_reference) {
        origin = detail::parsed_http_date{*clock_reference};
    }
    const auto supplied = head.header("Last-Modified");
    if (supplied) {
        validators.modified_ = detail::parse_http_date_fields(*supplied, clock_reference);
    } else if (origin) {
        validators.modified_ = detail::parsed_http_date{source_value.modified_seconds_};
    }
    if (validators.modified_ && origin) {
        const bool capped = *validators.modified_ > *origin;
        if (capped) {
            validators.modified_ = origin;
        }
        if (capped || !supplied) {
            std::string_view value;
            if (capped && use_date_field) {
                // Subsequent response-header edits can invalidate Date's view.
                date->copy(last_modified_storage.data(), last_modified_storage.size());
                value = std::string_view(last_modified_storage.data(), last_modified_storage.size());
            } else if (!capped && !source_value.precomputed_last_modified_.empty()) {
                value = source_value.precomputed_last_modified_;
            } else if (const auto formatted = format_http_date(validators.modified_->seconds_)) {
                if (emit || supplied) {
                    last_modified_storage = *formatted;
                    value = std::string_view(last_modified_storage.data(), last_modified_storage.size());
                }
            } else {
                validators.modified_.reset();
            }
            if (supplied && !value.empty()) {
                head.header("Last-Modified", value);
            } else if (emit) {
                validators.generated_last_modified_ = value;
            }
        }
    }
    if (const auto etag = head.header("ETag")) {
        if (source_value.content_coding_ == http_content_coding::identity || is_weak_http_entity_tag(*etag)) {
            validators.etag_ = *etag;
            return validators;
        }
        // The original file's strong tag cannot validate different coded
        // bytes. Use the variant's tag for both preconditions and emission
        // (RFC 9110 §§8.8.3.3, 13.1.5), or no tag when generation is off.
        head.remove_header("ETag");
    }
    if (emit) {
        if (source_value.precomputed_etag_.empty()) {
            etag_storage = detail::format_static_file_snapshot_etag(source_value.size_, source_value.modified_token_, source_value.identity_);
            validators.generated_etag_ = std::string_view(etag_storage.data(), etag_storage.size());
        } else {
            validators.generated_etag_ = source_value.precomputed_etag_;
        }
        validators.etag_ = validators.generated_etag_;
    }

    return validators;
}

[[nodiscard]] http_representation_response_plan plan_file_representation(const context& context_value, const file_response_source& source_value, const file_validators& validators, const http_response& head, std::optional<std::time_t> clock_reference) {
    bool content_coded = source_value.content_coding_ != http_content_coding::identity;
    if (!content_coded && head.header("Content-Encoding").has_value()) {
        const auto coding = parse_http_content_coding_headers(head.headers());
        // A valid extension coding still changes the byte sequence even if
        // it is not one of the framework's own codecs.
        content_coded = !coding.codings().empty() || coding.unsupported() != nullptr;
    }
    return plan_http_representation_response(detail::context_access::request(context_value),
        http_selected_representation_metadata{
            .length_ = source_value.size_,
            .etag_ = validators.etag_,
            .last_modified_ = validators.modified_ ? std::optional(validators.modified_->seconds_) : std::nullopt,
            // Neither filesystem metadata nor a supplied date establishes
            // that the representation changed at most once in that second.
            .strong_date_validator_ = false,
            .content_coded_ = content_coded,
            .last_modified_leap_second_ = validators.modified_ && validators.modified_->leap_second_,
        },
        http_representation_response_options{
            .normal_status_ = head.status(),
            .range_policy_ = source_value.range_requests_ == static_range_request_policy::honor ? http_range_request_policy::honor_byte_ranges : http_range_request_policy::ignore,
            .rfc850_date_reference_ = clock_reference,
        });
}

enum class file_delivery : std::uint8_t { metadata_only,
    head,
    content };

// The validators and the RFC 9110 response one file response's request
// selects, decided from the source alone, before any file is opened. The
// validator views may borrow this object's storage, so it stays where it was
// built.
class file_response_plan final {
public:
    file_response_plan(const context& context_value, const file_response_source& source_value, http_response& head, std::optional<std::time_t> clock_reference = detail::current_http_date_seconds()) :
        validators_(compute_file_validators(source_value, head, clock_reference, etag_storage_, last_modified_storage_)),
        representation_(plan_file_representation(context_value, source_value, validators_, head, clock_reference)),
        head_(detail::context_access::request(context_value).known_method() == http_known_method::head) {}

    file_response_plan(const file_response_plan&) = delete;
    file_response_plan& operator=(const file_response_plan&) = delete;
    file_response_plan(file_response_plan&&) = delete;
    file_response_plan& operator=(file_response_plan&&) = delete;

    [[nodiscard]] const file_validators& validators() const noexcept {
        return validators_;
    }

    [[nodiscard]] const http_representation_response_plan& representation() const noexcept {
        return representation_;
    }

    // HEAD still publishes the file descriptor, unlike a 304, 412 or 416.
    // Neither causes a transport read, so the open must check the identity.
    [[nodiscard]] file_delivery delivery() const noexcept {
        if (representation_.precondition_failed() || representation_.not_modified() || representation_.range_unsatisfiable()) {
            return file_delivery::metadata_only;
        }
        return head_ ? file_delivery::head : file_delivery::content;
    }

private:
    std::array<char, detail::static_file_etag_size> etag_storage_{};
    std::array<char, http_imf_fixdate_size> last_modified_storage_{};
    file_validators validators_;
    http_representation_response_plan representation_;
    bool head_;
};

// Which representation metadata a response repeats. RFC 9110 15.4.5: a 304
// carries the validators and cache-guiding fields a 200 would, but no other
// representation metadata; Last-Modified guides the cache update only when no
// ETag is sent. RFC 9110 15.3.7: a 206 answering a matched If-Range SHOULD NOT
// repeat representation fields beyond the required ones (ETag, Cache-Control,
// Content-Range or the multipart Content-Type), because the client already
// holds them. Content-Encoding stays: it names the coding of the bytes this
// message carries, and the response coding policy reads it to keep a
// precompressed variant acceptable to a client that refuses identity.
// Our 416 carries an empty error body, not the file's representation
// (RFC 9110 §§6.4.1, 8.2). Keep Content-Range, validators and cache fields.
enum class file_header_set : std::uint8_t {
    full,
    if_range_partial,
    not_modified,
    range_unsatisfied,
};

void add_file_headers(http_response& response, const file_response_source& source_value, const file_validators& validators, file_header_set header_set = file_header_set::full, bool emit_content_type = true) {
    const bool full = header_set == file_header_set::full;
    const bool carries_content = header_set == file_header_set::full || header_set == file_header_set::if_range_partial;
    response.reserve_headers(file_response_header_reserve);
    if (full && emit_content_type) {
        response.header("Content-Type", source_value.content_type_);
    }
    if (!source_value.cache_control_.empty()) {
        response.header("Cache-Control", source_value.cache_control_);
    }
    // A precompressed variant carries the original Content-Type with the
    // encoding declared here.
    if (carries_content && source_value.content_coding_ != http_content_coding::identity) {
        response.header("Content-Encoding", http_content_coding_token(source_value.content_coding_));
    }
    if (header_set != file_header_set::not_modified && source_value.range_requests_ == static_range_request_policy::honor) {
        response.header("Accept-Ranges", "bytes");
    }
    if (!validators.generated_etag_.empty()) {
        response.header("ETag", validators.generated_etag_);
    }
    if ((full || header_set == file_header_set::range_unsatisfied) && !validators.generated_last_modified_.empty()) {
        response.header("Last-Modified", validators.generated_last_modified_);
    }
}

[[nodiscard]] file_header_set partial_file_header_set(const http_representation_response_plan& plan) noexcept {
    return plan.authorized_by_if_range() ? file_header_set::if_range_partial : file_header_set::full;
}

// `head` carries the caller's response_options; its fields apply over the file
// fields, and `status_code` is the status the plan settled.
void apply_file_response_state(http_response&& head, const file_response_source& source_value, http_response& response, http_status_code status_code) {
    response.status(status_code);
    if (!head.headers().empty()) {
        detail::http_response_header_batch_access::apply_owned(response, std::move(head).take_headers());
    }
    // Declare the negotiation dimension after context response metadata is
    // applied. A caller-provided Vary value must be merged, not allowed to
    // overwrite Accept-Encoding and make differently encoded variants share
    // one cache entry (RFC 9110 12.5.5 / RFC 9111 4.1). context::file does no
    // Accept-Encoding negotiation and stays Vary-free.
    if (source_value.negotiates_encoding_) {
        response.add_vary_token("Accept-Encoding");
    }
}

[[nodiscard]] http_response make_not_modified_response(http_response&& head, const file_response_source& source_value, const file_validators& validators, http_status_code status_code) {
    http_response response;
    add_file_headers(response, source_value, validators, file_header_set::not_modified);
    apply_file_response_state(std::move(head), source_value, response, status_code);
    return response;
}

[[nodiscard]] http_response make_full_file_response(http_response&& head, const file_response_source& source_value, file_response_body_source& body, const file_validators& validators, http_status_code status_code) {
    http_response response;
    add_file_headers(response, source_value, validators);
    body.set_full_body(response, source_value.size_);
    apply_file_response_state(std::move(head), source_value, response, status_code);
    return response;
}

[[nodiscard]] http_response make_multipart_response(http_response&& head, const file_response_source& source_value, file_response_body_source& body, const file_validators& validators, const http_byte_range_set& ranges, file_header_set header_set) {
    std::array<char, secure_token_size> boundary_token;
    const auto token = generate_secure_token(boundary_token);
    http_response response;
    add_file_headers(response, source_value, validators, header_set, false);
    apply_file_response_state(std::move(head), source_value, response, http_status::partial_content);
    const detail::http_multipart_ranges input{
        .ranges_ = ranges,
        .media_type_ = response.header("Content-Type").value_or(source_value.content_type_),
        .boundary_ = token,
    };
    body.set_multipart_body(response, source_value.size_, input);

    return response;
}

// Filter the original file's metadata before applying caller fields. Length
// follows the message bytes (except HEAD); representation digests survive
// slicing, but not substitution of a different representation.
void filter_file_headers(http_response& head, const file_response_source& source, const file_response_plan& planned) {
    const auto& plan = planned.representation();
    const bool unsatisfied = plan.range_unsatisfiable();
    const bool if_range = plan.authorized_by_if_range();
    const bool multipart = plan.multipart_ranges() != nullptr;
    const auto* range = plan.partial();
    const bool replaced = unsatisfied || source.content_coding_ != http_content_coding::identity;
    const bool resized = replaced || multipart || (range && range->length_ != source.size_);
    const bool omit_content_digest = resized || planned.delivery() == file_delivery::head;
    if (!omit_content_digest && !if_range) {
        return;
    }
    editable_http_headers(head).remove_if([=](std::string_view name) noexcept {
        const auto is = [name](std::string_view field) noexcept {
            return http_ascii_equals_ignore_case(name, field);
        };
        if (resized && is("Content-Length")) {
            return true;
        }
        if ((unsatisfied || if_range) && (is("Content-Language") || (!multipart && is("Content-Type")))) {
            return true;
        }
        // A 416 describes an empty error, not a download of the file (§8.7).
        // A 206 must keep Content-Location even after If-Range (§15.3.7).
        if (unsatisfied && (is("Content-Location") || is("Content-Disposition"))) {
            return true;
        }
        if (((unsatisfied || multipart) && is("Content-Encoding")) || (multipart && is("Content-Range")) || (if_range && is("Last-Modified"))) {
            return true;
        }
        const auto scope = detail::http_digest_field(name);
        return (omit_content_digest && scope == detail::http_digest_scope::content) || (replaced && scope == detail::http_digest_scope::representation);
    });
}

// Builds the response `planned` selected. An indexed file behind a response
// that sends none of its bytes was already checked by its open.
[[nodiscard]] tl::expected<http_response, http_error_view> make_file_response(http_response&& head, const file_response_source& source_value, file_response_body_source& body, const file_response_plan& planned) {
    const auto& validators = planned.validators();
    const auto& plan = planned.representation();
    if (plan.precondition_failed()) {
        return tl::unexpected(http_error_view{.status_ = plan.status(), .code_ = "precondition_failed", .message_ = "file precondition failed"});
    }
    if (plan.not_modified()) {
        sanitize_http_304_response_headers(head);
        return make_not_modified_response(std::move(head), source_value, validators, plan.status());
    }
    if (!head.headers().empty()) {
        filter_file_headers(head, source_value, planned);
    }
    if (plan.range_unsatisfiable()) {
        http_response response;
        add_file_headers(response, source_value, validators, file_header_set::range_unsatisfied);
        apply_file_response_state(std::move(head), source_value, response, plan.status());
        response.content_range_unsatisfied(source_value.size_);
        return response;
    }
    if (const auto* ranges = plan.multipart_ranges()) {
        return make_multipart_response(std::move(head), source_value, body, validators, *ranges, partial_file_header_set(plan));
    }
    if (const auto* range = plan.partial()) {
        http_response response;
        add_file_headers(response, source_value, validators, partial_file_header_set(plan));
        body.set_body(response, source_value.size_, range->offset_, range->length_);
        apply_file_response_state(std::move(head), source_value, response, plan.status());
        response.content_range(http_content_range_spec{.offset_ = range->offset_, .length_ = range->length_, .total_ = source_value.size_});
        return response;
    }
    return make_full_file_response(std::move(head), source_value, body, validators, plan.status());
}

[[nodiscard]] constexpr http_error_view file_not_found_error() noexcept {
    return {.status_ = ruvia::http_status::not_found, .code_ = "not_found", .message_ = "file not found"};
}

// The cold task owns the path and any explicit content type.
[[nodiscard]] task<http_response> serve_file(detail::response_builder builder, http_native_path_string native_path, std::string content_type, http_response head) {
    auto& context_value = builder.context_;
    const auto content_type_value = content_type.empty() ? detail::guess_static_file_content_type_from_path_view(http_native_path_view(native_path)) : std::string_view(content_type);
    // Open once, on the blocking pool: the response is framed from this
    // handle's metadata, and the body comes from the same handle, so no path
    // is resolved twice.
    // Finish constructing the cold task before suspension for MSVC LTCG's
    // coroutine tail transfer; no open callable is live in the await expression.
    auto opening = run_file_open(context_value, [path = std::move(native_path)]() mutable {
        opened_file_path result{.path_ = std::move(path)};
        result.file_ = detail::open_response_file(result.path_.c_str(), result.error_);
        return result;
    });
    auto open_result = co_await std::move(opening);
    auto opened = take_file_open(context_value, std::move(open_result));
    if (!opened || opened->error_) {
        auto recovery = builder.error(opened ? file_not_found_error() : opened.error());
        co_return co_await std::move(recovery);
    }
    const auto& snapshot = opened->file_.snapshot_;
    const file_response_source source_value{
        .size_ = snapshot.size_,
        .modified_token_ = snapshot.modified_token_,
        .modified_seconds_ = snapshot.modified_seconds_,
        .identity_ = snapshot.identity_,
        .content_type_ = content_type_value,
        .cache_control_ = {},
        .range_requests_ = static_range_request_policy::honor,
        .response_validators_ = static_response_validator_policy::emit,
        .precomputed_etag_ = {},
        .precomputed_last_modified_ = {},
        .content_coding_ = http_content_coding::identity,
        .negotiates_encoding_ = false,
    };
    const file_response_plan planned(context_value, source_value, head);
    auto body = file_response_body_source::file(file_response_path(std::move(opened->path_), snapshot.identity_, std::move(opened->file_.descriptor_)));
    auto built = make_file_response(std::move(head), source_value, body, planned);
    if (!built) {
        auto recovery = builder.error(built.error());
        co_return co_await std::move(recovery);
    }
    co_return std::move(*built);
}

[[nodiscard]] file_response_source make_static_file_source(const detail::static_file_representation& served, const detail::static_root_config_storage& config, std::string_view content_type) noexcept {
    const auto& entry = served.entry_;
    const auto& snapshot = entry.snapshot_;
    const auto* variant = served.memory_variant_;
    return {
        .size_ = variant == nullptr ? snapshot.size_ : variant->bytes_->size(),
        .modified_token_ = snapshot.modified_token_,
        .modified_seconds_ = snapshot.modified_seconds_,
        .identity_ = snapshot.identity_,
        .content_type_ = content_type,
        .cache_control_ = config.cache_control_,
        .range_requests_ = config.range_requests_,
        .response_validators_ = config.response_validators_,
        .precomputed_etag_ = detail::static_validator_text(variant == nullptr ? entry.etag_ : variant->etag_),
        .precomputed_last_modified_ = detail::static_validator_text(entry.last_modified_),
        .content_coding_ = served.content_coding_,
        // static_file negotiates the representation by Accept-Encoding.
        .negotiates_encoding_ = true,
    };
}

[[nodiscard]] task<http_response> ready_file_response(http_response response) {
    co_return response;
}

// A pool open may outlive the request. Own only the selected path and the
// resources needed to open it, not a lease on the entire snapshot.
class indexed_file_open final {
public:
    indexed_file_open([[maybe_unused]] const detail::static_root_state& state, const detail::static_root_entry& entry, file_delivery delivery) :
        identity_(entry.snapshot_.identity_),
        size_(entry.snapshot_.size_),
        check_identity_(delivery != file_delivery::content) {
#if !defined(_WIN32)
        root_directory_ = state.root_directory_;
        // The response owns the canonical path, but open beneath the retained
        // root fd using only its relative suffix, never the absolute string.
        if (delivery != file_delivery::metadata_only) {
            path_.reserve(state.root_.size() + 1 + entry.relative_path_.size());
            path_.append(state.root_);
            if (!path_.ends_with('/')) {
                path_.push_back('/');
            }
            relative_offset_ = path_.size();
        }
        path_.append(entry.relative_path_);
#else
        path_ = entry.file_path_;
#endif
    }

    [[nodiscard]] std::optional<file_response_path> operator()() {
        std::error_code ec;
#if !defined(_WIN32)
        auto input = detail::open_native_file_beneath(root_directory_->get(), path_.c_str() + relative_offset_, ec);
#else
        auto input = detail::open_native_file(path_.c_str(), ec);
#endif
        if (ec || (check_identity_ && detail::validate_native_file(input.get(), identity_, size_))) {
            return std::nullopt;
        }
        return file_response_path(std::move(path_), identity_, detail::adopt_response_file_descriptor(std::move(input)));
    }

private:
    http_response_file_identity identity_;
    std::uint64_t size_;
    bool check_identity_;
#if !defined(_WIN32)
    std::shared_ptr<const detail::native_file_descriptor> root_directory_;
    std::size_t relative_offset_{0};
#endif
    http_native_path_string path_;
};

// static_file once its representation is selected. `state_owner` pins the
// immutable snapshot so moving or destroying the caller's `static_root_snapshot` after
// creating the cold task cannot dangle `served` or `base_type`.
[[nodiscard]] task<http_response> serve_static_file(detail::response_builder builder, std::shared_ptr<const detail::static_root_state> state_owner, detail::static_file_representation served, std::string_view base_type, std::string content_type, http_response head) {
    auto& context_value = builder.context_;
    const auto& served_entry = served.entry_;
    const auto source_value = make_static_file_source(served, state_owner->config_, content_type.empty() ? base_type : std::string_view(content_type));
    const file_response_plan planned(context_value, source_value, head);

    // The indexed file is opened beneath its root on the blocking pool. One
    // that cannot be opened is gone or no longer where the index found it,
    // and its path is never resolved another way. A response that sends none
    // of its bytes checks the opened handle against the index there too.
    auto opening = run_file_open(context_value, indexed_file_open(*state_owner, served_entry, planned.delivery()));
    auto opened_file = co_await std::move(opening);
    auto open_result = take_file_open(context_value, std::move(opened_file));
    if (!open_result || !*open_result) {
        auto recovery = builder.error(open_result ? static_file_changed_error() : open_result.error());
        co_return co_await std::move(recovery);
    }
    auto body = file_response_body_source::file(std::move(**open_result));
    auto built = make_file_response(std::move(head), source_value, body, planned);
    if (!built) {
        auto recovery = builder.error(built.error());
        co_return co_await std::move(recovery);
    }
    co_return std::move(*built);
}

}  // namespace

// Not a coroutine: the options are owned before the task is returned, so a
// stored task never reads the caller's path, content type or head.
task<http_response> detail::response_builder::file(file_response_options options, response_options head) const {
    // Validate the file head even when the path is rejected, but do not
    // apply file representation metadata to an error response.
    auto head_response = detail::make_response(head);
    http_native_path_string native_path;
    if (!assign_native_file_path(options.path_, native_path)) {
        return error(file_not_found_error());
    }
    return serve_file(*this, std::move(native_path), std::string(options.content_type_.view()), std::move(head_response));
}

// Not a coroutine: the path is resolved, the immutable snapshot pinned, and the
// content type and head owned before the task is returned.
task<http_response> detail::response_builder::static_file(const static_root_snapshot& root, static_file_response_options options, response_options head) const {
    if (!root.valid()) {
        throw std::logic_error("static_root is empty");
    }
    auto head_response = detail::make_response(head);
    // relative_path_ is a decoded file path -- a wildcard capture from
    // req().param("*") is passed as is -- so it is never percent-decoded here:
    // a second decode would turn "%252E%252E" into a ".." no route or path
    // scope ever saw. Only indexed names, never request bytes, reach the open.
    const auto resolved = detail::static_root_access::resolve(root, options.relative_path_.view());
    if (resolved.status_ == detail::static_root_lookup_status::invalid_path || resolved.status_ == detail::static_root_lookup_status::no_directory_index) {
        return error(invalid_static_file_path_error());
    }
    if (resolved.entry_ == nullptr) {
        return error(file_not_found_error());
    }
    return static_file_resolved(root, *resolved.entry_, options.content_type_.view(), options.negotiate_precompressed_, std::move(head_response));
}

task<http_response> detail::response_builder::static_file_resolved(const static_root_snapshot& root, const detail::static_root_entry& base_entry, std::string_view content_type_value, std::optional<bool> negotiate_precompressed, http_response head) const {
    const auto& services = context_access::services(context_);
    // Serve a precompressed variant when the client accepts one; the bytes and
    // validators come from the variant, the Content-Type from the base entry.
    // Admission already folded Accept-Encoding; only a context created outside
    // admission negotiates from the request here.
    const auto served = [&]() -> std::optional<detail::static_file_representation> {
        if (!negotiate_precompressed.value_or(services.precompressed_static_files())) {
            return detail::static_file_representation{base_entry};
        }
        const auto& request = context_access::request(context_);
        const auto* admitted = services.response_coding();
        const auto selection = admitted ? *admitted : http_response_coding_selection_for(request);
        // A declared Content-Encoding describes the file itself. An indexed
        // variant would apply another coding not listed by the caller (§8.4).
        switch (evaluate_http_response_content_coding(selection, head, &request)) {
            case http_response_content_coding_status::absent:
                return base_entry.select(selection);
            case http_response_content_coding_status::accepted:
                return detail::static_file_representation{base_entry};
            case http_response_content_coding_status::not_acceptable:
            case http_response_content_coding_status::invalid:
                return std::nullopt;
        }
        std::terminate();
    }();
    if (!served.has_value()) {
        return error(detail::http_not_acceptable_coding_error());
    }
    // Only the selected byte buffer escapes a resident response.
    const auto& resident_bytes = served->memory_variant_ == nullptr ? served->entry_.resident_bytes_ : served->memory_variant_->bytes_;
    if (resident_bytes) {
        const auto source_value = make_static_file_source(*served, static_root_access::config(root), content_type_value.empty() ? base_entry.content_type_ : content_type_value);
        const file_response_plan planned(context_, source_value, head);
        auto body = file_response_body_source::bytes_value(resident_bytes);
        auto built = make_file_response(std::move(head), source_value, body, planned);
        if (!built) {
            return error(built.error());
        }
        return ready_file_response(std::move(*built));
    }
    return serve_static_file(*this, static_root_access::state_owner(root), *served, base_entry.content_type_, std::string(content_type_value), std::move(head));
}

}  // namespace ruvia
