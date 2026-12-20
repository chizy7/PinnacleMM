#include "SecureConfig.h"
#include "core/utils/TimeUtils.h"

#include <boost/filesystem.hpp>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <nlohmann/json.hpp>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <spdlog/spdlog.h>
#include <stdexcept>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace pinnacle {
namespace utils {

// Define API credentials key prefix
const std::string ApiCredentials::API_KEY_PREFIX = "api.credentials.";

namespace {

// ---- File format -----------------------------------------------------------
//
// Version 2 (written by this code):
//   {
//     "version": 2,
//     "cipher": "AES-256-GCM",
//     "kdf": "PBKDF2-HMAC-SHA256",
//     "iterations": <n>,
//     "salt": base64(32 random bytes),
//     "data": base64(nonce[12] || ciphertext || tag[16]),
//     "timestamp": "..."
//   }
// The version, iteration count and salt are bound to the ciphertext as GCM
// additional authenticated data, so none of them can be changed without the
// tag check failing.
//
// Legacy (read only, no "version" field): AES-256-CBC with a random IV
// prepended, PBKDF2-HMAC-SHA256 with 100,000 iterations, and either a "salt"
// field or (oldest files) a fixed salt. CBC has no integrity protection, so a
// legacy store is rewritten as version 2 the first time it is opened.

constexpr int kFormatVersion = 2;
constexpr int kKeyLength = 32;  // AES-256
constexpr int kSaltLength = 32; // 256 bits
constexpr int kGcmNonceLength = 12;
constexpr int kGcmTagLength = 16;
constexpr int kCbcIvLength = 16;
constexpr int kPbkdf2Iterations = 600000;
constexpr int kLegacyPbkdf2Iterations = 100000;
constexpr int kMinPbkdf2Iterations = 100000;
constexpr int kMaxPbkdf2Iterations = 10000000;
const char* const kLegacyFixedSalt = "PinnacleMM_SecureConfig_Salt";
const char* const kAadPrefix = "PinnacleMM-SecureConfig";

using Bytes = std::vector<unsigned char>;

void wipe(Bytes& bytes) {
  if (!bytes.empty()) {
    OPENSSL_cleanse(bytes.data(), bytes.size());
  }
  bytes.clear();
}

struct CipherCtx {
  EVP_CIPHER_CTX* ctx;
  CipherCtx() : ctx(EVP_CIPHER_CTX_new()) {
    if (!ctx) {
      throw std::runtime_error("Failed to create cipher context");
    }
  }
  ~CipherCtx() { EVP_CIPHER_CTX_free(ctx); }
  CipherCtx(const CipherCtx&) = delete;
  CipherCtx& operator=(const CipherCtx&) = delete;
};

std::string base64Encode(const Bytes& data) {
  if (data.empty()) {
    return "";
  }
  std::string out(4 * ((data.size() + 2) / 3), '\0');
  int written = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&out[0]),
                                data.data(), static_cast<int>(data.size()));
  if (written < 0) {
    throw std::runtime_error("Base64 encoding failed");
  }
  out.resize(static_cast<size_t>(written));
  return out;
}

Bytes base64Decode(const std::string& input) {
  if (input.empty()) {
    return {};
  }
  if (input.size() % 4 != 0) {
    throw std::runtime_error("Invalid base64 data");
  }

  Bytes out(3 * (input.size() / 4));
  int written = EVP_DecodeBlock(
      out.data(), reinterpret_cast<const unsigned char*>(input.data()),
      static_cast<int>(input.size()));
  if (written < 0) {
    throw std::runtime_error("Invalid base64 data");
  }

  // EVP_DecodeBlock counts padding as output bytes
  size_t padding = 0;
  if (input[input.size() - 1] == '=') {
    ++padding;
    if (input[input.size() - 2] == '=') {
      ++padding;
    }
  }
  out.resize(static_cast<size_t>(written) - padding);
  return out;
}

Bytes deriveKey(const std::string& password, const Bytes& salt,
                int iterations) {
  Bytes key(kKeyLength);
  if (PKCS5_PBKDF2_HMAC(password.c_str(), static_cast<int>(password.size()),
                        salt.data(), static_cast<int>(salt.size()), iterations,
                        EVP_sha256(), kKeyLength, key.data()) != 1) {
    throw std::runtime_error("Key derivation failed");
  }
  return key;
}

Bytes buildAad(int iterations, const Bytes& salt) {
  std::string prefix = std::string(kAadPrefix) + "|v" +
                       std::to_string(kFormatVersion) + "|" +
                       std::to_string(iterations) + "|";
  Bytes aad(prefix.begin(), prefix.end());
  aad.insert(aad.end(), salt.begin(), salt.end());
  return aad;
}

