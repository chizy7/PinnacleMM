#pragma once

#include "SecureConfig.h"

#include <functional>
#include <string>

namespace pinnacle {
namespace utils {

// Asks the operator for a password. Receives the prompt, returns the input.
using PasswordPrompt = std::function<std::string(const std::string&)>;

/**
 * @brief Whether an encrypted credential store exists at the path
 *
 * @throws boost::filesystem::filesystem_error if this cannot be determined
 */
bool credentialStoreExists(const std::string& path);

/**
 * @brief Open the credential store for changes, or prepare a new one
 *
 * An existing store is loaded with the entered password, so that saving it
 * again keeps every entry that was not changed. For a new store the password
 * must be strong and is asked for twice. Nothing is written to disk.
 *
 * @param path Path of the encrypted store
 * @param prompt Asks for a password
 * @param config Receives the entries of an existing store
 * @param masterPassword Receives the password to save the store with
 * @param error Receives the reason if the store cannot be opened
 * @return true if the store can be changed and saved
 */
bool openCredentialStore(const std::string& path, const PasswordPrompt& prompt,
                         SecureConfig& config, std::string& masterPassword,
                         std::string& error);

} // namespace utils
} // namespace pinnacle
