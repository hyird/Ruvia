#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "http_field_kind.h"
#include "http_message_access.h"
#include "http_response_headers_stage.h"
#include "response_header_batch.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_header.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_headers.h"

namespace ruvia {

bool detail::http_response_header_batch_access::field_update::discards(std::string_view name) const noexcept {
    return std::ranges::any_of(discard_names_, [name](std::string_view discarded) noexcept {
        return http_ascii_equals_ignore_case(name, discarded);
    });
}

// Inherited slots precede the input slots. Only the latter are indexed;
// moving a winner into an inherited position never changes that index.
struct http_response_headers::descriptor_stage::batch_slot final {
    const http_header_view* input_;
    const char* shared_text_;
    std::uint32_t bit_;
    bool append_;
    bool removed_;
    bool canonical_cookie_;

    [[nodiscard]] http_header_view text(source_range original, std::size_t index) const noexcept {
        if (!input_) {
            return {original[index].name(), original[index].value()};
        }
        return canonical_cookie_ ? http_header_view{"Set-Cookie", input_->value()} : *input_;
    }
};

class http_response_headers::descriptor_stage::batch_index final {
public:
    explicit batch_index(std::size_t limit) {
        if (limit > inline_capacity) {
            extensions_.emplace(limit);
        }
    }

    [[nodiscard]] std::optional<std::size_t> find_or_record(std::span<const batch_slot> slots, std::string_view name, std::uint32_t bit, std::optional<std::size_t> insert_at = std::nullopt) noexcept {
        if (bit != 0) {
            auto& index = known_[std::countr_zero(bit)];
            if ((seen_ & bit) != 0) {
                return index;
            }
            if (insert_at) {
                seen_ |= bit;
                index = *insert_at;
            }
            return std::nullopt;
        }
        const auto name_at = [slots](std::size_t i) noexcept {
            return slots[i].input_->name();
        };
        if (extensions_) {
            return extensions_->find_or_record(name, name_at, insert_at);
        }
        for (std::size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].bit_ == 0 && http_ascii_equals_ignore_case(name_at(i), name)) {
                return i;
            }
        }
        return std::nullopt;
    }

private:
    std::uint32_t seen_{0};
    std::array<std::size_t, std::bit_width(detail::response_header_proxy_connection)> known_;
    std::optional<extension_index> extensions_;
};

void http_response_headers::descriptor_stage::build_fields(http_response_headers& result, source_range original, const detail::http_response_header_batch_access::field_update& update, batch_mode mode, std::size_t additional_fields) {
    const auto fields = update.fields_;
    const auto available = result.heap_.max_size() - original.size();
    if (fields.size() > available || additional_fields > available - fields.size()) {
        throw std::length_error("HTTP response header table is too large");
    }
    const auto limit = original.size() + fields.size();
    std::array<batch_slot, 64> local_plan;
    const auto storage = limit > local_plan.size() ? std::make_unique_for_overwrite<batch_slot[]>(limit) : nullptr;
    const std::span plan(storage ? storage.get() : local_plan.data(), limit);
    const auto inputs = plan.subspan(original.size());
    batch_index names(fields.size());
    std::size_t used = 0;
    for (const auto& field : fields) {
        const auto& classification = detail::classify_response_header(field.name(), field.value());
        const auto bit = classification.response_bit_;
        const auto builtin = make_static_header(field.name(), field.value(), bit);
        if (!builtin) {
            // The cache parser already rejected malformed field lines.
            if (mode != batch_mode::freshen) {
                detail::validate_response_header_syntax(classification, field.name(), field.value());
            }
            detail::validate_response_header_value(classification.kind_, field.value());
        }
        batch_slot incoming{&field, builtin ? builtin->bytes_ : nullptr, bit, false, false, false};
        const auto first = names.find_or_record(inputs.first(used), field.name(), bit, used);
        if (!first) {
            inputs[used++] = incoming;
            continue;
        }
        auto& retained = inputs[*first];
        require_appendable(bit);
        retained.append_ = true;
        incoming.append_ = true;
        if (bit == detail::response_header_set_cookie) {
            incoming.canonical_cookie_ = true;
            if (const auto key = set_cookie_storage_key::parse(field.value())) {
                const auto candidates = inputs.subspan(*first, used - *first);
                const auto match = std::ranges::find_if(candidates, [&](const batch_slot& slot) noexcept {
                    return slot.bit_ == bit && key->matches(slot.input_->value());
                });
                if (match != candidates.end()) {
                    *match = incoming;
                    continue;
                }
            }
        }
        inputs[used++] = incoming;
    }

    // Normal overlays reuse the first inherited slot. A 304 instead
    // emits all replacements after surviving fields, in validation order.
    const auto discard_bits = mode == batch_mode::forward ? detail::response_header_content_length | detail::response_header_transfer_encoding : 0U;
    auto count = original.size() + used;
    for (std::size_t i = 0; i < original.size(); ++i) {
        const auto& field = original[i];
        auto& slot = plan[i];
        const bool discard = (field.known_bit_ & discard_bits) != 0 || update.discards(field.name());
        slot = {nullptr, field.owned_ ? nullptr : field.bytes_, field.known_bit_, field.append_, discard, false};
        if (discard) {
            --count;
            continue;
        }
        if (const auto first = names.find_or_record(inputs.first(used), field.name(), field.known_bit_)) {
            auto& replacement = inputs[*first];
            if (mode == batch_mode::freshen || replacement.removed_) {
                slot.removed_ = true;
            } else {
                slot = replacement;
                replacement.removed_ = true;
            }
            --count;
        }
    }
    if (count > inline_capacity) {
        result.reserve(count + additional_fields);
    }
    pack_fields(result, original, plan.first(original.size() + used));
}