// Returns nonce || ciphertext || tag
Bytes encryptGcm(const std::string& plaintext, const Bytes& key,
                 const Bytes& aad) {
  Bytes nonce(kGcmNonceLength);
  if (RAND_bytes(nonce.data(), kGcmNonceLength) != 1) {
    throw std::runtime_error("Failed to generate random nonce");
  }

  CipherCtx c;
  if (EVP_EncryptInit_ex(c.ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) !=
          1 ||
      EVP_CIPHER_CTX_ctrl(c.ctx, EVP_CTRL_GCM_SET_IVLEN, kGcmNonceLength,
                          nullptr) != 1 ||
      EVP_EncryptInit_ex(c.ctx, nullptr, nullptr, key.data(), nonce.data()) !=
          1) {
    throw std::runtime_error("Failed to initialize encryption");
  }

  int len = 0;
  if (EVP_EncryptUpdate(c.ctx, nullptr, &len, aad.data(),
                        static_cast<int>(aad.size())) != 1) {
    throw std::runtime_error("Failed to authenticate header");
  }

  Bytes ciphertext(plaintext.size() + 16);
  int ciphertextLen = 0;
  if (EVP_EncryptUpdate(
          c.ctx, ciphertext.data(), &len,
          reinterpret_cast<const unsigned char*>(plaintext.data()),
          static_cast<int>(plaintext.size())) != 1) {
    throw std::runtime_error("Failed to encrypt data");
  }
  ciphertextLen = len;

  if (EVP_EncryptFinal_ex(c.ctx, ciphertext.data() + ciphertextLen, &len) !=
      1) {
    throw std::runtime_error("Failed to finalize encryption");
  }
  ciphertextLen += len;

  unsigned char tag[kGcmTagLength];
  if (EVP_CIPHER_CTX_ctrl(c.ctx, EVP_CTRL_GCM_GET_TAG, kGcmTagLength, tag) !=
      1) {
    throw std::runtime_error("Failed to compute authentication tag");
  }

  Bytes result(nonce);
  result.insert(result.end(), ciphertext.begin(),
                ciphertext.begin() + ciphertextLen);
  result.insert(result.end(), tag, tag + kGcmTagLength);
  return result;
}

std::string decryptGcm(const Bytes& data, const Bytes& key, const Bytes& aad) {
  if (data.size() < static_cast<size_t>(kGcmNonceLength + kGcmTagLength)) {
    throw std::runtime_error("Invalid encrypted data");
  }

  const unsigned char* nonce = data.data();
  const unsigned char* ciphertext = data.data() + kGcmNonceLength;
  size_t ciphertextLen = data.size() - kGcmNonceLength - kGcmTagLength;
  Bytes tag(data.end() - kGcmTagLength, data.end());

  CipherCtx c;
  if (EVP_DecryptInit_ex(c.ctx, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) !=
          1 ||
      EVP_CIPHER_CTX_ctrl(c.ctx, EVP_CTRL_GCM_SET_IVLEN, kGcmNonceLength,
                          nullptr) != 1 ||
      EVP_DecryptInit_ex(c.ctx, nullptr, nullptr, key.data(), nonce) != 1) {
    throw std::runtime_error("Failed to initialize decryption");
  }

  int len = 0;
  if (EVP_DecryptUpdate(c.ctx, nullptr, &len, aad.data(),
                        static_cast<int>(aad.size())) != 1) {
    throw std::runtime_error("Failed to authenticate header");
  }

  Bytes plaintext(ciphertextLen + 16);
  int plaintextLen = 0;
  if (EVP_DecryptUpdate(c.ctx, plaintext.data(), &len, ciphertext,
                        static_cast<int>(ciphertextLen)) != 1) {
    wipe(plaintext);
    throw std::runtime_error("Failed to decrypt data");
  }
  plaintextLen = len;

  if (EVP_CIPHER_CTX_ctrl(c.ctx, EVP_CTRL_GCM_SET_TAG, kGcmTagLength,
                          tag.data()) != 1) {
    wipe(plaintext);
    throw std::runtime_error("Failed to set authentication tag");
  }

  // Fails when the password is wrong or the file was modified. Nothing
  // decrypted is released before this check passes.
  if (EVP_DecryptFinal_ex(c.ctx, plaintext.data() + plaintextLen, &len) != 1) {
    wipe(plaintext);
    throw std::runtime_error(
        "Authentication failed (wrong password or modified file)");
  }
  plaintextLen += len;

  std::string result(reinterpret_cast<char*>(plaintext.data()),
                     static_cast<size_t>(plaintextLen));
  wipe(plaintext);
  return result;
}

