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

// ------------------------------------------------------------
// SEC-7: Nonblocking TLS tests
// ------------------------------------------------------------

#include <array>
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace {

struct NonblockingTlsPair {
    forge::TlsStream client;
    forge::TlsStream server;
};

NonblockingTlsPair create_tls_pair() {
    const auto paths = find_certificates();

    int fds[2];

    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        throw std::runtime_error("socketpair failed");
    }

    for (int fd : fds) {
        const int flags = ::fcntl(fd, F_GETFL, 0);

        if (flags == -1 ||
            ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
            ::close(fds[0]);
            ::close(fds[1]);
            throw std::runtime_error("Could not set nonblocking socket");
        }
    }

    forge::TlsContext server_context(paths.cert, paths.key);
    auto client_context = forge::TlsContext::client(paths.ca);

    forge::TlsStream server(
        server_context.native_handle(),
        forge::Socket(fds[0]),
        true
    );

    forge::TlsStream client(
        client_context.native_handle(),
        forge::Socket(fds[1]),
        false,
        "localhost"
    );

    return {std::move(client), std::move(server)};
}

void complete_nonblocking_handshake(
    forge::TlsStream& client,
    forge::TlsStream& server
) {
    bool client_done = false;
    bool server_done = false;

    for (int i = 0; i < 10000; ++i) {
        if (!client_done) {
            const auto result = client.handshake_step();

            if (result.status == forge::TlsIoStatus::complete) {
                client_done = true;
            }
        }

        if (!server_done) {
            const auto result = server.handshake_step();

            if (result.status == forge::TlsIoStatus::complete) {
                server_done = true;
            }
        }

        if (client_done && server_done) {
            return;
        }
    }

    throw std::runtime_error("Nonblocking TLS handshake did not complete");
}

// The first nonblocking handshake calls should request socket readiness.
TEST(TlsNonblockingTest, HandshakeReportsWantRead) {
    auto pair = create_tls_pair();

    const auto client_result = pair.client.handshake_step();
    const auto server_result = pair.server.handshake_step();

    EXPECT_EQ(
        client_result.status,
        forge::TlsIoStatus::want_read
    );

    EXPECT_EQ(
        server_result.status,
        forge::TlsIoStatus::want_read
    );

    complete_nonblocking_handshake(pair.client, pair.server);

    EXPECT_TRUE(pair.client.handshaken());
    EXPECT_TRUE(pair.server.handshaken());
}

// A read with no available application data must not block.
TEST(TlsNonblockingTest, ReadReportsWantRead) {
    auto pair = create_tls_pair();

    complete_nonblocking_handshake(pair.client, pair.server);

    std::array<char, 64> buffer{};

    const auto result = pair.server.read_step(buffer);

    EXPECT_EQ(result.status, forge::TlsIoStatus::want_read);
    EXPECT_EQ(result.bytes, 0u);
}

// Successfully written TLS data can be read by the peer.
// Reading only part of a TLS record should leave decrypted data pending.
TEST(TlsNonblockingTest, WriteReadAndPendingData) {
    auto pair = create_tls_pair();

    complete_nonblocking_handshake(pair.client, pair.server);

    const std::string payload(128, 'A');

    const auto write_result = pair.client.write_step(payload);

    ASSERT_EQ(
        write_result.status,
        forge::TlsIoStatus::complete
    );

    ASSERT_EQ(write_result.bytes, payload.size());

    std::array<char, 16> buffer{};

    forge::TlsIoResult read_result{};

    for (int i = 0; i < 10000; ++i) {
        read_result = pair.server.read_step(buffer);

        if (read_result.status != forge::TlsIoStatus::want_read &&
            read_result.status != forge::TlsIoStatus::want_write) {
            break;
        }
    }

    ASSERT_EQ(
        read_result.status,
        forge::TlsIoStatus::complete
    );

    EXPECT_EQ(read_result.bytes, buffer.size());

    EXPECT_EQ(
        std::string(buffer.data(), read_result.bytes),
        std::string(16, 'A')
    );

    EXPECT_GT(pair.server.pending(), 0u);
}

} // namespace