void http_response_headers::descriptor_stage::pack_fields(http_response_headers& result, source_range original, std::span<const batch_slot> plan) {
    text_plan packed;
    for (std::size_t i = 0; i < plan.size(); ++i) {
        const auto& slot = plan[i];
        if (slot.removed_) {
            continue;
        }
        const auto line = slot.text(original, i);
        if (!slot.shared_text_) {
            packed.add(line.name().size() + line.value().size());
        }
    }
    // Allocate dynamic text before mutating `result` so an OOM or length
    // error never leaves null descriptors inside a live response header set.
    auto block = packed.allocate();
    auto* cursor = block.get();
    for (std::size_t i = 0; i < plan.size(); ++i) {
        const auto& slot = plan[i];
        if (slot.removed_) {
            continue;
        }
        const auto line = slot.text(original, i);
        auto field = detail::http_response_header_access::make(slot.shared_text_, static_cast<std::uint32_t>(line.name().size()), static_cast<std::uint32_t>(line.value().size()), slot.bit_, false);
        field.append_ = slot.append_;
        if (!field.bytes_) {
            packed.copy(field, line, cursor);
        }
        result.record_known_header_index(slot.bit_, result.size());
        result.append_prepared_header(field);
    }
    if (block) {
        packed.commit(result, std::move(block));
    }
}

void detail::http_response_header_batch_access::apply_fields(http_response& response, std::span<const http_header_view> fields, std::size_t additional_fields) {
    using stage = http_response_headers::descriptor_stage;
    auto& headers = response.headers_;
    if (fields.size() == 1) {
        headers.header(fields.front().name(), fields.front().value());
        return;
    }
    if (headers.empty()) {
        stage::build_fields(headers, {}, {fields}, stage::batch_mode::apply, additional_fields);
        return;
    }
    http_response_headers staged;
    stage::build_fields(staged, {headers.begin(), headers.size()}, {fields}, stage::batch_mode::apply, additional_fields);
    headers.commit(std::move(staged));
}

http_response_headers detail::http_response_header_batch_access::forwarded_fields(const http_response_headers& downstream, std::span<const http_header_view> fields) {
    using stage = http_response_headers::descriptor_stage;
    http_response_headers staged;
    stage::build_fields(staged, {downstream.begin(), downstream.size()}, {fields}, stage::batch_mode::forward);
    return staged;
}

void detail::http_response_header_batch_access::freshen(editable_http_headers target, const field_update& update) {
    if (update.fields_.empty()) {
        target.remove_if([&update](std::string_view name) noexcept {
            return update.discards(name);
        });
        return;
    }
    using stage = http_response_headers::descriptor_stage;
    if (auto* const block = std::get_if<http_response_headers*>(&target.target_)) {
        http_response_headers staged;
        stage::build_fields(staged, {(*block)->begin(), (*block)->size()}, update, stage::batch_mode::freshen);
        (*block)->commit(std::move(staged));
        return;
    }

    // Raw header vectors preserve every occurrence, including Set-Cookie.
    // Own the replacements and their lookup keys before retiring any aliases.
    auto& stored = *std::get<std::vector<http_header>*>(target.target_);
    std::vector<http_header> incoming;
    incoming.reserve(update.fields_.size());
    for (const auto& field : update.fields_) {
        incoming.emplace_back(field.name(), field.value());
    }
    std::optional<stage::extension_index> names;
    const auto name_at = [&incoming](std::size_t i) noexcept {
        return incoming[i].name();
    };
    if (incoming.size() > http_response_headers::inline_capacity && !stored.empty()) {
        names.emplace(incoming.size());
        for (std::size_t i = 0; i < incoming.size(); ++i) {
            (void)names->find_or_record(name_at(i), name_at, i);
        }
    }
    const auto displaced = [&](const http_header& field) noexcept {
        const auto name = field.name();
        if (update.discards(name)) {
            return true;
        }
        if (names) {
            return names->find_or_record(name, name_at).has_value();
        }
        return std::ranges::any_of(incoming, [name](const http_header& replacement) noexcept {
            return http_ascii_equals_ignore_case(name, replacement.name());
        });
    };
    if (incoming.size() > stored.capacity() - stored.size()) {
        const auto keep = stored.size() - static_cast<std::size_t>(std::ranges::count_if(stored, displaced));
        if (keep == 0) {
            stored.swap(incoming);
            return;
        }
        if (incoming.size() > stored.max_size() - keep) {
            throw std::length_error("HTTP header vector transaction exceeds max_size");
        }
        stored.reserve(keep + incoming.size());
    }
    // From here on only nonthrowing moves and destruction remain.
    std::erase_if(stored, displaced);
    for (auto& field : incoming) {
        stored.push_back(std::move(field));
    }
}

}  // namespace ruvia
