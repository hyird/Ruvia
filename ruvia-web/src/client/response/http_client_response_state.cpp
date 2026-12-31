#include "client/response/http_client_response_state.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "client/exchange/http_client_request_storage.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"

namespace ruvia::detail {

bool http_client_in_flight_charge::try_resize_to(http_client_response_memory_domain& domain, std::size_t target_bytes) noexcept {
    if (target_bytes == bytes_) {
        return true;
    }
    if (target_bytes > bytes_) {
        if (!domain.try_charge_in_flight(target_bytes - bytes_)) {
            return false;
        }
    } else {
        domain.release_in_flight(bytes_ - target_bytes);
    }
    bytes_ = target_bytes;
    return true;
}

void http_client_in_flight_charge::resize_to(http_client_response_memory_domain& domain, std::size_t target_bytes) {
    if (target_bytes == bytes_) {
        return;
    }
    if (target_bytes > bytes_) {
        domain.charge_in_flight(target_bytes - bytes_);
    } else {
        domain.release_in_flight(bytes_ - target_bytes);
    }
    bytes_ = target_bytes;
}

void http_client_in_flight_charge::shrink_to(http_client_response_memory_domain& domain, std::size_t target_bytes) noexcept {
    if (target_bytes < bytes_) {
        domain.release_in_flight(bytes_ - target_bytes);
        bytes_ = target_bytes;
    }
}

void http_client_in_flight_charge::clear(http_client_response_memory_domain& domain) noexcept {
    if (bytes_ != 0) {
        domain.release_in_flight(bytes_);
        bytes_ = 0;
    }
}

http_client_output_queue::http_client_output_queue(const worker_ref& worker_value) :
    chunk_signal_(worker_value),
    space_(worker_value),
    output_scope_(worker_value) {}

void http_client_output_queue::notify_chunk() noexcept {
    chunk_signal_.notify();
    if (wake_ != nullptr) {
        wake_(wake_target_);
    }
}

void http_client_output_queue::publish_chunk(outbound_bytes&& bytes) {
    require_space();
    chunk_.emplace<outbound_bytes>(std::move(bytes));
    notify_chunk();
}

http_client_output_queue::borrowed_chunk::borrowed_chunk(http_client_output_queue& output, std::string_view bytes) :
    output_(output) {
    output_.require_space();
    output_.chunk_.emplace<std::string_view>(bytes);
    output_.notify_chunk();
}

http_client_output_queue::borrowed_chunk::~borrowed_chunk() {
    output_.chunk_.emplace<std::monostate>();
}

bool http_client_output_queue::borrowed_chunk::pending() const noexcept {
    return output_.chunk_ready() && (!output_.stopped_ || output_.chunk_in_flight_);
}

http_client_output_queue::chunk_lease::chunk_lease(http_client_output_queue& output) noexcept :
    output_(output) {
    output_.chunk_in_flight_ = true;
}

http_client_output_queue::chunk_lease::~chunk_lease() {
    output_.chunk_in_flight_ = false;
    if (output_.stopped_ && std::holds_alternative<std::string_view>(output_.chunk_)) {
        output_.space_.notify();
    }
}

std::string_view http_client_output_queue::chunk_lease::view() const noexcept {
    if (const auto* owned = std::get_if<outbound_bytes>(&output_.chunk_)) {
        return owned->text();
    }
    return std::get<std::string_view>(output_.chunk_);
}

void http_client_output_queue::acknowledge_chunk() noexcept {
    chunk_.emplace<std::monostate>();
    space_.notify();
}

void http_client_output_queue::finish() noexcept {
    ended_ = true;
    space_.notify();
}

void http_client_output_queue::stop() noexcept {
    if (stopped_) {
        return;
    }
    stopped_ = true;
    notify_chunk();
    space_.notify();
    if (auto* stop_relay = relay_stop_) {
        stop_relay->request_stop();
    }
}

void http_client_output_queue::retire() noexcept {
    // The last wire borrow has ended. Preserve the unacknowledged state for
    // a suspended writer, but not its payload; borrowed chunks own no bytes.
    if (std::holds_alternative<outbound_bytes>(chunk_)) {
        chunk_.emplace<outbound_bytes>();
    }
    stop();
}

void http_client_output_queue::require_space() const {
    if (chunk_ready()) {
        throw std::logic_error("HTTP client output queue still owns a chunk");
    }
}

http_client_upload_state::http_client_upload_state(const worker_ref& worker_value, http_client_upload_config config) :
    output_(worker_value),
    config_(config),
    content_released_(config.expectation_ == http_client_request_expectation::none),
    response_(worker_value) {}

std::string_view http_client_body_buffer::view() const& noexcept {
    if (const auto* text = std::get_if<std::string>(&storage_)) {
        return *text;
    }
    return as_chars(std::get<byte_storage>(storage_));
}

std::size_t http_client_body_buffer::size() const noexcept {
    return view().size();
}

bool http_client_body_buffer::empty() const noexcept {
    return size() == 0;
}

std::size_t http_client_body_buffer::capacity() const noexcept {
    if (const auto* text = std::get_if<std::string>(&storage_)) {
        return text->capacity();
    }
    return std::get<byte_storage>(storage_).capacity();
}

std::size_t http_client_body_buffer::heap_bytes() const noexcept {
    const auto* bytes = std::get_if<byte_storage>(&storage_);
    return bytes ? bytes->capacity() : 0;
}

void http_client_body_buffer::adopt(byte_storage&& bytes) noexcept {
    storage_.emplace<byte_storage>(std::move(bytes));
}

void http_client_body_buffer::reserve(std::size_t target) {
    if (auto* bytes = std::get_if<byte_storage>(&storage_)) {
        bytes->reserve(target);
        return;
    }
    const auto prefix = as_bytes(view());
    byte_storage bytes;
    bytes.reserve(target);
    bytes.insert(bytes.end(), prefix.begin(), prefix.end());
    adopt(std::move(bytes));
}

void http_client_body_buffer::append(std::string_view chunk) {
    if (auto* text = std::get_if<std::string>(&storage_)) {
        text->append(chunk);
        return;
    }
    auto& bytes = std::get<byte_storage>(storage_);
    const auto raw = as_bytes(chunk);
    bytes.insert(bytes.end(), raw.begin(), raw.end());
}

void http_client_body_buffer::erase_prefix(std::size_t count) noexcept {
    if (auto* text = std::get_if<std::string>(&storage_)) {
        text->erase(0, count);
        return;
    }
    auto& bytes = std::get<byte_storage>(storage_);
    bytes.erase(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(count));
}

void http_client_body_buffer::clear_retaining_small(std::size_t retained_bytes) noexcept {
    if (auto* bytes = std::get_if<byte_storage>(&storage_); bytes && bytes->capacity() <= retained_bytes) {
        bytes->clear();
    } else {
        discard();
    }
}

void http_client_body_buffer::discard() noexcept {
    storage_.emplace<std::string>();
}

std::string http_client_body_buffer::take_string_from(std::size_t offset) {
    std::string result(view().substr(offset));
    discard();
    return result;
}

http_client_body_buffer::byte_storage http_client_body_buffer::collect(std::string_view prefix, std::size_t offset) && {
    const auto tail = as_bytes(view().substr(offset));
    // The retained lease covers only unread bytes, never a consumed
    // prefix or unused growth capacity from the in-flight reservation.
    if (prefix.empty()) {
        if (auto* bytes = std::get_if<byte_storage>(&storage_); bytes && bytes->capacity() == tail.size()) {
            return std::move(*bytes);
        }
        return {tail.begin(), tail.end()};
    }
    const auto first = as_bytes(prefix);
    byte_storage result;
    result.reserve(first.size() + tail.size());
    result.insert(result.end(), first.begin(), first.end());
    if (!tail.empty()) {
        result.insert(result.end(), tail.begin(), tail.end());
    }
    return result;
}

void http_client_body_buffer::swap(http_client_body_buffer& other) noexcept {
    storage_.swap(other.storage_);
}

void response_head_state::set_headers(http_client_response_memory_domain& domain, http_header_block&& fields) {
    headers_charge_.resize_to(domain, fields.heap_bytes());
    headers_ = std::move(fields);
}

void response_head_state::set_trailers(http_client_response_memory_domain& domain, http_header_block&& fields) {
    trailers_charge_.resize_to(domain, fields.heap_bytes());
    trailers_ = std::move(fields);
}

http_header_block response_head_state::take_headers(http_client_response_memory_domain& domain) noexcept {
    auto extracted = std::exchange(headers_, {});
    headers_charge_.clear(domain);
    return extracted;
}

http_header_block response_head_state::take_trailers(http_client_response_memory_domain& domain) noexcept {
    auto extracted = std::exchange(trailers_, {});
    trailers_charge_.clear(domain);
    return extracted;
}

void response_head_state::release_charges(http_client_response_memory_domain& domain) noexcept {
    headers_charge_.clear(domain);
    trailers_charge_.clear(domain);
    informational_charge_.clear(domain);
}

void response_body_buffer::shrink_charge(http_client_response_memory_domain& domain) noexcept {
    charge_.shrink_to(domain, saturating_add(buffered_.heap_bytes(), pending_.heap_bytes()));
}

void response_body_buffer::append_in_flight(http_client_response_memory_domain& domain, std::string_view chunk, std::optional<std::uint64_t> content_length) {
    if (chunk.empty()) {
        return;
    }
    if (pending_offset_ != 0 && chunk.size() > pending_.capacity() - pending_.size()) {
        pending_.erase_prefix(std::exchange(pending_offset_, 0));
    }
    const auto capacity = pending_.capacity();
    const auto size = pending_.size();
    if (chunk.size() > capacity - size) {
        constexpr auto max_size = static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
        if (chunk.size() > max_size - size) {
            throw http_client_error(make_error_code(http_client_errc::result_budget_exceeded), "HTTP client in-flight response memory budget is exhausted");
        }
        const auto needed = size + chunk.size();
        auto target = (std::max)(needed, (std::min)(max_size, http_client_response_state::saturating_mul(pending_.heap_bytes(), 2)));
        // A declared length may cap geometric growth, never trigger it.
        if (!content_decoder_ && content_length && *content_length >= needed && *content_length < target) {
            target = static_cast<std::size_t>(*content_length);
        }
        const auto buffered_heap = buffered_.heap_bytes();
        const auto peak_pending = saturating_add(pending_.heap_bytes(), target);
        charge_.resize_to(domain, saturating_add(buffered_heap, peak_pending));
        try {
            pending_.reserve(target);
        } catch (...) {
            shrink_charge(domain);
            throw;
        }
        const auto final_charge = saturating_add(buffered_heap, pending_.heap_bytes());
        if (final_charge < charge_.bytes()) {
            charge_.shrink_to(domain, final_charge);
        } else if (final_charge > charge_.bytes()) {
            charge_.resize_to(domain, final_charge);
        }
    }
    pending_.append(chunk);
}

void response_body_buffer::adopt_pending(http_client_response_memory_domain& domain, std::vector<std::byte>&& owned) {
    charge_.resize_to(domain, saturating_add(buffered_.heap_bytes(), owned.capacity()));
    pending_.adopt(std::move(owned));
}

bool response_body_buffer::exceeds_limit(std::size_t limit) const noexcept {
    if (content_decoder_ != nullptr) {
        return buffered_view().size() - offset_ > limit;
    }
    const auto unread_pending = unread_pending_bytes();
    return unread_pending > limit || buffered_.size() - offset_ > limit - unread_pending;
}

bool response_body_buffer::collecting() const noexcept {
    return collection_limit_ && !exceeds_limit(*collection_limit_);
}

bool response_body_buffer::collecting_wire() const noexcept {
    return !content_decoder_ && collecting();
}

bool response_body_buffer::awaiting_space() const noexcept {
    if (collecting()) {
        return content_decoder_ && !pending_.empty();
    }
    return !pending_.empty() || !buffered_view().empty();
}

http_client_error http_client_response_state::make_response_error(std::error_code code, std::string_view message, std::optional<http_status_code> status) const {
    return http_client_error(code, message, status, bound_connection_info(), flags_.request_written_);
}

http_client_in_flight_reservation http_client_exchange_control_state::reserve(http_client_response_state& response) {
    http_client_in_flight_reservation charge(&response.memory_domain());
    charge.resize_to(sizeof(http_client_exchange_control_state));
    return charge;
}

http_client_exchange_control_state::http_client_exchange_control_state(http_client_response_state& response, http_client_in_flight_reservation charge, http_client_request_storage* request) noexcept :
    response_(response),
    charge_(std::move(charge)),
    request_(request) {
    response_.exchange_ = this;
}

http_client_exchange_control_state::~http_client_exchange_control_state() {
    // A failed stream can retire before a stopped 1xx callback returns its
    // borrowed fields. Never expose that partially delivered head.
    if (response_.informational_active()) {
        response_.flags_.informational_failed_ = true;
    }
    response_.flags_.complete_ = true;
    if (auto* upload = response_.upload()) {
        upload->trailers_ = {};
    }
    if (auto* output = response_.output()) {
        output->retire();
    }
    response_.exchange_ = nullptr;
    if (release_mode_) {
        response_.release_mode();
    }
    response_.head_signal_.notify();
    response_.body_signal_.notify();
}

http_client_attempt& http_client_exchange_control_state::begin_attempt(http_client_response_transport transport) {
    return attempt_.emplace(transport, response_.memory_domain().worker());
}

void http_client_exchange_control_state::prepare_retry() {
    // No final head or DATA may be rolled back, even if a peer subsequently
    // claims that the request was not processed.
    if (response_.flags_.head_ready_ || response_.informational_active()) {
        throw http_client_error(make_error_code(http_client_errc::protocol_error), "HTTP retry after response delivery");
    }
    attempt_.reset();
    response_.flags_.request_written_ = false;
    auto& head = response_.head_;
    head.connection_info_ = {};
    head.informational_.clear();
    head.informational_charge_.shrink_to(response_.memory_domain(), http_client_response_state::saturating_mul(head.informational_.capacity(), sizeof(http_client_informational_response)));
}

void http_client_exchange_control_state::finish_body_write() noexcept {
    // An early final head and completion of the write can arrive in either
    // order. Until both arrive the body is either borrowed or replayable.
    attempt_->body_write_complete_ = true;
    if (response_.flags_.head_ready_) {
        request_->discard_body();
    }
}

void http_client_response_state::release_mode() noexcept {
    if (exchange_) {
        exchange_->release_mode_ = true;
    } else {
        mode_.emplace<std::monostate>();
    }
}

http_client_tunnel_state& http_client_response_state::emplace_tunnel_mode(http_client_tunnel_config config, bool udp) {
    auto& box = mode_.emplace<http_client_charged_box<http_client_tunnel_state>>(memory_domain_, *this, config, udp);
    return *box;
}

http_client_upload_state& http_client_response_state::emplace_upload_mode(http_client_upload_config config) {
    auto& box = mode_.emplace<http_client_charged_box<http_client_upload_state>>(memory_domain_, memory_domain_.worker(), config);
    return *box;
}

bool http_client_response_state::has_informational_callback() const noexcept {
    return exchange_->request_ && exchange_->request_->informational_;
}

void http_client_response_state::request_informational_stop() noexcept {
    if (exchange_ && exchange_->attempt_) {
        attempt().informational_abort_.request_stop();
    }
}

bool http_client_response_state::awaiting_body_delivery() const noexcept {
    return !receive_complete() && buffered_body().size() == body_.offset_ && body_.pending_offset_ == body_.pending_.size() && !has_pending_decoder_work();
}

bool http_client_response_state::admit_body_bytes(std::size_t count) {
    if (collecting_wire_body()) {
        const auto retained = body_.buffered_.size() - body_.offset_ + unread_pending_bytes();
        if (count > body_.buffered_limit_ - (std::min)(retained, body_.buffered_limit_)) {
            discard_response_body();
            return false;
        }
    }
    return true;
}

bool http_client_response_state::append_received_body(std::string_view chunk) {
    if (!admit_body_bytes(chunk.size())) {
        return false;
    }
    append_in_flight_body(chunk);
    body_signal_.notify();
    return true;
}

bool http_client_response_state::append_received_data_event(http_stream_data_event& event) {
    const auto incoming = event.bytes();
    if (incoming.empty()) {
        return true;
    }
    if (!event.owns_bytes() || !body_.pending_.empty()) {
        return append_received_body(as_chars(incoming));
    }
    if (!admit_body_bytes(incoming.size())) {
        return false;
    }
    body_.adopt_pending(memory_domain_, std::move(event).take_bytes());
    body_signal_.notify();
    return true;
}

http_client_attempt::http_client_attempt(http_client_response_transport transport, const worker_ref& worker) :
    transport_(transport) {
    if (transport == http_client_response_transport::http1) {
        flow_.emplace<worker_signal>(worker);
    }
}

bool http_client_attempt::retain_data_credit(http_received_data_credit&& credit) {
    if (!credit.valid()) {
        return false;
    }
    if (auto* pending = std::get_if<http_received_data_credit>(&flow_)) {
        pending->merge(std::move(credit));
    } else {
        flow_.emplace<http_received_data_credit>(std::move(credit));
    }
    return true;
}

bool http_client_attempt::release_data_credit() noexcept {
    if (!holds_credit()) {
        return false;
    }
    flow_.emplace<std::monostate>();
    return true;
}

}  // namespace ruvia::detail