// Legacy format: iv[16] || AES-256-CBC ciphertext
std::string decryptLegacyCbc(const Bytes& data, const Bytes& key) {
  if (data.size() < static_cast<size_t>(kCbcIvLength)) {
    throw std::runtime_error("Invalid encrypted data");
  }

  const unsigned char* iv = data.data();
  const unsigned char* ciphertext = data.data() + kCbcIvLength;
  size_t ciphertextLen = data.size() - kCbcIvLength;

  CipherCtx c;
  if (EVP_DecryptInit_ex(c.ctx, EVP_aes_256_cbc(), nullptr, key.data(), iv) !=
      1) {
    throw std::runtime_error("Failed to initialize decryption");
  }

  Bytes plaintext(ciphertextLen + 16);
  int len = 0;
  int plaintextLen = 0;
  if (EVP_DecryptUpdate(c.ctx, plaintext.data(), &len, ciphertext,
                        static_cast<int>(ciphertextLen)) != 1) {
    wipe(plaintext);
    throw std::runtime_error("Failed to decrypt data");
  }
  plaintextLen = len;

  if (EVP_DecryptFinal_ex(c.ctx, plaintext.data() + plaintextLen, &len) != 1) {
    wipe(plaintext);
    throw std::runtime_error("Failed to finalize decryption");
  }
  plaintextLen += len;

  std::string result(reinterpret_cast<char*>(plaintext.data()),
                     static_cast<size_t>(plaintextLen));
  wipe(plaintext);
  return result;
}

// Write `content` to `filename` so that it is never observable half-written
// and is readable by the owner only: write a 0600 temp file in the same
// directory, flush it to disk, then rename over the target.
bool writeFileAtomic(const std::string& filename, const std::string& content) {
#ifndef _WIN32
  // A temp file of its own for every save (created exclusively, mode 0600).
  // With one shared name, two processes saving at the same time could
  // rename each other's half-written file over the store.
  std::string tmpName = filename + ".XXXXXX.tmp";
  int fd = ::mkstemps(tmpName.data(), 4);
  if (fd < 0) {
    spdlog::error("Failed to create a temporary file next to {}: {}", filename,
                  std::strerror(errno));
    return false;
  }

  bool ok = ::fchmod(fd, 0600) == 0;
  size_t offset = 0;
  while (ok && offset < content.size()) {
    ssize_t n = ::write(fd, content.data() + offset, content.size() - offset);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      ok = false;
    } else {
      offset += static_cast<size_t>(n);
    }
  }
  ok = ok && ::fsync(fd) == 0;
  ok = (::close(fd) == 0) && ok;

  if (!ok || ::rename(tmpName.c_str(), filename.c_str()) != 0) {
    spdlog::error("Failed to write {}: {}", filename, std::strerror(errno));
    ::unlink(tmpName.c_str());
    return false;
  }
  return true;
#else
  const std::string tmpName = filename + ".tmp";
  {
    std::ofstream file(tmpName, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
      return false;
    }
    file << content;
    file.flush();
    if (!file.good()) {
      return false;
    }
  }
  boost::system::error_code ec;
  boost::filesystem::rename(tmpName, filename, ec);
  return !ec;
#endif
}

// A credential store that other local users can read gives them an offline
// guessing target for the master password. Tighten it when found.
void restrictPermissions(const std::string& filename) {
#ifndef _WIN32
  struct stat st;
  if (::stat(filename.c_str(), &st) != 0) {
    return;
  }
  if ((st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
    if (::chmod(filename.c_str(), S_IRUSR | S_IWUSR) == 0) {
      spdlog::warn("{} was accessible to other users; permissions changed to "
                   "0600",
                   filename);
    } else {
      spdlog::warn("{} is accessible to other users and its permissions "
                   "could not be changed: {}",
                   filename, std::strerror(errno));
    }
  }
#else
  (void)filename;
#endif
}

} // namespace

// SecureConfig implementation
SecureConfig::SecureConfig() : m_modified(false), m_legacyFormat(false) {}

SecureConfig::~SecureConfig() {
  // Clean up sensitive data in memory
  clear();
}

void SecureConfig::secureWipe(std::string& value) {
  if (!value.empty()) {
    OPENSSL_cleanse(&value[0], value.size());
  }
  value.clear();
}

