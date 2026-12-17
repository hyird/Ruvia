#include "http_response_headers_stage.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>

#include "http_connection_fields.h"
#include "http_field_kind.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_response_headers_ops.h"
#include "response_header_batch.h"
#include "ruvia/decimal_text.h"
#include "ruvia/http_cookie.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_representation.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_headers.h"

namespace ruvia::detail {

const http_field_classification& classify_response_header(std::string_view key, std::string_view value) {
    // Check the descriptor's representable storage before any grammar scan;
    // callers may provide a view over a bounded buffer with a hostile length.
    validate_response_header_storage_size(key.size(), value.size());
    return classify_http_field_name(key);
}

void validate_response_header_syntax(const http_field_classification& field, std::string_view key, std::string_view value) {
    if (!field.valid_name(key)) {
        throw std::invalid_argument("invalid HTTP header name");
    }
    if (!is_valid_http_header_value(value)) {
        throw std::invalid_argument("invalid HTTP header value");
    }
}

void validate_response_header_value(http_field_kind kind, std::string_view value) {
    if (kind == http_field_kind::other) {
        return;
    }
    http_connection_options connection_options;
    http_upgrade_protocols upgrade_protocols;
    switch (parse_http_response_control_field(kind, value, connection_options, upgrade_protocols)) {
        case http_response_control_field_status::invalid_connection:
            throw std::invalid_argument("invalid HTTP Connection header");
        case http_response_control_field_status::invalid_upgrade:
            throw std::invalid_argument("invalid HTTP Upgrade header");
        case http_response_control_field_status::te_forbidden:
            throw std::invalid_argument("TE is not a response field");
        case http_response_control_field_status::ok:
            break;
    }
    response_field_state fields;
    if (validate_response_field(kind, value, fields) != response_field_status::ok) {
        throw std::invalid_argument("invalid HTTP response field value");
    }
}

}  // namespace ruvia::detail

