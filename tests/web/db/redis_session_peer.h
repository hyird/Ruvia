#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>

namespace ruvia::test {

// Stateful, isolated RESP store. All map access and connection teardown run on
// its own event loop. Expiry is not simulated: these cases do not test time.
class redis_session_store_peer final {
public:
    explicit redis_session_store_peer(std::map<std::string, std::string> store = {});
    ~redis_session_store_peer();

    redis_session_store_peer(const redis_session_store_peer&) = delete;
    redis_session_store_peer& operator=(const redis_session_store_peer&) = delete;

    [[nodiscard]] std::uint16_t port() const;

private:
    struct impl;
    std::unique_ptr<impl> impl_;
};

}  // namespace ruvia::test
