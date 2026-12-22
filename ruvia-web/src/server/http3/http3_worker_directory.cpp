#include "server/http3/http3_endpoint.h"

#if defined(RUVIA_ENABLE_HTTP3)

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <asio/ip/udp.hpp>

#include "ruvia/move_only_function.h"
#include "ruvia/worker_ref.h"
#include "server/listener/server_listener.h"
#include "transport/quic/http3_udp_socket.h"

namespace ruvia::detail {

http3_worker_directory::receiver::~receiver() noexcept {
    for (auto& bank_atomic : banks_) {
        delete bank_atomic.exchange(nullptr, std::memory_order_acq_rel);
    }
}

http3_worker_directory::local_endpoint_group* http3_worker_directory::receiver::find_local_group(const asio::ip::udp::endpoint& local) noexcept {
    for (auto& group : local_groups_) {
        if (group.local_ == local) {
            return &group;
        }
    }
    return nullptr;
}

http3_worker_directory::local_endpoint_group& http3_worker_directory::receiver::ensure_local_group(const asio::ip::udp::endpoint& local) {
    if (auto* const existing = find_local_group(local)) {
        return *existing;
    }
    local_groups_.push_back(local_endpoint_group{.local_ = local});
    return local_groups_.back();
}

void http3_worker_directory::receiver::sweep_retired_generations() noexcept {
    for (auto& group : local_groups_) {
        group.sweep_retired();
    }
    std::erase_if(local_groups_, [](const auto& group) noexcept {
        return group.open_endpoints_.empty() && group.retired_generations_.empty();
    });
}

http3_worker_directory::handoff_bank* http3_worker_directory::receiver::ensure_bank(std::size_t bank_index) noexcept {
    if (auto* const existing = banks_[bank_index].load(std::memory_order_acquire)) {
        return existing;
    }
    auto* allocated = new (std::nothrow) handoff_bank();
    if (allocated == nullptr) {
        return nullptr;
    }
    handoff_bank* expected = nullptr;
    if (!banks_[bank_index].compare_exchange_strong(expected, allocated, std::memory_order_acq_rel, std::memory_order_acquire)) {
        delete allocated;
        return expected;
    }
    return allocated;
}

std::uint32_t http3_worker_directory::receiver::try_acquire_handoff_slot() noexcept {
    const auto start = next_bank_hint_.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t offset = 0; offset < handoff_bank_count; ++offset) {
        const std::size_t bank_index = (static_cast<std::size_t>(start) + offset) % handoff_bank_count;
        auto available = free_slots_[bank_index].load(std::memory_order_relaxed);
        while (available != 0) {
            const auto bit_index = static_cast<std::uint32_t>(std::countr_zero(available));
            const std::uint64_t bit = std::uint64_t{1} << bit_index;
            const auto previous = free_slots_[bank_index].fetch_and(~bit, std::memory_order_acquire);
            if ((previous & bit) != 0) {
                if (ensure_bank(bank_index) == nullptr) {
                    free_slots_[bank_index].fetch_or(bit, std::memory_order_release);
                    return no_handoff_slot;
                }
                return static_cast<std::uint32_t>(bank_index * handoff_bank_slots) + bit_index;
            }
            available = previous & ~bit;
        }
    }
    return no_handoff_slot;
}

void http3_worker_directory::receiver::release_handoff_slot(std::uint32_t slot_index) noexcept {
    const std::size_t bank_index = static_cast<std::size_t>(slot_index) / handoff_bank_slots;
    const std::size_t bit_index = static_cast<std::size_t>(slot_index) % handoff_bank_slots;
    auto* const bank = banks_[bank_index].load(std::memory_order_acquire);
    auto& slot = bank->slots_[bit_index];
    slot.datagram_.reset_payload();
    bool sweep = false;
    if (auto generation = std::exchange(slot.generation_, nullptr)) {
        if (generation->in_flight_handoffs_.fetch_sub(1, std::memory_order_acq_rel) == 1 && generation->drained()) {
            sweep = true;
        }
    }
    const std::uint64_t bit = std::uint64_t{1} << bit_index;
    free_slots_[bank_index].fetch_or(bit, std::memory_order_release);
    if (sweep && owner_worker_.valid() && owner_worker_.is_current()) {
        sweep_retired_generations();
    }
}

