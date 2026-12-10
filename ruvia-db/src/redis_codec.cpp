#include "redis_codec.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <hiredis/hiredis.h>

#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/json_codec.h"
#include "ruvia/redis_orm.h"

namespace ruvia::detail {

namespace {

constexpr std::string_view evalsha_command = "EVALSHA";

[[nodiscard]] std::size_t evalsha_fields_size(std::size_t digest_bytes) {
    auto size = resp_bulk_serialized_size(evalsha_command.size());
    add_resp_serialized_size(size, resp_bulk_serialized_size(digest_bytes));
    return size;
}

[[nodiscard]] std::size_t resp_decimal_size(std::size_t value) {
    if (value > (std::numeric_limits<std::uint64_t>::max)()) {
        throw std::length_error("redis RESP length is too large");
    }
    return decimal_size(static_cast<std::uint64_t>(value));
}

[[nodiscard]] std::size_t resp_argument_count(std::size_t prefix_count, std::size_t rest_count) {
    if (prefix_count > (std::numeric_limits<std::size_t>::max)() - rest_count) {
        throw std::length_error("redis RESP command is too large");
    }
    return prefix_count + rest_count;
}

template <typename args_type>
[[nodiscard]] std::size_t resp_serialized_size(const args_type& args, std::span<const std::string_view> prefix = {}) {
    std::size_t size = resp_header_serialized_size(resp_argument_count(prefix.size(), args.size()));
    for (const auto arg : prefix) {
        add_resp_serialized_size(size, resp_bulk_serialized_size(arg.size()));
    }
    for (const auto& arg : args) {
        add_resp_serialized_size(size, resp_bulk_serialized_size(static_cast<std::size_t>(arg.size())));
    }
    return size;
}

// Writes the RESP multi-bulk encoding of `args` to `output`. Callers reserve
// the required capacity up front (per command in append_resp_command(), or once
// for the whole batch in redis_pool::execute_commands()).
template <typename args_type>
void serialize_resp_command_impl(std::string& output, const args_type& args, std::span<const std::string_view> prefix = {}) {
    append_resp_header(output, resp_argument_count(prefix.size(), args.size()));
    for (const auto arg : prefix) {
        append_resp_bulk(output, arg);
    }
    for (const auto& arg : args) {
        append_resp_bulk(output, std::string_view(arg.data(), static_cast<std::size_t>(arg.size())));
    }
}

template <typename args_type>
void append_resp_command_impl(std::string& output, const args_type& args, std::span<const std::string_view> prefix = {}) {
    const auto serialized_size = resp_serialized_size(args, prefix);
    if (serialized_size > (std::numeric_limits<std::size_t>::max)() - output.size()) {
        throw std::length_error("redis RESP output is too large");
    }
    output.reserve(output.size() + serialized_size);
    serialize_resp_command_impl(output, args, prefix);
}

void append_resp_count(std::string& output, char marker, std::size_t count) {
    resp_header_buffer scratch;
    output.append(format_resp_header(scratch, marker, count));
}

[[nodiscard]] redis_reply_builder& builder_of(const redisReadTask* task_value) noexcept {
    return *static_cast<redis_reply_builder*>(task_value->privdata);
}

// Unique non-null sentinel returned to hiredis while streaming directly into
// redis_direct_sink or discarding an abandoned/errored reply without node allocations.
constinit char redis_direct_reply_sentinel = 0;

[[nodiscard]] redis_wire_token_kind token_kind_from_hiredis(int hiredis_type) noexcept {
    switch (hiredis_type) {
        case REDIS_REPLY_NIL:
            return redis_wire_token_kind::nil;
        case REDIS_REPLY_BOOL:
            return redis_wire_token_kind::boolean;
        case REDIS_REPLY_INTEGER:
            return redis_wire_token_kind::integer;
        case REDIS_REPLY_DOUBLE:
            return redis_wire_token_kind::double_;
        case REDIS_REPLY_BIGNUM:
            return redis_wire_token_kind::big_number;
        case REDIS_REPLY_STATUS:
            return redis_wire_token_kind::simple_string;
        case REDIS_REPLY_VERB:
            return redis_wire_token_kind::verbatim_string;
        case REDIS_REPLY_ERROR:
            return redis_wire_token_kind::error_reply;
        case REDIS_REPLY_MAP:
        case REDIS_REPLY_ATTR:
            return redis_wire_token_kind::map;
        case REDIS_REPLY_SET:
            return redis_wire_token_kind::set;
        case REDIS_REPLY_PUSH:
            return redis_wire_token_kind::pushed;
        case REDIS_REPLY_ARRAY:
            return redis_wire_token_kind::array;
        case REDIS_REPLY_STRING:
        default:
            return redis_wire_token_kind::bulk_string;
    }
}

[[nodiscard]] std::size_t hiredis_task_depth(const redisReadTask* task_value) noexcept {
    std::size_t depth = 0;
    for (auto* parent_value = task_value->parent; parent_value != nullptr; parent_value = parent_value->parent) {
        ++depth;
    }
    return depth;
}

[[nodiscard]] redis_direct_token_parent hiredis_parent_info(const redisReadTask* task_value) noexcept {
    if (task_value->parent == nullptr) {
        return {};
    }
    return {
        .kind_ = token_kind_from_hiredis(task_value->parent->type),
        .count_ = task_value->parent->elements > 0 ? static_cast<std::size_t>(task_value->parent->elements) : std::size_t{0},
    };
}

[[nodiscard]] double resolve_hiredis_double(double value, std::string_view raw) noexcept {
    if (raw == "inf" || raw == "+inf") {
        return std::numeric_limits<double>::infinity();
    }
    if (raw == "-inf") {
        return -std::numeric_limits<double>::infinity();
    }
    if (raw == "nan") {
        return std::numeric_limits<double>::quiet_NaN();
    }
    return value;
}

}  // namespace

void add_resp_serialized_size(std::size_t& current, std::size_t amount) {
    if (amount > (std::numeric_limits<std::size_t>::max)() - current) {
        throw std::length_error("redis RESP command is too large");
    }
    current += amount;
}

std::size_t resp_header_serialized_size(std::size_t arg_count) {
    if (arg_count == 0) {
        throw std::invalid_argument("redis command must not be empty");
    }
    std::size_t size = 0;
    add_resp_serialized_size(size, 1);
    add_resp_serialized_size(size, resp_decimal_size(arg_count));
    add_resp_serialized_size(size, 2);
    return size;
}

std::optional<std::size_t> try_resp_bulk_serialized_size(std::size_t arg_bytes) noexcept {
    if (arg_bytes > (std::numeric_limits<std::uint64_t>::max)()) {
        return std::nullopt;
    }
    // '$', length digits, CRLF, payload, CRLF.
    const auto framing = std::size_t{5} + decimal_size(static_cast<std::uint64_t>(arg_bytes));
    if (arg_bytes > (std::numeric_limits<std::size_t>::max)() - framing) {
        return std::nullopt;
    }
    return arg_bytes + framing;
}

std::size_t resp_bulk_serialized_size(std::size_t arg_bytes) {
    const auto size = try_resp_bulk_serialized_size(arg_bytes);
    if (!size.has_value()) {
        throw std::length_error("redis RESP command is too large");
    }
    return *size;
}

void append_resp_header(std::string& output, std::size_t arg_count) {
    append_resp_count(output, '*', arg_count);
}

void append_resp_bulk_prefix(std::string& output, std::size_t payload_size) {
    append_resp_count(output, '$', payload_size);
}

void append_resp_bulk(std::string& output, std::string_view arg) {
    append_resp_bulk_prefix(output, arg.size());
    if (!arg.empty()) {
        output.append(arg.data(), arg.size());
    }
    output.append("\r\n", 2);
}

redis_encoded_script_call begin_redis_evalsha(std::string_view sha1, redis_evalsha_layout layout) {
    auto size = resp_header_serialized_size(layout.argument_count_);
    add_resp_serialized_size(size, evalsha_fields_size(sha1.size()));
    add_resp_serialized_size(size, layout.tail_capacity_);

    redis_encoded_script_call call;
    call.evalsha_wire_.reserve(size);
    append_resp_header(call.evalsha_wire_, layout.argument_count_);
    append_resp_bulk(call.evalsha_wire_, evalsha_command);
    append_resp_bulk(call.evalsha_wire_, sha1);
    call.args_tail_offset_ = call.evalsha_wire_.size();
    return call;
}

std::string encode_redis_eval_fallback(redis_encoded_script_call call, const redis_script& script) {
    constexpr std::string_view command = "EVAL";
    auto& wire = call.evalsha_wire_;
    const auto header_size = call.args_tail_offset_ - evalsha_fields_size(script.sha1().size());
    const auto tail_size = wire.size() - call.args_tail_offset_;
    const auto body = script.body();
    auto tail_offset = header_size;
    add_resp_serialized_size(tail_offset, resp_bulk_serialized_size(command.size()));
    add_resp_serialized_size(tail_offset, resp_bulk_serialized_size(body.size()));
    auto size = tail_offset;
    add_resp_serialized_size(size, tail_size);

    if (size > wire.capacity()) {
        // Growth would copy the old command and then shift the arguments.
        std::string output;
        output.reserve(size);
        output.append(wire.data(), header_size);
        append_resp_bulk(output, command);
        append_resp_bulk(output, body);
        output.append(wire.data() + call.args_tail_offset_, tail_size);
        return output;
    }

    // Shift the encoded arguments once before overwriting either bulk.
    if (tail_offset < call.args_tail_offset_) {
        wire.erase(tail_offset, call.args_tail_offset_ - tail_offset);
    } else if (tail_offset > call.args_tail_offset_) {
        wire.insert(call.args_tail_offset_, tail_offset - call.args_tail_offset_, '\0');
    }
    auto* const body_start = write_resp_bulk_to(wire.data() + header_size, command);
    (void)write_resp_bulk_to(body_start, body);
    return std::move(wire);
}

void serialize_resp_command(std::string& output, std::span<const std::string_view> args) {
    serialize_resp_command_impl(output, args);
}

void serialize_resp_command(std::string& output, std::span<const std::string> args) {
    serialize_resp_command_impl(output, args);
}

void serialize_resp_command(std::string& output, std::string_view first, std::span<const std::string_view> rest) {
    serialize_resp_command_impl(output, rest, std::span(&first, 1));
}

void append_resp_command(std::string& output, std::span<const std::string_view> args) {
    append_resp_command_impl(output, args);
}

void append_resp_command(std::string& output, std::span<const std::string> args) {
    append_resp_command_impl(output, args);
}

void append_resp_command(std::string& output, std::string_view first, std::span<const std::string_view> rest) {
    append_resp_command_impl(output, rest, std::span(&first, 1));
}

void append_resp_command(std::string& output, std::span<const std::string_view> prefix, std::span<const std::string> rest) {
    append_resp_command_impl(output, rest, prefix);
}

std::size_t resp_command_serialized_size(std::span<const std::string_view> args) {
    return resp_serialized_size(args);
}

std::size_t resp_command_serialized_size(std::span<const std::string> args) {
    return resp_serialized_size(args);
}

std::size_t resp_command_serialized_size(std::string_view first, std::span<const std::string_view> rest) {
    return resp_serialized_size(rest, std::span(&first, 1));
}

const char* hiredis_reader_error(const redisReader& reader_value) noexcept {
    return reader_value.errstr[0] == '\0' ? "redis protocol error" : reader_value.errstr;
}

redis_reply_builder::redis_reply_builder(std::optional<std::size_t> max_reply_bytes, std::size_t max_depth) noexcept :
    max_reply_bytes_(max_reply_bytes),
    maximum_elements_(max_reply_bytes.has_value() ? *max_reply_bytes / 3 : (std::numeric_limits<std::size_t>::max)()),
    remaining_elements_(maximum_elements_),
    max_depth_(max_depth) {}

redisReader* redis_reply_builder::create_reader() {
    auto* reader_value = redisReaderCreateWithFunctions(&functions_);
    if (reader_value == nullptr) {
        throw std::bad_alloc();
    }
    reader_value->privdata = this;
    if (max_reply_bytes_.has_value()) {
        // Rejects an oversized array header before any element arrives.
        // Every element requires at least three RESP bytes (e.g. "+\r\n").
        const auto elements = (std::max<std::size_t>)(1, *max_reply_bytes_ / 3);
        reader_value->maxelements = static_cast<long long>((std::min)(elements, static_cast<std::size_t>(REDIS_READER_MAX_ARRAY_ELEMENTS)));
    }
    reader_ = reader_value;
    return reader_value;
}

void redis_reply_builder::begin() noexcept {
    if (root_) {
        std::terminate();
    }
    direct_sink_ = nullptr;
    direct_discarding_ = false;
    direct_failure_ = nullptr;
    remaining_elements_ = maximum_elements_;
    rejection_ = rejection_type::none;
    failure_ = nullptr;
}

void redis_reply_builder::begin_direct(redis_direct_sink* sink) noexcept {
    begin();
    if (sink != nullptr) {
        sink->reset();
        direct_sink_ = sink;
    } else {
        direct_discarding_ = true;
    }
}

void redis_reply_builder::detach_direct_sink() noexcept {
    // An ordinary decoder already waiting for bytes still owns its tree.
    // Only a direct decoder can substitute sentinel nodes for that frame.
    if (direct_sink_ != nullptr) {
        direct_sink_ = nullptr;
        direct_discarding_ = true;
    }
}

void redis_reply_builder::throw_if_rejected() {
    const auto rejection = rejection_;
    auto failure = std::move(failure_);
    if (rejection != rejection_type::none) {
        clear();
    }
    switch (rejection) {
        case rejection_type::none:
            return;
        case rejection_type::elements:
            throw redis_error(backend_error_code::protocol_error, "redis reply exceeds configured element limit");
        case rejection_type::depth:
            throw redis_error(backend_error_code::protocol_error, "redis array nesting is too deep");
        case rejection_type::failed:
            std::rethrow_exception(failure);
    }
}

void redis_reply_builder::throw_if_direct_failure() {
    direct_sink_ = nullptr;
    direct_discarding_ = false;
    if (direct_failure_ != nullptr) {
        auto failure = std::exchange(direct_failure_, nullptr);
        std::rethrow_exception(failure);
    }
}

void redis_reply_builder::clear() noexcept {
    root_.reset();
    direct_sink_ = nullptr;
    direct_discarding_ = false;
    direct_failure_ = nullptr;
    remaining_elements_ = maximum_elements_;
    rejection_ = rejection_type::none;
    failure_ = nullptr;
}

redis_value redis_reply_builder::take(void* reply) noexcept {
    auto* root = static_cast<root_slot*>(reply);
    auto& owner = root->owner_;
    redis_value value(std::move(root->value_));
    owner.root_.reset();
    return value;
}

// hiredis creates the elements of an array in index order, so each child is
// appended to its parent. Only the innermost open container grows and hiredis
// keeps no pointer to its earlier, completed elements, so a reallocation never
// invalidates a node the reader still refers to. The root stays in this
// connection's builder and hiredis only passes that root to free_object().
template <typename factory_type>
void* redis_reply_builder::place(const redisReadTask* task_value, factory_type&& factory) noexcept {
    try {
        if (task_value->parent != nullptr) {
            auto* parent = task_value->parent->parent == nullptr ? &static_cast<root_slot*>(task_value->parent->obj)->value_ : static_cast<redis_value*>(task_value->parent->obj);
            if (parent->is_map()) {
                auto& entries = redis_types_access::map_entries(*parent);
                if ((task_value->idx % 2) == 0) {
                    entries.push_back(redis_map_entry{factory(), redis_types_access::null_value()});
                    return &entries.back().key_;
                }
                if (entries.empty()) {
                    throw redis_error(backend_error_code::protocol_error, "malformed redis map value without key");
                }
                entries.back().value_ = factory();
                return &entries.back().value_;
            }
            auto& siblings = redis_types_access::elements(*parent);
            siblings.push_back(factory());
            return &siblings.back();
        }
        root_.emplace(*this, factory());
        return &*root_;
    } catch (...) {
        rejection_ = rejection_type::failed;
        failure_ = std::current_exception();
        return nullptr;
    }
}

template <typename fn_type>
void* redis_reply_builder::dispatch_direct(const redisReadTask* task_value, fn_type&& fn) noexcept {
    if (!direct_discarding_ && direct_sink_ != nullptr) {
        try {
            fn(*direct_sink_, hiredis_task_depth(task_value), static_cast<std::size_t>(task_value->idx), hiredis_parent_info(task_value));
        } catch (...) {
            if (direct_failure_ == nullptr) {
                direct_failure_ = std::current_exception();
            }
            direct_discarding_ = true;
            direct_sink_ = nullptr;
        }
    }
    return &redis_direct_reply_sentinel;
}

void* redis_reply_builder::create_string(const redisReadTask* task_value, char* data, std::size_t size) noexcept {
    auto& builder = builder_of(task_value);
    std::string_view text(data, size);
    std::array<char, 3> verb_format{'t', 'x', 't'};
    if (task_value->type == REDIS_REPLY_VERB && size >= 4) {
        verb_format = {data[0], data[1], data[2]};
        // The reader has verified the "fmt:" prefix; the value excludes it.
        text.remove_prefix(4);
    }
    if (builder.direct_sink_ != nullptr || builder.direct_discarding_) {
        const auto kind = token_kind_from_hiredis(task_value->type);
        return builder.dispatch_direct(task_value, [&](redis_direct_sink& sink, std::size_t depth, std::size_t idx, redis_direct_token_parent parent) {
            sink.on_string(kind, text, depth, idx, parent);
        });
    }
    return builder.place(task_value, [&]() -> redis_value {
        switch (task_value->type) {
            case REDIS_REPLY_ERROR:
                return redis_types_access::error_value(text);
            case REDIS_REPLY_STATUS:
                return redis_types_access::simple_string_value(text);
            case REDIS_REPLY_BIGNUM:
                return redis_types_access::big_number_value(text);
            case REDIS_REPLY_VERB:
                return redis_types_access::verbatim_string_value(verb_format, text);
            case REDIS_REPLY_STRING:
            default:
                return redis_types_access::string_value(text);
        }
    });
}

void* redis_reply_builder::create_array(const redisReadTask* task_value, std::size_t elements) noexcept {
    auto& builder = builder_of(task_value);
    std::size_t depth = 0;
    for (auto* parent_value = task_value; parent_value != nullptr; parent_value = parent_value->parent) {
        if (++depth > builder.max_depth_) {
            builder.rejection_ = rejection_type::depth;
            return nullptr;
        }
    }
    if (elements > builder.remaining_elements_) {
        builder.rejection_ = rejection_type::elements;
        return nullptr;
    }
    if (builder.direct_sink_ != nullptr || builder.direct_discarding_) {
        const auto kind = token_kind_from_hiredis(task_value->type);
        auto* const node = builder.dispatch_direct(task_value, [&](redis_direct_sink& sink, std::size_t token_depth, std::size_t idx, redis_direct_token_parent parent) {
            sink.on_container_begin(kind, elements, token_depth, idx, parent);
        });
        builder.remaining_elements_ -= elements;
        return node;
    }
    // Reserve only what the buffered bytes can already describe; a header
    // announcing more elements grows the array as they actually arrive.
    const auto buffered = builder.reader_->len - builder.reader_->pos;
    const auto capacity = (std::min)(elements, buffered / 3);
    auto* node = builder.place(task_value, [&]() -> redis_value {
        switch (task_value->type) {
            case REDIS_REPLY_MAP:
            case REDIS_REPLY_ATTR:
                return redis_types_access::map_value(capacity / 2);
            case REDIS_REPLY_SET:
                return redis_types_access::set_value(capacity);
            case REDIS_REPLY_PUSH:
                return redis_types_access::pushed_value(capacity);
            case REDIS_REPLY_ARRAY:
            default:
                return redis_types_access::array_value(capacity);
        }
    });
    if (node != nullptr) {
        builder.remaining_elements_ -= elements;
    }
    return node;
}

void* redis_reply_builder::create_integer(const redisReadTask* task_value, long long value) noexcept {
    auto& builder = builder_of(task_value);
    if (builder.direct_sink_ != nullptr || builder.direct_discarding_) {
        return builder.dispatch_direct(task_value, [&](redis_direct_sink& sink, std::size_t depth, std::size_t idx, redis_direct_token_parent parent) {
            sink.on_integer(static_cast<std::int64_t>(value), depth, idx, parent);
        });
    }
    return builder.place(task_value, [&] {
        return redis_types_access::integer_value(static_cast<std::int64_t>(value));
    });
}

void* redis_reply_builder::create_double(const redisReadTask* task_value, double value, char* data, std::size_t size) noexcept {
    auto& builder = builder_of(task_value);
    const std::string_view raw(data, size);
    const double parsed = resolve_hiredis_double(value, raw);
    if (builder.direct_sink_ != nullptr || builder.direct_discarding_) {
        return builder.dispatch_direct(task_value, [&](redis_direct_sink& sink, std::size_t depth, std::size_t idx, redis_direct_token_parent parent) {
            sink.on_double(parsed, raw, depth, idx, parent);
        });
    }
    return builder.place(task_value, [&] {
        return redis_types_access::double_value(parsed);
    });
}

void* redis_reply_builder::create_nil(const redisReadTask* task_value) noexcept {
    auto& builder = builder_of(task_value);
    if (builder.direct_sink_ != nullptr || builder.direct_discarding_) {
        return builder.dispatch_direct(task_value, [&](redis_direct_sink& sink, std::size_t depth, std::size_t idx, redis_direct_token_parent parent) {
            sink.on_nil(depth, idx, parent);
        });
    }
    return builder.place(task_value, [&] {
        return redis_types_access::null_value();
    });
}

void* redis_reply_builder::create_bool(const redisReadTask* task_value, int value) noexcept {
    auto& builder = builder_of(task_value);
    if (builder.direct_sink_ != nullptr || builder.direct_discarding_) {
        return builder.dispatch_direct(task_value, [&](redis_direct_sink& sink, std::size_t depth, std::size_t idx, redis_direct_token_parent parent) {
            sink.on_boolean(value != 0, depth, idx, parent);
        });
    }
    return builder.place(task_value, [&] {
        return redis_types_access::boolean_value(value != 0);
    });
}

void redis_reply_builder::free_object(void* reply) noexcept {
    if (reply == nullptr || reply == &redis_direct_reply_sentinel) {
        return;
    }
    auto* root = static_cast<root_slot*>(reply);
    auto& owner = root->owner_;
    owner.root_.reset();
}

std::vector<redis_value>& redis_types_access::elements(redis_value& value) noexcept {
    if (auto* arr = std::get_if<redis_value::array_node>(&value.storage_)) {
        return arr->items_;
    }
    if (auto* set_val = std::get_if<redis_value::set_node>(&value.storage_)) {
        return set_val->items_;
    }
    return std::get<redis_value::pushed_node>(value.storage_).items_;
}

std::vector<redis_map_entry>& redis_types_access::map_entries(redis_value& value) noexcept {
    return std::get<redis_value::map_node>(value.storage_).entries_;
}

std::string& redis_types_access::text(redis_value& value) noexcept {
    if (auto* bulk = std::get_if<redis_value::bulk_string_node>(&value.storage_)) {
        return bulk->value_;
    }
    if (auto* simple = std::get_if<redis_value::simple_string_node>(&value.storage_)) {
        return simple->value_;
    }
    if (auto* verb = std::get_if<redis_value::verbatim_string_node>(&value.storage_)) {
        return verb->value_;
    }
    if (auto* bignum = std::get_if<redis_value::big_number_node>(&value.storage_)) {
        return bignum->value_;
    }
    return std::get<redis_value::error_node>(value.storage_).message_;
}

namespace {

[[nodiscard]] std::optional<redis_scan_cursor> decode_redis_cursor(std::string_view value) {
    const auto cursor_value = parse_integer<std::uint64_t>(value);
    if (!cursor_value) {
        throw redis_error(backend_error_code::protocol_error, "invalid redis scan cursor");
    }
    if (*cursor_value == 0) {
        return std::nullopt;
    }
    return redis_types_access::scan_cursor(*cursor_value);
}

void throw_if_redis_error(const redis_value& value) {
    if (value.is_error()) {
        throw redis_error(backend_error_code::command_failed, value.error());
    }
}

[[nodiscard]] std::span<redis_value> redis_sequence_mut(redis_value& value) {
    throw_if_redis_error(value);
    if (!value.is_array() && !value.is_set() && !value.is_pushed()) {
        throw redis_error(backend_error_code::protocol_error, "redis reply is not an array");
    }
    return redis_types_access::elements(value);
}

[[nodiscard]] std::span<const redis_value> redis_sequence_view(const redis_value& value) {
    throw_if_redis_error(value);
    if (value.is_array()) {
        return value.array();
    }
    if (value.is_set()) {
        return value.set();
    }
    if (value.is_pushed()) {
        return value.pushed();
    }
    throw redis_error(backend_error_code::protocol_error, "redis reply is not an array");
}

[[nodiscard]] double decode_score_value(const redis_value& score_value, std::string_view context_value) {
    throw_if_redis_error(score_value);
    if (score_value.is_double()) {
        return score_value.double_value();
    }
    if (score_value.is_integer()) {
        return static_cast<double>(score_value.integer());
    }
    return decode_redis_double(redis_value_string(score_value), context_value);
}

}  // namespace

std::string_view redis_value_string(const redis_value& value) {
    throw_if_redis_error(value);
    if (!value.is_string()) {
        throw redis_error(backend_error_code::protocol_error, "redis reply is not a string");
    }
    return value.string();
}

std::string take_redis_string(redis_value&& value) {
    (void)redis_value_string(value);
    return std::move(value).take_string();
}

std::int64_t redis_value_integer(const redis_value& value) {
    throw_if_redis_error(value);
    if (!value.is_integer()) {
        throw redis_error(backend_error_code::protocol_error, "redis reply is not an integer");
    }
    return value.integer();
}

bool redis_value_integer_bool(const redis_value& value) {
    throw_if_redis_error(value);
    if (value.is_boolean()) {
        return value.boolean();
    }
    const auto integer = redis_value_integer(value);
    if (integer == 0) {
        return false;
    }
    if (integer == 1) {
        return true;
    }
    throw redis_error(backend_error_code::protocol_error, "redis boolean reply is not 0 or 1");
}

std::span<const redis_value> redis_value_array(const redis_value& value) {
    throw_if_redis_error(value);
    if (!value.is_array()) {
        throw redis_error(backend_error_code::protocol_error, "redis reply is not an array");
    }
    return value.array();
}

std::span<redis_value> redis_value_array(redis_value& value) {
    (void)redis_value_array(std::as_const(value));
    return redis_types_access::elements(value);
}

std::vector<redis_value> take_redis_value_array(redis_value&& value) {
    (void)redis_value_array(std::as_const(value));
    return std::move(value).take_array();
}

void throw_if_redis_transaction_reply_error(const redis_value& value, std::size_t index) {
    if (!value.is_error()) {
        return;
    }
    std::array<char, max_decimal_size> index_digits;
    const auto index_text = format_decimal(index_digits, index);
    std::string message;
    message.reserve(26 + index_text.size() + value.error().size());
    message.append("redis transaction reply ");
    message.append(index_text);
    message.append(": ");
    message.append(value.error());
    throw redis_error(backend_error_code::command_failed, message);
}

std::optional<std::string> decode_redis_optional_string(redis_value&& value) {
    if (value.is_null()) {
        return std::nullopt;
    }
    return take_redis_string(std::move(value));
}

std::int64_t decode_redis_integer(redis_value&& value) {
    return redis_value_integer(value);
}

bool decode_redis_integer_bool(redis_value&& value) {
    return redis_value_integer_bool(value);
}

void decode_redis_ok(redis_value&& value) {
    if (!http_ascii_equals_ignore_case(redis_value_string(value), "OK")) {
        throw redis_error(backend_error_code::command_failed, "unexpected redis status reply");
    }
}

void decode_redis_pong(redis_value&& value) {
    if (!http_ascii_equals_ignore_case(redis_value_string(value), "PONG")) {
        throw redis_error(backend_error_code::command_failed, "unexpected redis ping reply");
    }
}

std::vector<bool> decode_redis_bool_array(redis_value&& value) {
    const auto items = redis_sequence_view(value);
    std::vector<bool> output;
    output.reserve(items.size());
    for (const auto& item : items) {
        output.emplace_back(redis_value_integer_bool(item));
    }
    return output;
}

std::vector<std::optional<std::string>> decode_redis_optional_string_array(redis_value&& value) {
    const auto items = redis_sequence_mut(value);
    std::vector<std::optional<std::string>> output;
    output.reserve(items.size());
    for (auto& item : items) {
        output.emplace_back(decode_redis_optional_string(std::move(item)));
    }
    return output;
}

std::optional<double> decode_redis_optional_double(redis_value&& value, std::string_view context_value) {
    throw_if_redis_error(value);
    if (value.is_null()) {
        return std::nullopt;
    }
    return decode_score_value(value, context_value);
}

redis_set_result decode_redis_set_reply(redis_value&& value, const redis_set_options& options) {
    const auto returns_previous = redis_set_returns_previous(options.previous_value_);
    if (value.is_null()) {
        const bool applied = returns_previous && (!options.condition_.has_value() || *options.condition_ == redis_set_condition::if_absent);
        return redis_types_access::set_result(applied);
    }
    if (!returns_previous) {
        if (!http_ascii_equals_ignore_case(redis_value_string(value), "OK")) {
            throw redis_error(backend_error_code::command_failed, "unexpected redis set reply");
        }
        return redis_types_access::set_result(true);
    }
    const bool applied = !options.condition_.has_value() || *options.condition_ != redis_set_condition::if_absent;
    return redis_types_access::set_result(applied, take_redis_string(std::move(value)));
}

redis_ttl decode_redis_ttl(redis_value&& value, bool seconds_precision) {
    const auto integer = redis_value_integer(value);
    if (integer == -2) {
        return redis_types_access::ttl(redis_ttl_state::missing);
    }
    if (integer == -1) {
        return redis_types_access::ttl(redis_ttl_state::persistent);
    }
    if (integer < 0) {
        throw redis_error(backend_error_code::protocol_error, "invalid redis TTL reply");
    }
    using milliseconds_type = std::chrono::milliseconds;
    auto milliseconds = integer;
    if (seconds_precision) {
        constexpr auto scale = milliseconds_type(std::chrono::seconds(1)).count();
        if (integer > (milliseconds_type::max)().count() / scale) {
            throw redis_error(backend_error_code::protocol_error, "redis TTL reply exceeds milliseconds range");
        }
        milliseconds *= scale;
    }
    return redis_types_access::ttl(redis_ttl_state::expiring, milliseconds_type(milliseconds));
}

// Redis replies non-finite doubles textually: scores added as +inf/-inf come
// back as "inf"/"-inf", and RESP3-style doubles may also be "nan". Every other
// spelling must be a plain finite decimal.
double decode_redis_double(std::string_view value, std::string_view context_value) {
    if (value == "inf" || value == "+inf") {
        return std::numeric_limits<double>::infinity();
    }
    if (value == "-inf") {
        return -std::numeric_limits<double>::infinity();
    }
    if (value == "nan") {
        return std::numeric_limits<double>::quiet_NaN();
    }
    const auto output = detail::parse_decimal_number(value);
    if (!output || !std::isfinite(*output)) {
        throw redis_error(backend_error_code::protocol_error, context_value);
    }
    return *output;
}

std::vector<redis_key_value> decode_redis_key_value_array(redis_value&& value, std::string_view context_value) {
    throw_if_redis_error(value);
    if (value.is_map()) {
        auto& entries = redis_types_access::map_entries(value);
        std::vector<redis_key_value> result;
        result.reserve(entries.size());
        for (auto& entry : entries) {
            result.push_back(redis_types_access::key_value(take_redis_string(std::move(entry.key_)), take_redis_string(std::move(entry.value_))));
        }
        return result;
    }
    const auto values = redis_sequence_mut(value);
    if (values.size() % 2 != 0) {
        throw redis_error(backend_error_code::protocol_error, context_value);
    }
    std::vector<redis_key_value> result;
    result.reserve(values.size() / 2);
    for (std::size_t i = 0; i < values.size(); i += 2) {
        result.push_back(redis_types_access::key_value(take_redis_string(std::move(values[i])), take_redis_string(std::move(values[i + 1]))));
    }
    return result;
}

std::vector<redis_scored_value> decode_redis_scored_array(redis_value&& value) {
    throw_if_redis_error(value);
    if (value.is_map()) {
        auto& entries = redis_types_access::map_entries(value);
        std::vector<redis_scored_value> result;
        result.reserve(entries.size());
        for (auto& entry : entries) {
            const auto score = decode_score_value(entry.value_, "invalid redis score");
            result.push_back(redis_types_access::scored_value(take_redis_string(std::move(entry.key_)), score));
        }
        return result;
    }
    const auto values = redis_sequence_mut(value);
    if (!values.empty() && (values[0].is_array() || values[0].is_set() || values[0].is_pushed())) {
        std::vector<redis_scored_value> result;
        result.reserve(values.size());
        for (auto& pair_node : values) {
            const auto pair = redis_sequence_mut(pair_node);
            if (pair.size() != 2) {
                throw redis_error(backend_error_code::protocol_error, "unexpected redis scored pair reply");
            }
            const auto score = decode_score_value(pair[1], "invalid redis score");
            result.push_back(redis_types_access::scored_value(take_redis_string(std::move(pair[0])), score));
        }
        return result;
    }
    if (values.size() % 2 != 0) {
        throw redis_error(backend_error_code::protocol_error, "unexpected redis scored array reply");
    }
    std::vector<redis_scored_value> result;
    result.reserve(values.size() / 2);
    for (std::size_t i = 0; i < values.size(); i += 2) {
        const auto score = decode_score_value(values[i + 1], "invalid redis score");
        result.push_back(redis_types_access::scored_value(take_redis_string(std::move(values[i])), score));
    }
    return result;
}

std::vector<std::string> decode_redis_string_array(redis_value&& value) {
    const auto items = redis_sequence_mut(value);
    std::vector<std::string> output;
    output.reserve(items.size());
    for (auto& item : items) {
        output.emplace_back(take_redis_string(std::move(item)));
    }
    return output;
}

namespace {

// SCAN-family replies share one envelope: [cursor, payload]. The payload is
// handed to the matching array decoder.
template <typename result_type, typename payload_decoder_type>
[[nodiscard]] result_type decode_redis_scan_envelope(redis_value&& value, result_type result_value, std::string_view context_value, payload_decoder_type decode_payload) {
    const auto root = redis_value_array(value);
    if (root.size() != 2) {
        throw redis_error(backend_error_code::protocol_error, context_value);
    }
    redis_types_access::next_cursor(result_value) = decode_redis_cursor(redis_value_string(root[0]));
    decode_payload(result_value, std::move(root[1]));
    return result_value;
}

}  // namespace

redis_scan_result decode_redis_scan_result(redis_value&& value) {
    return decode_redis_scan_envelope(std::move(value), redis_types_access::scan_page<std::string>(), "unexpected redis scan reply", [](redis_scan_result& result_value, redis_value&& payload) {
        redis_types_access::entries(result_value) = decode_redis_string_array(std::move(payload));
    });
}

redis_hscan_result decode_redis_hscan_result(redis_value&& value) {
    return decode_redis_scan_envelope(std::move(value), redis_types_access::scan_page<redis_key_value>(), "unexpected redis hscan reply", [](redis_hscan_result& result_value, redis_value&& payload) {
        redis_types_access::entries(result_value) = decode_redis_key_value_array(std::move(payload), "unexpected redis hscan entry count");
    });
}

redis_zscan_result decode_redis_zscan_result(redis_value&& value) {
    return decode_redis_scan_envelope(std::move(value), redis_types_access::scan_page<redis_scored_value>(), "unexpected redis zscan reply", [](redis_zscan_result& result_value, redis_value&& payload) {
        redis_types_access::entries(result_value) = decode_redis_scored_array(std::move(payload));
    });
}

std::optional<redis_key_value> decode_redis_blocking_pop_reply(redis_value&& value) {
    if (value.is_null()) {
        return std::nullopt;
    }
    const auto items = redis_value_array(value);
    if (items.size() != 2) {
        throw redis_error(backend_error_code::protocol_error, "unexpected redis blocking pop reply");
    }
    return redis_types_access::key_value(take_redis_string(std::move(items[0])), take_redis_string(std::move(items[1])));
}

std::optional<std::vector<redis_stream_read_result>> decode_redis_stream_read_reply(redis_value&& value) {
    throw_if_redis_error(value);
    if (value.is_null()) {
        return std::nullopt;
    }

    auto decode_stream_entries = [](std::string&& stream_name, redis_value&& entries_node) -> redis_stream_read_result {
        auto stream = redis_types_access::stream_read_result(std::move(stream_name));
        const auto entry_values = redis_sequence_mut(entries_node);
        auto& entries = redis_types_access::entries(stream);
        entries.reserve(entry_values.size());
        for (auto& entry_value : entry_values) {
            const auto entry_parts = redis_sequence_mut(entry_value);
            if (entry_parts.size() != 2) {
                throw redis_error(backend_error_code::protocol_error, "unexpected redis stream entry reply");
            }
            auto parsed_entry = redis_types_access::stream_entry(take_redis_string(std::move(entry_parts[0])));
            if (!entry_parts[1].is_null()) {
                redis_types_access::fields(parsed_entry) = decode_redis_key_value_array(std::move(entry_parts[1]), "unexpected redis stream field reply");
            }
            entries.emplace_back(std::move(parsed_entry));
        }
        return stream;
    };

    if (value.is_map()) {
        auto& map_items = redis_types_access::map_entries(value);
        std::vector<redis_stream_read_result> streams;
        streams.reserve(map_items.size());
        for (auto& entry : map_items) {
            streams.emplace_back(decode_stream_entries(take_redis_string(std::move(entry.key_)), std::move(entry.value_)));
        }
        return streams;
    }

    const auto stream_values = redis_sequence_mut(value);
    std::vector<redis_stream_read_result> streams;
    streams.reserve(stream_values.size());
    for (auto& stream_value : stream_values) {
        const auto stream_parts = redis_sequence_mut(stream_value);
        if (stream_parts.size() != 2) {
            throw redis_error(backend_error_code::protocol_error, "unexpected redis stream read reply");
        }
        streams.emplace_back(decode_stream_entries(take_redis_string(std::move(stream_parts[0])), std::move(stream_parts[1])));
    }
    return streams;
}

// RESP2/RESP3 subscribed-mode pushes are array/push frames led by their kind:
// confirmations carry the name (nil when UNSUBSCRIBE finds nothing to leave)
// and the remaining subscription count; messages carry the channel and payload,
// with the matched pattern first for a pattern subscription.
redis_pubsub_event decode_redis_pubsub_event(const redis_value& value) {
    constexpr std::string_view malformed = "unexpected redis pub/sub push";
    const auto items = redis_sequence_view(value);
    if (items.size() < 3 || items.size() > 4) {
        throw redis_error(backend_error_code::protocol_error, malformed);
    }
    const auto kind = redis_value_string(items[0]);
    const auto optional_name = [&](const redis_value& item) -> std::optional<std::string_view> {
        return item.is_null() ? std::nullopt : std::optional(redis_value_string(item));
    };
    if (items.size() == 3) {
        if (kind == "message") {
            return redis_types_access::pubsub_message(redis_value_string(items[1]), std::nullopt, redis_value_string(items[2]));
        }
        const bool pattern = kind == "psubscribe" || kind == "punsubscribe";
        const bool subscribed = kind == "subscribe" || kind == "psubscribe";
        if (!subscribed && kind != "unsubscribe" && kind != "punsubscribe") {
            throw redis_error(backend_error_code::protocol_error, malformed);
        }
        const auto name = optional_name(items[1]);
        const auto confirmation_kind = pattern ? (subscribed ? redis_pubsub_confirmation_kind::pattern_subscribed : redis_pubsub_confirmation_kind::pattern_unsubscribed) : (subscribed ? redis_pubsub_confirmation_kind::subscribed : redis_pubsub_confirmation_kind::unsubscribed);
        return redis_types_access::pubsub_confirmation(confirmation_kind, name, redis_value_integer(items[2]));
    }
    if (kind != "pmessage") {
        throw redis_error(backend_error_code::protocol_error, malformed);
    }
    return redis_types_access::pubsub_message(redis_value_string(items[2]), redis_value_string(items[1]), redis_value_string(items[3]));
}

// RESP2 answers PING on a subscribed connection with the push-shaped
// ["pong", <argument>]; once the last subscription is gone the connection is
// back in normal mode and answers +PONG, which is also the RESP3 reply (though
// RESP3 servers in pubsub push mode may also send >2 ["pong", ""]).
bool is_redis_subscription_pong(const redis_value& value) {
    if (value.is_string()) {
        return http_ascii_equals_ignore_case(value.string(), "PONG");
    }
    if (!value.is_array() && !value.is_pushed()) {
        return false;
    }
    const auto items = value.is_pushed() ? value.pushed() : value.array();
    return items.size() == 2 && items[0].is_string() && http_ascii_equals_ignore_case(items[0].string(), "pong") && items[1].is_string() && items[1].string().empty();
}

}  // namespace ruvia::detail

