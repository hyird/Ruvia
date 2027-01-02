#include "transport/tls/posix_tls_stream.h"

#if !defined(_WIN32)

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <span>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#if defined(__linux__)
#include <linux/tls.h>
#endif

#include <asio/error.hpp>
#include <asio/ssl/error.hpp>
#include <asio/system_error.hpp>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/ssl3.h>
#include <openssl/tls1.h>

#include "server/connection/connection_lifecycle.h"
#include "transport/tcp/server_socket_stream.h"
#include "transport/tls/tls.h"

namespace ruvia::detail {
namespace {

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#if defined(__linux__)
#ifndef SOL_TLS
#define SOL_TLS 282
#endif
#ifndef TLS_SET_RECORD_TYPE
#define TLS_SET_RECORD_TYPE 1
#endif
#ifndef TLS_GET_RECORD_TYPE
#define TLS_GET_RECORD_TYPE 2
#endif
#endif

// OpenSSL internal BIO control codes (include/internal/bio.h & openssl/bio.h)
// forwarded to OpenSSL's own BIO_s_socket() so ktls_crypto_info_t stays owned
// by libssl without any struct layout assumptions in Ruvia.
constexpr int openssl_bio_ctrl_set_ktls = 72;
constexpr int openssl_bio_ctrl_get_ktls_send = 73;
constexpr int openssl_bio_ctrl_set_ktls_tx_send_ctrl_msg = 74;
constexpr int openssl_bio_ctrl_clear_ktls_tx_ctrl_msg = 75;
constexpr int openssl_bio_ctrl_get_ktls_recv = 76;
constexpr int openssl_bio_ctrl_set_ktls_tx_zerocopy_sendfile = 90;

constexpr std::size_t max_pending_tx_retain_capacity = std::size_t{32} * 1024;
constexpr std::size_t max_single_record_ciphertext_bytes = SSL3_RT_MAX_PLAIN_LENGTH + 2048;
constexpr std::size_t max_ktls_gather_iovecs = 16;
constexpr std::size_t max_ktls_single_sendmsg_bytes = std::size_t{16} * 1024 * 1024;

[[nodiscard]] bool is_would_block_errno(int err) noexcept {
    return err == EAGAIN || err == EWOULDBLOCK;
}

#if defined(__linux__)
[[nodiscard]] std::error_code classify_ktls_recv_errno(int err) noexcept {
    switch (err) {
        case EBADMSG:
            return {static_cast<int>(ERR_PACK(ERR_LIB_SSL, 0, SSL_R_DECRYPTION_FAILED_OR_BAD_RECORD_MAC)), asio::error::get_ssl_category()};
        case EMSGSIZE:
            return {static_cast<int>(ERR_PACK(ERR_LIB_SSL, 0, SSL_R_PACKET_LENGTH_TOO_LONG)), asio::error::get_ssl_category()};
        case EINVAL:
        case EPROTO:
            return {static_cast<int>(ERR_PACK(ERR_LIB_SSL, 0, SSL_R_WRONG_VERSION_NUMBER)), asio::error::get_ssl_category()};
        default:
            return {err, asio::error::get_system_category()};
    }
}

[[nodiscard]] const struct cmsghdr* next_control_message(const struct msghdr& msg, const struct cmsghdr* current) noexcept {
    if (msg.msg_control == nullptr) {
        return nullptr;
    }
    const auto* const base = static_cast<const unsigned char*>(msg.msg_control);
    const auto total = static_cast<std::size_t>(msg.msg_controllen);
    if (current == nullptr) {
        return total >= sizeof(struct cmsghdr) ? reinterpret_cast<const struct cmsghdr*>(base) : nullptr;
    }
    const auto* const cur_bytes = reinterpret_cast<const unsigned char*>(current);
    const auto offset = static_cast<std::size_t>(cur_bytes - base);
    const std::size_t step = CMSG_ALIGN(static_cast<std::size_t>(current->cmsg_len));
    if (step < sizeof(struct cmsghdr) || offset > total || step > total - offset || total - offset - step < sizeof(struct cmsghdr)) {
        return nullptr;
    }
    const auto* const next = reinterpret_cast<const struct cmsghdr*>(cur_bytes + step);
    const auto next_offset = offset + step;
    if (static_cast<std::size_t>(next->cmsg_len) < sizeof(struct cmsghdr) || static_cast<std::size_t>(next->cmsg_len) > total - next_offset) {
        return nullptr;
    }
    return next;
}

[[nodiscard]] ssize_t send_ktls_ctrl_record(int fd, unsigned char record_type, const void* data, std::size_t length) noexcept {
    struct msghdr msg{};
    union {
        struct cmsghdr hdr;
        char buf[CMSG_SPACE(sizeof(unsigned char))];
    } cmsgbuf{};
    struct iovec iov{
        .iov_base = const_cast<void*>(data),
        .iov_len = length,
    };
    msg.msg_control = cmsgbuf.buf;
    msg.msg_controllen = sizeof(cmsgbuf.buf);
    struct cmsghdr* const cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_TLS;
    cmsg->cmsg_type = TLS_SET_RECORD_TYPE;
    cmsg->cmsg_len = CMSG_LEN(sizeof(record_type));
    *reinterpret_cast<unsigned char*>(CMSG_DATA(cmsg)) = record_type;
    msg.msg_controllen = cmsg->cmsg_len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    ssize_t sent = 0;
    do {
        sent = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    return sent;
}
#endif

}  // namespace

BIO_METHOD* posix_tls_engine::bio_method() {
    static const openssl_ptr<BIO_METHOD, &BIO_meth_free> method = [] {
        openssl_ptr<BIO_METHOD, &BIO_meth_free> value(BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK | BIO_TYPE_DESCRIPTOR, "Ruvia POSIX TLS socket"));
        if (!value || BIO_meth_set_create(value.get(), &bio_create) != 1 || BIO_meth_set_destroy(value.get(), &bio_destroy) != 1 || BIO_meth_set_read_ex(value.get(), &bio_read_ex) != 1 || BIO_meth_set_write_ex(value.get(), &bio_write_ex) != 1 || BIO_meth_set_ctrl(value.get(), &bio_ctrl) != 1) {
            throw std::bad_alloc();
        }
        return value;
    }();
    return method.get();
}

int posix_tls_engine::bio_create(BIO* bio) noexcept {
    BIO_set_init(bio, 1);
    BIO_set_data(bio, nullptr);
    return 1;
}

int posix_tls_engine::bio_destroy(BIO* bio) noexcept {
    BIO_set_data(bio, nullptr);
    BIO_set_init(bio, 0);
    return 1;
}

posix_tls_engine::posix_tls_engine(asio::ip::tcp::socket& socket, SSL_CTX& context, adopted_prefix* prefix, connection_control_record* record, std::uint8_t* inline_writes, std::uint8_t max_inline_writes) :
    socket_(&socket),
    prefix_(prefix),
    record_(record),
    inline_writes_(inline_writes),
    max_inline_writes_(max_inline_writes) {
    reset_ssl(context);
}

posix_tls_engine::~posix_tls_engine() {
    clear_ctrl_rx();
    clear_pending_tx();
}

void posix_tls_engine::ensure_socket_non_blocking() noexcept {
    if (socket_ == nullptr || !socket_->is_open()) {
        return;
    }
    if (!socket_->non_blocking()) {
        std::error_code ignored;
#if defined(__linux__)
        struct non_blocking_command final {
            int enabled_{1};
            [[nodiscard]] int name() const noexcept {
                return FIONBIO;
            }
            [[nodiscard]] int* data() noexcept {
                return &enabled_;
            }
        } command;
        socket_->io_control(command, ignored);
#else
        socket_->non_blocking(true, ignored);
#endif
    }
}

void posix_tls_engine::sync_inner_fd() noexcept {
    ensure_socket_non_blocking();
    if (inner_socket_bio_ != nullptr) {
        const int fd = (socket_ != nullptr && socket_->is_open()) ? socket_->native_handle() : -1;
        (void)BIO_set_fd(inner_socket_bio_.get(), fd, BIO_NOCLOSE);
    }
}

void posix_tls_engine::replace_socket(asio::ip::tcp::socket& target) noexcept {
    socket_ = &target;
    reset_transport_state();
    sync_inner_fd();
}

void posix_tls_engine::reset_transport_state() noexcept {
    clear_pending_tx();
    clear_ctrl_rx();
    last_socket_errno_ = 0;
    ctrl_tx_record_type_ = 0;
    ctrl_tx_armed_ = false;
    ctrl_rx_incomplete_ = false;
    ctrl_rx_type_ = 0;
    ktls_tx_ = false;
    ktls_rx_ = false;
    write_in_flight_ = false;
    write_failed_ = false;
    shutdown_sent_ = false;
    cancelled_ = false;
}

void posix_tls_engine::reset_ssl(SSL_CTX& context) {
    ssl_.reset();
    inner_socket_bio_.reset();
    reset_transport_state();

    const int fd = (socket_ != nullptr && socket_->is_open()) ? socket_->native_handle() : -1;
    ::ERR_clear_error();
    openssl_bio_ptr inner(BIO_new_socket(fd, BIO_NOCLOSE));
    if (!inner) {
        ::ERR_clear_error();
        throw std::bad_alloc();
    }
    openssl_bio_ptr wrapper(BIO_new(bio_method()));
    if (!wrapper) {
        ::ERR_clear_error();
        throw std::bad_alloc();
    }
    openssl_ssl_ptr fresh(SSL_new(&context));
    if (!fresh) {
        const auto code = ::ERR_get_error();
        ::ERR_clear_error();
        if (code == 0 || ERR_GET_REASON(code) == ERR_R_MALLOC_FAILURE) {
            throw std::bad_alloc();
        }
        throw asio::system_error(std::error_code(static_cast<int>(code), asio::error::get_ssl_category()), "SSL_new");
    }

    ensure_socket_non_blocking();
    if (socket_ != nullptr && socket_->is_open()) {
        (void)BIO_set_fd(inner.get(), socket_->native_handle(), BIO_NOCLOSE);
    }
    inner_socket_bio_ = std::move(inner);
    BIO_set_data(wrapper.get(), this);
    BIO* const raw_bio = wrapper.release();
    SSL_set_bio(fresh.get(), raw_bio, raw_bio);
    // Free OpenSSL's internal read/write record buffers whenever idle so
    // established connections hold zero user-space TLS buffers at rest.
    SSL_set_mode(fresh.get(), SSL_MODE_RELEASE_BUFFERS);
    SSL_clear_mode(fresh.get(), SSL_MODE_ENABLE_PARTIAL_WRITE);
    ssl_ = std::move(fresh);
}

void posix_tls_engine::mark_cancelled() noexcept {
    cancelled_ = true;
    if (write_in_flight_ || !pending_tx_empty()) {
        write_failed_ = true;
    }
}

void posix_tls_engine::clear_pending_tx() noexcept {
    if (!pending_tx_.empty()) {
        OPENSSL_cleanse(pending_tx_.data(), pending_tx_.size());
        pending_tx_.clear();
    }
    pending_tx_offset_ = 0;
    if (pending_tx_.capacity() > max_pending_tx_retain_capacity) {
        std::vector<char>{}.swap(pending_tx_);
    }
}

void posix_tls_engine::clear_ctrl_rx() noexcept {
    if (!ctrl_rx_.empty()) {
        OPENSSL_cleanse(ctrl_rx_.data(), ctrl_rx_.size());
        std::vector<char>{}.swap(ctrl_rx_);
    }
    ctrl_rx_offset_ = 0;
    ctrl_rx_incomplete_ = false;
    ctrl_rx_type_ = 0;
}

void posix_tls_engine::note_socket_read(std::size_t bytes) noexcept {
    if (record_ != nullptr && bytes != 0) {
        record_->note_read(bytes);
    }
}

void posix_tls_engine::note_socket_write(std::size_t bytes, const std::error_code& error) noexcept {
    if (bytes != 0 && inline_writes_ != nullptr && *inline_writes_ != 0) {
        --(*inline_writes_);
    }
    if (record_ != nullptr) {
        record_->note_transport_write(bytes, error);
        if (error) {
            note_socket_error(error);
        }
    }
}

void posix_tls_engine::note_socket_error(const std::error_code& error) noexcept {
    if (record_ != nullptr && error && error != asio::error::operation_aborted && error != asio::error::bad_descriptor) {
        record_->note_error(error);
    }
}

void posix_tls_engine::note_wait_error(const std::error_code& error) noexcept {
    if (write_in_flight_) {
        write_failed_ = true;
    }
    note_socket_error(error);
}

bool posix_tls_engine::flush_pending_tx(std::error_code& ec) noexcept {
    ec.clear();
    if (pending_tx_empty()) {
        return true;
    }
    if (socket_ == nullptr || !socket_->is_open()) {
        ec = asio::error::bad_descriptor;
        write_failed_ = true;
        return false;
    }
    const int fd = socket_->native_handle();
    while (!pending_tx_empty()) {
        const char* const ptr = pending_tx_.data() + pending_tx_offset_;
        const std::size_t len = pending_tx_.size() - pending_tx_offset_;
        ssize_t sent = 0;
        do {
            sent = ::send(fd, ptr, len, MSG_NOSIGNAL);
        } while (sent < 0 && errno == EINTR);
        if (sent > 0) {
            const auto count = static_cast<std::size_t>(sent);
            pending_tx_offset_ += count;
            note_socket_write(count, {});
            continue;
        }
        const int err = sent == 0 ? EPIPE : errno;
        if (is_would_block_errno(err)) {
            return false;
        }
        last_socket_errno_ = err;
        ec = std::error_code(err, asio::error::get_system_category());
        write_failed_ = true;
        note_socket_write(0, ec);
        return false;
    }
    clear_pending_tx();
    return true;
}

int posix_tls_engine::bio_read_ex(BIO* bio, char* data, std::size_t data_len, std::size_t* read_bytes) noexcept {
    *read_bytes = 0;
    BIO_clear_retry_flags(bio);
    auto* const self = static_cast<posix_tls_engine*>(BIO_get_data(bio));
    if (self == nullptr || data == nullptr || data_len == 0) {
        return 0;
    }
    self->last_socket_errno_ = 0;

    if (!self->ctrl_rx_incomplete_ && self->ctrl_rx_offset_ < self->ctrl_rx_.size()) {
        const std::size_t available = self->ctrl_rx_.size() - self->ctrl_rx_offset_;
        const std::size_t count = (std::min)(data_len, available);
        std::memcpy(data, self->ctrl_rx_.data() + self->ctrl_rx_offset_, count);
        self->ctrl_rx_offset_ += count;
        if (self->ctrl_rx_offset_ >= self->ctrl_rx_.size()) {
            self->clear_ctrl_rx();
        }
        *read_bytes = count;
        return 1;
    }

    if (self->prefix_ != nullptr && !self->prefix_->empty()) {
        const auto unread = self->prefix_->span();
        const std::size_t count = (std::min)(data_len, unread.size());
        std::memcpy(data, unread.data(), count);
        self->prefix_->consume(count);
        *read_bytes = count;
        return 1;
    }

    if (self->socket_ == nullptr || !self->socket_->is_open() || self->inner_socket_bio_ == nullptr) {
        self->last_socket_errno_ = EBADF;
        return 0;
    }

    // Delegate to OpenSSL's BIO_s_socket (handles both raw socket reads and
    // ktls_read_record when OpenSSL's state machine reads post-handshake data).
    const int fd = self->socket_->native_handle();
    (void)BIO_set_fd(self->inner_socket_bio_.get(), fd, BIO_NOCLOSE);
    errno = 0;
    std::size_t inner_read = 0;
    const int ok = BIO_read_ex(self->inner_socket_bio_.get(), data, data_len, &inner_read);
    const int err = errno;
    if (ok == 1 && inner_read != 0) {
        // Under kTLS RX, BIO_s_socket prepends a synthetic 5-byte TLS header.
        const std::size_t wire_bytes = (self->ktls_rx_ && inner_read > SSL3_RT_HEADER_LENGTH) ? (inner_read - SSL3_RT_HEADER_LENGTH) : inner_read;
        self->note_socket_read(wire_bytes);
        *read_bytes = inner_read;
        return 1;
    }
    if (BIO_should_read(self->inner_socket_bio_.get())) {
        BIO_set_retry_read(bio);
        return 0;
    }
    self->last_socket_errno_ = err;
    if (err != 0) {
        self->note_socket_error(std::error_code(err, asio::error::get_system_category()));
    }
    return 0;
}

int posix_tls_engine::bio_write_ex(BIO* bio, const char* data, std::size_t data_len, std::size_t* written) noexcept {
    *written = 0;
    BIO_clear_retry_flags(bio);
    auto* const self = static_cast<posix_tls_engine*>(BIO_get_data(bio));
    if (self == nullptr) {
        return 0;
    }
    self->last_socket_errno_ = 0;
    if (self->socket_ == nullptr || !self->socket_->is_open()) {
        self->last_socket_errno_ = EBADF;
        self->write_failed_ = true;
        return 0;
    }
    const int fd = self->socket_->native_handle();

    if (!self->pending_tx_empty()) {
        std::error_code flush_ec;
        if (!self->flush_pending_tx(flush_ec)) {
            if (flush_ec) {
                return 0;
            }
            // Buffer a concurrent post-handshake reply (e.g. TLS 1.3 KeyUpdate)
            // behind the in-flight record tail so OpenSSL never enters wpend_tot.
            if (!self->ctrl_tx_armed_ && data_len <= max_single_record_ciphertext_bytes && self->pending_tx_size() <= max_single_record_ciphertext_bytes) {
                try {
                    if (self->pending_tx_offset_ != 0) {
                        self->pending_tx_.erase(self->pending_tx_.begin(), self->pending_tx_.begin() + static_cast<std::ptrdiff_t>(self->pending_tx_offset_));
                        self->pending_tx_offset_ = 0;
                    }
                    self->pending_tx_.insert(self->pending_tx_.end(), data, data + data_len);
                    *written = data_len;
                    return 1;
                } catch (...) {
                    BIO_set_retry_write(bio);
                    return 0;
                }
            }
            BIO_set_retry_write(bio);
            return 0;
        }
    }

#if defined(__linux__)
    if (self->ctrl_tx_armed_) {
        if (self->ssl_ != nullptr && !charge_ktls_outgoing_records(*self->ssl_, 1)) {
            self->write_failed_ = true;
            ERR_raise_data(ERR_LIB_SSL, ERR_R_OPERATION_FAIL, "TLS outgoing record limit reached");
            return 0;
        }
        const ssize_t sent = send_ktls_ctrl_record(fd, self->ctrl_tx_record_type_, data, data_len);
        if (sent >= 0) {
            self->ctrl_tx_armed_ = false;
            if (self->inner_socket_bio_ != nullptr) {
                (void)BIO_ctrl(self->inner_socket_bio_.get(), openssl_bio_ctrl_clear_ktls_tx_ctrl_msg, 0, nullptr);
            }
            self->note_socket_write(data_len, {});
            *written = data_len;
            return 1;
        }
        const int err = errno;
        if (is_would_block_errno(err)) {
            BIO_set_retry_write(bio);
            return 0;
        }
        self->last_socket_errno_ = err;
        self->write_failed_ = true;
        self->note_socket_write(0, std::error_code(err, asio::error::get_system_category()));
        return 0;
    }
#endif

    if (data_len == 0) {
        return 1;
    }

    ssize_t sent = 0;
    do {
        sent = ::send(fd, data, data_len, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);

    if (sent > 0) {
        const auto count = static_cast<std::size_t>(sent);
        self->note_socket_write(count, {});
        if (count == data_len) {
            *written = data_len;
            return 1;
        }
        // After handshake completion on user-space TLS, stage the single-record
        // remainder so OpenSSL releases its wbuf and wpend_tot stays zero.
        if (!self->ktls_tx_ && self->ssl_ != nullptr && SSL_is_init_finished(self->ssl_.get()) == 1 && (data_len - count) <= max_single_record_ciphertext_bytes) {
            try {
                self->pending_tx_.assign(data + count, data + data_len);
                self->pending_tx_offset_ = 0;
                *written = data_len;
                return 1;
            } catch (...) {
                // Fall back to OpenSSL's own partial retry with the prefix accepted.
            }
        }
        *written = count;
        return 1;
    }

    const int err = sent == 0 ? EPIPE : errno;
    if (is_would_block_errno(err)) {
        if (!self->ktls_tx_ && self->ssl_ != nullptr && SSL_is_init_finished(self->ssl_.get()) == 1 && data_len <= max_single_record_ciphertext_bytes) {
            try {
                self->pending_tx_.assign(data, data + data_len);
                self->pending_tx_offset_ = 0;
                *written = data_len;
                return 1;
            } catch (...) {
                // Fall through to retry_write.
            }
        }
        BIO_set_retry_write(bio);
        return 0;
    }
    self->last_socket_errno_ = err;
    self->write_failed_ = true;
    self->note_socket_write(0, std::error_code(err, asio::error::get_system_category()));
    return 0;
}

long posix_tls_engine::bio_ctrl(BIO* bio, int cmd, long num, void* ptr) noexcept {
    auto* const self = static_cast<posix_tls_engine*>(BIO_get_data(bio));
    if (self == nullptr) {
        return 0;
    }
    switch (cmd) {
        case BIO_CTRL_FLUSH: {
            if (!self->pending_tx_empty()) {
                std::error_code ec;
                if (!self->flush_pending_tx(ec)) {
                    if (!ec) {
                        BIO_set_retry_write(bio);
                    }
                    return -1;
                }
            }
            return 1;
        }
        case BIO_CTRL_DUP:
            return 1;
        case BIO_CTRL_PENDING: {
            const std::size_t ctrl_bytes = (!self->ctrl_rx_incomplete_ && self->ctrl_rx_offset_ < self->ctrl_rx_.size()) ? (self->ctrl_rx_.size() - self->ctrl_rx_offset_) : 0;
            const std::size_t prefix_bytes = self->prefix_ != nullptr ? self->prefix_->size() : 0;
            return static_cast<long>(ctrl_bytes + prefix_bytes);
        }
        case BIO_CTRL_WPENDING:
            return static_cast<long>(self->pending_tx_size());
        case BIO_CTRL_EOF: {
            if (self->ctrl_rx_offset_ < self->ctrl_rx_.size()) {
                return 0;
            }
            if (self->prefix_ != nullptr && !self->prefix_->empty()) {
                return 0;
            }
            return self->inner_socket_bio_ != nullptr ? BIO_ctrl(self->inner_socket_bio_.get(), BIO_CTRL_EOF, 0, nullptr) : 1;
        }
        case BIO_C_GET_FD: {
            if (self->socket_ == nullptr || !self->socket_->is_open()) {
                return -1;
            }
            const int fd = self->socket_->native_handle();
            if (ptr != nullptr) {
                *static_cast<int*>(ptr) = fd;
            }
            return fd;
        }
        case openssl_bio_ctrl_set_ktls: {
            if (self->inner_socket_bio_ == nullptr || self->socket_ == nullptr || !self->socket_->is_open()) {
                return 0;
            }
            // If an adopted connection still carries unconsumed pre-read ciphertext
            // in user memory after handshake completion, keep RX in user space so
            // kernel record sequence numbers cannot desynchronize.
            if (num == 0 && self->prefix_ != nullptr && !self->prefix_->empty()) {
                return 0;
            }
            if (num != 0 && !self->pending_tx_empty()) {
                std::error_code ec;
                if (!self->flush_pending_tx(ec)) {
                    return 0;
                }
            }
            (void)BIO_set_fd(self->inner_socket_bio_.get(), self->socket_->native_handle(), BIO_NOCLOSE);
            const long applied = BIO_ctrl(self->inner_socket_bio_.get(), cmd, num, ptr);
            if (applied > 0) {
                if (num != 0) {
                    self->ktls_tx_ = true;
                } else {
                    self->ktls_rx_ = true;
                }
            }
            return applied;
        }
        case openssl_bio_ctrl_get_ktls_send:
            return self->ktls_tx_ ? 1 : 0;
        case openssl_bio_ctrl_get_ktls_recv:
            return self->ktls_rx_ ? 1 : 0;
        case openssl_bio_ctrl_set_ktls_tx_send_ctrl_msg:
            self->ctrl_tx_armed_ = true;
            self->ctrl_tx_record_type_ = static_cast<unsigned char>(num);
            if (self->inner_socket_bio_ != nullptr) {
                (void)BIO_ctrl(self->inner_socket_bio_.get(), cmd, num, ptr);
            }
            return 0;
        case openssl_bio_ctrl_clear_ktls_tx_ctrl_msg:
            self->ctrl_tx_armed_ = false;
            if (self->inner_socket_bio_ != nullptr) {
                (void)BIO_ctrl(self->inner_socket_bio_.get(), cmd, num, ptr);
            }
            return 0;
        case openssl_bio_ctrl_set_ktls_tx_zerocopy_sendfile:
            if (self->inner_socket_bio_ == nullptr || self->socket_ == nullptr || !self->socket_->is_open()) {
                return 0;
            }
            (void)BIO_set_fd(self->inner_socket_bio_.get(), self->socket_->native_handle(), BIO_NOCLOSE);
            return BIO_ctrl(self->inner_socket_bio_.get(), cmd, num, ptr);
        default:
            return 0;
    }
}

posix_tls_step posix_tls_engine::map_ssl_outcome(int ret, std::error_code& ec) noexcept {
    const int ssl_err = ::SSL_get_error(ssl_.get(), ret);
    const unsigned long err_code = ::ERR_get_error();
    ::ERR_clear_error();

    switch (ssl_err) {
        case SSL_ERROR_NONE:
            ec.clear();
            return posix_tls_step::completed;
        case SSL_ERROR_WANT_READ:
            ec.clear();
            return posix_tls_step::want_read;
        case SSL_ERROR_WANT_WRITE:
            ec.clear();
            return posix_tls_step::want_write;
        case SSL_ERROR_ZERO_RETURN:
            ec = asio::error::eof;
            return posix_tls_step::failed;
        case SSL_ERROR_SSL: {
            if (ERR_GET_LIB(err_code) == ERR_LIB_SSL && ERR_GET_REASON(err_code) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
                ec = asio::ssl::error::stream_truncated;
            } else {
                ec = std::error_code(static_cast<int>(err_code), asio::error::get_ssl_category());
            }
            note_socket_error(ec);
            return posix_tls_step::failed;
        }
        case SSL_ERROR_SYSCALL: {
            if (err_code != 0) {
                ec = ERR_SYSTEM_ERROR(err_code) ? std::error_code(ERR_GET_REASON(err_code), asio::error::get_system_category()) : std::error_code(static_cast<int>(err_code), asio::error::get_ssl_category());
            } else if (last_socket_errno_ != 0) {
                ec = std::error_code(last_socket_errno_, asio::error::get_system_category());
            } else {
                ec = (SSL_get_shutdown(ssl_.get()) & SSL_RECEIVED_SHUTDOWN) != 0 ? std::error_code(asio::error::eof) : std::error_code(asio::ssl::error::stream_truncated);
            }
            note_socket_error(ec);
            return posix_tls_step::failed;
        }
        default:
            ec = asio::ssl::error::unexpected_result;
            note_socket_error(ec);
            return posix_tls_step::failed;
    }
}

std::size_t posix_tls_engine::pending_decrypted_bytes() const noexcept {
    if (ssl_ == nullptr) {
        return 0;
    }
    const int pending = SSL_pending(ssl_.get());
    return pending > 0 ? static_cast<std::size_t>(pending) : 0;
}

std::size_t posix_tls_engine::read_pending_decrypted(std::span<char> buffer) noexcept {
    if (buffer.empty() || ssl_ == nullptr || pending_decrypted_bytes() == 0) {
        return 0;
    }
    ::ERR_clear_error();
    std::size_t bytes_read = 0;
    if (SSL_read_ex(ssl_.get(), buffer.data(), buffer.size(), &bytes_read) != 1) {
        ::ERR_clear_error();
        return 0;
    }
    return bytes_read;
}

posix_tls_idle_status posix_tls_engine::probe_idle() const noexcept {
    if (socket_ == nullptr || !socket_->is_open() || ssl_ == nullptr) {
        return posix_tls_idle_status::closed;
    }
    if (SSL_has_pending(ssl_.get()) != 0 || ctrl_rx_offset_ < ctrl_rx_.size() || (prefix_ != nullptr && !prefix_->empty())) {
        return posix_tls_idle_status::pending_input;
    }
    const int fd = socket_->native_handle();
#if defined(__linux__)
    if (ktls_rx_) {
        char byte{};
        struct iovec iov{
            .iov_base = &byte,
            .iov_len = 1,
        };
        union {
            struct cmsghdr hdr;
            char buf[CMSG_SPACE(sizeof(unsigned char))];
        } cmsgbuf{};
        struct msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cmsgbuf.buf;
        msg.msg_controllen = sizeof(cmsgbuf.buf);
        ssize_t ret = 0;
        do {
            ret = ::recvmsg(fd, &msg, MSG_PEEK | MSG_DONTWAIT);
        } while (ret < 0 && errno == EINTR);
        if (ret < 0) {
            return is_would_block_errno(errno) ? posix_tls_idle_status::reusable : posix_tls_idle_status::closed;
        }
        return (ret > 0 || msg.msg_controllen > 0) ? posix_tls_idle_status::pending_input : posix_tls_idle_status::closed;
    }
#endif
    char byte{};
    ssize_t ret = 0;
    do {
        ret = ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    } while (ret < 0 && errno == EINTR);
    if (ret < 0) {
        return is_would_block_errno(errno) ? posix_tls_idle_status::reusable : posix_tls_idle_status::closed;
    }
    return ret > 0 ? posix_tls_idle_status::pending_input : posix_tls_idle_status::closed;
}

posix_tls_step posix_tls_engine::try_handshake(asio::ssl::stream_base::handshake_type type, std::error_code& ec) noexcept {
    ec.clear();
    if (cancelled_) {
        ec = asio::error::operation_aborted;
        return posix_tls_step::failed;
    }
    sync_inner_fd();
    if (!pending_tx_empty()) {
        if (!flush_pending_tx(ec)) {
            return ec ? posix_tls_step::failed : posix_tls_step::want_write;
        }
    }
    ::ERR_clear_error();
    const int ret = type == asio::ssl::stream_base::server ? ::SSL_accept(ssl_.get()) : ::SSL_connect(ssl_.get());
    if (ret == 1) {
        if (!pending_tx_empty() && !flush_pending_tx(ec)) {
            return ec ? posix_tls_step::failed : posix_tls_step::want_write;
        }
        return posix_tls_step::completed;
    }
    return map_ssl_outcome(ret, ec);
}

#if defined(__linux__)
posix_tls_step posix_tls_engine::try_ktls_read_direct(std::span<char> buffer, std::size_t& transferred, std::error_code& ec) {
    transferred = 0;
    ec.clear();
    if (socket_ == nullptr || !socket_->is_open()) {
        ec = asio::error::bad_descriptor;
        return posix_tls_step::failed;
    }
    const int fd = socket_->native_handle();

    if (ctrl_rx_incomplete_) {
        std::array<char, 4096> scratch{};
        for (;;) {
            struct iovec iov{
                .iov_base = scratch.data(),
                .iov_len = scratch.size(),
            };
            union {
                struct cmsghdr hdr;
                char buf[CMSG_SPACE(sizeof(unsigned char))];
            } cmsgbuf{};
            struct msghdr msg{};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = cmsgbuf.buf;
            msg.msg_controllen = sizeof(cmsgbuf.buf);
            ssize_t ret = 0;
            do {
                ret = ::recvmsg(fd, &msg, 0);
            } while (ret < 0 && errno == EINTR);
            if (ret < 0) {
                const int err = errno;
                if (is_would_block_errno(err)) {
                    return posix_tls_step::want_read;
                }
                clear_ctrl_rx();
                ec = classify_ktls_recv_errno(err);
                note_socket_error(ec);
                return posix_tls_step::failed;
            }
            if (ret == 0) {
                clear_ctrl_rx();
                ec = asio::ssl::error::stream_truncated;
                note_socket_error(ec);
                return posix_tls_step::failed;
            }
            const auto chunk = static_cast<std::size_t>(ret);
            note_socket_read(chunk);
            if (ctrl_rx_.size() - SSL3_RT_HEADER_LENGTH + chunk > SSL3_RT_MAX_PLAIN_LENGTH) {
                OPENSSL_cleanse(scratch.data(), chunk);
                clear_ctrl_rx();
                ec = {static_cast<int>(ERR_PACK(ERR_LIB_SSL, 0, SSL_R_PACKET_LENGTH_TOO_LONG)), asio::error::get_ssl_category()};
                note_socket_error(ec);
                return posix_tls_step::failed;
            }
            ctrl_rx_.insert(ctrl_rx_.end(), scratch.data(), scratch.data() + chunk);
            OPENSSL_cleanse(scratch.data(), chunk);
            if ((msg.msg_flags & MSG_EOR) != 0) {
                const std::size_t payload_len = ctrl_rx_.size() - SSL3_RT_HEADER_LENGTH;
                ctrl_rx_[0] = static_cast<char>(ctrl_rx_type_);
                ctrl_rx_[1] = static_cast<char>(TLS1_2_VERSION_MAJOR);
                ctrl_rx_[2] = static_cast<char>(TLS1_2_VERSION_MINOR);
                ctrl_rx_[3] = static_cast<char>((payload_len >> 8) & 0xffU);
                ctrl_rx_[4] = static_cast<char>(payload_len & 0xffU);
                ctrl_rx_offset_ = 0;
                ctrl_rx_incomplete_ = false;
                break;
            }
        }
        return posix_tls_step::progressed;
    }

    struct iovec iov{
        .iov_base = buffer.data(),
        .iov_len = buffer.size(),
    };
    union {
        struct cmsghdr hdr;
        char buf[CMSG_SPACE(sizeof(unsigned char))];
    } cmsgbuf{};
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsgbuf.buf;
    msg.msg_controllen = sizeof(cmsgbuf.buf);

    ssize_t ret = 0;
    do {
        ret = ::recvmsg(fd, &msg, 0);
    } while (ret < 0 && errno == EINTR);

    if (ret < 0) {
        const int err = errno;
        if (is_would_block_errno(err)) {
            return posix_tls_step::want_read;
        }
        ec = classify_ktls_recv_errno(err);
        note_socket_error(ec);
        return posix_tls_step::failed;
    }

    if ((msg.msg_flags & MSG_CTRUNC) != 0) {
        ec = {static_cast<int>(ERR_PACK(ERR_LIB_SSL, 0, SSL_R_PACKET_LENGTH_TOO_LONG)), asio::error::get_ssl_category()};
        note_socket_error(ec);
        return posix_tls_step::failed;
    }

    unsigned char record_type = SSL3_RT_APPLICATION_DATA;
    bool has_record_type = false;
    for (const struct cmsghdr* cmsg = next_control_message(msg, nullptr); cmsg != nullptr; cmsg = next_control_message(msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_TLS && cmsg->cmsg_type == TLS_GET_RECORD_TYPE && static_cast<std::size_t>(cmsg->cmsg_len) >= CMSG_LEN(sizeof(unsigned char))) {
            record_type = *reinterpret_cast<const unsigned char*>(CMSG_DATA(const_cast<struct cmsghdr*>(cmsg)));
            has_record_type = true;
            break;
        }
    }

    if (ret == 0 && !has_record_type) {
        ec = (SSL_get_shutdown(ssl_.get()) & SSL_RECEIVED_SHUTDOWN) != 0 ? std::error_code(asio::error::eof) : std::error_code(asio::ssl::error::stream_truncated);
        note_socket_error(ec);
        return posix_tls_step::failed;
    }

    const auto count = static_cast<std::size_t>(ret);
    note_socket_read(count);

    if (record_type == SSL3_RT_APPLICATION_DATA) {
        if (count == 0) {
            // Ignore a zero-length TLS 1.2/1.3 application record and try again.
            return posix_tls_step::progressed;
        }
        transferred = count;
        return posix_tls_step::completed;
    }

    // Non-application TLS control record (Alert or post-handshake Handshake):
    // wrap with a 5-byte synthetic record header and replay into OpenSSL's
    // state machine, cleansing the caller's buffer first.
    if (count > SSL3_RT_MAX_PLAIN_LENGTH) {
        OPENSSL_cleanse(buffer.data(), count);
        ec = {static_cast<int>(ERR_PACK(ERR_LIB_SSL, 0, SSL_R_PACKET_LENGTH_TOO_LONG)), asio::error::get_ssl_category()};
        note_socket_error(ec);
        return posix_tls_step::failed;
    }
    ctrl_rx_.resize(SSL3_RT_HEADER_LENGTH + count);
    if (count != 0) {
        std::memcpy(ctrl_rx_.data() + SSL3_RT_HEADER_LENGTH, buffer.data(), count);
        OPENSSL_cleanse(buffer.data(), count);
    }
    ctrl_rx_type_ = record_type;
    if ((msg.msg_flags & MSG_EOR) == 0) {
        ctrl_rx_incomplete_ = true;
        return try_ktls_read_direct(buffer, transferred, ec);
    }
    ctrl_rx_[0] = static_cast<char>(record_type);
    ctrl_rx_[1] = static_cast<char>(TLS1_2_VERSION_MAJOR);
    ctrl_rx_[2] = static_cast<char>(TLS1_2_VERSION_MINOR);
    ctrl_rx_[3] = static_cast<char>((count >> 8) & 0xffU);
    ctrl_rx_[4] = static_cast<char>(count & 0xffU);
    ctrl_rx_offset_ = 0;
    ctrl_rx_incomplete_ = false;
    return posix_tls_step::progressed;
}
#endif

posix_tls_step posix_tls_engine::try_read_some(std::span<char> buffer, std::size_t& transferred, std::error_code& ec) {
    transferred = 0;
    ec.clear();
    if (cancelled_) {
        ec = asio::error::operation_aborted;
        return posix_tls_step::failed;
    }
    if (buffer.empty()) {
        return posix_tls_step::completed;
    }
    if ((SSL_get_shutdown(ssl_.get()) & SSL_RECEIVED_SHUTDOWN) != 0 && SSL_pending(ssl_.get()) == 0) {
        ec = asio::error::eof;
        return posix_tls_step::failed;
    }

#if defined(__linux__)
    while (ktls_rx_ && (ctrl_rx_incomplete_ || (ctrl_rx_offset_ >= ctrl_rx_.size() && (prefix_ == nullptr || prefix_->empty()) && SSL_has_pending(ssl_.get()) == 0 && SSL_in_init(ssl_.get()) == 0))) {
        const auto direct = try_ktls_read_direct(buffer, transferred, ec);
        if (direct == posix_tls_step::completed || direct == posix_tls_step::want_read || direct == posix_tls_step::failed) {
            return direct;
        }
        // direct == progressed: either an empty app-data record was skipped or
        // a control record was staged in ctrl_rx_ for SSL_read_ex below.
        if (ctrl_rx_offset_ < ctrl_rx_.size()) {
            break;
        }
    }
#endif

    ::ERR_clear_error();
    std::size_t bytes_read = 0;
    const int ret = ::SSL_read_ex(ssl_.get(), buffer.data(), buffer.size(), &bytes_read);
    if (ret == 1) {
        transferred = bytes_read;
        return posix_tls_step::completed;
    }
    return map_ssl_outcome(ret, ec);
}

#if defined(__linux__)
posix_tls_step posix_tls_engine::try_ktls_write_gather(std::span<const asio::const_buffer> buffers, std::size_t skip, std::size_t& transferred, std::error_code& ec) noexcept {
    transferred = 0;
    ec.clear();
    if (socket_ == nullptr || !socket_->is_open()) {
        ec = asio::error::bad_descriptor;
        write_failed_ = true;
        return posix_tls_step::failed;
    }

    std::array<struct iovec, max_ktls_gather_iovecs> iov{};
    std::size_t iov_count = 0;
    std::size_t candidate_bytes = 0;
    std::size_t remaining_skip = skip;
    for (const auto& piece : buffers) {
        if (piece.size() <= remaining_skip) {
            remaining_skip -= piece.size();
            continue;
        }
        const auto* const base = static_cast<const char*>(piece.data()) + remaining_skip;
        const std::size_t avail = piece.size() - remaining_skip;
        remaining_skip = 0;
        if (avail == 0) {
            continue;
        }
        const std::size_t room = max_ktls_single_sendmsg_bytes - candidate_bytes;
        const std::size_t take = (std::min)(avail, room);
        iov[iov_count++] = iovec{
            .iov_base = const_cast<char*>(base),
            .iov_len = take,
        };
        candidate_bytes += take;
        if (iov_count == iov.size() || candidate_bytes == max_ktls_single_sendmsg_bytes) {
            break;
        }
    }

    if (candidate_bytes == 0) {
        return posix_tls_step::completed;
    }

    const std::size_t allowed = remaining_ktls_write_bytes(*ssl_, candidate_bytes);
    if (allowed == 0) {
        write_failed_ = true;
        ec = make_tls_record_limit_error();
        note_socket_error(ec);
        return posix_tls_step::failed;
    }
    if (allowed < candidate_bytes) {
        std::size_t budget = allowed;
        std::size_t trimmed_count = 0;
        for (; trimmed_count < iov_count && budget != 0; ++trimmed_count) {
            if (iov[trimmed_count].iov_len > budget) {
                iov[trimmed_count].iov_len = budget;
                ++trimmed_count;
                break;
            }
            budget -= iov[trimmed_count].iov_len;
        }
        iov_count = trimmed_count;
    }

    struct msghdr msg{};
    msg.msg_iov = iov.data();
    msg.msg_iovlen = static_cast<decltype(msg.msg_iovlen)>(iov_count);

    const int fd = socket_->native_handle();
    ssize_t sent = 0;
    do {
        sent = ::sendmsg(fd, &msg, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);

    if (sent > 0) {
        const auto count = static_cast<std::size_t>(sent);
        note_socket_write(count, {});
        const std::size_t records = (count + SSL3_RT_MAX_PLAIN_LENGTH - 1) / SSL3_RT_MAX_PLAIN_LENGTH;
        if (!charge_ktls_outgoing_records(*ssl_, records)) {
            write_failed_ = true;
            ec = make_tls_record_limit_error();
            note_socket_error(ec);
            return posix_tls_step::failed;
        }
        transferred = count;
        return posix_tls_step::progressed;
    }

    const int err = sent == 0 ? EPIPE : errno;
    if (is_would_block_errno(err)) {
        return posix_tls_step::want_write;
    }
    last_socket_errno_ = err;
    write_failed_ = true;
    ec = std::error_code(err, asio::error::get_system_category());
    note_socket_write(0, ec);
    return posix_tls_step::failed;
}
#endif

posix_tls_step posix_tls_engine::try_write_some(asio::const_buffer buffer, std::size_t& transferred, std::error_code& ec) {
    const std::array<asio::const_buffer, 1> single{buffer};
    return try_write_buffers(single, 0, transferred, ec);
}

posix_tls_step posix_tls_engine::try_write_buffers(std::span<const asio::const_buffer> buffers, std::size_t skip, std::size_t& transferred, std::error_code& ec) {
    transferred = 0;
    ec.clear();
    if (cancelled_) {
        write_failed_ = true;
        ec = asio::error::operation_aborted;
        return posix_tls_step::failed;
    }

    if (!pending_tx_empty()) {
        if (!flush_pending_tx(ec)) {
            return ec ? posix_tls_step::failed : posix_tls_step::want_write;
        }
    }

#if defined(__linux__)
    if (ktls_tx_ && !ctrl_tx_armed_ && SSL_in_init(ssl_.get()) == 0) {
        return try_ktls_write_gather(buffers, skip, transferred, ec);
    }
#endif

    asio::const_buffer first_piece{};
    std::size_t remaining_skip = skip;
    for (const auto& piece : buffers) {
        if (piece.size() <= remaining_skip) {
            remaining_skip -= piece.size();
            continue;
        }
        first_piece = piece + remaining_skip;
        break;
    }
    if (first_piece.size() == 0) {
        return posix_tls_step::completed;
    }

    const std::size_t chunk_size = (std::min)(first_piece.size(), static_cast<std::size_t>(SSL3_RT_MAX_PLAIN_LENGTH));
    ::ERR_clear_error();
    std::size_t ssl_written = 0;
    const int ret = ::SSL_write_ex(ssl_.get(), first_piece.data(), chunk_size, &ssl_written);
    if (ret == 1) {
        transferred = ssl_written;
        if (!pending_tx_empty() && !flush_pending_tx(ec)) {
            return ec ? posix_tls_step::failed : posix_tls_step::want_write;
        }
        return posix_tls_step::progressed;
    }
    const auto step = map_ssl_outcome(ret, ec);
    if (step == posix_tls_step::failed) {
        write_failed_ = true;
    }
    return step;
}

posix_tls_step posix_tls_engine::try_shutdown_send(std::error_code& ec) noexcept {
    ec.clear();
    if (cancelled_) {
        write_failed_ = true;
        ec = asio::error::operation_aborted;
        return posix_tls_step::failed;
    }
    if (!pending_tx_empty()) {
        if (!flush_pending_tx(ec)) {
            return ec ? posix_tls_step::failed : posix_tls_step::want_write;
        }
    }
    if (shutdown_sent_) {
        return posix_tls_step::completed;
    }
    if (ssl_ == nullptr || SSL_is_init_finished(ssl_.get()) != 1) {
        ec = std::make_error_code(std::errc::io_error);
        return posix_tls_step::failed;
    }

    ::ERR_clear_error();
    const int ret = ::SSL_shutdown(ssl_.get());
    if (ret < 0) {
        const auto step = map_ssl_outcome(ret, ec);
        if (step != posix_tls_step::want_read || (SSL_get_shutdown(ssl_.get()) & SSL_SENT_SHUTDOWN) == 0) {
            if (step == posix_tls_step::failed) {
                write_failed_ = true;
            }
            return step;
        }
        ::ERR_clear_error();
    }
    // The BIO may still hold the alert. Resume only its flush: a second
    // SSL_shutdown would read peer data that belongs to the receive lane.
    shutdown_sent_ = true;
    if (!pending_tx_empty() && !flush_pending_tx(ec)) {
        return ec ? posix_tls_step::failed : posix_tls_step::want_write;
    }
    return posix_tls_step::completed;
}

void posix_tls_engine::best_effort_shutdown_send(std::error_code& ec) noexcept {
    ec.clear();
    if (!records_whole() || shutdown_sent_ || socket_ == nullptr || !socket_->is_open() || ssl_ == nullptr || SSL_is_init_finished(ssl_.get()) != 1 || (SSL_get_shutdown(ssl_.get()) & SSL_SENT_SHUTDOWN) != 0) {
        return;
    }
    ::ERR_clear_error();
    const int ret = ::SSL_shutdown(ssl_.get());
    if (ret >= 0 || (::SSL_get_error(ssl_.get(), ret) == SSL_ERROR_WANT_READ && (SSL_get_shutdown(ssl_.get()) & SSL_SENT_SHUTDOWN) != 0)) {
        if (pending_tx_empty() || flush_pending_tx(ec)) {
            shutdown_sent_ = true;
        }
    }
    ::ERR_clear_error();
}

}  // namespace ruvia::detail

#endif  // !defined(_WIN32)
