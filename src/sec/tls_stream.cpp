#include "forge/tls.hpp"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

#include <arpa/inet.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

namespace forge {
namespace {

// Convert OpenSSL errors into a readable message.
std::string openssl_error_message() {
    std::string message;
    unsigned long error = 0;

    while ((error = ERR_get_error()) != 0) {
        char buffer[256];
        ERR_error_string_n(error, buffer, sizeof(buffer));

        if (!message.empty()) {
            message += "; ";
        }

        message += buffer;
    }

    return message;
}


// Create a useful exception for an OpenSSL operation.
[[noreturn]] void throw_ssl_error(
    const char* operation,
    SSL* ssl,
    int result,
    int saved_errno = 0
) {
    const int error = SSL_get_error(ssl, result);

    std::string message = operation;

    switch (error) {
        case SSL_ERROR_ZERO_RETURN:
            message += ": TLS connection was closed cleanly";
            break;

        case SSL_ERROR_WANT_READ:
            message += ": operation needs more data";
            break;

        case SSL_ERROR_WANT_WRITE:
            message += ": operation needs the socket to be writable";
            break;

        case SSL_ERROR_SYSCALL:
            message += ": underlying socket operation failed";

            if (saved_errno != 0) {
                message += ": ";
                message += std::strerror(saved_errno);
            }
            break;

        case SSL_ERROR_SSL:
            message += ": TLS protocol or certificate error";
            break;

        default:
            message += ": unexpected TLS error";
            break;
    }

    const std::string details = openssl_error_message();

    if (!details.empty()) {
        message += " (";
        message += details;
        message += ")";
    }

    throw std::runtime_error(message);
}


// Determine whether a hostname is an IP address.
bool is_ip_address(const std::string& hostname) {
    in_addr ipv4{};
    in6_addr ipv6{};

    return inet_pton(AF_INET, hostname.c_str(), &ipv4) == 1 ||
           inet_pton(AF_INET6, hostname.c_str(), &ipv6) == 1;
}

} // namespace


// ------------------------------------------------------------
// TlsStream
// ------------------------------------------------------------

void TlsStream::SslDeleter::operator()(SSL* ssl) const noexcept {
    if (ssl != nullptr) {
        SSL_free(ssl);
    }
}


TlsStream::TlsStream(
    SSL_CTX* context,
    Socket socket,
    bool server_side,
    const std::string& hostname
)
    : socket_(std::move(socket)),
      server_side_(server_side) {

    if (context == nullptr) {
        throw std::invalid_argument("TLS context cannot be null");
    }

    if (!socket_.valid()) {
        throw std::invalid_argument("TLS socket is invalid");
    }

    if (!server_side_) {
        if (hostname.empty()) {
            throw std::invalid_argument(
                "Client TLS requires a hostname for verification"
            );
        }

        if ((SSL_CTX_get_verify_mode(context) & SSL_VERIFY_PEER) == 0) {
            throw std::invalid_argument(
                "Client TLS context must verify peer certificates"
            );
        }
    }

    ERR_clear_error();

    SSL* raw = SSL_new(context);

    if (raw == nullptr) {
        throw std::runtime_error(
            "SSL_new failed: " + openssl_error_message()
        );
    }

    ssl_.reset(raw);

    if (SSL_set_fd(ssl_.get(), socket_.fd()) != 1) {
        throw std::runtime_error(
            "SSL_set_fd failed: " + openssl_error_message()
        );
    }

    SSL_set_mode(
    ssl_.get(),
    SSL_MODE_ENABLE_PARTIAL_WRITE |
    SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER
);

    if (!server_side_) {
        X509_VERIFY_PARAM* parameters =
            SSL_get0_param(ssl_.get());

        if (is_ip_address(hostname)) {
            if (X509_VERIFY_PARAM_set1_ip_asc(
                    parameters,
                    hostname.c_str()
                ) != 1) {
                throw std::runtime_error(
                    "Unable to configure IP address verification: " +
                    openssl_error_message()
                );
            }
        } else {
            if (SSL_set1_host(
                    ssl_.get(),
                    hostname.c_str()
                ) != 1) {
                throw std::runtime_error(
                    "Unable to configure hostname verification: " +
                    openssl_error_message()
                );
            }

            // SNI allows the server to select the correct certificate.
            if (SSL_set_tlsext_host_name(
                    ssl_.get(),
                    hostname.c_str()
                ) != 1) {
                throw std::runtime_error(
                    "Unable to configure TLS SNI: " +
                    openssl_error_message()
                );
            }
        }
    }
}


TlsStream::~TlsStream() = default;


// Move constructor.
TlsStream::TlsStream(TlsStream&& other) noexcept
    : socket_(std::move(other.socket_)),
      ssl_(std::move(other.ssl_)),
      server_side_(other.server_side_),
      handshaken_(other.handshaken_) {

    other.server_side_ = false;
    other.handshaken_ = false;
}


// Move assignment.
TlsStream& TlsStream::operator=(TlsStream&& other) noexcept {
    if (this != &other) {
        // Release SSL before replacing its underlying socket.
        ssl_.reset();

        socket_ = std::move(other.socket_);
        ssl_ = std::move(other.ssl_);

        server_side_ = other.server_side_;
        handshaken_ = other.handshaken_;

        other.server_side_ = false;
        other.handshaken_ = false;
    }

    return *this;
}


// ------------------------------------------------------------
// TLS handshake
// ------------------------------------------------------------

void TlsStream::handshake() {
    if (!ssl_) {
        throw std::logic_error("TLS stream has no SSL object");
    }

    if (handshaken_) {
        throw std::logic_error("TLS handshake already completed");
    }

    while (true) {
        ERR_clear_error();
        errno = 0;

        const int result = server_side_
            ? SSL_accept(ssl_.get())
            : SSL_connect(ssl_.get());

        const int saved_errno = errno;

        if (result == 1) {
            handshaken_ = true;
            return;
        }

        const int error = SSL_get_error(ssl_.get(), result);

        if (error == SSL_ERROR_WANT_READ ||
            error == SSL_ERROR_WANT_WRITE) {
            continue;
        }

        throw_ssl_error(
            server_side_ ? "SSL_accept failed" : "SSL_connect failed",
            ssl_.get(),
            result,
            saved_errno
        );
    }
}

TlsIoResult TlsStream::handshake_step() {
    if (!ssl_) {
        throw std::logic_error("TLS stream has no SSL object");
    }

    if (handshaken_) {
        return {TlsIoStatus::complete, 0};
    }

    ERR_clear_error();
    errno = 0;

    const int result = server_side_
        ? SSL_accept(ssl_.get())
        : SSL_connect(ssl_.get());

    const int saved_errno = errno;

    if (result == 1) {
        handshaken_ = true;
        return {TlsIoStatus::complete, 0};
    }

    const int error = SSL_get_error(ssl_.get(), result);

    if (error == SSL_ERROR_WANT_READ) {
        return {TlsIoStatus::want_read, 0};
    }

    if (error == SSL_ERROR_WANT_WRITE) {
        return {TlsIoStatus::want_write, 0};
    }

    throw_ssl_error(
        server_side_ ? "SSL_accept failed" : "SSL_connect failed",
        ssl_.get(),
        result,
        saved_errno
    );
}

// ------------------------------------------------------------
// Reading decrypted application data
// ------------------------------------------------------------

std::size_t TlsStream::read_some(std::span<char> buffer) {
    if (!handshaken_) {
        throw std::logic_error(
            "Cannot read before TLS handshake"
        );
    }

    if (buffer.empty()) {
        return 0;
    }

    while (true) {
        std::size_t bytes_read = 0;

        ERR_clear_error();
        errno = 0;

        const int result = SSL_read_ex(
            ssl_.get(),
            buffer.data(),
            buffer.size(),
            &bytes_read
        );

        const int saved_errno = errno;

        if (result == 1) {
            return bytes_read;
        }

        const int error = SSL_get_error(ssl_.get(), result);

        if (error == SSL_ERROR_ZERO_RETURN) {
            return 0;
        }

        if (error == SSL_ERROR_WANT_READ ||
            error == SSL_ERROR_WANT_WRITE) {
            continue;
        }

        throw_ssl_error(
            "SSL_read_ex failed",
            ssl_.get(),
            result,
            saved_errno
        );
    }
}

TlsIoResult TlsStream::read_step(std::span<char> buffer) {
    if (!handshaken_) {
        throw std::logic_error(
            "Cannot read before TLS handshake"
        );
    }

    if (buffer.empty()) {
        return {TlsIoStatus::complete, 0};
    }

    std::size_t bytes_read = 0;

    ERR_clear_error();
    errno = 0;

    const int result = SSL_read_ex(
        ssl_.get(),
        buffer.data(),
        buffer.size(),
        &bytes_read
    );

    const int saved_errno = errno;

    if (result == 1) {
        return {TlsIoStatus::complete, bytes_read};
    }

    const int error = SSL_get_error(ssl_.get(), result);

    if (error == SSL_ERROR_WANT_READ) {
        return {TlsIoStatus::want_read, 0};
    }

    if (error == SSL_ERROR_WANT_WRITE) {
        return {TlsIoStatus::want_write, 0};
    }

    if (error == SSL_ERROR_ZERO_RETURN) {
        return {TlsIoStatus::closed, 0};
    }

    throw_ssl_error(
        "SSL_read_ex failed",
        ssl_.get(),
        result,
        saved_errno
    );
}

TlsIoResult TlsStream::write_step(std::string_view data) {
    if (!handshaken_) {
        throw std::logic_error(
            "Cannot write before TLS handshake"
        );
    }

    if (data.empty()) {
        return {TlsIoStatus::complete, 0};
    }

    std::size_t bytes_written = 0;

    ERR_clear_error();
    errno = 0;

    const int result = SSL_write_ex(
        ssl_.get(),
        data.data(),
        data.size(),
        &bytes_written
    );

    const int saved_errno = errno;

    if (result == 1) {
        if (bytes_written == 0) {
            throw std::runtime_error(
                "SSL_write_ex made no progress"
            );
        }

        return {TlsIoStatus::complete, bytes_written};
    }

    const int error = SSL_get_error(ssl_.get(), result);

    if (error == SSL_ERROR_WANT_READ) {
        return {TlsIoStatus::want_read, 0};
    }

    if (error == SSL_ERROR_WANT_WRITE) {
        return {TlsIoStatus::want_write, 0};
    }

    if (error == SSL_ERROR_ZERO_RETURN) {
        return {TlsIoStatus::closed, 0};
    }

    throw_ssl_error(
        "SSL_write_ex failed",
        ssl_.get(),
        result,
        saved_errno
    );
}

std::size_t TlsStream::pending() const noexcept {
    if (!ssl_) {
        return 0;
    }

    return static_cast<std::size_t>(
        SSL_pending(ssl_.get())
    );
}

bool TlsStream::handshaken() const noexcept {
    return handshaken_;
}


// ------------------------------------------------------------
// Writing encrypted application data
// ------------------------------------------------------------

void TlsStream::write_all(std::string_view data) {
    if (!handshaken_) {
        throw std::logic_error(
            "Cannot write before TLS handshake"
        );
    }

    std::size_t offset = 0;

    while (offset < data.size()) {
        std::size_t bytes_written = 0;

        ERR_clear_error();
        errno = 0;

        const int result = SSL_write_ex(
            ssl_.get(),
            data.data() + offset,
            data.size() - offset,
            &bytes_written
        );

        const int saved_errno = errno;

        if (result == 1) {
            if (bytes_written == 0) {
                throw std::runtime_error(
                    "SSL_write_ex made no progress"
                );
            }

            offset += bytes_written;
            continue;
        }

        const int error = SSL_get_error(ssl_.get(), result);

        if (error == SSL_ERROR_WANT_READ ||
            error == SSL_ERROR_WANT_WRITE) {
            continue;
        }

        throw_ssl_error(
            "SSL_write_ex failed",
            ssl_.get(),
            result,
            saved_errno
        );
    }
}


// ------------------------------------------------------------
// Underlying socket
// ------------------------------------------------------------

const Socket& TlsStream::socket() const noexcept {
    return socket_;
}

} // namespace forge