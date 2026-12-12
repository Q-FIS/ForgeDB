#include "forge/tls.hpp"

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <stdexcept>
#include <utility>

namespace forge {
namespace {

[[noreturn]] void throw_openssl_error(const char* message) {
    ERR_print_errors_fp(stderr);
    ERR_clear_error();
    throw std::runtime_error(message);
}

}  // namespace

TlsContext::TlsContext(
    const std::string& certificate_file,
    const std::string& private_key_file
) {
    ERR_clear_error();
    context_ = SSL_CTX_new(TLS_server_method());
    if (context_ == nullptr) {
        throw_openssl_error("Failed to create TLS context");
    }

    SSL_CTX_set_mode(context_, SSL_MODE_AUTO_RETRY);

    if (SSL_CTX_set_min_proto_version(context_, TLS1_2_VERSION) != 1) {
        SSL_CTX_free(context_);
        context_ = nullptr;
        throw_openssl_error("Failed to set minimum TLS version");
    }

    if (SSL_CTX_use_certificate_file(
            context_, certificate_file.c_str(), SSL_FILETYPE_PEM) != 1) {
        SSL_CTX_free(context_);
        context_ = nullptr;
        throw_openssl_error("Failed to load TLS certificate");
    }

    if (SSL_CTX_use_PrivateKey_file(
            context_, private_key_file.c_str(), SSL_FILETYPE_PEM) != 1) {
        SSL_CTX_free(context_);
        context_ = nullptr;
        throw_openssl_error("Failed to load TLS private key");
    }

    if (SSL_CTX_check_private_key(context_) != 1) {
        SSL_CTX_free(context_);
        context_ = nullptr;
        throw_openssl_error("TLS private key does not match certificate");
    }
}

TlsContext::TlsContext(TlsContext&& other) noexcept
    : context_(std::exchange(other.context_, nullptr)) {}

TlsContext& TlsContext::operator=(TlsContext&& other) noexcept {
    if (this != &other) {
        if (context_ != nullptr) {
            SSL_CTX_free(context_);
        }
        context_ = std::exchange(other.context_, nullptr);
    }
    return *this;
}

TlsContext::TlsContext(SSL_CTX* context)
    : context_(context) {}

TlsContext TlsContext::client(const std::string& ca_file) {
    ERR_clear_error();
    SSL_CTX* context = SSL_CTX_new(TLS_client_method());
    if (context == nullptr) {
        throw_openssl_error("Failed to create TLS client context");
    }

    SSL_CTX_set_mode(context, SSL_MODE_AUTO_RETRY);

    if (SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) != 1) {
        SSL_CTX_free(context);
        throw_openssl_error("Failed to set minimum TLS version");
    }

    if (SSL_CTX_load_verify_locations(
            context, ca_file.c_str(), nullptr) != 1) {
        SSL_CTX_free(context);
        throw_openssl_error("Failed to load CA certificate");
    }

    SSL_CTX_set_verify(context, SSL_VERIFY_PEER, nullptr);

    return TlsContext(context);
}

TlsContext::~TlsContext() {
    if (context_ != nullptr) {
        SSL_CTX_free(context_);
    }
}

}  // namespace forge
