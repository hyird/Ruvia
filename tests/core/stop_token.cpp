#include "ruvia/stop_token.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/bind_allocator.hpp>
#include <asio/bind_executor.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <gtest/gtest.h>

#include "handoff_fixture.h"
#include "ruvia/allocator.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/failure_report.h"
#include "ruvia/move_only_function.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_runtime.h"

namespace ruvia::test::stop_token_tests {

struct stop_callback_counts final {
    int calls_{0};
    int releases_{0};
};

class counted_stop_callback final {
public:
    explicit counted_stop_callback(stop_callback_counts& counts) noexcept :
        counts_(&counts) {}
    counted_stop_callback(counted_stop_callback&& other) noexcept :
        counts_(std::exchange(other.counts_, nullptr)) {}
    ~counted_stop_callback() {
        if (counts_ != nullptr) {
            ++counts_->releases_;
        }
    }
    void operator()() const noexcept {
        ++counts_->calls_;
    }

private:
    stop_callback_counts* counts_;
};

[[nodiscard]] bool is_utf8(std::string_view text) {
    std::size_t index = 0;
    while (index < text.size()) {
        const auto lead = static_cast<unsigned char>(text[index]);
        std::size_t length = 0;
        if (lead < 0x80U) {
            length = 1;
        } else if (lead >= 0xC2U && lead <= 0xDFU) {
            length = 2;
        } else if (lead >= 0xE0U && lead <= 0xEFU) {
            length = 3;
        } else if (lead >= 0xF0U && lead <= 0xF4U) {
            length = 4;
        } else {
            return false;
        }
        if (length > text.size() - index) {
            return false;
        }
        for (std::size_t offset = 1; offset < length; ++offset) {
            if ((static_cast<unsigned char>(text[index + offset]) & 0xC0U) != 0x80U) {
                return false;
            }
        }
        index += length;
    }
    return true;
}

struct alignas(4096) aligned_result final {
    explicit aligned_result(int value) :
        value_(std::make_unique<int>(value)),
        addresses_aligned_(is_aligned(this)) {}
    aligned_result(aligned_result&& other) noexcept :
        value_(std::move(other.value_)),
        addresses_aligned_(other.addresses_aligned_ && is_aligned(&other) && is_aligned(this)) {}

    std::unique_ptr<int> value_;
    bool addresses_aligned_;
    std::array<std::byte, 4096 - sizeof(std::unique_ptr<int>) - sizeof(bool)> padding_;

private:
    static bool is_aligned(const void* value) noexcept {
        return reinterpret_cast<std::uintptr_t>(value) % alignof(aligned_result) == 0;
    }
};

task<aligned_result> make_aligned_value(worker_ref worker, std::unique_ptr<aligned_result> value) {
    if (!worker.is_current()) {
        throw std::logic_error("task started outside its event loop");
    }
    co_return std::move(*value);
}

task<void> fail_root() {
    throw std::runtime_error("root task failure");
    co_return;
}

task<int> answer_task(bool fail = false) {
    if (fail) {
        throw std::runtime_error("no answer");
    }
    co_return 7;
}

}  // namespace ruvia::test::stop_token_tests

