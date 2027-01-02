#pragma once

#include <exception>
#include <string_view>
#include <system_error>

#include <asio/error.hpp>
#include <gtest/gtest.h>

namespace ruvia::test {

[[nodiscard]] inline bool backend_peer_disconnected(const std::error_code& code, bool closing) noexcept {
    return code == asio::error::eof || code == asio::error::connection_reset || code == asio::error::connection_aborted || code == asio::error::broken_pipe ||
        (closing && (code == asio::error::operation_aborted || code == asio::error::bad_descriptor));
}

inline void check_backend_peer(std::string_view context, const std::exception_ptr& failure, bool closing) {
    if (!failure) {
        return;
    }
    try {
        std::rethrow_exception(failure);
    } catch (const std::system_error& error) {
        if (!backend_peer_disconnected(error.code(), closing)) {
            ADD_FAILURE() << context << ": " << error.what() << " (" << error.code() << ")";
        }
    } catch (const std::exception& error) {
        ADD_FAILURE() << context << ": " << error.what();
    } catch (...) {
        ADD_FAILURE() << context << ": unknown exception";
    }
}

}  // namespace ruvia::test
