#include "ruvia/entity_storage.h"

#include <string>
#include <system_error>

namespace ruvia {

std::error_code make_error_code(backend_error_code code) noexcept {
    if (code == backend_error_code::timeout) {
        return std::make_error_code(std::errc::timed_out);
    }
    if (code == backend_error_code::cancelled) {
        return std::make_error_code(std::errc::operation_canceled);
    }
    class backend_category final : public std::error_category {
    public:
        [[nodiscard]] const char* name() const noexcept override {
            return "ruvia.backend";
        }

        [[nodiscard]] std::string message(int value) const override {
            switch (static_cast<backend_error_code>(value)) {
                case backend_error_code::not_configured:
                    return "backend is not configured";
                case backend_error_code::connect_failed:
                    return "backend connection failed";
                case backend_error_code::io_error:
                    return "backend I/O failed";
                case backend_error_code::protocol_error:
                    return "backend protocol error";
                case backend_error_code::command_failed:
                    return "backend command failed";
                case backend_error_code::timeout:
                    return "backend operation timed out";
                case backend_error_code::cancelled:
                    return "backend operation cancelled";
                case backend_error_code::closing:
                    return "backend is closing";
            }
            return "unknown backend error";
        }
    };
    static const backend_category category;
    return {static_cast<int>(code), category};
}

}  // namespace ruvia
