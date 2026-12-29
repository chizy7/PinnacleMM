#include "../../core/utils/InputValidator.h"
#include "../../core/utils/RateLimiter.h"
#include "../../exchange/connector/CredentialStore.h"
#include "../../exchange/connector/ExchangeConnectorFactory.h"
#include "../../exchange/connector/SecureConfig.h"

#include <atomic>
#include <boost/filesystem.hpp>
#include <chrono>
#include <fstream>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace pinnacle::utils;

namespace {

const std::string kPassword = "Correct-Horse-7-Battery";

std::string base64(const std::vector<unsigned char>& data) {
  std::string out(4 * ((data.size() + 2) / 3), '\0');
  int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&out[0]),
                          data.data(), static_cast<int>(data.size()));
  out.resize(static_cast<size_t>(n));
  return out;
}

nlohmann::json readJson(const std::string& path) {
  std::ifstream in(path);
  nlohmann::json j;
  in >> j;
  return j;
}

void writeJson(const std::string& path, const nlohmann::json& j) {
  std::ofstream out(path, std::ios::trunc);
  out << j.dump(4);
}

// Produces a credential file exactly as versions before the authenticated
// format wrote it: AES-256-CBC, random IV prepended, PBKDF2-HMAC-SHA256 with
// 100,000 iterations, no "version" field.
void writeLegacyStore(const std::string& path, const std::string& plaintext,
                      const std::string& password, bool withSalt) {
  std::vector<unsigned char> salt;
  if (withSalt) {
    salt.resize(32);
    ASSERT_EQ(RAND_bytes(salt.data(), 32), 1);
  } else {
    const std::string fixed = "PinnacleMM_SecureConfig_Salt";
    salt.assign(fixed.begin(), fixed.end());
  }

  std::vector<unsigned char> key(32);
  ASSERT_EQ(PKCS5_PBKDF2_HMAC(password.c_str(),
                              static_cast<int>(password.size()), salt.data(),
                              static_cast<int>(salt.size()), 100000,
                              EVP_sha256(), 32, key.data()),
            1);

  std::vector<unsigned char> iv(16);
  ASSERT_EQ(RAND_bytes(iv.data(), 16), 1);

  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  ASSERT_NE(ctx, nullptr);
  ASSERT_EQ(EVP_EncryptInit_ex(ctx, EVP_aes_256_cbc(), nullptr, key.data(),
                               iv.data()),
            1);
  std::vector<unsigned char> ciphertext(plaintext.size() + 32);
  int len = 0;
  int total = 0;
  ASSERT_EQ(EVP_EncryptUpdate(
                ctx, ciphertext.data(), &len,
                reinterpret_cast<const unsigned char*>(plaintext.data()),
                static_cast<int>(plaintext.size())),
            1);
  total = len;
  ASSERT_EQ(EVP_EncryptFinal_ex(ctx, ciphertext.data() + total, &len), 1);
  total += len;
  EVP_CIPHER_CTX_free(ctx);

  std::vector<unsigned char> blob(iv);
  blob.insert(blob.end(), ciphertext.begin(), ciphertext.begin() + total);

  nlohmann::json file;
  file["timestamp"] = "2025-01-01T00:00:00Z";
  file["data"] = base64(blob);
  if (withSalt) {
    file["salt"] = base64(salt);
  }
  writeJson(path, file);
}

class SecureConfigTest : public ::testing::Test {
protected:
  void SetUp() override {
    dir = boost::filesystem::temp_directory_path() /
          boost::filesystem::unique_path("pinnacle-sec-%%%%-%%%%-%%%%");
    boost::filesystem::create_directories(dir);
    path = (dir / "secure_config.json").string();
  }

  void TearDown() override { boost::filesystem::remove_all(dir); }

  boost::filesystem::path dir;
  std::string path;
};

} // namespace

// ---------------------------------------------------------------------------
// SecureConfig
// ---------------------------------------------------------------------------

