#pragma once

#include <utility>

#include "ruvia/routes.h"

namespace ruvia::test {

// A test can bind local probes during synchronous controller registration.
// Each lambda type has its own slot. Restore it before the test can suspend.
template <typename setup_type>
class controller_fixture final {
public:
    struct controller final {
        static void routes(ruvia::routes& declarations) {
            (*current())(declarations);
        }
    };

    explicit controller_fixture(setup_type setup) :
        setup_(std::move(setup)),
        previous_(std::exchange(current(), &setup_)) {}
    controller_fixture(const controller_fixture&) = delete;
    controller_fixture& operator=(const controller_fixture&) = delete;
    ~controller_fixture() {
        current() = previous_;
    }

private:
    static const setup_type*& current() noexcept {
        static thread_local const setup_type* active = nullptr;
        return active;
    }

    setup_type setup_;
    const setup_type* previous_;
};

}  // namespace ruvia::test
