#include <stdexcept>
#include "forge/tls.hpp"
#include <openssl/ssl.h>
#include <gtest/gtest.h>


#include <filesystem>
#include <string>


namespace {

struct CertificatePaths {
    std::string ca;
    std::string cert;
    std::string key;
};

CertificatePaths find_certificates() {
    auto current = std::filesystem::current_path();

    while (true) {
        const auto cert_dir = current / "certs";

        const auto ca = cert_dir / "test-ca.pem";
        const auto cert = cert_dir / "server-cert.pem";
        const auto key = cert_dir / "server-key.pem";

        if (std::filesystem::exists(ca) &&
            std::filesystem::exists(cert) &&
            std::filesystem::exists(key)) {
            return {
                ca.string(),
                cert.string(),
                key.string()
            };
        }

        if (current == current.root_path()) {
            break;
        }

        current = current.parent_path();
    }

    throw std::runtime_error(
        "Could not locate ForgeDB test certificates"
    );
}

// 1. Server TLS context can load its certificate and private key.
TEST(TlsContextTest, CreatesServerContext) {
    const auto paths = find_certificates();

    EXPECT_NO_THROW({
        forge::TlsContext context(paths.cert, paths.key);
        EXPECT_NE(context.native_handle(), nullptr);
    });
}

// 2. Client TLS context can load the trusted CA.
TEST(TlsContextTest, CreatesClientContext) {
    const auto paths = find_certificates();

    EXPECT_NO_THROW({
        auto context = forge::TlsContext::client(paths.ca);
        EXPECT_NE(context.native_handle(), nullptr);
    });
}
// 3. Server context rejects a missing certificate.
TEST(TlsContextTest, RejectsMissingServerCertificate) {
    const auto paths = find_certificates();

    EXPECT_THROW(
        forge::TlsContext(
            paths.cert + ".missing",
            paths.key
        ),
        std::runtime_error
    );
}

// 4. Server context rejects a missing private key.
TEST(TlsContextTest, RejectsMissingPrivateKey) {
    const auto paths = find_certificates();

    EXPECT_THROW(
        forge::TlsContext(
            paths.cert,
            paths.key + ".missing"
        ),
        std::runtime_error
    );
}

// 5. Server context rejects a certificate/key mismatch.
TEST(TlsContextTest, RejectsMismatchedCertificateAndKey) {
    const auto paths = find_certificates();

    EXPECT_THROW(
        forge::TlsContext(
            paths.ca,
            paths.key
        ),
        std::runtime_error
    );
}

// 6. Client context rejects a missing CA certificate.
TEST(TlsContextTest, RejectsMissingCACertificate) {
    const auto paths = find_certificates();

    EXPECT_THROW(
        forge::TlsContext::client(paths.ca + ".missing"),
        std::runtime_error
    );
}
// 7. Server context requires at least TLS 1.2.
TEST(TlsContextTest, EnforcesMinimumTLS12) {
    const auto paths = find_certificates();

    forge::TlsContext context(paths.cert, paths.key);

    EXPECT_EQ(
        SSL_CTX_get_min_proto_version(context.native_handle()),
        TLS1_2_VERSION
    );
}

// 8. Client context verifies peer certificates.
TEST(TlsContextTest, ClientContextVerifiesPeer) {
    const auto paths = find_certificates();

    auto context = forge::TlsContext::client(paths.ca);

    EXPECT_NE(
        SSL_CTX_get_verify_mode(context.native_handle()) & SSL_VERIFY_PEER,
        0
    );
}

// 9. Server context does not require client certificates.
TEST(TlsContextTest, ServerContextDoesNotRequireClientCertificate) {
    const auto paths = find_certificates();

    forge::TlsContext context(paths.cert, paths.key);

    EXPECT_EQ(
        SSL_CTX_get_verify_mode(context.native_handle()) & SSL_VERIFY_PEER,
        0
    );
}
} // namespace