TEST(Ruvia, stop_source_and_token_lifecycle_and_cross_thread_lifetime) {
    // Transition semantics and deferred state creation on first token().
    {
        ruvia::stop_source unobserved;
        EXPECT_FALSE(unobserved.stop_requested());
        EXPECT_TRUE(unobserved.request_stop());
        EXPECT_FALSE(unobserved.request_stop());
        EXPECT_TRUE(unobserved.stop_requested());

        ruvia::stop_source stopped_early;
        EXPECT_TRUE(stopped_early.request_stop());
        const auto token = stopped_early.token();
        EXPECT_TRUE(token.has_state() && token.stop_requested() && token.stoppable());
        int calls = 0;
        auto reg = token.register_callback([&calls]() noexcept {
            ++calls;
        });
        EXPECT_EQ(calls, 1);
        EXPECT_FALSE(reg.registered());
    }

    // Registration runs once, is reusable, replaces previous callback, and detaches cleanly between live siblings.
    {
        ruvia::stop_source first;
        ruvia::stop_source second;
        int older_calls = 0;
        int newer_calls = 0;
        int replaced_calls = 0;
        int rearmed_calls = 0;
        auto token = first.token();
        auto older = token.register_callback([&]() noexcept {
            ++older_calls;
        });
        ruvia::stop_registration reg;
        token.register_callback(reg, []() noexcept {
            ADD_FAILURE() << "replaced callback ran";
        });
        token.register_callback(reg, [&]() noexcept {
            EXPECT_FALSE(reg.registered());
            ++replaced_calls;
        });
        EXPECT_TRUE(reg.registered());
        const auto moved = std::move(token);
        auto newer = moved.register_callback([&]() noexcept {
            ++newer_calls;
        });
        reg.reset();
        second.token().register_callback(reg, [&]() noexcept {
            ++rearmed_calls;
        });
        first.request_stop();
        first.request_stop();
        EXPECT_EQ(older_calls, 1);
        EXPECT_EQ(newer_calls, 1);
        EXPECT_EQ(replaced_calls, 0);
        EXPECT_EQ(rearmed_calls, 0);
        EXPECT_TRUE(reg.registered());
        second.request_stop();
        second.request_stop();
        EXPECT_EQ(rearmed_calls, 1);
        EXPECT_FALSE(reg.registered());
    }

    // Late registration runs once after source teardown and releases captures.
    {
        ruvia::stop_token token;
        {
            ruvia::stop_source source;
            token = source.token();
            source.request_stop();
        }
        int calls = 0;
        auto payload = std::make_shared<int>(42);
        const std::weak_ptr<int> retained = payload;
        {
            auto reg = token.register_callback([&calls, owned = std::move(payload)]() noexcept {
                EXPECT_TRUE(owned && *owned == 42);
                ++calls;
            });
            EXPECT_EQ(calls, 1);
            EXPECT_FALSE(reg.registered());
        }
        EXPECT_TRUE(retained.expired());
    }

    // Token and registration outlive source across threads (stopped and unstopped).
    for (const bool request_stop : {false, true}) {
        std::optional<ruvia::stop_source> source;
        std::thread([&] {
            source.emplace();
        }).join();
        auto token = source->token();
        int calls = 0;
        ruvia::stop_registration reg;
        token.register_callback(reg, [&calls]() noexcept {
            ++calls;
        });
        if (request_stop) {
            source->request_stop();
        }
        source.reset();
        EXPECT_EQ(token.stop_requested(), request_stop);
        EXPECT_EQ(token.stoppable(), request_stop);
        EXPECT_EQ(calls, request_stop ? 1 : 0);

        bool valid = false;
        std::thread([retained = std::move(token), &reg, &valid, request_stop]() mutable {
            valid = retained.stop_requested() == request_stop && retained.stoppable() == request_stop;
            retained = {};
            reg.reset();
        }).join();
        EXPECT_TRUE(valid);
        EXPECT_FALSE(reg.registered());
        EXPECT_EQ(calls, request_stop ? 1 : 0);
    }
}