bool SecureConfig::loadFromFile(const std::string& filename,
                                const std::string& masterPassword) {
  std::lock_guard<std::mutex> lock(m_mutex);

  // Check if file exists
  if (!boost::filesystem::exists(filename)) {
    return false;
  }

  restrictPermissions(filename);

  std::string decryptedData;
  bool legacy = false;
  Bytes key;
  try {
    nlohmann::json file;
    {
      std::ifstream in(filename);
      if (!in.is_open()) {
        return false;
      }
      in >> file;
    }

    if (!file.is_object() || !file.contains("data") ||
        !file["data"].is_string()) {
      return false;
    }
    Bytes data = base64Decode(file["data"].get<std::string>());

    if (file.contains("version")) {
      if (!file["version"].is_number_integer() ||
          file["version"].get<int>() != kFormatVersion) {
        spdlog::error("Unsupported secure config version in {}", filename);
        return false;
      }
      if (!file.contains("salt") || !file["salt"].is_string() ||
          !file.contains("iterations") ||
          !file["iterations"].is_number_integer()) {
        return false;
      }

      int iterations = file["iterations"].get<int>();
      if (iterations < kMinPbkdf2Iterations ||
          iterations > kMaxPbkdf2Iterations) {
        spdlog::error("Secure config iteration count out of range in {}",
                      filename);
        return false;
      }

      Bytes salt = base64Decode(file["salt"].get<std::string>());
      key = deriveKey(masterPassword, salt, iterations);
      decryptedData = decryptGcm(data, key, buildAad(iterations, salt));
    } else {
      // Legacy AES-256-CBC store
      legacy = true;
      Bytes salt;
      if (file.contains("salt") && file["salt"].is_string()) {
        salt = base64Decode(file["salt"].get<std::string>());
      } else {
        const std::string fixedSalt = kLegacyFixedSalt;
        salt.assign(fixedSalt.begin(), fixedSalt.end());
      }
      key = deriveKey(masterPassword, salt, kLegacyPbkdf2Iterations);
      decryptedData = decryptLegacyCbc(data, key);
    }
    wipe(key);
  } catch (const std::exception&) {
    wipe(key);
    secureWipe(decryptedData);
    return false;
  }

  // Parse JSON
  try {
    nlohmann::json json = nlohmann::json::parse(decryptedData);
    secureWipe(decryptedData);

    if (!json.is_object()) {
      return false;
    }

    // Build the new entries first so a malformed file cannot leave the
    // in-memory state half replaced
    std::unordered_map<std::string, SecureEntry> entries;
    for (auto it = json.begin(); it != json.end(); ++it) {
      const std::string& key = it.key();

      SecureEntry entry;
      entry.value = it.value().get<std::string>();
      entry.sensitive = key.find(ApiCredentials::API_KEY_PREFIX) == 0;

      entries[key] = std::move(entry);
    }

    for (auto& pair : m_entries) {
      secureWipe(pair.second.value);
    }
    m_entries = std::move(entries);

    m_modified = false;
    m_legacyFormat = legacy;
    return true;
  } catch (const std::exception&) {
    secureWipe(decryptedData);
    return false;
  }
}

bool SecureConfig::saveToFile(const std::string& filename,
                              const std::string& masterPassword) {
  std::lock_guard<std::mutex> lock(m_mutex);

  // Create JSON
  nlohmann::json json = nlohmann::json::object();
  for (const auto& pair : m_entries) {
    json[pair.first] = pair.second.value;
  }
  std::string jsonStr = json.dump();

  Bytes key;
  std::string fileContent;
  try {
    Bytes salt(kSaltLength);
    if (RAND_bytes(salt.data(), kSaltLength) != 1) {
      throw std::runtime_error("Failed to generate random salt");
    }

    key = deriveKey(masterPassword, salt, kPbkdf2Iterations);
    Bytes aad = buildAad(kPbkdf2Iterations, salt);
    Bytes encrypted = encryptGcm(jsonStr, key, aad);

    // Make sure what is about to replace the store can be read back
    std::string check = decryptGcm(encrypted, key, aad);
    bool roundTrip = check == jsonStr;
    secureWipe(check);
    wipe(key);
    if (!roundTrip) {
      throw std::runtime_error("Encryption self-check failed");
    }

    nlohmann::json file;
    file["version"] = kFormatVersion;
    file["cipher"] = "AES-256-GCM";
    file["kdf"] = "PBKDF2-HMAC-SHA256";
    file["iterations"] = kPbkdf2Iterations;
    file["salt"] = base64Encode(salt);
    file["data"] = base64Encode(encrypted);
    file["timestamp"] = utils::TimeUtils::getCurrentISOTimestamp();
    fileContent = file.dump(4);
  } catch (const std::exception& e) {
    wipe(key);
    secureWipe(jsonStr);
    spdlog::error("Failed to encrypt secure config: {}", e.what());
    return false;
  }
  secureWipe(jsonStr);

  if (!writeFileAtomic(filename, fileContent)) {
    return false;
  }

  m_modified = false;
  m_legacyFormat = false;
  return true;
}