TEST_F(SecureConfigTest, ConcurrentSavesNeverPublishAPartialFile) {
  // Separate instances stand in for separate processes: nothing but the file
  // system coordinates them. Each save must publish only its own complete
  // file, and leave no temporary file behind.
  auto writer = [&](const std::string& value, std::atomic<int>& failures) {
    SecureConfig config;
    config.setValue("writer", value);
    for (int i = 0; i < 3; ++i) {
      if (!config.saveToFile(path, kPassword)) {
        ++failures;
      }
    }
  };

  std::atomic<int> failures{0};
  std::thread a(writer, "first", std::ref(failures));
  std::thread b(writer, "second", std::ref(failures));
  a.join();
  b.join();
  EXPECT_EQ(failures.load(), 0);

  SecureConfig loaded;
  ASSERT_TRUE(loaded.loadFromFile(path, kPassword));
  const std::string value = loaded.getValue("writer").value_or("");
  EXPECT_TRUE(value == "first" || value == "second") << value;

  size_t entries = 0;
  for (boost::filesystem::directory_iterator
           it(boost::filesystem::path(path).parent_path()),
       end;
       it != end; ++it) {
    ++entries;
  }
  EXPECT_EQ(entries, 1u) << "temporary files were left next to the store";
}

TEST_F(SecureConfigTest, RoundTripsThroughAuthenticatedFormat) {
  SecureConfig config;
  ApiCredentials credentials(config);
  credentials.setCredentials("coinbase", "key-123",
                             "secret/with+chars=", std::string("phrase"));
  ASSERT_TRUE(config.saveToFile(path, kPassword));

  auto file = readJson(path);
  EXPECT_EQ(file["version"], 2);
  EXPECT_EQ(file["cipher"], "AES-256-GCM");
  EXPECT_GE(file["iterations"].get<int>(), 600000);
  // Nothing secret may appear in the file in the clear
  const std::string raw = file.dump();
  EXPECT_EQ(raw.find("key-123"), std::string::npos);
  EXPECT_EQ(raw.find("secret/with+chars="), std::string::npos);

  SecureConfig loaded;
  ASSERT_TRUE(loaded.loadFromFile(path, kPassword));
  EXPECT_FALSE(loaded.isLegacyFormat());
  ApiCredentials loadedCredentials(loaded);
  EXPECT_EQ(loadedCredentials.getApiKey("coinbase").value_or(""), "key-123");
  EXPECT_EQ(loadedCredentials.getApiSecret("coinbase").value_or(""),
            "secret/with+chars=");
  EXPECT_EQ(loadedCredentials.getPassphrase("coinbase").value_or(""), "phrase");
}

TEST_F(SecureConfigTest, EmptyStoreRoundTrips) {
  SecureConfig config;
  ASSERT_TRUE(config.saveToFile(path, kPassword));

  SecureConfig loaded;
  EXPECT_TRUE(loaded.loadFromFile(path, kPassword));
  EXPECT_FALSE(loaded.hasKey("anything"));
}

TEST_F(SecureConfigTest, WrongPasswordIsRejected) {
  SecureConfig config;
  config.setValue("api.credentials.coinbase.apiKey", "key-123");
  ASSERT_TRUE(config.saveToFile(path, kPassword));

  SecureConfig loaded;
  EXPECT_FALSE(loaded.loadFromFile(path, "Not-The-Password-1"));
  EXPECT_FALSE(loaded.hasKey("api.credentials.coinbase.apiKey"));
}

TEST_F(SecureConfigTest, FailedLoadKeepsExistingEntries) {
  SecureConfig config;
  config.setValue("k", "v");
  ASSERT_TRUE(config.saveToFile(path, kPassword));

  SecureConfig other;
  other.setValue("existing", "value");
  EXPECT_FALSE(other.loadFromFile(path, "Not-The-Password-1"));
  EXPECT_EQ(other.getValue("existing").value_or(""), "value");
}

TEST_F(SecureConfigTest, ModifiedCiphertextIsRejected) {
  SecureConfig config;
  config.setValue("api.credentials.coinbase.apiSecret", "secret-value-000");
  ASSERT_TRUE(config.saveToFile(path, kPassword));

  auto file = readJson(path);
  std::string data = file["data"].get<std::string>();
  // Flip one character in the middle of the ciphertext
  size_t pos = data.size() / 2;
  data[pos] = data[pos] == 'A' ? 'B' : 'A';
  file["data"] = data;
  writeJson(path, file);

  SecureConfig loaded;
  EXPECT_FALSE(loaded.loadFromFile(path, kPassword));
}

