#pragma once

#include "forge/socket.hpp"

#include <openssl/ssl.h>

#include <cstddef>
#include <span>
#include <string>
#include <string_view>

namespace forge {

class TlsContext {
public:
    TlsContext(
        const std::string& certificate_file,
        const std::string& private_key_file
    );

    ~TlsContext();

    TlsContext(TlsContext&& other) noexcept;
    TlsContext& operator=(TlsContext&& other) noexcept;

    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;

    static TlsContext client(const std::string& ca_file);

    SSL_CTX* native_handle() const noexcept { return context_; }

private:
    explicit TlsContext(SSL_CTX* context);

    friend class TlsStream;
    SSL_CTX* context_ = nullptr;
};

class TlsStream {
public:
    TlsStream(Socket socket, const TlsContext& context);

    ~TlsStream();

    TlsStream(TlsStream&& other) noexcept;
    TlsStream& operator=(TlsStream&& other) noexcept;

    TlsStream(const TlsStream&) = delete;
    TlsStream& operator=(const TlsStream&) = delete;

    void accept();

    void connect(const std::string& hostname);

    std::size_t read_some(std::span<char> buffer);

    void write_all(std::string_view data);

    void shutdown() noexcept;

    const Socket& socket() const noexcept { return socket_; }
    int fd() const noexcept { return socket_.fd(); }

private:
    Socket socket_;
    SSL* ssl_ = nullptr;
};

}  // namespace forge
