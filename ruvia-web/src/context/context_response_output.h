#pragma once

#include <functional>
#include <stdexcept>
#include <variant>

namespace ruvia {

class http_tunnel;
class websocket;

namespace detail {

class response_stream_channel;

template <typename session_type>
class context_upgrade_binding;

// A request has just one legal output. A committed handshake remains
// committed both before its session binds and after that binding retires.
class context_response_output final {
    struct buffered final {};
    struct handshake final {};

    template <typename session_type>
    using session_ref = std::reference_wrapper<context_upgrade_binding<session_type>>;
    using writer_ref = std::reference_wrapper<response_stream_channel>;
    using value_type = std::variant<buffered, writer_ref, session_ref<websocket>, session_ref<http_tunnel>, handshake>;

public:
    context_response_output() noexcept = default;

    explicit context_response_output(response_stream_channel& writer) noexcept :
        value_(std::ref(writer)) {}

    template <typename session_type>
    explicit context_response_output(context_upgrade_binding<session_type>& session) noexcept :
        value_(std::ref(session)) {}

    void commit_upgrade() noexcept {
        value_.emplace<handshake>();
    }

    [[nodiscard]] bool committed() const noexcept;

    [[nodiscard]] response_stream_channel* response_stream() const noexcept {
        const auto* writer = std::get_if<writer_ref>(&value_);
        return writer ? &writer->get() : nullptr;
    }

    template <typename session_type>
    [[nodiscard]] context_upgrade_binding<session_type>& session() const {
        const auto* binding = std::get_if<session_ref<session_type>>(&value_);
        if (binding == nullptr) {
            throw std::logic_error("route has no established session of this type");
        }
        return binding->get();
    }

private:
    value_type value_{buffered{}};
};

}  // namespace detail

}  // namespace ruvia
