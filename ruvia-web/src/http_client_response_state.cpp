#include "http_client_response_state.h"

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

#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"

namespace ruvia::detail {

http_client_in_flight_reservation::~http_client_in_flight_reservation() {
    clear();
}

http_client_in_flight_reservation::http_client_in_flight_reservation(http_client_in_flight_reservation&& other) noexcept :
    domain_(std::exchange(other.domain_, nullptr)),
    bytes_(std::exchange(other.bytes_, 0)) {}

http_client_in_flight_reservation& http_client_in_flight_reservation::operator=(http_client_in_flight_reservation&& other) noexcept {
    if (this != &other) {
        clear();
        domain_ = std::exchange(other.domain_, nullptr);
        bytes_ = std::exchange(other.bytes_, 0);
    }
    return *this;
}

bool http_client_in_flight_reservation::try_resize_to(std::size_t target_bytes) noexcept {
    if (domain_ == nullptr || target_bytes == bytes_) {
        return true;
    }
    if (target_bytes > bytes_) {
        if (!domain_->try_charge_in_flight(target_bytes - bytes_)) {
            return false;
        }
    } else {
        domain_->release_in_flight(bytes_ - target_bytes);
    }
    bytes_ = target_bytes;
    return true;
}

void http_client_in_flight_reservation::resize_to(std::size_t target_bytes) {
    if (domain_ == nullptr || target_bytes == bytes_) {
        return;
    }
    if (target_bytes > bytes_) {
        domain_->charge_in_flight(target_bytes - bytes_);
    } else {
        domain_->release_in_flight(bytes_ - target_bytes);
    }
    bytes_ = target_bytes;
}

void http_client_in_flight_reservation::shrink_to(std::size_t target_bytes) noexcept {
    if (domain_ != nullptr && target_bytes < bytes_) {
        domain_->release_in_flight(bytes_ - target_bytes);
        bytes_ = target_bytes;
    }
}

void http_client_in_flight_reservation::clear() noexcept {
    if (domain_ != nullptr && bytes_ != 0) {
        domain_->release_in_flight(bytes_);
        bytes_ = 0;
    }
}

void http_client_in_flight_reservation::swap(http_client_in_flight_reservation& other) noexcept {
    std::swap(domain_, other.domain_);
    std::swap(bytes_, other.bytes_);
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

void response_head_state::reset_for_retry(http_client_response_memory_domain& domain) noexcept {
    status_ = http_received_status{http_status::ok};
    protocol_version_ = http_protocol_version::http11;
    response_body_plan_.reset();
    framing_ = http_client_response_framing::none;
    content_length_.reset();
    headers_ = {};
    headers_charge_.clear(domain);
    trailers_ = {};
    trailers_charge_.clear(domain);
    informational_.clear();
    informational_charge_.shrink_to(domain, http_client_response_state::saturating_mul(informational_.capacity(), sizeof(http_client_informational_response)));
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
        charge_.resize_to(domain, saturating_add(buffered_heap, target));
        try {
            pending_.reserve(target);
        } catch (...) {
            shrink_charge(domain);
            throw;
        }
        if (pending_.heap_bytes() != target) {
            charge_.resize_to(domain, saturating_add(buffered_heap, pending_.heap_bytes()));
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

void response_body_buffer::release_charges(http_client_response_memory_domain& domain) noexcept {
    charge_.clear(domain);
}

http_client_error http_client_response_state::make_response_error(std::error_code code, std::string_view message, std::optional<http_status_code> status) const {
    return http_client_error(code, message, status, bound_connection_info(), flags_.request_written_);
}

http_client_exchange_control_state& http_client_response_state::ensure_exchange_control() {
    if (!exchange_) {
        exchange_ = http_client_charged_box<http_client_exchange_control_state>(memory_domain_);
    }
    return *exchange_;
}

void http_client_response_state::finish_exchange_control() noexcept {
    exchange_.reset();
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
    const auto* ex = exchange_control();
    return ex != nullptr && static_cast<bool>(ex->informational_callback_);
}

bool http_client_response_state::informational_active() const noexcept {
    const auto* ex = exchange_control();
    return ex != nullptr && ex->informational_phase_ == http_client_informational_delivery_phase::active;
}

bool http_client_response_state::read_inactivity_suppressed() const noexcept {
    return informational_active() || (body_.data_credit_.has_value() && accepted_tunnel() == nullptr);
}

void http_client_response_state::request_informational_stop() noexcept {
    if (auto* ex = exchange_control()) {
        ex->informational_stop_requested_ = ex->informational_stop_requested_ || informational_active();
        if (ex->informational_abort_) {
            ex->informational_abort_->request_stop();
        }
    }
}

void http_client_response_state::shrink_body_in_flight() noexcept {
    body_.shrink_charge(memory_domain_);
}

void http_client_response_state::append_in_flight_body(std::string_view chunk) {
    body_.append_in_flight(memory_domain_, chunk, head_.content_length_);
}

void http_client_response_state::set_headers(http_header_block&& fields) {
    head_.set_headers(memory_domain_, std::move(fields));
}

void http_client_response_state::set_trailers(http_header_block&& fields) {
    head_.set_trailers(memory_domain_, std::move(fields));
}

void http_client_response_state::reset_for_retry() noexcept {
    head_.reset_for_retry(memory_domain_);
    discard_response_body();
    body_.consumed_bytes_ = 0;
    if (auto* ex = exchange_control()) {
        ex->informational_budget_ = {};
        ex->informational_heap_ = 0;
        ex->informational_delivered_ = 0;
        ex->informational_phase_ = http_client_informational_delivery_phase::idle;
        ex->informational_stop_requested_ = false;
        ex->informational_abort_.reset();
    }
    flags_.reset_for_retry();
}

bool http_client_response_state::exceeds_body_limit(std::size_t limit) const noexcept {
    return body_.exceeds_limit(limit);
}

bool http_client_response_state::collecting_body() const noexcept {
    return body_.collecting();
}

bool http_client_response_state::collecting_wire_body() const noexcept {
    return body_.collecting_wire();
}

bool http_client_response_state::awaiting_body_space() const noexcept {
    return body_.awaiting_space();
}

bool http_client_response_state::awaiting_body_delivery() const noexcept {
    return !receive_complete() && buffered_body().size() == body_.offset_ && body_.pending_offset_ == body_.pending_.size() && !has_pending_decoder_work();
}

bool http_client_response_state::admit_body_bytes(std::size_t count, std::size_t max_response_bytes) {
    if (collecting_wire_body()) {
        const auto retained = body_.buffered_.size() - body_.offset_ + unread_pending_bytes();
        if (count > max_response_bytes - (std::min)(retained, max_response_bytes)) {
            discard_response_body();
            return false;
        }
    }
    return true;
}

bool http_client_response_state::append_received_body(std::string_view chunk, std::size_t max_response_bytes) {
    if (!admit_body_bytes(chunk.size(), max_response_bytes)) {
        return false;
    }
    append_in_flight_body(chunk);
    body_signal_.notify();
    return true;
}

bool http_client_response_state::append_received_data_event(http_stream_data_event& event, std::size_t max_response_bytes) {
    const auto incoming = event.bytes();
    if (incoming.empty()) {
        return true;
    }
    if (!event.owns_bytes() || !body_.pending_.empty()) {
        return append_received_body(as_chars(incoming), max_response_bytes);
    }
    if (!admit_body_bytes(incoming.size(), max_response_bytes)) {
        return false;
    }
    body_.adopt_pending(memory_domain_, std::move(event).take_bytes());
    body_signal_.notify();
    return true;
}

bool http_client_response_state::retain_data_credit(::ruvia::http_received_data_credit&& credit) {
    if (collecting_wire_body() || !credit.valid()) {
        return false;
    }
    if (body_.data_credit_) {
        body_.data_credit_->merge(std::move(credit));
    } else {
        body_.data_credit_.emplace(std::move(credit));
    }
    return true;
}

bool http_client_response_state::release_data_credit() noexcept {
    if (!body_.data_credit_) {
        return false;
    }
    body_.data_credit_.reset();
    return true;
}

std::span<const http_header> http_client_response_state::request_headers() const& noexcept {
    if (const auto* fields = std::get_if<std::vector<http_header>>(&mode_)) {
        return *fields;
    }
    if (const auto* sending = upload()) {
        return sending->request_headers_;
    }
    return tunnel()->request_headers_;
}

std::vector<http_header> http_client_response_state::take_redirect_headers() noexcept {
    if (auto* sending = upload()) {
        return std::move(sending->request_headers_);
    }
    return std::move(std::get<std::vector<http_header>>(mode_));
}

http_client_upload_state* http_client_response_state::upload() noexcept {
    auto* box = std::get_if<http_client_charged_box<http_client_upload_state>>(&mode_);
    return box != nullptr ? box->get() : nullptr;
}

const http_client_upload_state* http_client_response_state::upload() const noexcept {
    const auto* box = std::get_if<http_client_charged_box<http_client_upload_state>>(&mode_);
    return box != nullptr ? box->get() : nullptr;
}

http_client_tunnel_state* http_client_response_state::tunnel() noexcept {
    auto* box = std::get_if<http_client_charged_box<http_client_tunnel_state>>(&mode_);
    return box != nullptr ? box->get() : nullptr;
}

const http_client_tunnel_state* http_client_response_state::tunnel() const noexcept {
    const auto* box = std::get_if<http_client_charged_box<http_client_tunnel_state>>(&mode_);
    return box != nullptr ? box->get() : nullptr;
}

http_client_tunnel_state* http_client_response_state::accepted_tunnel() noexcept {
    auto* value = tunnel();
    return value && value->accepted_ ? value : nullptr;
}

const http_client_tunnel_state* http_client_response_state::accepted_tunnel() const noexcept {
    const auto* value = tunnel();
    return value && value->accepted_ ? value : nullptr;
}

bool http_client_response_state::has_output() const noexcept {
    return tunnel() != nullptr || upload() != nullptr;
}

http_client_output_queue* http_client_response_state::output() noexcept {
    if (auto* value = tunnel()) {
        return &value->output_;
    }
    auto* value = upload();
    return value ? &value->output_ : nullptr;
}

const http_client_output_queue* http_client_response_state::output() const noexcept {
    if (const auto* value = tunnel()) {
        return &value->output_;
    }
    const auto* value = upload();
    return value ? &value->output_ : nullptr;
}

bool http_client_response_state::tunnel_receive_ended() const noexcept {
    const auto* value = tunnel();
    return value && value->accepted_ && value->receive_ended_;
}

bool http_client_response_state::receive_complete() const noexcept {
    return flags_.complete_ || tunnel_receive_ended();
}

}  // namespace ruvia::detail