namespace ruvia {

redis_error::redis_error(backend_error_code code, std::string_view message) :
    std::system_error(make_error_code(code), std::string(message)) {}

redis_value::array_node::array_node(std::size_t capacity) {
    items_.reserve(capacity);
}
redis_value::array_node::array_node(const array_node&) = default;
redis_value::array_node::array_node(array_node&&) noexcept = default;
redis_value::array_node& redis_value::array_node::operator=(const array_node&) = default;
redis_value::array_node& redis_value::array_node::operator=(array_node&&) noexcept = default;
redis_value::array_node::~array_node() = default;

redis_value::set_node::set_node(std::size_t capacity) {
    items_.reserve(capacity);
}
redis_value::set_node::set_node(const set_node&) = default;
redis_value::set_node::set_node(set_node&&) noexcept = default;
redis_value::set_node& redis_value::set_node::operator=(const set_node&) = default;
redis_value::set_node& redis_value::set_node::operator=(set_node&&) noexcept = default;
redis_value::set_node::~set_node() = default;

redis_value::pushed_node::pushed_node(std::size_t capacity) {
    items_.reserve(capacity);
}
redis_value::pushed_node::pushed_node(const pushed_node&) = default;
redis_value::pushed_node::pushed_node(pushed_node&&) noexcept = default;
redis_value::pushed_node& redis_value::pushed_node::operator=(const pushed_node&) = default;
redis_value::pushed_node& redis_value::pushed_node::operator=(pushed_node&&) noexcept = default;
redis_value::pushed_node::~pushed_node() = default;

redis_value::map_node::map_node(std::size_t capacity) {
    entries_.reserve(capacity);
}
redis_value::map_node::map_node(const map_node&) = default;
redis_value::map_node::map_node(map_node&&) noexcept = default;
redis_value::map_node& redis_value::map_node::operator=(const map_node&) = default;
redis_value::map_node& redis_value::map_node::operator=(map_node&&) noexcept = default;
redis_value::map_node::~map_node() = default;

redis_value::redis_value() noexcept = default;
redis_value::redis_value(const redis_value&) = default;
redis_value::redis_value(redis_value&&) noexcept = default;
redis_value::~redis_value() = default;

redis_value& redis_value::operator=(const redis_value& other) {
    if (this != &other) {
        redis_value owned(other);
        storage_.swap(owned.storage_);
    }
    return *this;
}

redis_value& redis_value::operator=(redis_value&& other) noexcept {
    if (this != &other) {
        storage_ = std::move(other.storage_);
        other.storage_.emplace<std::monostate>();
    }
    return *this;
}

redis_value::kind_type redis_value::kind() const noexcept {
    static constexpr std::array<kind_type, std::variant_size_v<storage_type>> kinds{
        kind_type::null,
        kind_type::boolean,
        kind_type::integer,
        kind_type::double_,
        kind_type::big_number,
        kind_type::simple_string,
        kind_type::bulk_string,
        kind_type::verbatim_string,
        kind_type::error_reply,
        kind_type::array,
        kind_type::set,
        kind_type::pushed,
        kind_type::map,
    };
    return kinds[storage_.index()];
}

bool redis_value::boolean() const {
    const auto* value = std::get_if<bool>(&storage_);
    if (value == nullptr) {
        throw std::logic_error("redis value is not a boolean");
    }
    return *value;
}

std::int64_t redis_value::integer() const {
    const auto* value = std::get_if<std::int64_t>(&storage_);
    if (value == nullptr) {
        throw std::logic_error("redis value is not an integer");
    }
    return *value;
}

double redis_value::double_value() const {
    const auto* value = std::get_if<double>(&storage_);
    if (value == nullptr) {
        throw std::logic_error("redis value is not a double");
    }
    return *value;
}

std::string_view redis_value::big_number() const& {
    const auto* node = std::get_if<big_number_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not a big number");
    }
    return node->value_;
}

