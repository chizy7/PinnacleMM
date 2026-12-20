#include "../../core/utils/CertificatePinner.h"
#include <arpa/inet.h>
#include <fstream>
#include <gtest/gtest.h>
#include <netdb.h>
#include <netinet/in.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace pinnacle::utils;

class CertificatePinnerTest : public ::testing::Test {
protected:
  void SetUp() override { pinner = std::make_shared<CertificatePinner>(); }

  void TearDown() override { pinner.reset(); }

  std::shared_ptr<CertificatePinner> pinner;

  // Self-signed certificate with a fresh key, for tests that must not depend
  // on the network
  static X509* makeCertificate() {
    // EVP_PKEY_CTX key generation: also available before OpenSSL 3.0
    EVP_PKEY* key = nullptr;
    EVP_PKEY_CTX* keyCtx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (keyCtx) {
      if (EVP_PKEY_keygen_init(keyCtx) <= 0 ||
          EVP_PKEY_CTX_set_rsa_keygen_bits(keyCtx, 2048) <= 0 ||
          EVP_PKEY_keygen(keyCtx, &key) <= 0) {
        key = nullptr;
      }
      EVP_PKEY_CTX_free(keyCtx);
    }
    if (!key) {
      return nullptr;
    }

    X509* cert = X509_new();
    ASN1_INTEGER_set(X509_get_serialNumber(cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(cert), 0);
    X509_gmtime_adj(X509_getm_notAfter(cert), 3600);
    X509_set_pubkey(cert, key);

    // Build the name separately: newer OpenSSL returns the certificate's own
    // subject name as const
    X509_NAME* name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(
        name, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char*>("pin.test.invalid"), -1, -1, 0);
    X509_set_subject_name(cert, name);
    X509_set_issuer_name(cert, name);
    X509_NAME_free(name);
    X509_sign(cert, key, EVP_sha256());

    EVP_PKEY_free(key);
    return cert;
  }

  // Helper to connect and get certificate from a real endpoint
  X509* fetchCertificate(const std::string& hostname, int port = 443) {
    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) {
      return nullptr;
    }

    SSL* ssl = SSL_new(ctx);
    if (!ssl) {
      SSL_CTX_free(ctx);
      return nullptr;
    }

    // Create socket
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
      SSL_free(ssl);
      SSL_CTX_free(ctx);
      return nullptr;
    }

    // Set timeout
    struct timeval timeout;
    timeout.tv_sec = 5;
    timeout.tv_usec = 0;
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) <
            0 ||
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) <
            0) {
      // Continue anyway - timeouts are best-effort
      // But log that timeout setting failed
    }

    // Resolve hostname
    struct hostent* host = gethostbyname(hostname.c_str());
    if (!host) {
      close(sock);
      SSL_free(ssl);
      SSL_CTX_free(ctx);
      return nullptr;
    }

    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr = *reinterpret_cast<struct in_addr*>(host->h_addr);

    // Connect
    if (connect(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) <
        0) {
      close(sock);
      SSL_free(ssl);
      SSL_CTX_free(ctx);
      return nullptr;
    }

    // SSL handshake
    SSL_set_fd(ssl, sock);
    SSL_set_tlsext_host_name(ssl, hostname.c_str());

    if (SSL_connect(ssl) != 1) {
      close(sock);
      SSL_free(ssl);
      SSL_CTX_free(ctx);
      return nullptr;
    }

    // Get certificate (this creates a copy, so we own it)
    X509* cert = SSL_get_peer_certificate(ssl);

    // Cleanup
    SSL_shutdown(ssl);
    close(sock);
    SSL_free(ssl);
    SSL_CTX_free(ctx);

    return cert;
  }
};

TEST_F(CertificatePinnerTest, StartsEnabledWithNoBuiltInPins) {
  EXPECT_TRUE(pinner->isEnabled());

  // Built-in leaf pins go stale every few months, so none are shipped
  EXPECT_FALSE(pinner->hasPins("advanced-trade-ws.coinbase.com"));
  EXPECT_FALSE(pinner->hasPins("ws-feed.exchange.coinbase.com"));
}