void http3_worker_directory::receiver::deliver_handoff_slot(std::uint32_t slot_index) noexcept {
    struct slot_guard final {
        receiver& owner_;
        std::uint32_t index_;
        ~slot_guard() noexcept {
            owner_.release_handoff_slot(index_);
        }
    } guard{*this, slot_index};
    if (stopped_) {
        return;
    }
    const std::size_t bank_index = static_cast<std::size_t>(slot_index) / handoff_bank_slots;
    const std::size_t bit_index = static_cast<std::size_t>(slot_index) % handoff_bank_slots;
    auto& slot = banks_[bank_index].load(std::memory_order_acquire)->slots_[bit_index];
    if (auto* live = live_by_index_.find(slot.listener_index_)) {
        live->receive_handoff(slot.datagram_);
        return;
    }
    // This worker may already have released the old endpoint while another
    // worker still owns a session of that generation or queued a late packet.
    if (slot.generation_ != nullptr) {
        if (auto* const group = find_local_group(slot.generation_->bound_local_)) {
            for (auto* const fallback : group->open_endpoints_) {
                if (fallback->is_open()) {
                    fallback->receive_handoff(slot.datagram_);
                    return;
                }
            }
        }
    }
}

struct http3_worker_directory::pending_handoff final {
    std::shared_ptr<receiver> receiver_;
    std::uint32_t slot_index_{no_handoff_slot};

    pending_handoff(std::shared_ptr<receiver> receiver_value, std::uint32_t slot_index) noexcept :
        receiver_(std::move(receiver_value)),
        slot_index_(slot_index) {}

    pending_handoff(pending_handoff&& other) noexcept :
        receiver_(std::move(other.receiver_)),
        slot_index_(std::exchange(other.slot_index_, no_handoff_slot)) {}

    pending_handoff(const pending_handoff&) = delete;
    pending_handoff& operator=(const pending_handoff&) = delete;
    pending_handoff& operator=(pending_handoff&&) = delete;

    ~pending_handoff() {
        if (slot_index_ != no_handoff_slot && receiver_ != nullptr) {
            receiver_->release_handoff_slot(slot_index_);
        }
    }

    void operator()() noexcept {
        if (slot_index_ == no_handoff_slot || receiver_ == nullptr) {
            return;
        }
        const auto index = std::exchange(slot_index_, no_handoff_slot);
        receiver_->deliver_handoff_slot(index);
    }
};

http3_worker_directory::http3_worker_directory(std::size_t worker_count) :
    slots_(worker_count),
    listener_sockets_(),
    active_generations_() {}

http3_worker_directory::~http3_worker_directory() {
#if !defined(_WIN32)
    for (auto& [listener_index, group] : listener_sockets_) {
        (void)listener_index;
        for (int& fd : group.fds_) {
            close_http3_udp_fd(std::exchange(fd, -1));
        }
    }
#endif
}

void http3_worker_directory::bind_worker(std::size_t index, const worker_ref& worker_value) {
    if (index >= slots_.size() || !worker_value.valid()) {
        throw std::invalid_argument("invalid HTTP/3 worker directory slot");
    }
    slots_[index].worker_ = worker_value;
    slots_[index].receiver_->owner_worker_ = worker_value;
}

void http3_worker_directory::stop_receiving(std::size_t index) noexcept {
    slots_[index].receiver_->stopped_ = true;
}

http3_worker_directory::local_endpoint_group* http3_worker_directory::find_local_group(std::size_t worker_index, const asio::ip::udp::endpoint& local) noexcept {
    return slots_[worker_index].receiver_->find_local_group(local);
}

std::shared_ptr<http3_listener_generation> http3_worker_directory::register_endpoint(std::size_t worker_index, http3_endpoint& endpoint) {
    const auto listener_index = endpoint.listener_index();
    const auto& local = endpoint.local_endpoint();
    auto& worker_receiver = *slots_[worker_index].receiver_;
    worker_receiver.sweep_retired_generations();
    auto& group = worker_receiver.ensure_local_group(local);
    if (!worker_receiver.live_by_index_.try_emplace(listener_index, endpoint).second) {
        throw std::logic_error("HTTP/3 listener index already registered");
    }
    try {
        group.open_endpoints_.push_back(&endpoint);

        // Publish only after local registration. Claim the generation under
        // the same lock that removes its last endpoint on another worker.
        const std::scoped_lock lock(bind_mutex_);
        auto it = active_generations_.find(listener_index);
        if (it == active_generations_.end()) {
            auto generation = std::make_shared<http3_listener_generation>();
            generation->listener_index_ = listener_index;
            generation->bound_local_ = local;
            generation->secret_ = endpoint.session_config().http3_->secret_;
            it = active_generations_.emplace(listener_index, std::move(generation)).first;
        }
        it->second->registered_endpoints_.fetch_add(1, std::memory_order_acq_rel);
        return it->second;
    } catch (...) {
        std::erase(group.open_endpoints_, &endpoint);
        (void)worker_receiver.live_by_index_.erase(listener_index);
        throw;
    }
}