TEST(Ruvia, stop_registration_concurrent_reset_and_stop_race) {
    // reset() waits for callback currently running on another thread.
    {
        ruvia::stop_source source;
        std::atomic_bool entered{false};
        std::atomic_bool released{false};
        std::atomic_bool returned{false};
        ruvia::stop_registration reg;
        source.token().register_callback(reg, [&]() noexcept {
            entered.store(true, std::memory_order_release);
            while (!released.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            returned.store(true, std::memory_order_release);
        });
        std::thread stopper([&] {
            source.request_stop();
        });
        while (!entered.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            released.store(true, std::memory_order_release);
        });
        reg.reset();
        EXPECT_TRUE(returned.load(std::memory_order_acquire));
        releaser.join();
        stopper.join();
    }

    // A displaced callback and its replacement may finish concurrently on
    // different requesters, even when neither is the original source.
    {
        ruvia::stop_source original, first, second;
        ruvia::stop_registration reg;
        original.token().register_callback(reg, []() noexcept {
            ADD_FAILURE() << "replaced callback must not run";
        });
        const auto next = second.token();
        std::barrier rearmed(2);
        std::atomic_bool released{false};
        int calls = 0;
        first.token().register_callback(reg, [&reg, &next, &rearmed, &released, &calls]() noexcept {
            next.register_callback(reg, [&calls]() noexcept {
                ++calls;
            });
            rearmed.arrive_and_wait();
            // Order the exits without supplying the synchronization that
            // protects the registration's own bookkeeping.
            released.wait(false, std::memory_order_relaxed);
        });
        std::thread requester([&first] {
            first.request_stop();
        });
        rearmed.arrive_and_wait();
        second.request_stop();
        released.store(true, std::memory_order_relaxed);
        released.notify_one();
        requester.join();
        reg.reset();
        original.request_stop();
        EXPECT_EQ(calls, 1);
        EXPECT_FALSE(reg.registered());
    }

    // Concurrent register_callback() racing request_stop() invokes each callback strictly once.
    {
        constexpr std::size_t rounds = 256;
        std::array<ruvia::stop_source, rounds> sources;
        std::array<std::atomic_int, rounds> calls{};
        std::barrier gate(2);
        std::thread stopper([&] {
            for (std::size_t i = 0; i < rounds; ++i) {
                gate.arrive_and_wait();
                sources[i].request_stop();
                gate.arrive_and_wait();
            }
        });
        for (std::size_t i = 0; i < rounds; ++i) {
            gate.arrive_and_wait();
            ruvia::stop_registration reg;
            sources[i].token().register_callback(reg, [&, i]() noexcept {
                calls[i].fetch_add(1, std::memory_order_relaxed);
            });
            gate.arrive_and_wait();
            reg.reset();
            sources[i].request_stop();
            EXPECT_EQ(calls[i].load(std::memory_order_relaxed), 1);
        }
        stopper.join();
    }
}

TEST(Ruvia, stop_registration_reentrant_reset_rebind_and_destruction) {
    using namespace ruvia::test::stop_token_tests;
    // 1. Self-reset from callback + rearm from old callback destructor on reset().
    {
        ruvia::stop_source first;
        ruvia::stop_source second;
        ruvia::stop_registration reg;
        int calls = 0;
        int rearmed_calls = 0;
        first.token().register_callback(reg, [&]() noexcept {
            ++calls;
            reg.reset();
        });
        first.request_stop();
        EXPECT_EQ(calls, 1);
        EXPECT_FALSE(reg.registered());

        struct rearm_on_destroy final {
            ruvia::stop_token next_;
            ruvia::stop_registration& reg_;
            int& calls_;
            ~rearm_on_destroy() {
                EXPECT_FALSE(reg_.registered());
                next_.register_callback(reg_, [&c = calls_]() noexcept {
                    ++c;
                });
                EXPECT_TRUE(reg_.registered());
            }
        };
        ruvia::stop_source third;
        auto payload = std::make_unique<rearm_on_destroy>(second.token(), reg, rearmed_calls);
        third.token().register_callback(reg, [owned = std::move(payload)]() noexcept {
            ADD_FAILURE() << "reset must unlink previous callback";
        });
        reg.reset();
        EXPECT_TRUE(reg.registered());
        EXPECT_TRUE(third.request_stop());
        EXPECT_EQ(rearmed_calls, 0);
        EXPECT_TRUE(second.request_stop());
        EXPECT_EQ(rearmed_calls, 1);
    }

    // 2. Destruction cannot relink the retiring node (both unstopped and already-stopped next token).
    for (const bool already_stopped : {false, true}) {
        ruvia::stop_source first, next;
        if (already_stopped) {
            EXPECT_TRUE(next.request_stop());
        }
        const auto token = next.token();
        stop_callback_counts replacement;
        {
            ruvia::stop_registration reg;
            auto on_dtor = std::shared_ptr<int>(new int(0), [&](int* p) noexcept {
                delete p;
                token.register_callback(reg, counted_stop_callback(replacement));
                EXPECT_FALSE(reg.registered());
                EXPECT_EQ(replacement.releases_, 1);
                EXPECT_EQ(replacement.calls_, static_cast<int>(already_stopped));
                EXPECT_EQ(next.request_stop(), !already_stopped);
            });
            first.token().register_callback(reg, [d = std::move(on_dtor)]() noexcept {
                static_cast<void>(d);
            });
        }
        EXPECT_EQ(replacement.calls_, static_cast<int>(already_stopped));
    }

    // 3. Reuses storage at same address after nested synchronous callbacks destroy registration.
    {
        ruvia::stop_source first, stopped, last;
        EXPECT_TRUE(stopped.request_stop());
        const auto stopped_token = stopped.token();
        const auto last_token = last.token();
        stop_callback_counts last_counts;
        std::optional<ruvia::stop_registration> slot(std::in_place);
        int nested_calls = 0;
        first.token().register_callback(*slot, [&]() noexcept {
            stopped_token.register_callback(*slot, [&]() noexcept {
                ++nested_calls;
                stopped_token.register_callback(*slot, [&]() noexcept {
                    ++nested_calls;
                    slot.reset();
                    last_token.register_callback(slot.emplace(), counted_stop_callback(last_counts));
                });
            });
            EXPECT_EQ(nested_calls, 2);
        });
        EXPECT_TRUE(first.request_stop());
        ASSERT_TRUE(slot && slot->registered());
        EXPECT_TRUE(last.request_stop());
        EXPECT_EQ(last_counts.calls_, 1);
    }

    // 4. Replacing registration when old callback destructor destroys the stop_token (and optionally stops).
    struct clear_token final {
        std::unique_ptr<ruvia::stop_token>& token_;
        ruvia::stop_source* source_;
        ~clear_token() {
            token_.reset();
            if (source_ != nullptr) {
                source_->request_stop();
            }
        }
    };
    for (const bool stop_during_retire : {false, true}) {
        int calls = 0;
        ruvia::stop_source source;
        auto token = std::make_unique<ruvia::stop_token>(source.token());
        ruvia::stop_registration reg;
        auto payload = std::make_unique<clear_token>(token, stop_during_retire ? &source : nullptr);
        token->register_callback(reg, [owned = std::move(payload)]() noexcept {});
        token->register_callback(reg, [&calls]() noexcept {
            ++calls;
        });
        EXPECT_TRUE(!token && reg.registered() == !stop_during_retire && calls == static_cast<int>(stop_during_retire));
        source.request_stop();
        EXPECT_EQ(calls, 1);
    }
}

