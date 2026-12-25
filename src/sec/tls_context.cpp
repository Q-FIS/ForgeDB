#include "forge/tls.hpp"

#include <stdexcept>
#include <string>
#include <utility>

#include <openssl/err.h>
#include <openssl/ssl.h>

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

// Create a TLS context with secure protocol defaults.
std::unique_ptr<SSL_CTX, TlsContext::Deleter> make_context() {
    ERR_clear_error();

    SSL_CTX* raw = SSL_CTX_new(TLS_method());

    if (raw == nullptr) {
        throw std::runtime_error(
            "SSL_CTX_new failed: " + openssl_error_message()
        );
    }

    std::unique_ptr<SSL_CTX, TlsContext::Deleter> context(raw);

    if (SSL_CTX_set_min_proto_version(
            context.get(),
            TLS1_2_VERSION
        ) != 1) {
        throw std::runtime_error(
            "Unable to set minimum TLS version: " +
            openssl_error_message()
        );
    }

    SSL_CTX_set_options(context.get(), SSL_OP_NO_COMPRESSION);

    return context;
}

} // namespace


// ------------------------------------------------------------
// TlsContext
// ------------------------------------------------------------

void TlsContext::Deleter::operator()(SSL_CTX* context) const noexcept {
    if (context != nullptr) {
        SSL_CTX_free(context);
    }
}


// Server-side context.
TlsContext::TlsContext(
    const std::string& certificate_file,
    const std::string& private_key_file
) : context_(make_context()) {

    ERR_clear_error();

    if (SSL_CTX_use_certificate_chain_file(
            context_.get(),
            certificate_file.c_str()
        ) != 1) {
        throw std::runtime_error(
            "Unable to load server certificate: " +
            openssl_error_message()
        );
    }

    ERR_clear_error();

    if (SSL_CTX_use_PrivateKey_file(
            context_.get(),
            private_key_file.c_str(),
            SSL_FILETYPE_PEM
        ) != 1) {
        throw std::runtime_error(
            "Unable to load server private key: " +
            openssl_error_message()
        );
    }

    ERR_clear_error();

    if (SSL_CTX_check_private_key(context_.get()) != 1) {
        throw std::runtime_error(
            "Server certificate and private key do not match: " +
            openssl_error_message()
        );
    }

    SSL_CTX_set_verify(context_.get(), SSL_VERIFY_NONE, nullptr);
}


// Private constructor used by the client factory.
TlsContext::TlsContext(
    std::unique_ptr<SSL_CTX, Deleter> context
) : context_(std::move(context)) {}


// Client-side context.
TlsContext TlsContext::client(const std::string& ca_file) {
    auto context = make_context();

    SSL_CTX_set_verify(
        context.get(),
        SSL_VERIFY_PEER,
        nullptr
    );

    ERR_clear_error();

    if (SSL_CTX_load_verify_locations(
            context.get(),
            ca_file.c_str(),
            nullptr
        ) != 1) {
        throw std::runtime_error(
            "Unable to load trusted CA certificate: " +
            openssl_error_message()
        );
    }

    return TlsContext(std::move(context));
}


TlsContext::~TlsContext() = default;

TlsContext::TlsContext(TlsContext&& other) noexcept = default;

TlsContext& TlsContext::operator=(TlsContext&& other) noexcept = default;


SSL_CTX* TlsContext::native_handle() const noexcept {
    return context_.get();
}

} // namespace forge