std::string redis_value::take_big_number() && {
    auto* node = std::get_if<big_number_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not a big number");
    }
    auto taken = std::move(node->value_);
    storage_.emplace<std::monostate>();
    return taken;
}

std::string_view redis_value::string() const& {
    if (const auto* bulk = std::get_if<bulk_string_node>(&storage_)) {
        return bulk->value_;
    }
    if (const auto* simple = std::get_if<simple_string_node>(&storage_)) {
        return simple->value_;
    }
    if (const auto* verb = std::get_if<verbatim_string_node>(&storage_)) {
        return verb->value_;
    }
    throw std::logic_error("redis value is not a string");
}

std::string redis_value::take_string() && {
    std::string taken;
    if (auto* bulk = std::get_if<bulk_string_node>(&storage_)) {
        taken = std::move(bulk->value_);
    } else if (auto* simple = std::get_if<simple_string_node>(&storage_)) {
        taken = std::move(simple->value_);
    } else if (auto* verb = std::get_if<verbatim_string_node>(&storage_)) {
        taken = std::move(verb->value_);
    } else {
        throw std::logic_error("redis value is not a string");
    }
    storage_.emplace<std::monostate>();
    return taken;
}

std::string_view redis_value::verbatim_format() const& {
    const auto* verb = std::get_if<verbatim_string_node>(&storage_);
    if (verb == nullptr) {
        throw std::logic_error("redis value is not a verbatim string");
    }
    return {verb->format_.data(), verb->format_.size()};
}