TEST(Ruvia, stop_group_composition_dedup_growth_and_pre_stopped) {
    // Single/duplicate/empty inputs pass through; pre-stopped parent wins immediately.
    {
        ruvia::stop_source source;
        ruvia::stop_group single{{}, source.token(), source.token()};
        EXPECT_EQ(single.token(), source.token());
        source.request_stop();
        EXPECT_TRUE(single.token().stop_requested());

        ruvia::stop_source stopped;
        ruvia::stop_source idle;
        stopped.request_stop();
        ruvia::stop_group pre{stopped.token(), idle.token()};
        EXPECT_EQ(pre.token(), stopped.token());
        EXPECT_TRUE(pre.token().stop_requested());
    }

    // Nested groups propagate, survive dead earlier parent, and rebind cleanly to pre-stopped parent.
    {
        std::optional<ruvia::stop_source> first(std::in_place);
        ruvia::stop_source second;
        ruvia::stop_source third;
        ruvia::stop_group inner{first->token(), second.token()};
        ruvia::stop_group outer{inner.token(), third.token()};
        first.reset();
        EXPECT_TRUE(outer.token().stoppable());
        int calls = 0;
        ruvia::stop_registration reg;
        outer.token().register_callback(reg, [&calls]() noexcept {
            ++calls;
        });
        ruvia::stop_source pre_stopped;
        pre_stopped.request_stop();
        ruvia::stop_group already{second.token(), third.token(), pre_stopped.token()};
        EXPECT_EQ(already.token(), pre_stopped.token());
        int immediate_calls = 0;
        already.token().register_callback(reg, [&immediate_calls]() noexcept {
            ++immediate_calls;
        });
        EXPECT_FALSE(reg.registered());
        EXPECT_EQ(immediate_calls, 1);
        third.request_stop();
        second.request_stop();
        EXPECT_TRUE(outer.token().stop_requested());
        EXPECT_EQ(calls, 0);
    }

    // Many distinct parents across growth + duplicate dedup + late pre-stopped input.
    {
        std::array<ruvia::stop_source, 160> sources;
        std::vector<ruvia::stop_token> parents;
        for (const auto& source : sources) {
            parents.push_back(source.token());
            parents.push_back(sources.front().token());
            parents.emplace_back();
        }
        const auto last = sources.back().token();
        ruvia::stop_group group(parents);
        parents.clear();
        int calls = 0;
        auto reg = group.token().register_callback([&calls]() noexcept {
            ++calls;
        });
        EXPECT_TRUE(sources.back().request_stop());
        EXPECT_EQ(calls, 1);
        for (const auto& source : sources) {
            parents.push_back(source.token());
        }
        const ruvia::stop_group stopped(parents);
        EXPECT_EQ(stopped.token(), last);
        EXPECT_TRUE(sources.front().request_stop());
        EXPECT_EQ(calls, 1);
    }
}