void SecureConfig::setValue(const std::string& key, const std::string& value) {
  std::lock_guard<std::mutex> lock(m_mutex);

  // Check if this is a sensitive entry
  bool sensitive = false;
  if (key.find(ApiCredentials::API_KEY_PREFIX) == 0) {
    sensitive = true;
  }

  auto it = m_entries.find(key);
  if (it != m_entries.end()) {
    secureWipe(it->second.value);
  }

  SecureEntry entry;
  entry.value = value;
  entry.sensitive = sensitive;

  m_entries[key] = entry;
  m_modified = true;
}

std::optional<std::string>
SecureConfig::getValue(const std::string& key) const {
  std::lock_guard<std::mutex> lock(m_mutex);

  auto it = m_entries.find(key);
  if (it != m_entries.end()) {
    return it->second.value;
  }

  return std::nullopt;
}

bool SecureConfig::hasKey(const std::string& key) const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_entries.find(key) != m_entries.end();
}

bool SecureConfig::removeKey(const std::string& key) {
  std::lock_guard<std::mutex> lock(m_mutex);

  auto it = m_entries.find(key);
  if (it != m_entries.end()) {
    secureWipe(it->second.value);
    m_entries.erase(it);
    m_modified = true;
    return true;
  }

  return false;
}

void SecureConfig::clear() {
  std::lock_guard<std::mutex> lock(m_mutex);

  // Overwrite every value before releasing the memory
  for (auto& pair : m_entries) {
    secureWipe(pair.second.value);
  }

  m_entries.clear();
  m_modified = true;
}

bool SecureConfig::isModified() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_modified;
}

bool SecureConfig::isLegacyFormat() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_legacyFormat;
}

// ApiCredentials implementation
ApiCredentials::ApiCredentials(SecureConfig& config) : m_config(config) {}

bool ApiCredentials::setCredentials(
    const std::string& exchange, const std::string& apiKey,
    const std::string& apiSecret,
    const std::optional<std::string>& passphrase) {
  // Construct key prefixes
  std::string baseKey = API_KEY_PREFIX + exchange + ".";
  std::string apiKeyKey = baseKey + "apiKey";
  std::string apiSecretKey = baseKey + "apiSecret";
  std::string passphraseKey = baseKey + "passphrase";

  // Set values
  m_config.setValue(apiKeyKey, apiKey);
  m_config.setValue(apiSecretKey, apiSecret);

  if (passphrase) {
    m_config.setValue(passphraseKey, *passphrase);
  } else {
    // Remove passphrase if it exists
    m_config.removeKey(passphraseKey);
  }

  return true;
}

std::optional<std::string>
ApiCredentials::getApiKey(const std::string& exchange) const {
  std::string key = API_KEY_PREFIX + exchange + ".apiKey";
  return m_config.getValue(key);
}

std::optional<std::string>
ApiCredentials::getApiSecret(const std::string& exchange) const {
  std::string key = API_KEY_PREFIX + exchange + ".apiSecret";
  return m_config.getValue(key);
}

std::optional<std::string>
ApiCredentials::getPassphrase(const std::string& exchange) const {
  std::string key = API_KEY_PREFIX + exchange + ".passphrase";
  return m_config.getValue(key);
}

bool ApiCredentials::hasCredentials(const std::string& exchange) const {
  std::string apiKeyKey = API_KEY_PREFIX + exchange + ".apiKey";
  std::string apiSecretKey = API_KEY_PREFIX + exchange + ".apiSecret";

  return m_config.hasKey(apiKeyKey) && m_config.hasKey(apiSecretKey);
}

bool ApiCredentials::removeCredentials(const std::string& exchange) {
  std::string baseKey = API_KEY_PREFIX + exchange + ".";
  std::string apiKeyKey = baseKey + "apiKey";
  std::string apiSecretKey = baseKey + "apiSecret";
  std::string passphraseKey = baseKey + "passphrase";

  bool removedApiKey = m_config.removeKey(apiKeyKey);
  bool removedApiSecret = m_config.removeKey(apiSecretKey);

  // Remove passphrase if it exists
  m_config.removeKey(passphraseKey);

  // Return true if at least one of the main credentials was removed
  return removedApiKey || removedApiSecret;
}

} // namespace utils
} // namespace pinnacle