void http3_worker_directory::unregister_endpoint(std::size_t worker_index, http3_endpoint& endpoint) noexcept {
    auto& worker_receiver = *slots_[worker_index].receiver_;
    const auto listener_index = endpoint.listener_index();
    const auto& generation = endpoint.generation();
    (void)worker_receiver.live_by_index_.erase(listener_index);
    const bool last_endpoint = generation->registered_endpoints_.fetch_sub(1, std::memory_order_acq_rel) == 1;

    if (auto* const group = worker_receiver.find_local_group(endpoint.local_endpoint())) {
        std::erase(group->open_endpoints_, &endpoint);
        if (!generation->drained()) {
            try {
                group->retired_generations_.push_back(generation);
            } catch (...) {
                // Allocation failure only drops cross-worker routing fallback
                // on this worker once its own endpoint has closed.
            }
        }
    }
    worker_receiver.sweep_retired_generations();

    if (last_endpoint) {
        const std::lock_guard<std::mutex> lock(bind_mutex_);
        if (const auto it = active_generations_.find(listener_index); it != active_generations_.end() && it->second == generation && generation->registered_endpoints_.load(std::memory_order_acquire) == 0) {
            active_generations_.erase(it);
        }
    }
}

#if !defined(_WIN32)
void http3_worker_directory::prepare_listener_sockets(std::size_t listener_index, const asio::ip::udp::endpoint& configured_endpoint, const quic_endpoint_secret& secret, inherited_listener_sockets* inherited, std::optional<bool> ipv6_only) {
    auto fds = bind_http3_listener_socket_fds(slots_.size(), configured_endpoint, secret, inherited, ipv6_only);
    try {
        const std::lock_guard<std::mutex> lock(bind_mutex_);
        auto [it, inserted] = listener_sockets_.try_emplace(listener_index);
        if (!inserted) {
            throw std::logic_error("HTTP/3 listener sockets already prepared");
        }
        it->second.fds_.swap(fds);
        it->second.remaining_claims_ = slots_.size();
        it->second.initializing_ = false;
    } catch (...) {
        for (int& fd : fds) {
            close_http3_udp_fd(std::exchange(fd, -1));
        }
        throw;
    }
}

void http3_worker_directory::open_listener_socket(std::size_t worker_index, std::size_t listener_index, const asio::ip::udp::endpoint& configured_endpoint, const quic_endpoint_secret& secret, inherited_listener_sockets* inherited, asio::ip::udp::socket& socket, std::optional<bool> ipv6_only) {
    if (worker_index >= slots_.size()) {
        throw std::invalid_argument("invalid HTTP/3 worker index");
    }
    bool should_initialize = false;
    {
        std::unique_lock<std::mutex> lock(bind_mutex_);
        auto& group = listener_sockets_[listener_index];
        if (group.fds_.empty() && !group.init_error_) {
            if (!group.initializing_) {
                group.initializing_ = true;
                should_initialize = true;
            } else {
                bind_cv_.wait(lock, [&] {
                    const auto it = listener_sockets_.find(listener_index);
                    return it == listener_sockets_.end() || !it->second.initializing_;
                });
            }
        }
    }
    if (should_initialize) {
        std::vector<int> fds;
        bool committed = false;
        try {
            fds = bind_http3_listener_socket_fds(slots_.size(), configured_endpoint, secret, inherited, ipv6_only);
            {
                const std::lock_guard<std::mutex> lock(bind_mutex_);
                auto& group = listener_sockets_[listener_index];
                group.fds_.swap(fds);
                group.remaining_claims_ = slots_.size();
                group.initializing_ = false;
            }
            committed = true;
            bind_cv_.notify_all();
        } catch (...) {
            if (!committed) {
                auto failure = std::current_exception();
                {
                    const std::lock_guard<std::mutex> lock(bind_mutex_);
                    if (const auto it = listener_sockets_.find(listener_index); it != listener_sockets_.end()) {
                        it->second.initializing_ = false;
                        if (it->second.fds_.empty()) {
                            if (slots_.size() > 1) {
                                it->second.init_error_ = failure;
                                it->second.remaining_claims_ = slots_.size() - 1;
                            } else {
                                listener_sockets_.erase(it);
                            }
                        }
                    }
                }
                bind_cv_.notify_all();
                for (int& fd : fds) {
                    close_http3_udp_fd(std::exchange(fd, -1));
                }
            }
            throw;
        }
    }
    int claimed_fd = -1;
    std::exception_ptr init_error;
    {
        std::unique_lock<std::mutex> lock(bind_mutex_);
        bind_cv_.wait(lock, [&] {
            const auto it = listener_sockets_.find(listener_index);
            return it == listener_sockets_.end() || !it->second.initializing_;
        });
        if (const auto it = listener_sockets_.find(listener_index); it != listener_sockets_.end()) {
            if (it->second.init_error_) {
                init_error = it->second.init_error_;
                if (it->second.remaining_claims_ == 0 || --it->second.remaining_claims_ == 0) {
                    listener_sockets_.erase(it);
                }
            } else if (worker_index < it->second.fds_.size()) {
                claimed_fd = std::exchange(it->second.fds_[worker_index], -1);
                if (claimed_fd >= 0 && it->second.remaining_claims_ != 0 && --it->second.remaining_claims_ == 0) {
                    listener_sockets_.erase(it);
                }
            }
        }
    }
    if (init_error) {
        std::rethrow_exception(init_error);
    }
    if (claimed_fd < 0) {
        throw std::logic_error("HTTP/3 listener socket already claimed by worker");
    }
    unique_udp_fd assigned(claimed_fd);
    socket.assign(configured_endpoint.protocol(), assigned.get());
    (void)assigned.release();
    socket.non_blocking(true);
}

