#pragma once

#include <memory>
#include <mutex>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace pinnacle {
namespace utils {

/**
 * @class CertificatePinner
 * @brief Public-key pinning on top of normal TLS chain/hostname validation
 *
 * A pin is the Base64-encoded SHA-256 hash of a certificate's
 * SubjectPublicKeyInfo. A connection passes when any certificate in the
 * presented (verified) chain matches any pin configured for the hostname, so
 * an intermediate or root CA key can be pinned instead of a short-lived leaf.
 *
 * No pins are built in: leaf certificates rotate every few months and a stale
 * built-in pin would either block every connection or have to fail open. Pins
 * are loaded from a configuration file (see docs/security/
 * CERTIFICATE_PINNING.md). A host without pins is checked by the regular
 * certificate chain and hostname verification only.
 */
class CertificatePinner {
public:
  /**
   * @brief Pin configuration for a host
   */
  struct PinConfig {
    std::string hostname;
    std::vector<std::string>
        sha256Pins; // Base64-encoded SHA256 hashes of public keys
    bool enforcePin;

    PinConfig() : enforcePin(true) {}

    PinConfig(const std::string& host, bool enforce = true)
        : hostname(host), enforcePin(enforce) {}
  };

  /**
   * @brief Create a pinner with no pins configured
   */
  CertificatePinner();

  /**
   * @brief Add certificate pin for a hostname
   *
   * @param hostname Target hostname
   * @param sha256Pin Base64-encoded SHA256 hash of the public key
   * @param enforce Whether to enforce the pin (fail on mismatch)
   */
  void addPin(const std::string& hostname, const std::string& sha256Pin,
              bool enforce = true);

  /**
   * @brief Whether any pin is configured for a hostname
   */
  bool hasPins(const std::string& hostname) const;

  /**
   * @brief Verify a single certificate against the pins for a hostname
   *
   * @param hostname Target hostname
   * @param cert X.509 certificate to verify
   * @return true if the host has no pins, pinning is disabled, the certificate
   * matches a pin, or the mismatch is not enforced. A missing certificate
   * fails when the host has enforced pins.
   */
  bool verifyCertificate(const std::string& hostname, X509* cert) const;

  /**
   * @brief Verify a certificate chain against the pins for a hostname
   *
   * Passes when any certificate in the chain matches any pin.
   *
   * @param hostname Target hostname
   * @param chain Certificates presented by (or verified for) the peer
   */
  bool verifyChain(const std::string& hostname,
                   const std::vector<X509*>& chain) const;

  /**
   * @brief Verify public-key fingerprints against the pins for a hostname
   *
   * @param hostname Target hostname
   * @param fingerprints Base64 SHA-256 SPKI hashes of the peer's chain
   */
  bool verifyFingerprints(const std::string& hostname,
                          const std::vector<std::string>& fingerprints) const;

  /**
   * @brief Load certificate pins from configuration file
   *
   * @param configPath Path to certificate pin configuration
   * @return true if loaded successfully
   */
  bool loadPinsFromFile(const std::string& configPath);

  /**
   * @brief Save current pins to configuration file
   *
   * @param configPath Path to save certificate pin configuration
   * @return true if saved successfully
   */
  bool savePinsToFile(const std::string& configPath);

  /**
   * @brief Enable or disable certificate pinning
   *
   * @param enabled Whether to enable pinning
   */
  void setEnabled(bool enabled);

  /**
   * @brief Check if certificate pinning is enabled
   *
   * @return true if enabled
   */
  bool isEnabled() const;

  /**
   * @brief Get SHA256 fingerprint of a certificate's public key
   *
   * @param cert X.509 certificate
   * @return Base64-encoded SHA256 hash
   */
  static std::string getCertificateFingerprint(X509* cert);

private:
  std::unordered_map<std::string, PinConfig> m_pins;
  bool m_enabled;
  mutable std::mutex m_mutex;

  /**
   * @brief Extract public key from certificate and compute SHA256
   *
   * @param cert X.509 certificate
   * @param hash Output buffer for SHA256 hash (32 bytes)
   * @return true if successful
   */
  static bool extractPublicKeyHash(X509* cert,
                                   unsigned char hash[SHA256_DIGEST_LENGTH]);

  /**
   * @brief Convert binary hash to Base64 string
   */
  static std::string hashToBase64(const unsigned char* hash, size_t length);
};

} // namespace utils
} // namespace pinnacle
