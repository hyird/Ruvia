#include "http_c_library_memory.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

namespace ruvia {

http_codec_memory::http_codec_memory(std::size_t max_bytes, http_codec_allocation_callbacks callbacks) :
    max_bytes_(max_bytes),
    callbacks_(callbacks) {
    if ((callbacks_.allocate_ == nullptr) != (callbacks_.deallocate_ == nullptr)) {
        throw std::invalid_argument("codec allocation callbacks must be supplied together");
    }
}

void http_codec_memory::reserve_bytes(std::size_t payload_bytes) {
    if (payload_bytes > max_bytes_ - live_bytes_) {
        throw std::bad_alloc();
    }
    live_bytes_ += payload_bytes;
}

void http_codec_memory::release_bytes(std::size_t payload_bytes) noexcept {
    live_bytes_ -= payload_bytes;
}

void* http_codec_memory::allocate_storage(std::size_t total_bytes, std::size_t alignment) {
    void* pointer = callbacks_.allocate_ != nullptr ? callbacks_.allocate_(total_bytes, alignment, callbacks_.context_) : ::operator new(total_bytes, std::align_val_t{alignment});
    if (pointer == nullptr) {
        throw std::bad_alloc();
    }
    return pointer;
}

void http_codec_memory::deallocate_storage(void* pointer, std::size_t total_bytes, std::size_t alignment) noexcept {
    if (callbacks_.deallocate_ != nullptr) {
        callbacks_.deallocate_(pointer, total_bytes, alignment, callbacks_.context_);
    } else {
        ::operator delete(pointer, total_bytes, std::align_val_t{alignment});
    }
}

void* http_codec_memory::allocate(std::size_t payload_bytes, std::size_t total_bytes, std::size_t alignment) {
    reserve_bytes(payload_bytes);
    try {
        return allocate_storage(total_bytes, alignment);
    } catch (...) {
        release_bytes(payload_bytes);
        throw;
    }
}

void http_codec_memory::deallocate(void* pointer, std::size_t payload_bytes, std::size_t total_bytes, std::size_t alignment) noexcept {
    deallocate_storage(pointer, total_bytes, alignment);
    release_bytes(payload_bytes);
}

}  // namespace ruvia