TEST(Ruvia, stop_group_concurrency_and_reentrant_teardown) {
    // 1. Concurrent parents notify each registration once.
    {
        ruvia::stop_source first;
        ruvia::stop_source second;
        ruvia::stop_source third;
        const ruvia::stop_group inner{first.token(), second.token()};
        const ruvia::stop_group outer{first.token(), inner.token(), third.token()};
        const auto token = outer.token();
        std::atomic_int calls{0};
        int removed_calls = 0;
        auto removed = token.register_callback([&]() noexcept {
            ++removed_calls;
        });
        const auto kept = token.register_callback([&]() noexcept {
            ++calls;
        });
        removed.reset();
        std::barrier start{3};
        const auto fire = [&](ruvia::stop_source& src) {
            start.arrive_and_wait();
            src.request_stop();
        };
        std::thread a([&] {
            fire(first);
        });
        std::thread b([&] {
            fire(second);
        });
        fire(third);
        a.join();
        b.join();
        EXPECT_TRUE(token.stop_requested());
        EXPECT_FALSE(kept.registered());
        EXPECT_EQ(calls.load(), 1);
        EXPECT_EQ(removed_calls, 0);
    }

    // 2. Cross-thread destruction waits for running downstream callback.
    {
        ruvia::stop_source first;
        ruvia::stop_source second;
        auto group = std::make_unique<ruvia::stop_group>(std::initializer_list<ruvia::stop_token>{first.token(), second.token()});
        std::atomic_bool entered{false};
        std::atomic_bool released{false};
        std::atomic_bool returned{false};
        auto reg = group->token().register_callback([&]() noexcept {
            entered.store(true, std::memory_order_release);
            while (!released.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            returned.store(true, std::memory_order_release);
        });
        std::thread stopper([&] {
            first.request_stop();
        });
        while (!entered.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        std::thread releaser([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            released.store(true, std::memory_order_release);
        });
        group.reset();
        EXPECT_TRUE(returned.load(std::memory_order_acquire));
        releaser.join();
        stopper.join();
    }

    // 3. Worker can replace pending subscriber during concurrent foreign stop.
    {
        ruvia::test::handoff_worker owner;
        ruvia::stop_source upstream;
        ruvia::stop_source alternate;
        ruvia::stop_group group{upstream.token(), alternate.token()};
        const auto token = group.token();
        std::barrier entered(2);
        std::barrier finish(2);
        std::optional<std::size_t> running;
        std::array<int, 2> original_calls{};
        std::array<ruvia::stop_registration, 2> subs;
        for (std::size_t i = 0; i < 2; ++i) {
            token.register_callback(subs[i], [&, i]() noexcept {
                ++original_calls[i];
                if (!running) {
                    running = i;
                    entered.arrive_and_wait();
                    finish.arrive_and_wait();
                }
            });
        }
        int replacement_calls = 0;
        ASSERT_TRUE(owner.worker_.post([&] {
            entered.arrive_and_wait();
            if (running) {
                auto& pending = subs[1 - *running];
                pending.reset();
                token.register_callback(pending, [&]() noexcept {
                    EXPECT_TRUE(owner.worker_.is_current());
                    ++replacement_calls;
                });
                EXPECT_EQ(replacement_calls, 1);
            }
            finish.arrive_and_wait();
            owner.attachment_.request_stop();
        }).accepted());
        std::thread stopper([&] {
            upstream.request_stop();
            if (!running) {
                entered.arrive_and_drop();
                finish.arrive_and_drop();
            }
        });
        owner.attachment_.run();
        stopper.join();
        alternate.request_stop();
        ASSERT_TRUE(running.has_value());
        EXPECT_EQ(original_calls[*running], 1);
        EXPECT_EQ(original_calls[1 - *running], 0);
        EXPECT_EQ(replacement_calls, 1);
    }

    // 4. Reentrant downstream callback can rebind to another group and destroy the group itself.
    {
        ruvia::stop_source first;
        ruvia::stop_source second;
        ruvia::stop_source shared;
        auto original = std::make_unique<ruvia::stop_group>(std::initializer_list<ruvia::stop_token>{first.token(), shared.token()});
        ruvia::stop_group replacement{second.token(), shared.token()};
        auto token = original->token();
        ruvia::stop_registration reg;
        int original_calls = 0;
        int replacement_calls = 0;
        token.register_callback(reg, [&]() noexcept {
            ++original_calls;
            original.reset();
            replacement.token().register_callback(reg, [&]() noexcept {
                ++replacement_calls;
            });
        });
        first.request_stop();
        EXPECT_FALSE(original);
        EXPECT_TRUE(token.stop_requested());
        EXPECT_TRUE(reg.registered());
        EXPECT_EQ(original_calls, 1);
        shared.request_stop();
        second.request_stop();
        EXPECT_FALSE(reg.registered());
        EXPECT_EQ(replacement_calls, 1);
    }
}

TEST(Ruvia, equivalent_failures_and_error_code_text) {
    using namespace ruvia::test::stop_token_tests;
    const auto first = std::make_exception_ptr(std::runtime_error("redis connect timed out"));
    const auto same = std::make_exception_ptr(std::runtime_error("redis connect timed out"));
    const auto other = std::make_exception_ptr(std::runtime_error("redis connect timed in!"));
    const auto other_type = std::make_exception_ptr(std::logic_error("redis connect timed out"));
    const auto non_standard = std::make_exception_ptr(42);
    EXPECT_TRUE(ruvia::equivalent_failures(first, first));
    EXPECT_TRUE(ruvia::equivalent_failures(first, same));
    EXPECT_FALSE(ruvia::equivalent_failures(first, other));
    EXPECT_FALSE(ruvia::equivalent_failures(first, other_type));
    EXPECT_FALSE(ruvia::equivalent_failures(first, non_standard));
    EXPECT_FALSE(ruvia::equivalent_failures(first, nullptr));
    EXPECT_TRUE(ruvia::equivalent_failures(non_standard, non_standard));

    const auto timed_out = std::make_error_code(std::errc::timed_out);
    EXPECT_EQ(std::string_view(ruvia::error_code_text(timed_out)), timed_out.message());
    const std::system_error generic(timed_out, "upstream");
    EXPECT_EQ(ruvia::system_error_text(generic), std::string_view(generic.what()));
    for (const auto& error : {std::error_code(1, std::system_category()), std::error_code(0x7FFFFFF0, std::system_category()), std::error_code(asio::error::connection_reset), std::error_code(asio::error::host_not_found)}) {
        const auto text = ruvia::error_code_text(error);
        EXPECT_FALSE(text.empty());
        EXPECT_TRUE(is_utf8(text));
    }
    const std::system_error bind(std::error_code(1, std::system_category()), "bind");
    const auto text = ruvia::system_error_text(bind);
    EXPECT_TRUE(text.starts_with("bind: "));
    EXPECT_GT(text.size(), std::string_view("bind: ").size());
    EXPECT_TRUE(is_utf8(text));
}

TEST(Ruvia, collect_thread_heap_and_cross_thread_storage_survival) {
    // collect_thread_heap() preserves live storage addresses and contents.
    {
        std::string retained(30000, 'r');
        const auto* const address = retained.data();
        std::vector<std::byte> small(17, std::byte{0x33});
        {
            std::vector<std::byte> scratch(1024, std::byte{0xaa});
            static_cast<void>(scratch);
        }
        ruvia::collect_thread_heap();
        ruvia::collect_thread_heap();
        EXPECT_EQ(retained.data(), address);
        EXPECT_EQ(retained.find_first_not_of('r'), std::string::npos);
        EXPECT_TRUE(std::ranges::all_of(small, [](std::byte v) {
            return v == std::byte{0x33};
        }));
    }

    // Large and over-aligned allocations survive allocating thread exit and growth on another thread.
    struct alignas(4096) aligned_block final {
        std::array<std::byte, 4096> bytes_;
    };
    constexpr std::size_t text_bytes = 2 * 1024 * 1024;
    std::optional<std::string> text;
    std::optional<std::vector<aligned_block>> values;
    std::thread([&] {
        text.emplace(text_bytes, 's');
        values.emplace(3);
        for (std::size_t i = 0; i < values->size(); ++i) {
            (*values)[i].bytes_.fill(static_cast<std::byte>(i + 1));
        }
    }).join();
    for (std::size_t i = 0; i < values->size(); ++i) {
        EXPECT_EQ(reinterpret_cast<std::uintptr_t>(&(*values)[i]) % alignof(aligned_block), std::uintptr_t{0});
    }
    bool preserved = false;
    std::thread([&] {
        values->reserve(values->capacity() + 1);
        text->append(text->capacity() + 1, 't');
        preserved = text->find_first_not_of('s') == text_bytes && text->find_first_not_of('t', text_bytes) == std::string::npos;
        for (std::size_t i = 0; i < values->size(); ++i) {
            preserved = preserved && std::ranges::all_of((*values)[i].bytes_, [i](std::byte b) {
                return b == static_cast<std::byte>(i + 1);
            });
        }
        text.reset();
        values.reset();
    }).join();
    EXPECT_TRUE(preserved);
}

TEST(Ruvia, asio_task_lifecycle_abandoned_failure_async_start_and_submit) {
    using namespace ruvia::test::stop_token_tests;
    // asio_completion basics.
    {
        ruvia::asio_completion<void> ok_void(std::error_code{});
        ruvia::asio_completion<void> err_void(std::make_error_code(std::errc::invalid_argument));
        ruvia::asio_completion<int> ok_val({}, 17);
        EXPECT_TRUE(ok_void.ok() && !ok_void.failed());
        EXPECT_FALSE(err_void.ok());
        EXPECT_TRUE(err_void.failed());
        EXPECT_EQ(std::as_const(ok_val).value(), 17);
        EXPECT_EQ(std::move(ok_val).take_value(), 17);
    }

    // Over-aligned root_task result, void, exception, and same-loop take_value() guard.
    {
        ruvia::worker_pool loops({.worker_count_ = 1, .blocking_pool_ = nullptr});
        const auto worker = loops.worker(0);
        bool void_completed = false;
        auto value = worker.submit(make_aligned_value(worker, std::make_unique<aligned_result>(42))).take_value();
        auto no_value = worker.submit([](ruvia::worker_ref w, bool& done) -> ruvia::task<void> {
            EXPECT_TRUE(w.is_current());
            done = true;
            co_return;
        }(worker, void_completed))
                            .take_value();
        auto failure = worker.submit(fail_root()).take_value();
        std::promise<bool> same_loop_rejected;
        auto same_loop_future = same_loop_rejected.get_future();
        ASSERT_TRUE(worker.post([&] {
            try {
                static_cast<void>(std::move(value).take_value());
                same_loop_rejected.set_value(false);
            } catch (const std::logic_error&) {
                same_loop_rejected.set_value(value.valid());
            }
        }).accepted());
        loops.start();
        EXPECT_TRUE(same_loop_future.get());
        const auto result = std::move(value).take_value();
        std::move(no_value).take_value();
        EXPECT_THROW(std::move(failure).take_value(), std::runtime_error);
        loops.request_stop();
        loops.join();
        EXPECT_TRUE(void_completed);
        EXPECT_TRUE(result.addresses_aligned_ && result.value_ != nullptr && *result.value_ == 42);
    }

    // Abandoned root failure reaches worker_pool::join().
    {
        ruvia::worker_pool pool({.worker_count_ = 1, .blocking_pool_ = nullptr});
        {
            auto unobserved = pool.worker(0).submit(fail_root()).take_value();
            static_cast<void>(unobserved);
        }
        pool.start();
        pool.request_stop();
        EXPECT_THROW(pool.join(), std::runtime_error);
    }

    // A named handler is copied into the operation, not consumed or borrowed.
    {
        struct named_handler final {
            using executor_type = asio::io_context::executor_type;
            executor_type executor_;
            std::shared_ptr<int> destination_;

            executor_type get_executor() const noexcept {
                return executor_;
            }
            void operator()(ruvia::task_completion_result<int>&& result) const {
                ASSERT_EQ(result.index(), 0U);
                *destination_ = std::get<0>(result);
            }
        };
        asio::io_context io;
        const auto delivered = std::make_shared<int>(0);
        {
            named_handler handler{io.get_executor(), delivered};
            ruvia::async_start(answer_task(), handler);
            EXPECT_EQ(handler.destination_, delivered);
        }
        EXPECT_EQ(*delivered, 0);
        io.run();
        EXPECT_EQ(*delivered, 7);
    }

    // async_start uses associated executor & allocator and defers inline completions.
    {
        asio::io_context io;
        ruvia::test::payload_tracker tracker;
        std::optional<int> delivered;
        bool failure_delivered = false;
        std::exception_ptr value_failure;
        ruvia::async_start(answer_task(), asio::bind_allocator(ruvia::test::counting_allocator<int>(tracker), asio::bind_executor(io.get_executor(), [&delivered](ruvia::task_completion_result<int>&& res) {
            if (res.index() == 0) {
                delivered = std::get<0>(res);
            }
        })));
        ruvia::async_start(fail_root(), asio::bind_executor(io.get_executor(), [&failure_delivered](std::exception_ptr err) {
            failure_delivered = err != nullptr;
        }));
        ruvia::async_start(answer_task(true), asio::bind_executor(io.get_executor(), [&value_failure](ruvia::task_completion_result<int>&& res) {
            ASSERT_EQ(res.index(), 1U);
            value_failure = std::move(std::get<1>(res));
        }));
        EXPECT_FALSE(delivered.has_value());
        EXPECT_FALSE(failure_delivered);
        EXPECT_EQ(value_failure, nullptr);
        io.run();
        EXPECT_EQ(delivered, 7);
        EXPECT_TRUE(failure_delivered);
        ASSERT_NE(value_failure, nullptr);
        EXPECT_THROW(std::rethrow_exception(value_failure), std::runtime_error);
        EXPECT_GT(tracker.allocations_, 0U);
        EXPECT_EQ(tracker.live(), 0U);
    }

    // worker_ref::submit returns rejected task on full/stopping and root_task::wait_for bounds.
    {
        ruvia::worker_pool loops({.worker_count_ = 1, .queue_capacity_ = 1, .blocking_pool_ = nullptr});
        const auto worker = loops.worker(0);
        auto accepted = worker.submit(answer_task());
        ASSERT_TRUE(accepted.accepted());
        auto moved = std::move(accepted);
        EXPECT_FALSE(accepted.has_value());
        EXPECT_THROW((void)std::move(accepted).take_value(), std::logic_error);
        auto root = std::move(moved).take_value();

        auto full = worker.submit(answer_task());
        EXPECT_EQ(full.status(), ruvia::post_status::queue_full);
        EXPECT_THROW(static_cast<void>(full.value()), std::logic_error);
        auto moved_full = std::move(full);
        EXPECT_EQ(full.rejected(), nullptr);
        auto returned = std::move(moved_full).take_rejected();
        EXPECT_THROW((void)std::move(moved_full).take_rejected(), std::logic_error);

        const ruvia::operation_timeout expired((std::chrono::steady_clock::time_point::min)());
        EXPECT_FALSE(root.wait_for(expired));
        EXPECT_FALSE(root.wait_for(std::chrono::milliseconds(1)));
        EXPECT_THROW(static_cast<void>(root.wait_for(std::chrono::milliseconds(0))), std::invalid_argument);
        EXPECT_THROW(static_cast<void>(root.wait_for(std::chrono::milliseconds(-1))), std::invalid_argument);
        loops.start();
        EXPECT_TRUE(root.wait_for(std::chrono::seconds(30)));
        EXPECT_TRUE(root.wait_for(expired));
        EXPECT_EQ(std::move(root).take_value(), 7);
        EXPECT_EQ(worker.submit(std::move(returned)).take_value().take_value(), 7);

        loops.request_stop();
        loops.join();
        auto stopped = worker.submit(answer_task());
        EXPECT_EQ(stopped.status(), ruvia::post_status::stopping);
        EXPECT_NE(stopped.rejected(), nullptr);
        static_cast<void>(std::move(stopped).take_rejected());
    }
}
