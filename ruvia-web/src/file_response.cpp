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

#include "connection_lifecycle.h"
#include "context_access.h"
#include "response_coding_policy.h"
#include "response_file.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/http_content_coding.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_date.h"
#include "ruvia/http_error.h"
#include "ruvia/http_range.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/static_root.h"
#include "ruvia/task.h"
#include "ruvia/utf8.h"
#include "server_options.h"
#include "static_root_index.h"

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

// The validated handle travels with the path. An indexed path is copied only
// when a file body is published; a direct open has already paid for ownership.
class file_response_path final {
    using native_path_type = std::variant<http_native_path_view, http_native_path_string>;

public:
    file_response_path(native_path_type path, http_response_file_identity identity, http_response_file_descriptor opened) :
        path_(std::move(path)),
        identity_(identity),
        opened_(std::move(opened)) {
        if (!opened_) {
            throw std::logic_error("file response has no opened handle");
        }
    }

    void set_body(http_response& response, std::uint64_t size, std::uint64_t offset, std::uint64_t length) {
        response.file_body(take_path(), http_file_slice{.size_ = size, .offset_ = offset, .length_ = length}, identity_, std::move(opened_));
    }

    void set_multipart_body(http_response& response, std::uint64_t size, http_multipart_byte_range_plan&& plan) {
        response.multipart_file_body(take_path(), size, identity_, std::move(plan), std::move(opened_));
    }

private:
    [[nodiscard]] http_native_path_string take_path() {
        if (auto* owned = std::get_if<http_native_path_string>(&path_)) {
            return std::move(*owned);
        }
        return http_native_path_string(std::get<http_native_path_view>(path_));
    }

    native_path_type path_;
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
            response.file_representation_body(owner);
        } else {
            // Do not pin an entire old file version to serve a small range.
            response.file_representation_body(std::string(bytes_value.substr(static_cast<std::size_t>(offset), static_cast<std::size_t>(length))));
        }
    }

    void set_full_body(http_response& response, std::uint64_t size) {
        set_body(response, size, 0, size);
    }

    void set_multipart_body(http_response& response, std::uint64_t size, http_multipart_byte_range_plan&& plan) {
        if (auto* path = std::get_if<file_response_path>(&value_)) {
            path->set_multipart_body(response, size, std::move(plan));
            return;
        }
        const std::string_view source_value(**std::get<const std::shared_ptr<const std::string>*>(value_));
        const auto total_size = plan.content_length();
        std::string body;
        if (total_size > body.max_size()) {
            throw std::length_error("multipart static file response exceeds string capacity");
        }
        body.reserve(static_cast<std::size_t>(total_size));
        const auto metadata = plan.metadata();
        for (const auto& segment : plan.segments()) {
            if (segment.kind_ == http_multipart_byte_range_plan::segment_kind::file) {
                body.append(source_value.substr(static_cast<std::size_t>(segment.file_offset_), static_cast<std::size_t>(segment.file_length_)));
            } else {
                body.append(metadata.substr(segment.metadata_offset_, segment.metadata_length_));
            }
        }
        response.file_representation_body(std::move(body));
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
    // What a computed ETag digests; unchecked for bytes served from memory.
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
    std::optional<std::time_t> modified_seconds_;
    std::string_view generated_etag_;
    std::string_view generated_last_modified_;
};