TEST_F(CertificatePinnerTest, HostWithoutPinsIsNotBlocked) {
  X509* cert = makeCertificate();
  ASSERT_NE(cert, nullptr);

  EXPECT_TRUE(pinner->verifyCertificate("unpinned.example.com", cert));
  EXPECT_TRUE(pinner->verifyCertificate("unpinned.example.com", nullptr));

  X509_free(cert);
}

TEST_F(CertificatePinnerTest, MatchingPinIsAccepted) {
  X509* cert = makeCertificate();
  ASSERT_NE(cert, nullptr);

  std::string fingerprint = CertificatePinner::getCertificateFingerprint(cert);
  ASSERT_FALSE(fingerprint.empty());
  // Base64 of a SHA-256 digest
  EXPECT_EQ(fingerprint.size(), 44u);

  pinner->addPin("pin.test.invalid", fingerprint, true);
  EXPECT_TRUE(pinner->hasPins("pin.test.invalid"));
  EXPECT_TRUE(pinner->verifyCertificate("pin.test.invalid", cert));

  X509_free(cert);
}

TEST_F(CertificatePinnerTest, MismatchedPinIsRejectedWhenEnforced) {
  X509* pinned = makeCertificate();
  X509* presented = makeCertificate();
  ASSERT_NE(pinned, nullptr);
  ASSERT_NE(presented, nullptr);

  pinner->addPin("pin.test.invalid",
                 CertificatePinner::getCertificateFingerprint(pinned), true);

  EXPECT_FALSE(pinner->verifyCertificate("pin.test.invalid", presented));

  X509_free(pinned);
  X509_free(presented);
}

TEST_F(CertificatePinnerTest, MissingCertificateFailsWhenHostIsPinned) {
  X509* cert = makeCertificate();
  ASSERT_NE(cert, nullptr);
  pinner->addPin("pin.test.invalid",
                 CertificatePinner::getCertificateFingerprint(cert), true);
  X509_free(cert);

  EXPECT_FALSE(pinner->verifyCertificate("pin.test.invalid", nullptr));
  EXPECT_FALSE(pinner->verifyChain("pin.test.invalid", {}));
}

TEST_F(CertificatePinnerTest, AnyCertificateInChainMaySatisfyThePin) {
  X509* leaf = makeCertificate();
  X509* issuer = makeCertificate();
  X509* other = makeCertificate();
  ASSERT_NE(leaf, nullptr);
  ASSERT_NE(issuer, nullptr);
  ASSERT_NE(other, nullptr);

  // Pin the issuer key only: a rotated leaf still verifies
  pinner->addPin("pin.test.invalid",
                 CertificatePinner::getCertificateFingerprint(issuer), true);

  EXPECT_TRUE(pinner->verifyChain("pin.test.invalid", {leaf, issuer}));
  EXPECT_FALSE(pinner->verifyChain("pin.test.invalid", {leaf, other}));

  X509_free(leaf);
  X509_free(issuer);
  X509_free(other);
}

TEST_F(CertificatePinnerTest, UnenforcedMismatchIsReportedButAllowed) {
  X509* pinned = makeCertificate();
  X509* presented = makeCertificate();
  ASSERT_NE(pinned, nullptr);
  ASSERT_NE(presented, nullptr);

  pinner->addPin("report-only.test.invalid",
                 CertificatePinner::getCertificateFingerprint(pinned), false);
  EXPECT_TRUE(pinner->verifyCertificate("report-only.test.invalid", presented));

  X509_free(pinned);
  X509_free(presented);
}

TEST_F(CertificatePinnerTest, DisabledPinnerAllowsAll) {
  X509* pinned = makeCertificate();
  X509* presented = makeCertificate();
  ASSERT_NE(pinned, nullptr);
  ASSERT_NE(presented, nullptr);

  pinner->addPin("pin.test.invalid",
                 CertificatePinner::getCertificateFingerprint(pinned), true);
  ASSERT_FALSE(pinner->verifyCertificate("pin.test.invalid", presented));

  pinner->setEnabled(false);
  EXPECT_FALSE(pinner->isEnabled());
  EXPECT_TRUE(pinner->verifyCertificate("pin.test.invalid", presented));

  X509_free(pinned);
  X509_free(presented);
}