std::string_view redis_value::error() const& {
    const auto* node = std::get_if<error_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not an error");
    }
    return node->message_;
}

std::string redis_value::take_error() && {
    auto* node = std::get_if<error_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not an error");
    }
    auto taken = std::move(node->message_);
    storage_.emplace<std::monostate>();
    return taken;
}

std::span<const redis_value> redis_value::array() const& {
    const auto* node = std::get_if<array_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not an array");
    }
    return node->items_;
}

std::vector<redis_value> redis_value::take_array() && {
    auto* node = std::get_if<array_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not an array");
    }
    auto taken = std::move(node->items_);
    storage_.emplace<std::monostate>();
    return taken;
}

std::span<const redis_map_entry> redis_value::map() const& {
    const auto* node = std::get_if<map_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not a map");
    }
    return node->entries_;
}

std::vector<redis_map_entry> redis_value::take_map() && {
    auto* node = std::get_if<map_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not a map");
    }
    auto taken = std::move(node->entries_);
    storage_.emplace<std::monostate>();
    return taken;
}

std::span<const redis_value> redis_value::set() const& {
    const auto* node = std::get_if<set_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not a set");
    }
    return node->items_;
}

std::vector<redis_value> redis_value::take_set() && {
    auto* node = std::get_if<set_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not a set");
    }
    auto taken = std::move(node->items_);
    storage_.emplace<std::monostate>();
    return taken;
}