namespace ruvia {

namespace {

[[nodiscard]] bool response_header_mode_appends(http_response_header_mode mode) {
    switch (mode) {
        case http_response_header_mode::replace:
            return false;
        case http_response_header_mode::append:
            return true;
    }
    throw std::invalid_argument("invalid HTTP response header mode");
}

}  // namespace

void http_response_headers::set_cookie(const set_cookie_plan& plan) {
    // RFC 6265 section 5.2.4 treats an omitted or non-absolute Path as
    // the default-path. Keep the wire value, but look up its parsed scope.
    const bool has_path = plan.path().starts_with('/');
    auto* retained = find_set_cookie_header({
        .wire_prefix_ = plan.wire_prefix(),
        .name_ = plan.name(),
        .path_ = has_path ? plan.path() : std::string_view{},
        .domain_ = plan.domain(),
        .partitioned_ = plan.partitioned_,
    });
    if (retained == nullptr || detail::response_header_storage_overlaps(*retained, plan.name_) || detail::response_header_storage_overlaps(*retained, plan.value_) || detail::response_header_storage_overlaps(*retained, plan.path_) || detail::response_header_storage_overlaps(*retained, plan.domain_)) {
        auto prepared = make_uninitialized_header("Set-Cookie", plan.size(), detail::response_header_set_cookie);
        plan.write_fields(detail::http_response_header_access::value_begin(prepared));
        if (retained == nullptr) {
            append_occurrence(prepared);
            return;
        }
        release_header(*retained);
        *retained = prepared;
    } else {
        assign_uninitialized_value(*retained, "Set-Cookie", plan.size(), detail::response_header_set_cookie);
        plan.write_fields(detail::http_response_header_access::value_begin(*retained));
    }
    retained->append_ = true;
}

http_response_header* http_response_headers::find_set_cookie_header(std::string_view value) noexcept {
    if ((known_header_bits_ & detail::response_header_set_cookie) == 0) {
        return nullptr;
    }
    const auto key = set_cookie_storage_key::parse(value);
    return key ? find_set_cookie_header(*key) : nullptr;
}

http_response_header* http_response_headers::find_set_cookie_header(const set_cookie_storage_key& key) noexcept {
    if ((known_header_bits_ & detail::response_header_set_cookie) == 0) {
        return nullptr;
    }
    const auto slot = detail::response_known_header_slot(detail::response_header_set_cookie);
    const auto start = slot < known_header_indexes_.size() && known_header_indexes_[slot] > 0 ? static_cast<std::size_t>(known_header_indexes_[slot] - 1) : std::size_t{0};
    for (auto* header = mutable_begin() + start; header != mutable_end(); ++header) {
        if (detail::http_response_header_access::known_bit(*header) == detail::response_header_set_cookie && key.matches(header->value())) {
            return header;
        }
    }
    return nullptr;
}

void http_response_headers::descriptor_stage::require_appendable(std::uint32_t bit) {
    if (detail::response_header_append_forbidden(bit)) {
        throw std::invalid_argument("HTTP response header cannot be appended");
    }
}

void http_response_headers::descriptor_stage::write_field(http_response_headers& owner, std::string_view key, std::string_view value, std::uint32_t known_bit, bool append) {
    if (append) {
        require_appendable(known_bit);
        if (known_bit == detail::response_header_set_cookie) {
            key = "Set-Cookie";
            if (auto* retained = owner.find_set_cookie_header(value)) {
                owner.assign(*retained, key, value, known_bit);
                retained->append_ = true;
                return;
            }
        }
        owner.append_occurrence(owner.make_header(key, value, known_bit));
        return;
    }
    (void)owner.upsert_header(key, known_bit, [&](http_response_header* existing) -> http_response_header& {
        if (existing != nullptr) {
            owner.assign(*existing, key, value, known_bit);
            return *existing;
        }
        return owner.append_header(owner.make_header(key, value, known_bit));
    });
}

http_response_headers::descriptor_stage::~descriptor_stage() noexcept {
    for (const auto& edit : edits_.view()) {
        if (const auto* field = std::get_if<http_response_header>(&edit.field_); field && field->owned_) {
            const std::unique_ptr<const char[]> retired(field->bytes_);
        }
    }
}

void http_response_headers::descriptor_stage::mark_remove_known_headers(std::uint32_t bits) {
    if ((owner_.known_header_bits_ & bits) == 0) {
        return;
    }
    const auto marks = ensure_slots();
    for (std::size_t i = 0; i < original_.size(); ++i) {
        if ((original_[i].known_bit_ & bits) != 0 && !marks[i].remove_) {
            marks[i].remove_ = true;
            ++removed_;
        }
    }
}

void http_response_headers::descriptor_stage::stage_known(const known_field& input) {
    const auto name = input.line_.name();
    const auto value = input.line_.value();
    const auto first = owner_.find_header_index(name, input.bit_);
    if (const auto builtin = owner_.make_static_header(name, value, input.bit_)) {
        stage_prepared_known(*builtin, first);
    } else if (first && original_[*first].owned_ && original_[*first].name_size_ == name.size() && original_[*first].value_size_ == value.size() && !detail::response_header_storage_overlaps(original_[*first], value)) {
        collapse_replaced_slot(*first, input.bit_);
        edits_.append({*first, overwrite{name.data(), value.data()}});
    } else if (owner_.bulk_) {
        stage_prepared_known(owner_.make_owned_header(name, value, input.bit_), first);
    } else {
        packed_.add(name.size() + value.size());
        if (first) {
            collapse_replaced_slot(*first, input.bit_);
        } else {
            ++additions_;
        }
        edits_.append({first.value_or(original_.size()), &input});
    }
}

void http_response_headers::descriptor_stage::stage_weak_etag(std::string_view strong_etag) {
    const auto first = owner_.find_header_index("ETag", detail::response_header_etag);
    auto prepared = owner_.make_uninitialized_header("ETag", strong_etag.size() + 2U, detail::response_header_etag);
    auto* const out = detail::http_response_header_access::value_begin(prepared);
    out[0] = 'W';
    out[1] = '/';
    std::memcpy(out + 2, strong_etag.data(), strong_etag.size());
    stage_prepared_known(prepared, first);
}

void http_response_headers::descriptor_stage::apply_owned(http_response_headers& source) {
    if (!owner_.bulk_ || !source.bulk_) {
        donor_ = &source;
    }
    stage_transfer(source, http_response_header_transfer::apply);
    commit();
    if (donor_) {
        if (source.bulk_) {
            owner_.bulk_ = std::move(source.bulk_);
            owner_.bulk_live_count_ = std::exchange(source.bulk_live_count_, 0);
        }
        // All surviving descriptors now belong to the destination.
        source.truncate(source.mutable_begin());
        source.known_header_bits_ = 0;
    }
}

void http_response_headers::descriptor_stage::stage_transfer(const http_response_headers& source, http_response_header_transfer mode) {
    // Each known bit accounts for at least one line. The remaining
    // lines are extensions or repetitions of known fields.
    const auto extension_bound = [](const http_response_headers& headers) noexcept {
        return headers.size() - static_cast<std::size_t>(std::popcount(headers.known_header_bits_));
    };
    const auto conflicts = owner_.known_header_bits_ | (mode == http_response_header_transfer::assign ? detail::response_header_content_type : 0U);
    const auto may_share_extensions = extension_bound(owner_) != 0 && extension_bound(source) != 0;
    if ((source.known_header_bits_ & conflicts) == 0 && !may_share_extensions) {
        stage_range(original_.size(), {source.begin(), source.size()});
        return;
    }
    if (mode == http_response_header_transfer::assign && (source.known_header_bits_ & detail::response_header_set_cookie) != 0) {
        mark_remove_known_headers(detail::response_header_set_cookie);
    }
    // Only original occurrences can match. Additions never enter the index.
    const auto name_at = [this](std::size_t i) noexcept {
        return original_[i].name();
    };
    std::optional<extension_index> extensions;
    if (may_share_extensions && original_.size() > inline_capacity && extension_bound(source) > inline_capacity) {
        extensions.emplace(original_.size());
        for (std::size_t i = 0; i < original_.size(); ++i) {
            if (original_[i].known_bit_ == 0) {
                (void)extensions->find_or_record(name_at(i), name_at, i);
            }
        }
    }
    auto* first = source.begin();
    for (const auto& field : source) {
        const auto match = field.known_bit_ == 0 && extensions ? extensions->find_or_record(field.name(), name_at) : owner_.find_header_index(field.name(), field.known_bit_);
        const auto index = transfer_index(field, mode, match);
        if (index == original_.size()) {
            continue;
        }
        // A skipped or replaced line ends the preceding run of additions.
        stage_range(original_.size(), {first, &field});
        first = &field + 1;
        if (!index) {
            // Paired list lines stay in the destination. Retire the
            // skipped source line before transferring its pack's count.
            if (donor_) {
                donor_->release_header(donor_->data()[&field - source.begin()]);
            }
            continue;
        }
        const auto& old = original_[*index];
        if (!donor_ && field.owned_ && old.owned_ && old.value_size_ == field.value_size_) {
            // Matching names have the same length, including case variants.
            edits_.append({*index, overwrite{field.bytes_, field.value().data()}});
        } else {
            stage_range(*index, {&field, 1});
        }
    }
    stage_range(original_.size(), {first, source.end()});
}

void http_response_headers::descriptor_stage::commit() {
    if (edits_.size() == 0 && removed_ == 0) {
        return;
    }
    auto block = packed_.allocate();
    // The descriptor reservation is the last fallible step: after it
    // succeeds original_ may no longer point at the live table.
    owner_.reserve(original_.size() - removed_ + additions_);
    publish(std::move(block));
}

std::optional<std::size_t> http_response_headers::descriptor_stage::transfer_index(const http_response_header& field, http_response_header_transfer mode, std::optional<std::size_t> first) {
    const auto bit = field.known_bit_;
    if (mode == http_response_header_transfer::assign && bit == detail::response_header_content_type) {
        return std::nullopt;
    }
    if (!first) {
        return original_.size();
    }
    if (bit == detail::response_header_set_cookie) {
        if (mode != http_response_header_transfer::assign) {
            if (const auto* match = owner_.find_set_cookie_header(field.value())) {
                return static_cast<std::size_t>(match - original_.data());
            }
            ensure_slots()[*first].plural_ = true;
        }
        return original_.size();
    }
    const auto name = field.name();
    if (!field.append_) {
        if (mode == http_response_header_transfer::merge) {
            return std::nullopt;
        }
        collapse_replaced_slot(*first, bit, name);
        return first;
    }

    const auto marks = ensure_slots();
    const auto limit = original_[*first].append_ ? original_.size() : *first + 1;
    for (auto i = *first; i < limit; ++i) {
        if (!marks[i].consumed_ && original_[i].value() == field.value() && detail::response_header_matches(original_[i], name, bit)) {
            marks[i].consumed_ = true;
            return std::nullopt;
        }
    }
    marks[*first].plural_ = true;
    return original_.size();
}

void http_response_headers::descriptor_stage::stage_range(std::size_t index, source_range fields) {
    if (fields.empty()) {
        return;
    }
    if (index == original_.size()) {
        additions_ += fields.size();
    }
    if (donor_ || !owner_.bulk_) {
        if (!donor_) {
            packed_.add(fields);
        }
        edits_.append({index, fields});
        return;
    }
    // Never relocate a live block to make room for a later batch.
    if (edits_.size() <= inline_capacity) {
        edits_.reserve(edits_.size() + fields.size());
    }
    for (auto field : fields) {
        std::unique_ptr<char[]> copy;
        if (field.owned_) {
            copy = std::make_unique_for_overwrite<char[]>(text_size(field));
            auto* cursor = copy.get();
            copy_text(field, cursor);
            field.block_owned_ = false;
        }
        field.append_ |= field.known_bit_ == detail::response_header_set_cookie;
        edits_.append({index, field});
        (void)copy.release();
    }
}

http_response_header http_response_headers::descriptor_stage::transfer_field(http_response_header field, char*& cursor) const noexcept {
    if (!donor_) {
        packed_.copy(field, cursor);
    }
    field.append_ |= field.known_bit_ == detail::response_header_set_cookie;
    return field;
}

void http_response_headers::descriptor_stage::append(http_response_header field) noexcept {
    const auto index = owner_.size();
    owner_.append_prepared_header(field);
    owner_.record_known_header_index(field.known_bit_, index);
}

void http_response_headers::descriptor_stage::publish(std::unique_ptr<char[]> block) noexcept {
    auto* cursor = block.get();
    // A generated value may borrow a field about to be erased or replaced.
    // Resolve those slices before the first mutation, not at append time.
    if (block) {
        for (auto& edit : edits_.mutable_view()) {
            if (const auto* pending = std::get_if<const known_field*>(&edit.field_)) {
                const auto& input = **pending;
                auto field = detail::http_response_header_access::make(nullptr, static_cast<std::uint32_t>(input.line_.name().size()), 0, input.bit_, false);
                packed_.copy(field, input.line_, cursor);
                edit.field_ = field;
            }
        }
    }
    const auto append_index = original_.size();
    for (const auto& edit : edits_.view()) {
        if (edit.index_ == append_index) {
            continue;
        }
        auto& current = owner_.data()[edit.index_];
        if (const auto* text = std::get_if<overwrite>(&edit.field_)) {
            auto* const dst = const_cast<char*>(current.bytes_);
            std::memcpy(dst, text->name_, current.name_size_);
            if (current.value_size_ != 0) {
                std::memcpy(dst + current.name_size_, text->value_, current.value_size_);
            }
            current.append_ = current.known_bit_ == detail::response_header_set_cookie;
        } else {
            owner_.release_header(current);
            const auto* range = std::get_if<source_range>(&edit.field_);
            current = range ? transfer_field(range->front(), cursor) : std::get<http_response_header>(edit.field_);
        }
    }
    if (slots_.size() != 0) {
        const auto marks = slots_.view();
        auto* const first = owner_.data();
        owner_.erase_headers_if(first, [first, marks](http_response_header& field) noexcept {
            const auto& mark = marks[static_cast<std::size_t>(&field - first)];
            field.append_ |= mark.plural_;
            return mark.remove_;
        });
    }
    if (additions_ != 0) {
        for (const auto& edit : edits_.view()) {
            if (edit.index_ != append_index) {
                continue;
            }
            if (const auto* range = std::get_if<source_range>(&edit.field_)) {
                for (const auto& field : *range) {
                    append(transfer_field(field, cursor));
                }
            } else {
                append(std::get<http_response_header>(edit.field_));
            }
        }
    }
    packed_.commit(owner_, std::move(block));
    edits_.clear();
}

std::span<http_response_headers::descriptor_stage::slot_mark> http_response_headers::descriptor_stage::ensure_slots() {
    if (slots_.size() == 0 && !original_.empty()) {
        slots_.reserve(original_.size());
        for (std::size_t i = 0; i < original_.size(); ++i) {
            slots_.append({});
        }
    }
    return slots_.mutable_view();
}

void http_response_headers::descriptor_stage::collapse_replaced_slot(std::size_t first, std::uint32_t known_bit, std::string_view key) {
    if (slots_.size() != 0) {
        auto marks = slots_.mutable_view();
        if (marks[first].remove_) {
            marks[first].remove_ = false;
            --removed_;
        }
    }
    if (original_[first].append_) {
        auto marks = ensure_slots();
        for (auto i = first + 1; i < original_.size(); ++i) {
            if (!marks[i].remove_ && detail::response_header_matches(original_[i], key, known_bit)) {
                marks[i].remove_ = true;
                ++removed_;
            }
        }
    }
}

void http_response_headers::descriptor_stage::stage_prepared_known(http_response_header prepared, std::optional<std::size_t> first) {
    std::unique_ptr<const char[]> guard(prepared.owned_ && !prepared.block_owned_ ? prepared.bytes_ : nullptr);
    if (first) {
        collapse_replaced_slot(*first, prepared.known_bit_);
    }
    edits_.append({first.value_or(original_.size()), prepared});
    if (!first) {
        ++additions_;
    }
    (void)guard.release();
}

http_response_headers http_response_headers::clone(std::size_t additional_headers) const {
    const auto existing = size();
    if (additional_headers > heap_.max_size() - existing) {
        throw std::length_error("HTTP response header table is too large");
    }
    descriptor_stage::text_plan packed;
    packed.add({data(), existing});
    http_response_headers copy;
    copy.reserve(existing + additional_headers);
    auto block = packed.allocate();
    auto* cursor = block.get();
    for (auto field : *this) {
        packed.copy(field, cursor);
        (void)copy.append_prepared_header(field);
    }
    packed.commit(copy, std::move(block));
    copy.known_header_bits_ = known_header_bits_;
    if (known_header_bits_ != 0) {
        copy.known_header_indexes_ = known_header_indexes_;
    }
    return copy;
}

void http_response_headers::commit(http_response_headers&& staged) noexcept {
    if (this == &staged) {
        return;
    }
    // Reconstruction adopts the staged table without allocating; the move
    // leaves `staged` empty with its own resource and a cleared index.
    std::destroy_at(this);
    std::construct_at(this, std::move(staged));
}

void http_response_headers::apply_content_encoding_headers(std::string_view content_encoding, std::optional<std::size_t> encoded_body_size) {
    detail::validate_response_header_storage_size(std::string_view("Content-Encoding").size(), content_encoding.size());
    // Coding-list parsing permits field-line OWS; publish normalized field
    // content so the same response can be emitted by HTTP/1 and HTTP/2.
    content_encoding = http_trim_ows(content_encoding);
    detail::response_field_state fields;
    if (detail::validate_response_field(detail::http_field_kind::content_encoding, content_encoding, fields) != detail::response_field_status::ok) {
        throw std::invalid_argument("invalid HTTP Content-Encoding header");
    }
    // RFC 9110 §8.8.3: the coded representation is not byte-identical to the
    // identity one, so a strong validator becomes weak. A value that is not an
    // entity-tag cannot be weakened unambiguously and is dropped (nginx gzip
    // filter, Pingora weaken_or_clear_etag).
    const auto current_etag = detail::http_response_header_state_access::known_header_value(*this, detail::response_header_etag);
    const bool etag_well_formed = is_valid_http_entity_tag(current_etag);
    // Byte ranges of the identity representation do not address the coded
    // one, and the framework never serves ranges of a body it encoded
    // (RFC 9110 §14.3).
    auto removed_bits = detail::response_header_accept_ranges;
    if (!encoded_body_size) {
        removed_bits |= detail::response_header_content_length;
    }
    if (!etag_well_formed) {
        removed_bits |= detail::response_header_etag;
    }

    using known_field = detail::http_response_header_batch_access::known_field;
    const known_field encoding{{"Content-Encoding", content_encoding}, detail::response_header_content_encoding};
    std::array<char, max_decimal_size> length_digits;
    const known_field length{{"Content-Length", encoded_body_size ? format_decimal(length_digits, *encoded_body_size) : std::string_view{}}, detail::response_header_content_length};
    descriptor_stage update(*this);
    update.mark_remove_known_headers(removed_bits);
    update.stage_known(encoding);
    if (etag_well_formed && !detail::http_is_weak_etag(current_etag)) {
        update.stage_weak_etag(current_etag);
    }
    if (encoded_body_size) {
        update.stage_known(length);
    }
    update.commit();
}

void http_response_headers::transfer_from(const http_response_headers& source, http_response_header_transfer mode) {
    switch (mode) {
        case http_response_header_transfer::merge:
        case http_response_header_transfer::assign:
        case http_response_header_transfer::apply:
            break;
        default:
            throw std::invalid_argument("invalid HTTP response header transfer mode");
    }
    if (this == &source || source.empty()) {
        return;
    }
    descriptor_stage stage(*this);
    stage.stage_transfer(source, mode);
    stage.commit();
}

void detail::http_response_header_batch_access::set_known(http_response& response, std::span<const known_field> fields) {
    auto& headers = response.headers_;
    if (fields.size() == 1) {
        const auto& [line, bit] = fields.front();
        validate_response_header_storage_size(line.name().size(), line.value().size());
        http_response_headers::descriptor_stage::write_field(headers, line.name(), line.value(), bit, false);
        return;
    }
    http_response_headers::descriptor_stage stage(headers);
    for (const auto& field : fields) {
        validate_response_header_storage_size(field.line_.name().size(), field.line_.value().size());
        stage.stage_known(field);
    }
    stage.commit();
}

void http_response_headers::header(std::string_view key, std::string_view value, http_response_header_mode mode) {
    const auto& field = detail::classify_response_header(key, value);
    detail::validate_response_header_syntax(field, key, value);
    detail::validate_response_header_value(field.kind_, value);
    descriptor_stage::write_field(*this, key, value, field.response_bit_, response_header_mode_appends(mode));
}

void detail::http_response_header_batch_access::apply_owned(http_response& response, http_response_headers source) {
    auto& headers = response.headers_;
    if (headers.empty()) {
        headers.commit(std::move(source));
        return;
    }
    http_response_headers::descriptor_stage stage(headers);
    stage.apply_owned(source);
}

}  // namespace ruvia