namespace ruvia::detail {
namespace {

struct allocation_header final {
    std::size_t total_;
    std::size_t budgeted_;
};

constexpr std::size_t allocation_alignment = alignof(std::max_align_t);
// The prefix keeps the payload max-aligned while recording total and budgeted bytes.
constexpr std::size_t allocation_prefix_bytes = ((sizeof(allocation_header) + allocation_alignment - 1) / allocation_alignment) * allocation_alignment;

[[nodiscard]] std::byte* allocation_base(void* pointer) noexcept {
    return static_cast<std::byte*>(pointer) - allocation_prefix_bytes;
}

[[nodiscard]] allocation_header read_allocation_header(void* pointer) noexcept {
    allocation_header header{};
    std::memcpy(&header, allocation_base(pointer), sizeof(header));
    return header;
}

void write_allocation_header(std::byte* base, std::size_t total, std::size_t budgeted) noexcept {
    const allocation_header header{total, budgeted};
    std::memcpy(base, &header, sizeof(header));
}

}  // namespace

http_c_library_memory::http_c_library_memory(std::size_t max_bytes, bool throw_on_budget_exceeded, http_codec_memory* memory) noexcept :
    native_budget_(max_bytes),
    throw_on_budget_exceeded_(throw_on_budget_exceeded),
    memory_(memory) {}

http_c_library_memory::~http_c_library_memory() {
    if (memory_ != nullptr && reserved_remaining_ != 0) {
        memory_->release_bytes(reserved_remaining_);
    }
}

void http_c_library_memory::rethrow_if_failed() {
    if (auto failure = std::exchange(failure_, nullptr)) {
        std::rethrow_exception(failure);
    }
}

void http_c_library_memory::rethrow_allocation_failure() const {
    if (failure_ != nullptr) {
        std::rethrow_exception(failure_);
    }
    throw std::bad_alloc();
}

void http_c_library_memory::pre_reserve(std::size_t bytes) {
    if (bytes > native_budget_ - live_bytes_) {
        budget_exceeded_ = true;
        throw std::bad_alloc();
    }
    if (memory_ != nullptr) {
        memory_->reserve_bytes(bytes);
    }
    initial_reserved_ += bytes;
    reserved_remaining_ += bytes;
    live_bytes_ += bytes;
}

void http_c_library_memory::record_overflow_failure(void* context) noexcept {
    if (context == nullptr) {
        return;
    }
    auto& self = *static_cast<http_c_library_memory*>(context);
    if (self.throw_on_budget_exceeded_ && !self.failure_) {
        self.failure_ = std::make_exception_ptr(std::bad_alloc{});
    }
}

void* http_c_library_memory::allocate(std::size_t size, void* context) noexcept {
    if (context == nullptr) {
        return nullptr;
    }
    auto& self = *static_cast<http_c_library_memory*>(context);
    const std::size_t effective_size = size == 0 ? std::size_t{1} : size;
    if (effective_size > (std::numeric_limits<std::size_t>::max)() - allocation_prefix_bytes) {
        record_overflow_failure(context);
        return nullptr;
    }
    const std::size_t covered = (std::min)(effective_size, self.reserved_remaining_);
    std::size_t extra = effective_size - covered;
    if (extra > 0) {
        if (extra > self.native_budget_ - self.live_bytes_) {
            if (self.soft_budget_fallback_) {
                extra = 0;
            } else {
                self.budget_exceeded_ = true;
                if (self.throw_on_budget_exceeded_ && !self.failure_) {
                    self.failure_ = std::make_exception_ptr(std::bad_alloc{});
                }
                return nullptr;
            }
        }
        if (extra > 0 && self.memory_ != nullptr && extra > self.memory_->max_bytes_ - self.memory_->live_bytes_) {
            if (self.soft_budget_fallback_) {
                extra = 0;
            } else {
                if (!self.failure_) {
                    self.failure_ = std::make_exception_ptr(std::bad_alloc{});
                }
                return nullptr;
            }
        }
    }
    const std::size_t total = effective_size + allocation_prefix_bytes;
    const std::size_t block_budgeted = covered + extra;
    self.reserved_remaining_ -= covered;
    self.live_bytes_ += extra;
    bool reserved_external = false;
    try {
        if (self.memory_ != nullptr && extra > 0) {
            self.memory_->reserve_bytes(extra);
            reserved_external = true;
        }
        auto* base = static_cast<std::byte*>(self.memory_ != nullptr ? self.memory_->allocate_storage(total, allocation_alignment) : ::operator new(total, std::align_val_t{allocation_alignment}));
        write_allocation_header(base, total, block_budgeted);
        return base + allocation_prefix_bytes;
    } catch (...) {
        if (reserved_external) {
            self.memory_->release_bytes(extra);
        }
        self.live_bytes_ -= extra;
        self.reserved_remaining_ += covered;
        if (!self.failure_) {
            self.failure_ = std::current_exception();
        }
        return nullptr;
    }
}

void http_c_library_memory::release_budgeted(std::size_t delta) noexcept {
    if (delta == 0) {
        return;
    }
    const std::size_t current_allocated = live_bytes_ - reserved_remaining_;
    const std::size_t new_allocated = current_allocated - delta;
    const std::size_t new_reserved = new_allocated < initial_reserved_ ? initial_reserved_ - new_allocated : 0;
    const std::size_t new_live = new_allocated + new_reserved;
    const std::size_t released = live_bytes_ - new_live;
    reserved_remaining_ = new_reserved;
    live_bytes_ = new_live;
    if (memory_ != nullptr && released != 0) {
        memory_->release_bytes(released);
    }
}

void http_c_library_memory::deallocate(void* pointer, void* context) noexcept {
    if (pointer == nullptr || context == nullptr) {
        return;
    }
    auto& self = *static_cast<http_c_library_memory*>(context);
    const auto header = read_allocation_header(pointer);
    auto* const base = allocation_base(pointer);
    if (self.memory_ != nullptr) {
        self.memory_->deallocate_storage(base, header.total_, allocation_alignment);
    } else {
        ::operator delete(base, header.total_, std::align_val_t{allocation_alignment});
    }
    self.release_budgeted(header.budgeted_);
}

void* http_c_library_memory::allocate_zeroed(std::size_t count, std::size_t size, void* context) noexcept {
    if (size != 0 && count > (std::numeric_limits<std::size_t>::max)() / size) {
        record_overflow_failure(context);
        return nullptr;
    }
    const std::size_t requested = count * size;
    auto* pointer = allocate(requested, context);
    if (pointer != nullptr) {
        std::memset(pointer, 0, requested == 0 ? std::size_t{1} : requested);
    }
    return pointer;
}

void* http_c_library_memory::reallocate(void* pointer, std::size_t size, void* context) noexcept {
    if (context == nullptr) {
        return nullptr;
    }
    if (pointer == nullptr) {
        return allocate(size, context);
    }
    auto& self = *static_cast<http_c_library_memory*>(context);
    const auto old_header = read_allocation_header(pointer);
    const std::size_t old_size = old_header.total_ - allocation_prefix_bytes;
    const std::size_t old_budgeted = old_header.budgeted_;
    const std::size_t new_size = size == 0 ? std::size_t{1} : size;
    if (new_size == old_size) {
        return pointer;
    }
    if (new_size > (std::numeric_limits<std::size_t>::max)() - allocation_prefix_bytes) {
        record_overflow_failure(context);
        return nullptr;
    }
    const std::size_t new_total = new_size + allocation_prefix_bytes;
    std::size_t target_budgeted = new_size;
    std::size_t covered = 0;
    std::size_t extra = 0;
    if (new_size >= old_budgeted) {
        const std::size_t need = new_size - old_budgeted;
        covered = (std::min)(need, self.reserved_remaining_);
        extra = need - covered;
        if (extra > 0) {
            if (extra > self.native_budget_ - self.live_bytes_) {
                if (self.soft_budget_fallback_) {
                    // Keep the existing charge and apply available reservation;
                    // only the bytes that could not be reserved are unbudgeted.
                    extra = 0;
                } else {
                    self.budget_exceeded_ = true;
                    if (self.throw_on_budget_exceeded_ && !self.failure_) {
                        self.failure_ = std::make_exception_ptr(std::bad_alloc{});
                    }
                    return nullptr;
                }
            }
            if (extra > 0 && self.memory_ != nullptr && extra > self.memory_->max_bytes_ - self.memory_->live_bytes_) {
                if (self.soft_budget_fallback_) {
                    extra = 0;
                } else {
                    if (!self.failure_) {
                        self.failure_ = std::make_exception_ptr(std::bad_alloc{});
                    }
                    return nullptr;
                }
            }
        }
        target_budgeted = old_budgeted + covered + extra;
    }
    bool reserved_external = false;
    try {
        if (self.memory_ != nullptr && extra > 0) {
            self.memory_->reserve_bytes(extra);
            reserved_external = true;
        }
        auto* new_base = static_cast<std::byte*>(self.memory_ != nullptr ? self.memory_->allocate_storage(new_total, allocation_alignment) : ::operator new(new_total, std::align_val_t{allocation_alignment}));
        write_allocation_header(new_base, new_total, target_budgeted);
        const std::size_t copy_bytes = (std::min)(size, old_size);
        if (copy_bytes != 0) {
            std::memcpy(new_base + allocation_prefix_bytes, pointer, copy_bytes);
        }
        auto* const old_base = allocation_base(pointer);
        if (self.memory_ != nullptr) {
            self.memory_->deallocate_storage(old_base, old_header.total_, allocation_alignment);
        } else {
            ::operator delete(old_base, old_header.total_, std::align_val_t{allocation_alignment});
        }
        if (target_budgeted >= old_budgeted) {
            self.reserved_remaining_ -= covered;
            self.live_bytes_ += extra;
        } else {
            self.release_budgeted(old_budgeted - target_budgeted);
        }
        return new_base + allocation_prefix_bytes;
    } catch (...) {
        if (reserved_external) {
            self.memory_->release_bytes(extra);
        }
        if (!self.failure_) {
            self.failure_ = std::current_exception();
        }
        return nullptr;
    }
}

}  // namespace ruvia::detail