[[nodiscard]] file_validators compute_file_validators(const file_response_source& source_value, http_response& head, std::optional<std::time_t> clock_reference, std::array<char, detail::static_file_etag_size>& etag_storage, std::array<char, http_imf_fixdate_size>& last_modified_storage) {
    file_validators validators;
    // RFC 9110 §8.8.2.1: cap the advertised validator and the one used
    // for preconditions at the response's actual Date when supplied.
    std::optional<std::time_t> response_seconds;
    if (const auto date = head.header("Date")) {
        response_seconds = parse_http_date(*date, clock_reference);
        // time_t maps a leap second to the following midnight. The previous
        // representable second is the latest Last-Modified not after it.
        if (response_seconds && !http_date_not_modified(*date, *response_seconds, clock_reference)) {
            --*response_seconds;
        }
    }
    if (!response_seconds) {
        response_seconds = clock_reference;
    }
    const auto supplied_last_modified = head.header("Last-Modified");
    if (supplied_last_modified) {
        validators.modified_seconds_ = parse_http_date(*supplied_last_modified, response_seconds);
        if (validators.modified_seconds_ && response_seconds && *validators.modified_seconds_ > *response_seconds) {
            if (const auto date = format_http_date(*response_seconds)) {
                head.header("Last-Modified", std::string_view(date->data(), date->size()));
                validators.modified_seconds_ = *response_seconds;
            }
        }
    }
    const bool emit = source_value.response_validators_ == static_response_validator_policy::emit;
    if (const auto etag = head.header("ETag")) {
        validators.etag_ = *etag;
    } else if (emit) {
        if (source_value.precomputed_etag_.empty()) {
            etag_storage = detail::format_static_file_snapshot_etag(source_value.size_, source_value.modified_token_, source_value.identity_);
            validators.generated_etag_ = std::string_view(etag_storage.data(), etag_storage.size());
        } else {
            validators.generated_etag_ = source_value.precomputed_etag_;
        }
        validators.etag_ = validators.generated_etag_;
    }

    if (supplied_last_modified || !response_seconds) {
        return validators;
    }
    const bool last_modified_is_actual = source_value.modified_seconds_ <= *response_seconds;
    const auto modified_seconds = last_modified_is_actual ? source_value.modified_seconds_ : *response_seconds;
    if (last_modified_is_actual && !source_value.precomputed_last_modified_.empty()) {
        validators.generated_last_modified_ = source_value.precomputed_last_modified_;
    } else if (const auto date = format_http_date(modified_seconds)) {
        if (emit) {
            last_modified_storage = *date;
            validators.generated_last_modified_ = std::string_view(last_modified_storage.data(), last_modified_storage.size());
        }
    } else {
        return validators;
    }
    validators.modified_seconds_ = modified_seconds;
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
            .last_modified_ = validators.modified_seconds_,
            // Neither filesystem metadata nor a supplied date establishes
            // that the representation changed at most once in that second.
            .strong_date_validator_ = false,
            .content_coded_ = content_coded,
        },
        http_representation_response_options{
            .normal_status_ = head.status(),
            .range_policy_ = source_value.range_requests_ == static_range_request_policy::honor ? http_range_request_policy::honor_byte_ranges : http_range_request_policy::ignore,
            .rfc850_date_reference_ = clock_reference,
        });
}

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

    // Whether the response sends the file's bytes. A HEAD, 304, 412 or 416
    // only describes them, so no transport read ever checks the file behind
    // such a response; its open has to.
    [[nodiscard]] bool sends_file_bytes() const noexcept {
        return !head_ && representation_.precondition_failed() == nullptr && representation_.not_modified() == nullptr && representation_.range_unsatisfiable() == nullptr;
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
// RFC 9110 15.5.17: a 416 has no content, so Content-Type and Content-Encoding
// would describe bytes that are not sent; it keeps Content-Range and the
// validator and cache fields.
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
void apply_file_response_state(const http_response& head, const file_response_source& source_value, http_response& response, http_status_code status_code) {
    response.status(status_code);
    if (!head.headers().empty()) {
        response.transfer_headers_from(head, http_response_header_transfer::apply);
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

[[nodiscard]] http_response make_not_modified_response(const http_response& head, const file_response_source& source_value, const file_validators& validators, http_status_code status_code) {
    http_response response;
    add_file_headers(response, source_value, validators, file_header_set::not_modified);
    apply_file_response_state(head, source_value, response, status_code);
    return response;
}

[[nodiscard]] http_response make_full_file_response(const http_response& head, const file_response_source& source_value, file_response_body_source& body, const file_validators& validators, http_status_code status_code) {
    http_response response;
    add_file_headers(response, source_value, validators);
    body.set_full_body(response, source_value.size_);
    apply_file_response_state(head, source_value, response, status_code);
    return response;
}

[[nodiscard]] http_response make_multipart_response(const http_response& head, const file_response_source& source_value, file_response_body_source& body, const file_validators& validators, const http_byte_range_set& ranges, file_header_set header_set) {
    std::array<char, secure_token_size> boundary_token;
    const auto token = generate_secure_token(boundary_token);
    http_response response;
    add_file_headers(response, source_value, validators, header_set, false);
    apply_file_response_state(head, source_value, response, http_status::partial_content);
    const auto media_type = response.header("Content-Type");
    const auto selected_media_type = media_type.value_or(source_value.content_type_);
    auto multipart_plan = make_http_multipart_byte_range_plan(ranges, source_value.size_, selected_media_type, token);

    // The outer representation is the multipart body, which is not
    // content-coded; coded representations never reach this path.
    response.header("Content-Type", multipart_plan.content_type());
    response.remove_header("Content-Range");
    response.remove_header("Content-Encoding");
    response.remove_header("Content-Length");
    body.set_multipart_body(response, source_value.size_, std::move(multipart_plan));
    return response;
}

// Builds the response `planned` selected. An indexed file behind a response
// that sends none of its bytes was already checked by its open.
[[nodiscard]] tl::expected<http_response, http_error_view> make_file_response(const http_response& head, const file_response_source& source_value, file_response_body_source& body, const file_response_plan& planned) {
    const auto& validators = planned.validators();
    const auto& plan = planned.representation();
    if (plan.precondition_failed()) {
        return tl::unexpected(http_error_view{.status_ = plan.status(), .code_ = "precondition_failed", .message_ = "file precondition failed"});
    }
    if (plan.not_modified()) {
        return make_not_modified_response(head, source_value, validators, plan.status());
    }
    if (plan.range_unsatisfiable()) {
        http_response response;
        add_file_headers(response, source_value, validators, file_header_set::range_unsatisfied);
        apply_file_response_state(head, source_value, response, plan.status());
        response.content_range_unsatisfied(source_value.size_);
        return response;
    }
    if (const auto* ranges = plan.multipart_ranges()) {
        return make_multipart_response(head, source_value, body, validators, *ranges, partial_file_header_set(plan));
    }
    if (const auto* range = plan.partial()) {
        http_response response;
        add_file_headers(response, source_value, validators, partial_file_header_set(plan));
        body.set_body(response, source_value.size_, range->offset_, range->length_);
        apply_file_response_state(head, source_value, response, plan.status());
        response.content_range(http_content_range_spec{.offset_ = range->offset_, .length_ = range->length_, .total_ = source_value.size_});
        return response;
    }
    return make_full_file_response(head, source_value, body, validators, plan.status());
}

[[nodiscard]] constexpr http_error_view file_not_found_error() noexcept {
    return {.status_ = ruvia::http_status::not_found, .code_ = "not_found", .message_ = "file not found"};
}

// context::file once its inputs are owned: `native_path` in the process
// resource, since it travels to the pool thread, and `content_type` in the
// request pool. An empty `content_type` selects the type guessed from the
// path. `head` carries the caller's response_options.
[[nodiscard]] task<http_response> serve_file(context& context_value, http_native_path_string native_path, std::string content_type, http_response head) {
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
        auto recovery = detail::context_access::make_error_response(context_value, opened ? file_not_found_error() : opened.error());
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
    auto built = make_file_response(head, source_value, body, planned);
    if (!built) {
        auto recovery = detail::context_access::make_error_response(context_value, built.error());
        co_return co_await std::move(recovery);
    }
    co_return std::move(*built);
}

[[nodiscard]] file_response_source make_static_file_source(const detail::static_file_representation& served, const detail::static_root_entry_view& base_entry, std::string_view content_type, bool file_backed) {
    const auto& served_entry = served.entry();
    const auto* const memory_variant = served.memory_variant();
    return {
        .size_ = memory_variant == nullptr ? served_entry.size() : memory_variant->size(),
        .modified_token_ = memory_variant == nullptr ? served_entry.modified_token() : memory_variant->modified_token(),
        .modified_seconds_ = memory_variant == nullptr ? served_entry.modified_seconds() : memory_variant->modified_seconds(),
        .identity_ = file_backed ? served_entry.identity() : http_response_file_identity::unchecked(),
        .content_type_ = content_type.empty() ? base_entry.content_type() : content_type,
        .cache_control_ = base_entry.get_cache_control(),
        .range_requests_ = base_entry.range_requests(),
        .response_validators_ = base_entry.response_validators(),
        .precomputed_etag_ = memory_variant == nullptr ? served_entry.etag() : memory_variant->etag(),
        .precomputed_last_modified_ = memory_variant == nullptr ? served_entry.last_modified() : memory_variant->last_modified(),
        .content_coding_ = served.content_coding(),
        // static_file negotiates the representation by Accept-Encoding.
        .negotiates_encoding_ = true,
    };
}

[[nodiscard]] task<http_response> ready_file_response(http_response response) {
    co_return response;
}

// static_file once its representation is selected. `state_owner` pins the
// immutable snapshot so moving or destroying the caller's `static_root` after
// creating the cold task cannot dangle `served` or `base_entry`.
[[nodiscard]] task<http_response> serve_static_file(context& context_value, std::shared_ptr<const detail::static_root_state> state_owner, detail::static_file_representation served, detail::static_root_entry_view base_entry, std::string content_type, http_response head) {
    const auto& served_entry = served.entry();
    const file_response_source source_value = make_static_file_source(served, base_entry, content_type, /*file_backed=*/true);
    const file_response_plan planned(context_value, source_value, head);

    // The indexed file is opened beneath its root on the blocking pool. One
    // that cannot be opened is gone or no longer where the index found it,
    // and its path is never resolved another way. A response that sends none
    // of its bytes checks the opened handle against the index there too.
    auto opening = run_file_open(context_value, detail::static_root_access::entry_open(*state_owner, served_entry, !planned.sends_file_bytes()));
    auto opened_file = co_await std::move(opening);
    auto open_result = take_file_open(context_value, std::move(opened_file));
    if (!open_result || !*open_result) {
        auto recovery = detail::context_access::make_error_response(context_value, open_result ? static_file_changed_error() : open_result.error());
        co_return co_await std::move(recovery);
    }
    auto body = file_response_body_source::file(file_response_path(http_native_path_view(served_entry.file_path()), served_entry.identity(), std::move(*open_result)));
    auto built = make_file_response(head, source_value, body, planned);
    if (!built) {
        auto recovery = detail::context_access::make_error_response(context_value, built.error());
        co_return co_await std::move(recovery);
    }
    co_return std::move(*built);
}

}  // namespace

// Not a coroutine: the options are owned before the task is returned, so a
// stored task never reads the caller's path, content type or head.
task<http_response> detail::context_access::file(context& context_value, file_response_options options, response_options head) {
    // Validate the file head even when the path is rejected, but do not
    // apply file representation metadata to an error response.
    auto head_response = detail::make_response(head);
    http_native_path_string native_path;
    if (!assign_native_file_path(options.path_, native_path)) {
        return make_error_response(context_value, file_not_found_error());
    }
    return serve_file(context_value, std::move(native_path), std::string(options.content_type_.view()), std::move(head_response));
}

// Not a coroutine: the path is resolved, the immutable snapshot pinned, and the
// content type and head owned before the task is returned.
task<http_response> detail::context_access::static_file(context& context_value, const static_root& root, static_file_response_options options, response_options head) {
    if (!root.valid()) {
        throw std::logic_error("static_root is empty");
    }
    auto head_response = detail::make_response(head);
    // relative_path_ is a decoded file path -- a wildcard capture from
    // req().param("*") is passed as is -- so it is never percent-decoded here:
    // a second decode would turn "%252E%252E" into a ".." no route or path
    // scope ever saw. normalize_static_relative_path rejects "." and ".."
    // segments, absolute paths and NUL, and the lookup is a byte-exact
    // index compare that never joins the path onto the filesystem.
    std::string relative_storage;
    auto relative = options.relative_path_.view();
    const auto resolved = detail::static_root_access::resolve(root, relative, relative_storage);
    if (resolved.status_ == detail::static_root_lookup_status::invalid_path || resolved.status_ == detail::static_root_lookup_status::no_directory_index) {
        return make_error_response(context_value, invalid_static_file_path_error());
    }
    if (!resolved.entry_.has_value()) {
        return make_error_response(context_value, file_not_found_error());
    }
    const bool allow_precompressed = options.negotiate_precompressed_.value_or(context_value.runtime_services().precompressed_static_files());
    const auto mode = allow_precompressed ? detail::static_file_selection_mode::precompressed : detail::static_file_selection_mode::identity_only;
    return static_file_resolved(context_value, root, relative, options.content_type_.view(), *resolved.entry_, mode, std::move(head_response));
}

task<http_response> detail::context_access::static_file_resolved(context& context_value, const static_root& root, std::string_view relative, std::string_view content_type_value, detail::static_root_entry_view base_entry, detail::static_file_selection_mode mode, http_response head) {
    if (!root.valid()) {
        throw std::logic_error("static_root is empty");
    }
    // Serve a precompressed variant when the client accepts one; the bytes and
    // validators come from the variant, the Content-Type from the base entry.
    // Admission already folded Accept-Encoding; only a context created outside
    // admission negotiates from the request here.
    const auto served = [&]() -> std::optional<detail::static_file_representation> {
        if (mode == detail::static_file_selection_mode::identity_only) {
            return detail::static_file_representation(base_entry, http_content_coding::identity);
        }
        if (const auto* admitted = context_value.runtime_services().response_coding()) {
            return detail::select_static_file_representation(root, relative, *admitted, base_entry);
        }
        return detail::select_static_file_representation(root, relative, http_response_coding_selection_for(context_value.request_), base_entry);
    }();
    if (!served.has_value()) {
        return make_error_response(context_value, detail::http_not_acceptable_coding_error());
    }
    const auto& served_entry = served->entry();
    const auto* const memory_variant = served->memory_variant();
    // A document-root snapshot keeps small files' bytes; they describe exactly
    // the indexed metadata, so the response is framed and sent from memory.
    const auto* const resident_bytes = memory_variant == nullptr ? served_entry.resident_bytes() : &memory_variant->bytes_owner();
    if (resident_bytes != nullptr) {
        const auto source_value = make_static_file_source(*served, base_entry, content_type_value, /*file_backed=*/false);
        const file_response_plan planned(context_value, source_value, head);
        auto body = file_response_body_source::bytes_value(*resident_bytes);
        auto built = make_file_response(head, source_value, body, planned);
        if (!built) {
            return make_error_response(context_value, built.error());
        }
        return ready_file_response(std::move(*built));
    }
    auto state_owner = detail::static_root_access::state_owner(root);
    if (!state_owner) {
        throw std::logic_error("static_root is empty");
    }
    return serve_static_file(context_value, std::move(state_owner), *served, base_entry, std::string(content_type_value), std::move(head));
}

}  // namespace ruvia
