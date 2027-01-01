#pragma once

#include "ruvia/function_ref.h"
#include "ruvia/intrusive_list.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_ref.h"

namespace ruvia {

// One address-stable, worker-affine stop callback. The callable is borrowed
// until reset or destruction. A stop on this worker runs it inline; a foreign
// stop only queues it. Reset also withdraws an already queued delivery.
class worker_cancellation_registration final {
public:
    worker_cancellation_registration() noexcept = default;
    worker_cancellation_registration(const worker_ref& worker, const stop_token& stop, function_ref<void() noexcept> cancel);
    worker_cancellation_registration(const worker_cancellation_registration&) = delete;
    worker_cancellation_registration& operator=(const worker_cancellation_registration&) = delete;
    ~worker_cancellation_registration();

    // Publish all state before arming: even a racing stop can run inline.
    void arm(const worker_ref& worker, const stop_token& stop, function_ref<void() noexcept> cancel) &;
    void reset() noexcept;

private:
    friend class detail::worker_dispatcher;

    worker_ref worker_;
    function_ref<void() noexcept> cancel_;
    // A const RAII guard still participates in delivery and retirement.
    mutable intrusive_list_link<worker_cancellation_registration> link_;
    mutable stop_registration registration_;
};

}  // namespace ruvia
