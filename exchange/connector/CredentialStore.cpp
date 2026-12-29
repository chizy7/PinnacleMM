#include "CredentialStore.h"

#include "../../core/utils/InputValidator.h"

#include <boost/filesystem.hpp>

namespace pinnacle {
namespace utils {

bool credentialStoreExists(const std::string& path) {
  return boost::filesystem::exists(path);
}

bool openCredentialStore(const std::string& path, const PasswordPrompt& prompt,
                         SecureConfig& config, std::string& masterPassword,
                         std::string& error, bool repeatNew) {
  auto fail = [&](const std::string& reason) {
    SecureConfig::secureWipe(masterPassword);
    error = reason;
    return false;
  };

  bool exists = false;
  try {
    exists = credentialStoreExists(path);
  } catch (const boost::filesystem::filesystem_error& e) {
    return fail(std::string("Cannot access the credential store: ") + e.what());
  }

  if (exists) {
    masterPassword =
        prompt("Enter the master password of the existing credential store: ");
    if (masterPassword.empty()) {
      return fail("Master password cannot be empty");
    }
    if (!config.loadFromFile(path, masterPassword)) {
      return fail("Cannot open " + path +
                  ": wrong master password or damaged file. The file was not "
                  "changed.");
    }
    return true;
  }

  masterPassword = prompt(
      "Create a master password (used to encrypt all API credentials): ");
  if (masterPassword.empty()) {
    return fail("Master password cannot be empty");
  }

  // The master password is the only thing protecting the stored API keys
  // against offline guessing if the file is copied, so require a strong one.
  const auto check = InputValidator::validatePassword(masterPassword);
  if (!check.valid) {
    return fail(check.errorMessage);
  }

  if (!repeatNew) {
    return true;
  }

  // A typing error here would encrypt the store with an unknown password
  std::string repeated = prompt("Repeat the master password: ");
  const bool same = repeated == masterPassword;
  SecureConfig::secureWipe(repeated);
  if (!same) {
    return fail("The passwords do not match");
  }
  return true;
}

} // namespace utils
} // namespace pinnacle