std::span<const redis_value> redis_value::pushed() const& {
    const auto* node = std::get_if<pushed_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not a push reply");
    }
    return node->items_;
}

std::vector<redis_value> redis_value::take_pushed() && {
    auto* node = std::get_if<pushed_node>(&storage_);
    if (node == nullptr) {
        throw std::logic_error("redis value is not a push reply");
    }
    auto taken = std::move(node->items_);
    storage_.emplace<std::monostate>();
    return taken;
}

bool operator==(const redis_map_entry& left, const redis_map_entry& right) {
    return left.key_ == right.key_ && left.value_ == right.value_;
}

bool operator==(const redis_value& left, const redis_value& right) {
    if (left.kind() != right.kind()) {
        return false;
    }
    switch (left.kind()) {
        case redis_value::kind_type::null:
            return true;
        case redis_value::kind_type::boolean:
            return std::get<bool>(left.storage_) == std::get<bool>(right.storage_);
        case redis_value::kind_type::integer:
            return std::get<std::int64_t>(left.storage_) == std::get<std::int64_t>(right.storage_);
        case redis_value::kind_type::double_:
            return std::get<double>(left.storage_) == std::get<double>(right.storage_);
        case redis_value::kind_type::big_number:
            return std::get<redis_value::big_number_node>(left.storage_) == std::get<redis_value::big_number_node>(right.storage_);
        case redis_value::kind_type::simple_string:
            return std::get<redis_value::simple_string_node>(left.storage_) == std::get<redis_value::simple_string_node>(right.storage_);
        case redis_value::kind_type::bulk_string:
            return std::get<redis_value::bulk_string_node>(left.storage_) == std::get<redis_value::bulk_string_node>(right.storage_);
        case redis_value::kind_type::verbatim_string:
            return std::get<redis_value::verbatim_string_node>(left.storage_) == std::get<redis_value::verbatim_string_node>(right.storage_);
        case redis_value::kind_type::error_reply:
            return std::get<redis_value::error_node>(left.storage_) == std::get<redis_value::error_node>(right.storage_);
        case redis_value::kind_type::array:
            return std::get<redis_value::array_node>(left.storage_).items_ == std::get<redis_value::array_node>(right.storage_).items_;
        case redis_value::kind_type::set:
            return std::get<redis_value::set_node>(left.storage_).items_ == std::get<redis_value::set_node>(right.storage_).items_;
        case redis_value::kind_type::pushed:
            return std::get<redis_value::pushed_node>(left.storage_).items_ == std::get<redis_value::pushed_node>(right.storage_).items_;
        case redis_value::kind_type::map:
            return std::get<redis_value::map_node>(left.storage_).entries_ == std::get<redis_value::map_node>(right.storage_).entries_;
    }
    return false;
}