TEST_F(SecureConfigTest, ModifiedHeaderIsRejected) {
  SecureConfig config;
  config.setValue("k", "v");
  ASSERT_TRUE(config.saveToFile(path, kPassword));

  // The iteration count is authenticated: lowering it must not be accepted
  auto file = readJson(path);
  file["iterations"] = 100000;
  writeJson(path, file);
  SecureConfig lowered;
  EXPECT_FALSE(lowered.loadFromFile(path, kPassword));

  // Out-of-range counts are refused before any key derivation
  file["iterations"] = 1;
  writeJson(path, file);
  SecureConfig tiny;
  EXPECT_FALSE(tiny.loadFromFile(path, kPassword));
}

TEST_F(SecureConfigTest, StrippingVersionDoesNotDowngrade) {
  SecureConfig config;
  config.setValue("k", "v");
  ASSERT_TRUE(config.saveToFile(path, kPassword));

  auto file = readJson(path);
  file.erase("version");
  writeJson(path, file);

  SecureConfig loaded;
  EXPECT_FALSE(loaded.loadFromFile(path, kPassword));
}

TEST_F(SecureConfigTest, MalformedFilesAreRejected) {
  {
    std::ofstream out(path);
    out << "not json";
  }
  SecureConfig a;
  EXPECT_FALSE(a.loadFromFile(path, kPassword));

  writeJson(path, {{"version", 2}, {"data", "!!!!"}, {"salt", "AAAA"}});
  SecureConfig b;
  EXPECT_FALSE(b.loadFromFile(path, kPassword));

  writeJson(path, {{"version", 99},
                   {"data", "AAAA"},
                   {"salt", "AAAA"},
                   {"iterations", 600000}});
  SecureConfig c;
  EXPECT_FALSE(c.loadFromFile(path, kPassword));

  SecureConfig d;
  EXPECT_FALSE(d.loadFromFile((dir / "missing.json").string(), kPassword));
}

TEST_F(SecureConfigTest, ReadsLegacyCbcStoreAndUpgradesOnSave) {
  const std::string plaintext =
      R"({"api.credentials.coinbase.apiKey":"legacy-key",)"
      R"("api.credentials.coinbase.apiSecret":"legacy-secret"})";
  writeLegacyStore(path, plaintext, kPassword, true);

  SecureConfig loaded;
  ASSERT_TRUE(loaded.loadFromFile(path, kPassword));
  EXPECT_TRUE(loaded.isLegacyFormat());
  ApiCredentials credentials(loaded);
  EXPECT_EQ(credentials.getApiKey("coinbase").value_or(""), "legacy-key");
  EXPECT_EQ(credentials.getApiSecret("coinbase").value_or(""), "legacy-secret");

  ASSERT_TRUE(loaded.saveToFile(path, kPassword));
  EXPECT_FALSE(loaded.isLegacyFormat());
  EXPECT_EQ(readJson(path)["cipher"], "AES-256-GCM");

  SecureConfig upgraded;
  ASSERT_TRUE(upgraded.loadFromFile(path, kPassword));
  EXPECT_FALSE(upgraded.isLegacyFormat());
  ApiCredentials upgradedCredentials(upgraded);
  EXPECT_EQ(upgradedCredentials.getApiSecret("coinbase").value_or(""),
            "legacy-secret");
}

TEST_F(SecureConfigTest, ReadsOldestLegacyStoreWithFixedSalt) {
  writeLegacyStore(path, R"({"k":"v"})", kPassword, false);

  SecureConfig loaded;
  ASSERT_TRUE(loaded.loadFromFile(path, kPassword));
  EXPECT_TRUE(loaded.isLegacyFormat());
  EXPECT_EQ(loaded.getValue("k").value_or(""), "v");

  SecureConfig wrong;
  EXPECT_FALSE(wrong.loadFromFile(path, "Not-The-Password-1"));
}

