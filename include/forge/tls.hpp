
#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <openssl/ssl.h>

#include "forge/socket.hpp"

namespace forge {

// Result of one non-blocking TLS operation.
enum class TlsIoStatus {
    complete,
    want_read,
    want_write,
    closed
};

struct TlsIoResult {
    TlsIoStatus status = TlsIoStatus::complete;
    std::size_t bytes = 0;
};

class TlsContext {
public:
    struct Deleter {
        void operator()(SSL_CTX* context) const noexcept;
    };

    TlsContext(
        const std::string& certificate_file,
        const std::string& private_key_file
    );

    static TlsContext client(const std::string& ca_file);

    ~TlsContext();

    TlsContext(TlsContext&& other) noexcept;
    TlsContext& operator=(TlsContext&& other) noexcept;

    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;

    SSL_CTX* native_handle() const noexcept;

private:
    explicit TlsContext(
        std::unique_ptr<SSL_CTX, Deleter> context
    );

    std::unique_ptr<SSL_CTX, Deleter> context_;
};

class TlsStream {
public:
    TlsStream(
        SSL_CTX* context,
        Socket socket,
        bool server_side,
        const std::string& hostname = {}
    );

    ~TlsStream();

    TlsStream(TlsStream&& other) noexcept;
    TlsStream& operator=(TlsStream&& other) noexcept;

    TlsStream(const TlsStream&) = delete;
    TlsStream& operator=(const TlsStream&) = delete;

    // Existing blocking API.
    void handshake();
    std::size_t read_some(std::span<char> buffer);
    void write_all(std::string_view data);

    // New non-blocking API.
    TlsIoResult handshake_step();
    TlsIoResult read_step(std::span<char> buffer);
    TlsIoResult write_step(std::string_view data);

    // Number of decrypted bytes already buffered by OpenSSL.
    std::size_t pending() const noexcept;

    bool handshaken() const noexcept;

    const Socket& socket() const noexcept;

private:
    struct SslDeleter {
        void operator()(SSL* ssl) const noexcept;
    };

    Socket socket_;
    std::unique_ptr<SSL, SslDeleter> ssl_;

    bool server_side_ = false;
    bool handshaken_ = false;
};

} // namespace forge