void http3_worker_directory::close_unclaimed_listener_sockets(std::size_t listener_index) noexcept {
    std::vector<int> unclaimed;
    {
        const std::lock_guard<std::mutex> lock(bind_mutex_);
        if (const auto it = listener_sockets_.find(listener_index); it != listener_sockets_.end() && !it->second.initializing_) {
            unclaimed.swap(it->second.fds_);
            listener_sockets_.erase(it);
        }
    }
    for (int& fd : unclaimed) {
        close_http3_udp_fd(std::exchange(fd, -1));
    }
}
#endif

bool http3_worker_directory::hand_off(std::size_t owner, std::size_t listener_index, std::span<const std::byte> bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index, std::uint32_t ecn) noexcept {
    std::shared_ptr<http3_listener_generation> generation;
    {
        const std::lock_guard<std::mutex> lock(bind_mutex_);
        if (const auto it = active_generations_.find(listener_index); it != active_generations_.end()) {
            generation = it->second;
        }
    }
    return hand_off(owner, listener_index, generation, bytes, remote, local, interface_index, ecn);
}

bool http3_worker_directory::hand_off(std::size_t owner, std::size_t listener_index, const std::shared_ptr<http3_listener_generation>& generation, std::span<const std::byte> bytes, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index, std::uint32_t ecn) noexcept {
    static_assert(move_only_function_fits_inline<pending_handoff>);
    if (owner >= slots_.size()) {
        return false;
    }
    const auto& worker_slot_value = slots_[owner];
    auto& target_receiver = *worker_slot_value.receiver_;
    const auto slot_index = target_receiver.try_acquire_handoff_slot();
    if (slot_index == no_handoff_slot) {
        return false;
    }
    struct claimed_slot_guard final {
        receiver& target_;
        std::uint32_t index_;
        ~claimed_slot_guard() noexcept {
            if (index_ != no_handoff_slot) {
                target_.release_handoff_slot(index_);
            }
        }
        [[nodiscard]] std::uint32_t release() noexcept {
            return std::exchange(index_, no_handoff_slot);
        }
    } claimed{target_receiver, slot_index};

    try {
        const auto status = worker_slot_value.worker_.post_factory([&worker_slot_value, &target_receiver, &claimed, &generation, bytes, &remote, &local, listener_index, interface_index, ecn]() -> move_only_function<void()> {
            const std::size_t bank_index = static_cast<std::size_t>(claimed.index_) / handoff_bank_slots;
            const std::size_t bit_index = static_cast<std::size_t>(claimed.index_) % handoff_bank_slots;
            auto& slot = target_receiver.banks_[bank_index].load(std::memory_order_acquire)->slots_[bit_index];
            slot.datagram_.assign_payload(bytes);
            slot.datagram_.remote_ = remote;
            slot.datagram_.ecn_ = ecn;
            slot.datagram_.local_ = local;
            slot.datagram_.interface_index_ = interface_index;
            slot.listener_index_ = listener_index;
            if (generation != nullptr) {
                generation->in_flight_handoffs_.fetch_add(1, std::memory_order_acq_rel);
                slot.generation_ = generation;
            }
            return pending_handoff(worker_slot_value.receiver_, claimed.release());
        });
        return status == post_status::accepted;
    } catch (...) {
        return false;
    }
}

}  // namespace ruvia::detail

#endif