TEST_F(CertificatePinnerTest, PinsRoundTripThroughConfigFile) {
  X509* cert = makeCertificate();
  ASSERT_NE(cert, nullptr);
  std::string fingerprint = CertificatePinner::getCertificateFingerprint(cert);

  std::string path = ::testing::TempDir() + "pinnacle_pins_test.json";
  pinner->addPin("pin.test.invalid", fingerprint, true);
  ASSERT_TRUE(pinner->savePinsToFile(path));

  CertificatePinner loaded;
  ASSERT_TRUE(loaded.loadPinsFromFile(path));
  EXPECT_TRUE(loaded.hasPins("pin.test.invalid"));
  EXPECT_TRUE(loaded.verifyCertificate("pin.test.invalid", cert));

  // A file that is not a pin configuration is an error, not "no pins"
  {
    std::ofstream out(path, std::ios::trunc);
    out << "{\"something\": 1}";
  }
  CertificatePinner invalid;
  EXPECT_FALSE(invalid.loadPinsFromFile(path));
  EXPECT_FALSE(invalid.loadPinsFromFile(path + ".missing"));

  // A host entry that cannot be understood fails the whole load instead of
  // being skipped (which would leave that host unpinned without warning)
  const std::string good = "\"" + fingerprint + "\"";
  const std::vector<std::string> malformed = {
      R"({"certificate_pins":{"pin.test.invalid":{"pins":"bad"}}})",
      R"({"certificate_pins":{"pin.test.invalid":{"pins":[]}}})",
      R"({"certificate_pins":{"pin.test.invalid":{"pins":[42]}}})",
      R"({"certificate_pins":{"pin.test.invalid":{"pins":["not-a-hash"]}}})",
      R"({"certificate_pins":{"pin.test.invalid":"bad"}})",
      R"({"certificate_pins":{"pin.test.invalid":{"pins":[)" + good +
          R"(],"enforce":"yes"}}})",
      R"({"enabled":"no","certificate_pins":{"pin.test.invalid":{"pins":[)" +
          good + R"(]}}})",
      // One good host does not excuse a bad one
      R"({"certificate_pins":{"a.test.invalid":{"pins":[)" + good +
          R"(]},"b.test.invalid":{"pins":"bad"}}})",
  };
  for (const auto& content : malformed) {
    {
      std::ofstream out(path, std::ios::trunc);
      out << content;
    }
    CertificatePinner strict;
    EXPECT_FALSE(strict.loadPinsFromFile(path)) << content;
    EXPECT_FALSE(strict.hasPins("a.test.invalid")) << content;
  }

  // Deliberately switched off, or report-only, is still a valid file
  {
    std::ofstream out(path, std::ios::trunc);
    out << R"({"enabled":false,"certificate_pins":{"pin.test.invalid":{"pins":[)"
        << good << R"(],"enforce":false}}})";
  }
  CertificatePinner disabled;
  EXPECT_TRUE(disabled.loadPinsFromFile(path));
  EXPECT_FALSE(disabled.isEnabled());
  EXPECT_TRUE(disabled.hasPins("pin.test.invalid"));

  std::remove(path.c_str());
  X509_free(cert);
}

TEST_F(CertificatePinnerTest, NullCertificateHasNoFingerprint) {
  EXPECT_TRUE(CertificatePinner::getCertificateFingerprint(nullptr).empty());
}

// Network-dependent: skipped when the endpoint cannot be reached
TEST_F(CertificatePinnerTest, RealEndpointCertificateCanBePinned) {
  X509* cert = fetchCertificate("advanced-trade-ws.coinbase.com", 443);

  if (!cert) {
    GTEST_SKIP() << "Could not connect to Coinbase (network issue or endpoint "
                    "unavailable)";
    return;
  }

  std::string fingerprint = CertificatePinner::getCertificateFingerprint(cert);
  ASSERT_FALSE(fingerprint.empty());

  pinner->addPin("advanced-trade-ws.coinbase.com", fingerprint, true);
  EXPECT_TRUE(
      pinner->verifyCertificate("advanced-trade-ws.coinbase.com", cert));

  // The same certificate does not satisfy a different pin
  CertificatePinner other;
  other.addPin("advanced-trade-ws.coinbase.com",
               "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=", true);
  EXPECT_FALSE(other.verifyCertificate("advanced-trade-ws.coinbase.com", cert));

  X509_free(cert);
}
