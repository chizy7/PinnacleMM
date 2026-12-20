#include "CertificatePinner.h"
#include <fstream>
#include <nlohmann/json.hpp>
#include <openssl/bio.h>
#include <openssl/buffer.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <spdlog/spdlog.h>

namespace pinnacle {
namespace utils {

CertificatePinner::CertificatePinner() : m_enabled(true) {}

void CertificatePinner::setEnabled(bool enabled) {
  std::lock_guard<std::mutex> lock(m_mutex);
  m_enabled = enabled;
}

bool CertificatePinner::isEnabled() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_enabled;
}

void CertificatePinner::addPin(const std::string& hostname,
                               const std::string& sha256Pin, bool enforce) {
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_pins.find(hostname);
    if (it != m_pins.end()) {
      it->second.sha256Pins.push_back(sha256Pin);
      it->second.enforcePin = it->second.enforcePin || enforce;
    } else {
      PinConfig config(hostname, enforce);
      config.sha256Pins.push_back(sha256Pin);
      m_pins[hostname] = config;
    }
  }

  spdlog::info("Added certificate pin for {}, enforce: {}", hostname, enforce);
}

bool CertificatePinner::hasPins(const std::string& hostname) const {
  std::lock_guard<std::mutex> lock(m_mutex);
  auto it = m_pins.find(hostname);
  return it != m_pins.end() && !it->second.sha256Pins.empty();
}

bool CertificatePinner::verifyCertificate(const std::string& hostname,
                                          X509* cert) const {
  std::vector<X509*> chain;
  if (cert) {
    chain.push_back(cert);
  }
  return verifyChain(hostname, chain);
}

bool CertificatePinner::verifyChain(const std::string& hostname,
                                    const std::vector<X509*>& chain) const {
  std::vector<std::string> fingerprints;
  fingerprints.reserve(chain.size());
  for (X509* cert : chain) {
    if (!cert) {
      continue;
    }
    std::string fingerprint = getCertificateFingerprint(cert);
    if (!fingerprint.empty()) {
      fingerprints.push_back(std::move(fingerprint));
    }
  }
  return verifyFingerprints(hostname, fingerprints);
}

bool CertificatePinner::verifyFingerprints(
    const std::string& hostname,
    const std::vector<std::string>& fingerprints) const {
  PinConfig pinConfig;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_enabled) {
      return true;
    }

    auto it = m_pins.find(hostname);
    if (it == m_pins.end() || it->second.sha256Pins.empty()) {
      // No pins configured for this hostname: the caller's normal chain and
      // hostname verification is the only check.
      spdlog::debug("No certificate pins configured for {}", hostname);
      return true;
    }
    pinConfig = it->second;
  }

  for (const auto& fingerprint : fingerprints) {
    for (const auto& pin : pinConfig.sha256Pins) {
      if (fingerprint == pin) {
        spdlog::debug("Certificate pin matched for {}", hostname);
        return true;
      }
    }
  }

  // Nothing matched (or the peer presented nothing we could fingerprint)
  if (pinConfig.enforcePin) {
    spdlog::error("Certificate pin verification failed for {}: none of the {} "
                  "presented certificate(s) matches the {} configured pin(s)",
                  hostname, fingerprints.size(), pinConfig.sha256Pins.size());
    return false;
  }

  spdlog::warn("Certificate pin mismatch for {} (not enforced)", hostname);
  return true;
}

bool CertificatePinner::loadPinsFromFile(const std::string& configPath) {
  try {
    std::ifstream file(configPath);
    if (!file.is_open()) {
      spdlog::warn("Certificate pin configuration file not found: {}",
                   configPath);
      return false;
    }

    nlohmann::json config;
    file >> config;

    if (!config.contains("certificate_pins") ||
        !config["certificate_pins"].is_object()) {
      spdlog::error("Invalid certificate pin configuration format");
      return false;
    }

    for (const auto& [hostname, pinData] : config["certificate_pins"].items()) {
      if (!pinData.contains("pins") || !pinData["pins"].is_array()) {
        spdlog::warn("Invalid pin data for hostname: {}", hostname);
        continue;
      }

      bool enforce = pinData.value("enforce", true);

      for (const auto& pin : pinData["pins"]) {
        if (pin.is_string()) {
          addPin(hostname, pin.get<std::string>(), enforce);
        }
      }
    }

    setEnabled(config.value("enabled", true));

    spdlog::info("Loaded certificate pins from: {}", configPath);
    return true;

  } catch (const std::exception& e) {
    spdlog::error("Failed to load certificate pins: {}", e.what());
    return false;
  }
}

bool CertificatePinner::savePinsToFile(const std::string& configPath) {
  try {
    std::lock_guard<std::mutex> lock(m_mutex);
    nlohmann::json config;
    config["enabled"] = m_enabled;
    config["certificate_pins"] = nlohmann::json::object();

    for (const auto& [hostname, pinConfig] : m_pins) {
      nlohmann::json hostData;
      hostData["enforce"] = pinConfig.enforcePin;
      hostData["pins"] = pinConfig.sha256Pins;

      config["certificate_pins"][hostname] = hostData;
    }

    std::ofstream file(configPath);
    if (!file.is_open()) {
      spdlog::error(
          "Failed to open certificate pin config file for writing: {}",
          configPath);
      return false;
    }

    file << config.dump(4);

    spdlog::info("Saved certificate pins to: {}", configPath);
    return true;

  } catch (const std::exception& e) {
    spdlog::error("Failed to save certificate pins: {}", e.what());
    return false;
  }
}

std::string CertificatePinner::getCertificateFingerprint(X509* cert) {
  if (!cert) {
    return "";
  }

  unsigned char hash[SHA256_DIGEST_LENGTH];
  if (!extractPublicKeyHash(cert, hash)) {
    return "";
  }

  return hashToBase64(hash, SHA256_DIGEST_LENGTH);
}

bool CertificatePinner::extractPublicKeyHash(
    X509* cert, unsigned char hash[SHA256_DIGEST_LENGTH]) {
  EVP_PKEY* pubkey = X509_get_pubkey(cert);
  if (!pubkey) {
    return false;
  }

  // Extract DER-encoded public key
  unsigned char* pubkey_der = nullptr;
  int pubkey_der_len = i2d_PUBKEY(pubkey, &pubkey_der);

  EVP_PKEY_free(pubkey);

  if (pubkey_der_len <= 0 || !pubkey_der) {
    return false;
  }

  // Compute SHA256 hash of the DER-encoded SubjectPublicKeyInfo
  unsigned int hashLen = 0;
  int ok = EVP_Digest(pubkey_der, static_cast<size_t>(pubkey_der_len), hash,
                      &hashLen, EVP_sha256(), nullptr);

  OPENSSL_free(pubkey_der);
  return ok == 1 && hashLen == SHA256_DIGEST_LENGTH;
}

std::string CertificatePinner::hashToBase64(const unsigned char* hash,
                                            size_t length) {
  BIO* bio = BIO_new(BIO_s_mem());
  BIO* b64 = BIO_new(BIO_f_base64());
  BIO_set_flags(b64, BIO_FLAGS_BASE64_NO_NL);
  bio = BIO_push(b64, bio);

  BIO_write(bio, hash, static_cast<int>(length));
  BIO_flush(bio);

  BUF_MEM* bufferPtr;
  BIO_get_mem_ptr(bio, &bufferPtr);

  std::string result(bufferPtr->data, bufferPtr->length);
  BIO_free_all(bio);

  return result;
}

} // namespace utils
} // namespace pinnacle
