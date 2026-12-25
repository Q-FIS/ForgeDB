
#include "forge/tls.hpp"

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

} // namespace