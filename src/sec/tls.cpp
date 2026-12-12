#include "forge/tls.hpp"

#include <arpa/inet.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <climits>
#include <stdexcept>
#include <utility>

namespace forge {
namespace {

[[noreturn]] void throw_openssl_error(const char* message) {
    ERR_print_errors_fp(stderr);
    ERR_clear_error();
    throw std::runtime_error(message);
}

bool is_ip_address(const std::string& host) {
    unsigned char buf[sizeof(struct in6_addr)]{};
    return inet_pton(AF_INET, host.c_str(), buf) == 1 ||
           inet_pton(AF_INET6, host.c_str(), buf) == 1;
}

}  // namespace

TlsStream::TlsStream(Socket socket, const TlsContext& context)
    : socket_(std::move(socket)) {
    if (!socket_.valid()) {
        throw std::runtime_error("Invalid socket for TLS stream");
    }
    if (context.context_ == nullptr) {
        throw std::runtime_error("TLS context is not initialized");
    }

    ERR_clear_error();
    ssl_ = SSL_new(context.context_);
    if (ssl_ == nullptr) {
        throw_openssl_error("Failed to create TLS stream");
    }

    if (SSL_set_fd(ssl_, socket_.fd()) != 1) {
        SSL_free(ssl_);
        ssl_ = nullptr;
        throw_openssl_error("Failed to attach socket to TLS stream");
    }
}

TlsStream::TlsStream(TlsStream&& other) noexcept
    : socket_(std::move(other.socket_)),
      ssl_(std::exchange(other.ssl_, nullptr)) {}

TlsStream& TlsStream::operator=(TlsStream&& other) noexcept {
    if (this != &other) {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        socket_ = std::move(other.socket_);
        ssl_ = std::exchange(other.ssl_, nullptr);
    }
    return *this;
}

void TlsStream::accept() {
    if (ssl_ == nullptr) {
        throw std::runtime_error("TLS stream is not initialized");
    }

    SSL_set_accept_state(ssl_);

    while (true) {
        ERR_clear_error();
        const int result = SSL_accept(ssl_);
        if (result == 1) {
            return;
        }

        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            continue;
        }

        throw_openssl_error("TLS handshake failed");
    }
}

void TlsStream::connect(const std::string& hostname) {
    if (ssl_ == nullptr) {
        throw std::runtime_error("TLS stream is not initialized");
    }
    if (hostname.empty()) {
        throw std::invalid_argument("TLS hostname cannot be empty");
    }

    ERR_clear_error();
    if (is_ip_address(hostname)) {
        if (X509_VERIFY_PARAM_set1_ip_asc(
                SSL_get0_param(ssl_), hostname.c_str()) != 1) {
            throw_openssl_error("Failed to set TLS IP verification");
        }
    } else {
        // Verify that the server certificate matches the hostname.
        if (SSL_set1_host(ssl_, hostname.c_str()) != 1) {
            throw_openssl_error("Failed to set TLS hostname verification");
        }
        // Send Server Name Indication (SNI) for DNS hostnames.
        if (SSL_set_tlsext_host_name(ssl_, hostname.c_str()) != 1) {
            throw_openssl_error("Failed to set TLS SNI");
        }
    }

    SSL_set_connect_state(ssl_);

    while (true) {
        ERR_clear_error();
        const int result = SSL_connect(ssl_);
        if (result == 1) {
            break;
        }

        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            continue;
        }

        throw_openssl_error("TLS client handshake failed");
    }

    if (SSL_get_verify_result(ssl_) != X509_V_OK) {
        ERR_clear_error();
        throw std::runtime_error("TLS server certificate verification failed");
    }
}

std::size_t TlsStream::read_some(std::span<char> buffer) {
    if (ssl_ == nullptr) {
        throw std::runtime_error("TLS stream is not initialized");
    }
    if (buffer.empty()) {
        return 0;
    }
    if (buffer.size() > static_cast<std::size_t>(INT_MAX)) {
        throw std::length_error("TLS read buffer is too large");
    }

    while (true) {
        ERR_clear_error();
        const int result = SSL_read(
            ssl_,
            buffer.data(),
            static_cast<int>(buffer.size())
        );

        if (result > 0) {
            return static_cast<std::size_t>(result);
        }

        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            continue;
        }
        if (error == SSL_ERROR_ZERO_RETURN) {
            return 0;  // Peer closed TLS connection cleanly (close_notify).
        }

        throw_openssl_error("TLS read failed");
    }
}

void TlsStream::write_all(std::string_view data) {
    if (ssl_ == nullptr) {
        throw std::runtime_error("TLS stream is not initialized");
    }

    std::size_t total_written = 0;

    while (total_written < data.size()) {
        const std::size_t remaining = data.size() - total_written;
        const int chunk_size = static_cast<int>(
            std::min(remaining, static_cast<std::size_t>(INT_MAX))
        );

        ERR_clear_error();
        const int result = SSL_write(
            ssl_,
            data.data() + total_written,
            chunk_size
        );

        if (result > 0) {
            total_written += static_cast<std::size_t>(result);
            continue;
        }

        const int error = SSL_get_error(ssl_, result);
        if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
            continue;
        }

        throw_openssl_error("TLS write failed");
    }
}

void TlsStream::shutdown() noexcept {
    if (ssl_ != nullptr) {
        ERR_clear_error();
        SSL_shutdown(ssl_);
        ERR_clear_error();
    }
}

TlsStream::~TlsStream() {
    if (ssl_ != nullptr) {
        SSL_free(ssl_);
    }
}

}  // namespace forge
