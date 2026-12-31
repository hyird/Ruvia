#include <cstddef>
#include <exception>
#include <span>
#include <stdexcept>
#include <utility>

#include "capability/worker_capability_slot.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_client_types.h"
#include "ruvia/worker_capability.h"

namespace ruvia {

void* detail::worker_capability_inputs::operator[](std::size_t index) const noexcept {
    return slots_[providers_[index]].registry_.get();
}

worker_capability_runtime::worker_capability_runtime(event_loop_ref loop, worker_capability_plan plan) :
    worker_capability_runtime(std::move(loop), std::move(plan), http_client_worker_config{}) {}

worker_capability_runtime::worker_capability_runtime(event_loop_ref loop, worker_capability_plan plan, const http_client_worker_config& http_clients) :
    loop_(std::move(loop)),
    plan_(std::move(plan)),
    operations_(loop_.worker()),
    lifecycle_(loop_.worker()) {
    if (!plan_.program_) {
        return;
    }
    const auto& program = *plan_.program_;
    const worker_capability_context context{loop_, http_clients};
    slots_.reserve(program.order_.size());
    try {
        for (const auto& step : program.order_) {
            const auto& entry = *step.entry_;
            const auto providers = std::span(program.providers_).subspan(step.provider_offset_, entry.dependencies_.size());
            auto instance = entry.create_(entry.factory_.get(), context, {slots_.data(), providers});
            if (!instance) {
                throw std::invalid_argument("worker capability factory returned null");
            }
            slots_.push_back({entry, std::move(instance), step.retained_});
        }
    } catch (...) {
        destroy_registries();
        throw;
    }
}

worker_capability_runtime::~worker_capability_runtime() {
    if (phase_ != phase::created && phase_ != phase::stopped) {
        std::terminate();
    }
    lifecycle_.close();
    operations_.close();
    destroy_registries();
}

void worker_capability_runtime::destroy_registries() noexcept {
    while (!slots_.empty()) {
        slots_.pop_back();
    }
}

bool worker_capability_runtime::published() const noexcept {
    return phase_ == phase::ready && plan_.program_ && !stop_token_.stop_requested();
}

void* worker_capability_runtime::find_registry(const void* key) const noexcept {
    if (!published()) {
        return nullptr;
    }
    const auto slot = plan_.program_->find(key);
    return slot ? slots_[*slot].registry_.get() : nullptr;
}

worker_client_registry_view worker_capability_runtime::client_registries() const& noexcept {
    return published() ? worker_client_registry_view(*this) : worker_client_registry_view::detached();
}

ruvia::worker_services worker_capability_runtime::services() const noexcept {
    return ruvia::worker_services(loop_.worker(), stop_token_, stop_token_, nullptr, client_registries(), operations_, nullptr, nullptr);
}

bool worker_capability_runtime::has_live_peer_dependencies() const noexcept {
    return published() && !plan_.program_->providers_.empty();
}

task<void> worker_capability_runtime::start() & {
    return lifecycle_.attach(start_on_worker());
}

task<void> worker_capability_runtime::start_on_worker() {
    if (phase_ != phase::created || stop_token_.stop_requested()) {
        throw std::logic_error("worker capabilities must start once before shutdown");
    }
    phase_ = phase::starting;
    std::exception_ptr failure;
    try {
        for (auto& slot : slots_) {
            if (slot.entry_.connect_) {
                co_await slot.entry_.connect_(slot.registry_.get());
                if (stop_token_.stop_requested()) {
                    throw std::runtime_error("worker capability startup interrupted");
                }
            }
        }
    } catch (...) {
        failure = std::current_exception();
    }
    if (failure) {
        phase_ = phase::created;
        try {
            co_await stop_on_worker();
        } catch (...) {
            report_unhandled_failure("worker capability teardown", std::current_exception());
        }
        std::rethrow_exception(failure);
    }
    phase_ = phase::ready;
}

void worker_capability_runtime::close_now() noexcept {
    close_registries(phase_ == phase::ready || phase_ == phase::stopping);
}

void worker_capability_runtime::close_registries(bool retain_providers) noexcept {
    stop_source_.request_stop();
    operations_.seal();
    for (auto it = slots_.rbegin(); it != slots_.rend(); ++it) {
        if (!retain_providers || !it->retained_) {
            it->close();
        }
    }
}

void worker_capability_runtime::retire_immediately() noexcept {
    phase_ = phase::stopped;
    close_now();
    operations_.close();
}

task<void> worker_capability_runtime::stop() & {
    return lifecycle_.attach(stop_on_worker());
}

task<void> worker_capability_runtime::stop_on_worker() {
    if (phase_ == phase::stopped) {
        co_return;
    }
    if (phase_ == phase::starting || phase_ == phase::stopping) {
        throw std::logic_error("worker capability lifecycle operations must not overlap");
    }
    const bool retain_providers = phase_ == phase::ready;
    phase_ = phase::stopping;
    close_registries(retain_providers);
    co_await operations_.close_and_join();
    std::exception_ptr failure;
    for (auto it = slots_.rbegin(); it != slots_.rend(); ++it) {
        it->close();
        if (it->entry_.join_) {
            try {
                co_await it->entry_.join_(it->registry_.get());
            } catch (...) {
                if (!failure) {
                    failure = std::current_exception();
                }
            }
        }
    }
    phase_ = phase::stopped;
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace ruvia
