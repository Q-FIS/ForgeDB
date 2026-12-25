
#pragma once

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <openssl/ssl.h>

#include "forge/socket.hpp"

namespace forge {

// Shared TLS configuration.
//
// Server:
//   Loads a certificate and private key.
//
// Client:
//   Loads a trusted CA certificate.
//
// SSL_CTX is shared configuration. Each connection gets
// its own SSL object through TlsStream.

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



// One encrypted TCP connection.
//
// Owns:
//   - One TCP Socket
//   - One OpenSSL SSL connection object
//
// The SSL object is destroyed before the socket.
class TlsStream {
public:
    // Takes ownership of the socket and creates an SSL connection.
    //
    // server_side:
    //   true  -> server connection; perform SSL_accept()
    //   false -> client connection; perform SSL_connect()
    //
    // hostname:
    //   Required for client-side hostname verification.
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

    // Performs the TLS handshake.
    void handshake();

    // Reads some decrypted application data.
    // Returns 0 when the peer closes the connection.
    std::size_t read_some(std::span<char> buffer);

    // Writes all supplied application data.
    void write_all(std::string_view data);

    // Returns the underlying TCP socket.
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