redis_value redis_value::null_value() noexcept {
    return {};
}

redis_value redis_value::boolean_value(bool input) noexcept {
    redis_value value;
    value.storage_.emplace<bool>(input);
    return value;
}

redis_value redis_value::integer_value(std::int64_t input) noexcept {
    redis_value value;
    value.storage_.emplace<std::int64_t>(input);
    return value;
}

redis_value redis_value::double_value_of(double input) noexcept {
    redis_value value;
    value.storage_.emplace<double>(input);
    return value;
}

redis_value redis_value::big_number_value(std::string_view input) {
    redis_value value;
    value.storage_.emplace<big_number_node>(std::string(input.data(), input.size()));
    return value;
}

redis_value redis_value::simple_string_value(std::string_view input) {
    redis_value value;
    value.storage_.emplace<simple_string_node>(std::string(input.data(), input.size()));
    return value;
}

redis_value redis_value::bulk_string_value(std::string_view input) {
    redis_value value;
    value.storage_.emplace<bulk_string_node>(std::string(input.data(), input.size()));
    return value;
}

redis_value redis_value::verbatim_string_value(std::array<char, 3> format, std::string_view input) {
    redis_value value;
    value.storage_.emplace<verbatim_string_node>(format, std::string(input.data(), input.size()));
    return value;
}

redis_value redis_value::error_value(std::string_view input) {
    redis_value value;
    value.storage_.emplace<error_node>(std::string(input.data(), input.size()));
    return value;
}

redis_value redis_value::array_value(std::size_t capacity) {
    redis_value value;
    value.storage_.emplace<array_node>(capacity);
    return value;
}

redis_value redis_value::set_value(std::size_t capacity) {
    redis_value value;
    value.storage_.emplace<set_node>(capacity);
    return value;
}

redis_value redis_value::pushed_value(std::size_t capacity) {
    redis_value value;
    value.storage_.emplace<pushed_node>(capacity);
    return value;
}

redis_value redis_value::map_value(std::size_t capacity) {
    redis_value value;
    value.storage_.emplace<map_node>(capacity);
    return value;
}

}  // namespace ruvia
