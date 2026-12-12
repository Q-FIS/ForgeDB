#include "forge/tls.hpp"

#include <gtest/gtest.h>
#include <openssl/bn.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); }
};
struct X509Deleter {
    void operator()(X509* x) const { X509_free(x); }
};
struct X509ExtDeleter {
    void operator()(X509_EXTENSION* e) const { X509_EXTENSION_free(e); }
};
struct BioDeleter {
    void operator()(BIO* b) const { BIO_free(b); }
};
struct SslDeleter {
    void operator()(SSL* s) const { SSL_free(s); }
};

using UniquePkey = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using UniqueX509 = std::unique_ptr<X509, X509Deleter>;
using UniqueExt = std::unique_ptr<X509_EXTENSION, X509ExtDeleter>;
using UniqueBio = std::unique_ptr<BIO, BioDeleter>;
using UniqueSsl = std::unique_ptr<SSL, SslDeleter>;

UniquePkey generate_rsa_key() {
    EVP_PKEY_CTX* raw_ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (!raw_ctx) {
        throw std::runtime_error("EVP_PKEY_CTX_new_id failed");
    }
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> ctx(
        raw_ctx, EVP_PKEY_CTX_free
    );
    if (EVP_PKEY_keygen_init(ctx.get()) <= 0 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(ctx.get(), 2048) <= 0) {
        throw std::runtime_error("RSA keygen init failed");
    }
    EVP_PKEY* pkey = nullptr;
    if (EVP_PKEY_keygen(ctx.get(), &pkey) <= 0) {
        throw std::runtime_error("EVP_PKEY_keygen failed");
    }
    return UniquePkey(pkey);
}

void add_ext(X509* cert, X509* issuer, int nid, const char* value) {
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
    UniqueExt ext(X509V3_EXT_conf_nid(nullptr, &ctx, nid, value));
    if (!ext) {
        throw std::runtime_error("X509V3_EXT_conf_nid failed");
    }
    if (X509_add_ext(cert, ext.get(), -1) != 1) {
        throw std::runtime_error("X509_add_ext failed");
    }
}

UniqueX509 create_ca_cert(EVP_PKEY* ca_key, const char* cn) {
    UniqueX509 cert(X509_new());
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 3600 * 24);
    X509_set_pubkey(cert.get(), ca_key);

    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(
        name, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>(cn), -1, -1, 0
    );
    X509_set_issuer_name(cert.get(), name);

    add_ext(cert.get(), cert.get(), NID_basic_constraints, "critical,CA:TRUE");
    add_ext(cert.get(), cert.get(), NID_key_usage, "critical,keyCertSign,cRLSign");

    if (X509_sign(cert.get(), ca_key, EVP_sha256()) == 0) {
        throw std::runtime_error("Failed to sign CA cert");
    }
    return cert;
}

UniqueX509 create_server_cert(
    EVP_PKEY* server_key,
    X509* ca_cert,
    EVP_PKEY* ca_key
) {
    UniqueX509 cert(X509_new());
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 2);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 3600 * 24);
    X509_set_pubkey(cert.get(), server_key);

    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(
        name, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0
    );
    X509_set_issuer_name(cert.get(), X509_get_subject_name(ca_cert));

    add_ext(cert.get(), ca_cert, NID_basic_constraints, "critical,CA:FALSE");
    add_ext(cert.get(), ca_cert, NID_key_usage, "critical,digitalSignature,keyEncipherment");
    add_ext(cert.get(), ca_cert, NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1");

    if (X509_sign(cert.get(), ca_key, EVP_sha256()) == 0) {
        throw std::runtime_error("Failed to sign server cert");
    }
    return cert;
}

void write_cert_pem(const std::filesystem::path& path, X509* cert) {
    UniqueBio bio(BIO_new_file(path.c_str(), "wb"));
    ASSERT_TRUE(bio != nullptr);
    ASSERT_EQ(PEM_write_bio_X509(bio.get(), cert), 1);
}

void write_key_pem(const std::filesystem::path& path, EVP_PKEY* key) {
    UniqueBio bio(BIO_new_file(path.c_str(), "wb"));
    ASSERT_TRUE(bio != nullptr);
    ASSERT_EQ(
        PEM_write_bio_PrivateKey(bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr),
        1
    );
}

class TlsContextTest : public ::testing::Test {
protected:
    std::filesystem::path dir;
    std::filesystem::path ca_cert_path;
    std::filesystem::path other_ca_cert_path;
    std::filesystem::path server_cert_path;
    std::filesystem::path server_key_path;
    std::filesystem::path wrong_key_path;