#ifndef _WIN32
TEST_F(SecureConfigTest, FileIsOwnerOnlyAndNoTempFileIsLeft) {
  SecureConfig config;
  config.setValue("k", "v");
  ASSERT_TRUE(config.saveToFile(path, kPassword));

  struct stat st;
  ASSERT_EQ(::stat(path.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600);
  EXPECT_FALSE(boost::filesystem::exists(path + ".tmp"));

  // Overwriting an existing, too-permissive file tightens it again
  ASSERT_EQ(::chmod(path.c_str(), 0644), 0);
  ASSERT_TRUE(config.saveToFile(path, kPassword));
  ASSERT_EQ(::stat(path.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600);
}

TEST_F(SecureConfigTest, LoadTightensPermissiveFile) {
  SecureConfig config;
  config.setValue("k", "v");
  ASSERT_TRUE(config.saveToFile(path, kPassword));
  ASSERT_EQ(::chmod(path.c_str(), 0644), 0);

  SecureConfig loaded;
  ASSERT_TRUE(loaded.loadFromFile(path, kPassword));

  struct stat st;
  ASSERT_EQ(::stat(path.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600);
}
#endif

TEST_F(SecureConfigTest, FactoryUpgradesLegacyStoreWhenOpened) {
  writeLegacyStore(path,
                   R"({"api.credentials.coinbase.apiKey":"legacy-key",)"
                   R"("api.credentials.coinbase.apiSecret":"legacy-secret"})",
                   kPassword, true);

  {
    pinnacle::exchange::ExchangeConnectorFactory factory;
    ASSERT_TRUE(factory.initialize(dir.string(), kPassword));
    EXPECT_TRUE(factory.hasApiCredentials("coinbase"));
  }

  // Rewritten in the authenticated format, still readable, same content
  auto file = readJson(path);
  EXPECT_EQ(file["version"], 2);
  EXPECT_EQ(file["cipher"], "AES-256-GCM");

  SecureConfig loaded;
  ASSERT_TRUE(loaded.loadFromFile(path, kPassword));
  EXPECT_FALSE(loaded.isLegacyFormat());
  EXPECT_EQ(loaded.getValue("api.credentials.coinbase.apiSecret").value_or(""),
            "legacy-secret");
}

TEST_F(SecureConfigTest, FactoryRejectsWrongPasswordWithoutTouchingStore) {
  writeLegacyStore(path, R"({"k":"v"})", kPassword, true);
  const std::string before = readJson(path).dump();

  pinnacle::exchange::ExchangeConnectorFactory factory;
  EXPECT_FALSE(factory.initialize(dir.string(), "Not-The-Password-1"));
  EXPECT_EQ(readJson(path).dump(), before);
}

TEST_F(SecureConfigTest, FactoryDoesNotCreateAStore) {
  pinnacle::exchange::ExchangeConnectorFactory factory;
  EXPECT_FALSE(factory.initialize(dir.string(), kPassword));
  EXPECT_FALSE(boost::filesystem::exists(path));

  // A missing directory isn't created either
  const auto missing = dir / "missing";
  EXPECT_FALSE(factory.initialize(missing.string(), kPassword));
  EXPECT_FALSE(boost::filesystem::exists(missing));
}

// Answers the password prompts with the given values, in order
class PromptScript {
public:
  explicit PromptScript(std::vector<std::string> answers)
      : m_answers(std::move(answers)) {}

  pinnacle::utils::PasswordPrompt prompt() {
    return [this](const std::string&) {
      return m_asked < m_answers.size() ? m_answers[m_asked++] : std::string();
    };
  }

  size_t asked() const { return m_asked; }

private:
  std::vector<std::string> m_answers;
  size_t m_asked{0};
};

TEST_F(SecureConfigTest, SetupKeepsTheOtherExchanges) {
  {
    SecureConfig config;
    pinnacle::utils::ApiCredentials credentials(config);
    credentials.setCredentials("coinbase", "cb-key", "cb-secret", "cb-pass");
    credentials.setCredentials("kraken", "old-key", "old-secret");
    ASSERT_TRUE(config.saveToFile(path, kPassword));
  }

  PromptScript script({kPassword});
  SecureConfig config;
  std::string password, error;
  ASSERT_TRUE(pinnacle::utils::openCredentialStore(path, script.prompt(),
                                                   config, password, error))
      << error;
  EXPECT_EQ(script.asked(), 1u);
  EXPECT_EQ(password, kPassword);
  pinnacle::utils::ApiCredentials(config).setCredentials("kraken", "new-key",
                                                         "new-secret");
  ASSERT_TRUE(config.saveToFile(path, password));

  SecureConfig loaded;
  ASSERT_TRUE(loaded.loadFromFile(path, kPassword));
  pinnacle::utils::ApiCredentials credentials(loaded);
  EXPECT_EQ(credentials.getApiKey("coinbase").value_or(""), "cb-key");
  EXPECT_EQ(credentials.getApiSecret("coinbase").value_or(""), "cb-secret");
  EXPECT_EQ(credentials.getPassphrase("coinbase").value_or(""), "cb-pass");
  EXPECT_EQ(credentials.getApiKey("kraken").value_or(""), "new-key");
}

TEST_F(SecureConfigTest, SetupRefusesAWrongPassword) {
  SecureConfig stored;
  stored.setValue("k", "v");
  ASSERT_TRUE(stored.saveToFile(path, kPassword));
  const std::string before = readJson(path).dump();

  for (const std::string& wrong :
       {std::string("Not-The-Password-1"), std::string()}) {
    PromptScript script({wrong});
    SecureConfig config;
    std::string password, error;
    EXPECT_FALSE(pinnacle::utils::openCredentialStore(path, script.prompt(),
                                                      config, password, error));
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(password.empty());
  }
  EXPECT_EQ(readJson(path).dump(), before);
}

TEST_F(SecureConfigTest, SetupAcceptsAnOlderWeakPassword) {
  // The rules for new passwords must not lock anybody out of their store
  writeLegacyStore(path, R"({"k":"v"})", "weak", true);
  PromptScript script({"weak"});
  SecureConfig config;
  std::string password, error;
  EXPECT_TRUE(pinnacle::utils::openCredentialStore(path, script.prompt(),
                                                   config, password, error));
  EXPECT_EQ(config.getValue("k").value_or(""), "v");
}

TEST_F(SecureConfigTest, ScriptedSetupSendsANewPasswordOnce) {
  auto open = [&](const std::string& answer) {
    pinnacle::utils::SecureConfig config;
    std::string password, error;
    PromptScript script({answer});
    const bool opened = pinnacle::utils::openCredentialStore(
        path, script.prompt(), config, password, error, false);
    EXPECT_EQ(script.asked(), 1u);
    return opened;
  };
  EXPECT_TRUE(open(kPassword));
  EXPECT_FALSE(open("test123")); // Still has to be strong
  EXPECT_FALSE(open(""));
}

TEST_F(SecureConfigTest, NewStoreAsksForThePasswordTwice) {
  auto open = [&](std::vector<std::string> answers, size_t expectedPrompts) {
    PromptScript script(std::move(answers));
    SecureConfig config;
    std::string password, error;
    const bool opened = pinnacle::utils::openCredentialStore(
        path, script.prompt(), config, password, error);
    EXPECT_EQ(script.asked(), expectedPrompts);
    EXPECT_EQ(password, opened ? kPassword : std::string());
    EXPECT_EQ(error.empty(), opened);
    return opened;
  };
  EXPECT_TRUE(open({kPassword, kPassword}, 2));
  EXPECT_FALSE(open({kPassword, std::string(kPassword) + "x"}, 2));
  EXPECT_FALSE(open({"weak", "weak"}, 1));
  EXPECT_FALSE(open({""}, 1));
  EXPECT_FALSE(boost::filesystem::exists(path));
}

TEST(SecureWipe, ClearsString) {
  std::string secret = "super-secret";
  SecureConfig::secureWipe(secret);
  EXPECT_TRUE(secret.empty());
}

// ---------------------------------------------------------------------------
// InputValidator
// ---------------------------------------------------------------------------

TEST(InputValidatorTest, Symbols) {
  EXPECT_TRUE(InputValidator::validateSymbol("BTC-USD").valid);
  EXPECT_TRUE(InputValidator::validateSymbol("EUR/USD").valid);
  EXPECT_FALSE(InputValidator::validateSymbol("").valid);
  EXPECT_FALSE(InputValidator::validateSymbol("../../etc/passwd").valid);
  EXPECT_FALSE(InputValidator::validateSymbol("/BTC").valid);
  EXPECT_FALSE(InputValidator::validateSymbol("BTC USD").valid);
  EXPECT_FALSE(InputValidator::validateSymbol("BTC\"USD").valid);
  EXPECT_FALSE(InputValidator::validateSymbol(std::string(21, 'A')).valid);
  EXPECT_FALSE(InputValidator::validateSymbol("BTC\xC3\xA9").valid);
}

TEST(InputValidatorTest, FilePathsAcceptOrdinaryRelativeAndAbsolutePaths) {
  EXPECT_TRUE(
      InputValidator::validateFilePath("config/default_config.json").valid);
  EXPECT_TRUE(InputValidator::validateFilePath("./pinnaclemm.log").valid);
  EXPECT_TRUE(
      InputValidator::validateFilePath("/var/log/pinnaclemm.log").valid);
  EXPECT_TRUE(InputValidator::validateFilePath("notes..txt").valid);
  EXPECT_FALSE(InputValidator::validateFilePath("").valid);
}

TEST(InputValidatorTest, FilePathsRejectTraversalUnlessOperatorSupplied) {
  for (const char* path :
       {"../secret", "a/../../b", "a/..", "..", "a\\..\\b", "%2e%2e/secret",
        "..%2fsecret", "%252e%252e%252fsecret", "a/%2E%2E/b"}) {
    EXPECT_FALSE(InputValidator::validateFilePath(path).valid) << path;
  }

  // Operator-supplied paths (command line) may point upwards
  EXPECT_TRUE(
      InputValidator::validateFilePath("../config/default_config.json", true)
          .valid);
}

TEST(InputValidatorTest, FilePathsRejectControlCharactersAndOverlongInput) {
  EXPECT_FALSE(
      InputValidator::validateFilePath(std::string("a\0b", 3), true).valid);
  EXPECT_FALSE(InputValidator::validateFilePath("a\nb", true).valid);
  EXPECT_FALSE(
      InputValidator::validateFilePath(std::string(5000, 'a'), true).valid);
}

TEST(InputValidatorTest, SanitizeFilePathLeavesNoTraversal) {
  for (const char* path : {"../a", "....//a", "a/../b", "..\\a", "..../a"}) {
    std::string cleaned = InputValidator::sanitizeFilePath(path);
    EXPECT_EQ(cleaned.find(".."), std::string::npos) << path;
  }
}

TEST(InputValidatorTest, ApiKeysAllowRealKeyShapes) {
  EXPECT_TRUE(InputValidator::validateApiKey("abcDEF123456").valid);
  EXPECT_TRUE(InputValidator::validateApiKey("aGVsbG8rd29ybGQvMTIz+/==").valid);
  EXPECT_TRUE(
      InputValidator::validateApiKey("organizations/1234/apiKeys/abcd-ef01")
          .valid);
  EXPECT_FALSE(InputValidator::validateApiKey("").valid);
  EXPECT_FALSE(InputValidator::validateApiKey("short").valid);
  EXPECT_FALSE(InputValidator::validateApiKey("has space in it").valid);
  EXPECT_FALSE(InputValidator::validateApiKey("line\nbreak123").valid);
  EXPECT_FALSE(InputValidator::validateApiKey(std::string(513, 'a')).valid);
}

TEST(InputValidatorTest, PatternChecksBoundInputLength) {
  // Must return (rejecting) rather than recurse through std::regex
  std::string huge(200000, '<');
  EXPECT_FALSE(InputValidator::checkForXss(huge).valid);
  EXPECT_FALSE(InputValidator::checkForSqlInjection(huge).valid);
  EXPECT_FALSE(InputValidator::checkForPathTraversal(huge).valid);
  EXPECT_FALSE(
      InputValidator::validateIPAddress(std::string(100000, '1')).valid);
}

TEST(InputValidatorTest, PasswordsPortsAndExchanges) {
  EXPECT_TRUE(InputValidator::validatePassword("Str0ng-Enough").valid);
  EXPECT_FALSE(InputValidator::validatePassword("weak").valid);
  EXPECT_FALSE(InputValidator::validatePassword("alllowercase1!").valid);

  EXPECT_TRUE(InputValidator::validatePort(8080).valid);
  EXPECT_FALSE(InputValidator::validatePort(0).valid);
  EXPECT_FALSE(InputValidator::validatePort(70000).valid);

  EXPECT_TRUE(InputValidator::validateExchangeName("coinbase").valid);
  EXPECT_FALSE(InputValidator::validateExchangeName("coinbase; rm -rf").valid);
}

// ---------------------------------------------------------------------------
// RateLimiter
// ---------------------------------------------------------------------------

TEST(RateLimiterTest, CheckAndRecordEnforcesLimitPerKey) {
  SlidingWindowRateLimiter limiter(
      RateLimitConfig(3, std::chrono::minutes(1), std::chrono::seconds(0)));

  auto first = limiter.checkAndRecord("a");
  EXPECT_TRUE(first.allowed);
  EXPECT_EQ(first.remainingRequests, 2u);
  EXPECT_TRUE(limiter.checkAndRecord("a").allowed);
  auto third = limiter.checkAndRecord("a");
  EXPECT_TRUE(third.allowed);
  EXPECT_EQ(third.remainingRequests, 0u);

  auto fourth = limiter.checkAndRecord("a");
  EXPECT_FALSE(fourth.allowed);
  EXPECT_GT(fourth.retryAfter.count(), 0);

  // Other keys are unaffected
  EXPECT_TRUE(limiter.checkAndRecord("b").allowed);
}

TEST(RateLimiterTest, CheckAloneDoesNotConsumeBudget) {
  SlidingWindowRateLimiter limiter(
      RateLimitConfig(2, std::chrono::minutes(1), std::chrono::seconds(0)));

  for (int i = 0; i < 10; ++i) {
    EXPECT_TRUE(limiter.checkRequest("a").allowed);
  }
  EXPECT_TRUE(limiter.checkAndRecord("a").allowed);
  EXPECT_TRUE(limiter.checkAndRecord("a").allowed);
  EXPECT_FALSE(limiter.checkRequest("a").allowed);
}

TEST(RateLimiterTest, RemainingDoesNotUnderflowWhenNotEnforced) {
  SlidingWindowRateLimiter limiter(RateLimitConfig(
      2, std::chrono::minutes(1), std::chrono::seconds(0), false));

  for (int i = 0; i < 5; ++i) {
    auto result = limiter.checkAndRecord("a");
    EXPECT_TRUE(result.allowed);
    EXPECT_LE(result.remainingRequests, 2u);
  }
  EXPECT_EQ(limiter.checkRequest("a").remainingRequests, 0u);
}

TEST(RateLimiterTest, CooldownBlocksUntilItExpires) {
  // Wide margins: a loaded CI runner can oversleep by a long way
  SlidingWindowRateLimiter limiter(RateLimitConfig(
      1, std::chrono::milliseconds(20), std::chrono::milliseconds(2000)));

  EXPECT_TRUE(limiter.checkAndRecord("a").allowed);
  EXPECT_FALSE(limiter.checkAndRecord("a").allowed);

  // Window has passed but the cooldown has not
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  auto during = limiter.checkAndRecord("a");
  EXPECT_FALSE(during.allowed);
  EXPECT_EQ(during.reason, "In cooldown period");

  std::this_thread::sleep_for(std::chrono::milliseconds(2100));
  EXPECT_TRUE(limiter.checkAndRecord("a").allowed);
}

TEST(RateLimiterTest, SingletonHasDefaultLimitsWithoutInitialize) {
  auto& limiter = RateLimiter::getInstance();
  ASSERT_TRUE(limiter.isEnabled());

  // "auth_login" allows 5 attempts per 15 minutes by default
  const std::string key = "security-tests-unique-key";
  limiter.reset("auth_login", key);
  for (int i = 0; i < 5; ++i) {
    EXPECT_TRUE(limiter.checkAndRecord("auth_login", key).allowed);
  }
  EXPECT_FALSE(limiter.checkAndRecord("auth_login", key).allowed);
  limiter.reset("auth_login", key);
}

TEST(RateLimiterTest, ConcurrentCallersCannotExceedLimit) {
  SlidingWindowRateLimiter limiter(
      RateLimitConfig(100, std::chrono::minutes(1), std::chrono::seconds(0)));

  std::atomic<int> allowed{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 100; ++i) {
        if (limiter.checkAndRecord("shared").allowed) {
          allowed.fetch_add(1);
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(allowed.load(), 100);
}