    void SetUp() override {
        const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = std::filesystem::temp_directory_path() /
              ("forge_tls_test_" + std::to_string(id));
        std::filesystem::create_directories(dir);

        ca_cert_path = dir / "ca.pem";
        other_ca_cert_path = dir / "other-ca.pem";
        server_cert_path = dir / "server-cert.pem";
        server_key_path = dir / "server-key.pem";
        wrong_key_path = dir / "wrong-key.pem";

        auto ca_key = generate_rsa_key();
        auto ca_cert = create_ca_cert(ca_key.get(), "ForgeDB Test CA");
        write_cert_pem(ca_cert_path, ca_cert.get());

        auto other_ca_key = generate_rsa_key();
        auto other_ca_cert = create_ca_cert(other_ca_key.get(), "Other CA");
        write_cert_pem(other_ca_cert_path, other_ca_cert.get());
        write_key_pem(wrong_key_path, other_ca_key.get());

        auto server_key = generate_rsa_key();
        auto server_cert = create_server_cert(server_key.get(), ca_cert.get(), ca_key.get());
        write_cert_pem(server_cert_path, server_cert.get());
        write_key_pem(server_key_path, server_key.get());
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

TEST_F(TlsContextTest, LoadsServerCertificateAndPrivateKey) {
    forge::TlsContext context(server_cert_path.string(), server_key_path.string());
    ASSERT_NE(context.native_handle(), nullptr);
    EXPECT_GE(SSL_CTX_get_min_proto_version(context.native_handle()), TLS1_2_VERSION);
}

TEST_F(TlsContextTest, SupportsMoveConstructionAndAssignment) {
    forge::TlsContext a(server_cert_path.string(), server_key_path.string());
    forge::TlsContext b(std::move(a));
    EXPECT_EQ(a.native_handle(), nullptr);
    EXPECT_NE(b.native_handle(), nullptr);

    forge::TlsContext c = forge::TlsContext::client(ca_cert_path.string());
    c = std::move(b);
    EXPECT_EQ(b.native_handle(), nullptr);
    EXPECT_NE(c.native_handle(), nullptr);
}

TEST_F(TlsContextTest, RejectsMissingCertificate) {
    EXPECT_THROW(
        forge::TlsContext((dir / "missing.pem").string(), server_key_path.string()),
        std::runtime_error
    );
}

TEST_F(TlsContextTest, LoadsClientCaCertificate) {
    auto context = forge::TlsContext::client(ca_cert_path.string());
    ASSERT_NE(context.native_handle(), nullptr);
    EXPECT_GE(SSL_CTX_get_min_proto_version(context.native_handle()), TLS1_2_VERSION);
}

TEST_F(TlsContextTest, RejectsMissingCaCertificate) {
    EXPECT_THROW(
        forge::TlsContext::client((dir / "missing-ca.pem").string()),
        std::runtime_error
    );
}

TEST_F(TlsContextTest, RejectsMismatchedPrivateKey) {
    EXPECT_THROW(
        forge::TlsContext(server_cert_path.string(), wrong_key_path.string()),
        std::runtime_error
    );
}

TEST_F(TlsContextTest, HandshakeVerifiesValidCaAndRejectsWrongCaAndPlainHttp) {
    std::signal(SIGPIPE, SIG_IGN);
    forge::TlsContext server_ctx(server_cert_path.string(), server_key_path.string());
    forge::TlsContext good_client_ctx = forge::TlsContext::client(ca_cert_path.string());
    forge::TlsContext bad_client_ctx = forge::TlsContext::client(other_ca_cert_path.string());

    // 1. Valid CA + hostname succeeds and encrypts traffic.
    int fds[2]{-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);

    std::thread server_thread([&] {
        UniqueSsl ssl(SSL_new(server_ctx.native_handle()));
        ASSERT_NE(ssl, nullptr);
        SSL_set_fd(ssl.get(), fds[0]);
        ASSERT_EQ(SSL_accept(ssl.get()), 1);
        char buf[16]{};
        int n = SSL_read(ssl.get(), buf, sizeof(buf));
        ASSERT_EQ(n, 4);
        EXPECT_EQ(std::string(buf, 4), "ping");
        ASSERT_EQ(SSL_write(ssl.get(), "pong", 4), 4);
        SSL_shutdown(ssl.get());
        close(fds[0]);
    });

    {
        UniqueSsl client(SSL_new(good_client_ctx.native_handle()));
        ASSERT_NE(client, nullptr);
        SSL_set_fd(client.get(), fds[1]);
        ASSERT_EQ(SSL_set1_host(client.get(), "localhost"), 1);
        ASSERT_EQ(SSL_connect(client.get()), 1);
        EXPECT_EQ(SSL_get_verify_result(client.get()), X509_V_OK);
        ASSERT_EQ(SSL_write(client.get(), "ping", 4), 4);
        char buf[16]{};
        int n = SSL_read(client.get(), buf, sizeof(buf));
        ASSERT_EQ(n, 4);
        EXPECT_EQ(std::string(buf, 4), "pong");
        SSL_shutdown(client.get());
        close(fds[1]);
    }
    server_thread.join();

    // 2. Wrong CA causes client handshake verification failure.
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    std::thread server_thread2([&] {
        UniqueSsl ssl(SSL_new(server_ctx.native_handle()));
        SSL_set_fd(ssl.get(), fds[0]);
        (void)SSL_accept(ssl.get());
        ERR_clear_error();
        close(fds[0]);
    });
    {
        UniqueSsl client(SSL_new(bad_client_ctx.native_handle()));
        SSL_set_fd(client.get(), fds[1]);
        SSL_set1_host(client.get(), "localhost");
        EXPECT_NE(SSL_connect(client.get()), 1);
        ERR_clear_error();
        close(fds[1]);
    }
    server_thread2.join();

    // 3. Plain HTTP sent to TLS server fails SSL_accept cleanly without crashing.
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    std::thread plain_client([&] {
        const char msg[] = "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n";
        (void)write(fds[1], msg, sizeof(msg) - 1);
        shutdown(fds[1], SHUT_WR);
        char sink[64];
        while (read(fds[1], sink, sizeof(sink)) > 0) {}
        close(fds[1]);
    });
    {
        UniqueSsl ssl(SSL_new(server_ctx.native_handle()));
        SSL_set_fd(ssl.get(), fds[0]);
        EXPECT_NE(SSL_accept(ssl.get()), 1);
        ERR_clear_error();
        close(fds[0]);
    }
    plain_client.join();
}

}  // namespace
