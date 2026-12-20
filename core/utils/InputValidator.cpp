#include "InputValidator.h"
#include <algorithm>
#include <boost/filesystem.hpp>
#include <cctype>
#include <limits>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

namespace pinnacle {
namespace utils {

namespace {
// std::regex backtracks recursively, so matching attacker-sized input can
// exhaust the stack. Nothing legitimate that goes through the pattern checks
// is anywhere near this long.
constexpr size_t kMaxPatternInputLength = 4096;
constexpr size_t kMaxPathLength = 4096;

std::string toLowerAscii(const std::string& input) {
  std::string result = input;
  std::transform(result.begin(), result.end(), result.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return result;
}
} // namespace

// Security patterns initialization
const std::vector<std::regex> InputValidator::SQL_INJECTION_PATTERNS = {
    std::regex(
        R"(\b(union|select|insert|update|delete|drop|alter|exec|execute)\b)",
        std::regex_constants::icase),
    std::regex(R"((\s|^)or\s+\d+\s*=\s*\d+)", std::regex_constants::icase),
    std::regex(R"((\s|^)and\s+\d+\s*=\s*\d+)", std::regex_constants::icase),
    std::regex(R"('(\s|;|$))", std::regex_constants::icase),
    std::regex(R"(--.*$)", std::regex_constants::icase),
    std::regex(R"(/\*.*\*/)", std::regex_constants::icase)};

const std::vector<std::regex> InputValidator::XSS_PATTERNS = {
    std::regex(R"(<script\b[^<]*(?:(?!<\/script>)<[^<]*)*<\/script>)",
               std::regex_constants::icase),
    std::regex(R"(javascript:)", std::regex_constants::icase),
    std::regex(R"(on\w+\s*=)", std::regex_constants::icase),
    std::regex(R"(<iframe\b)", std::regex_constants::icase),
    std::regex(R"(<object\b)", std::regex_constants::icase),
    std::regex(R"(<embed\b)", std::regex_constants::icase)};

ValidationResult
InputValidator::validateString(const std::string& input, size_t minLength,
                               size_t maxLength,
                               const std::string& allowedChars) {
  if (input.length() < minLength) {
    return ValidationResult(false, "String too short (minimum " +
                                       std::to_string(minLength) +
                                       " characters)");
  }

  if (input.length() > maxLength) {
    return ValidationResult(false, "String too long (maximum " +
                                       std::to_string(maxLength) +
                                       " characters)");
  }

  if (!allowedChars.empty() && !containsOnlyAllowedChars(input, allowedChars)) {
    return ValidationResult(false, "String contains invalid characters");
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validateDouble(const std::string& input,
                                                double minValue,
                                                double maxValue) {
  try {
    double value = std::stod(input);

    if (std::isnan(value) || std::isinf(value)) {
      return ValidationResult(false, "Invalid numeric value");
    }

    if (value < minValue || value > maxValue) {
      return ValidationResult(false, "Value out of range [" +
                                         std::to_string(minValue) + ", " +
                                         std::to_string(maxValue) + "]");
    }

    return ValidationResult(true);
  } catch (const std::exception&) {
    return ValidationResult(false, "Invalid numeric format");
  }
}

ValidationResult InputValidator::validateInteger(const std::string& input,
                                                 int minValue, int maxValue) {
  try {
    int value = std::stoi(input);

    if (value < minValue || value > maxValue) {
      return ValidationResult(false, "Value out of range [" +
                                         std::to_string(minValue) + ", " +
                                         std::to_string(maxValue) + "]");
    }

    return ValidationResult(true);
  } catch (const std::exception&) {
    return ValidationResult(false, "Invalid integer format");
  }
}

ValidationResult InputValidator::validateSymbol(const std::string& symbol) {
  if (symbol.empty()) {
    return ValidationResult(false, "Symbol cannot be empty");
  }

  if (symbol.length() > 20) {
    return ValidationResult(false, "Symbol too long (maximum 20 characters)");
  }

  if (!std::isalnum(static_cast<unsigned char>(symbol.front()))) {
    return ValidationResult(false, "Symbol must start with a letter or digit");
  }

  for (char c : symbol) {
    if (!isValidSymbolChar(c)) {
      return ValidationResult(false, "Symbol contains invalid character");
    }
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validatePrice(double price) {
  if (price < 0) {
    return ValidationResult(false, "Price cannot be negative");
  }

  if (std::isnan(price) || std::isinf(price)) {
    return ValidationResult(false, "Invalid price value");
  }

  if (price > 1000000000.0) { // 1 billion limit
    return ValidationResult(false, "Price too high");
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validateQuantity(double quantity) {
  if (quantity <= 0) {
    return ValidationResult(false, "Quantity must be positive");
  }

  if (std::isnan(quantity) || std::isinf(quantity)) {
    return ValidationResult(false, "Invalid quantity value");
  }

  if (quantity > 1000000000.0) { // 1 billion limit
    return ValidationResult(false, "Quantity too high");
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validateOrderId(const std::string& orderId) {
  if (orderId.empty()) {
    return ValidationResult(false, "Order ID cannot be empty");
  }

  if (orderId.length() > 64) {
    return ValidationResult(false, "Order ID too long (maximum 64 characters)");
  }

  // Allow alphanumeric, hyphens, and underscores
  for (char c : orderId) {
    if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') {
      return ValidationResult(false, "Order ID contains invalid character");
    }
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validateUrl(const std::string& url) {
  if (url.empty()) {
    return ValidationResult(false, "URL cannot be empty");
  }

  if (url.length() > 2048) {
    return ValidationResult(false, "URL too long");
  }

  // Basic URL validation
  std::regex urlPattern(
      R"(^https?:\/\/[a-zA-Z0-9\-\.]+\.[a-zA-Z]{2,}(\/.*)?$)");
  if (!std::regex_match(url, urlPattern)) {
    return ValidationResult(false, "Invalid URL format");
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validateIPAddress(const std::string& ip) {
  if (ip.length() > 15) {
    return ValidationResult(false, "Invalid IP address format");
  }

  std::regex ipPattern(R"(^(?:[0-9]{1,3}\.){3}[0-9]{1,3}$)");
  if (!std::regex_match(ip, ipPattern)) {
    return ValidationResult(false, "Invalid IP address format");
  }

  // Validate octets
  size_t pos = 0;
  for (int i = 0; i < 4; ++i) {
    size_t dotPos = ip.find('.', pos);
    if (i == 3)
      dotPos = ip.length();

    std::string octet = ip.substr(pos, dotPos - pos);
    int value = std::stoi(octet);
    if (value < 0 || value > 255) {
      return ValidationResult(false, "IP address octet out of range");
    }

    pos = dotPos + 1;
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validatePort(int port) {
  if (port < 1 || port > 65535) {
    return ValidationResult(false, "Port out of range (1-65535)");
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validateApiKey(const std::string& apiKey) {
  if (apiKey.empty()) {
    return ValidationResult(false, "API key cannot be empty");
  }

  if (apiKey.length() < 8) {
    return ValidationResult(false, "API key too short");
  }

  if (apiKey.length() > 512) {
    return ValidationResult(false, "API key too long");
  }

  // Exchanges issue keys in several shapes (hex, base64 with '+' and '/',
  // path-like key names), so accept any visible ASCII and reject whitespace,
  // control characters and non-ASCII bytes.
  for (char c : apiKey) {
    if (!std::isgraph(static_cast<unsigned char>(c)) ||
        static_cast<unsigned char>(c) > 126) {
      return ValidationResult(false, "API key contains invalid character");
    }
  }

  return ValidationResult(true);
}

ValidationResult
InputValidator::validateExchangeName(const std::string& exchange) {
  auto supportedExchanges = getSupportedExchanges();
  if (supportedExchanges.find(exchange) == supportedExchanges.end()) {
    return ValidationResult(false, "Unsupported exchange: " + exchange);
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validateJson(const std::string& jsonStr) {
  try {
    auto parsed = nlohmann::json::parse(jsonStr);
    (void)parsed; // Suppress unused variable warning
    return ValidationResult(true);
  } catch (const std::exception& e) {
    return ValidationResult(false, "Invalid JSON: " + std::string(e.what()));
  }
}

ValidationResult InputValidator::validateFilePath(const std::string& path,
                                                  bool allowParentRefs) {
  if (path.empty()) {
    return ValidationResult(false, "File path cannot be empty");
  }

  if (path.length() > kMaxPathLength) {
    return ValidationResult(false, "File path too long");
  }

  // Embedded NUL or control characters truncate or corrupt the path once it
  // reaches the C library
  for (char c : path) {
    unsigned char uc = static_cast<unsigned char>(c);
    if (uc < 0x20 || uc == 0x7f) {
      return ValidationResult(false, "File path contains control characters");
    }
  }

  // Paths that come from the operator (command line) may legitimately point
  // outside the working directory; paths from untrusted input may not.
  if (!allowParentRefs) {
    auto traversalResult = checkForPathTraversal(path);
    if (!traversalResult.valid) {
      return traversalResult;
    }
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::validateConfigPath(const std::string& path,
                                                    bool allowParentRefs) {
  auto fileResult = validateFilePath(path, allowParentRefs);
  if (!fileResult.valid) {
    return fileResult;
  }

  // Additional checks for config files
  auto hasExtension = [&path](const std::string& ext) {
    return path.length() >= ext.length() &&
           path.substr(path.length() - ext.length()) == ext;
  };

  if (!hasExtension(".json") && !hasExtension(".conf") &&
      !hasExtension(".config")) {
    return ValidationResult(
        false, "Config file must have .json, .conf, or .config extension");
  }

  return ValidationResult(true);
}

std::string InputValidator::sanitizeString(const std::string& input) {
  std::string result;
  result.reserve(input.length());

  for (char c : input) {
    if (std::isprint(static_cast<unsigned char>(c)) && c != '<' && c != '>' &&
        c != '&' && c != '"' && c != '\'') {
      result += c;
    } else {
      result += '_'; // Replace suspicious characters
    }
  }

  return result;
}

std::string InputValidator::sanitizeFilePath(const std::string& path) {
  std::string result = path;

  if (result.length() > kMaxPathLength) {
    result.resize(kMaxPathLength);
  }

  // Remove any path traversal attempts. Repeat until nothing changes:
  // removing ".." from "..../" would otherwise leave a new "../" behind.
  size_t pos;
  while ((pos = result.find("..")) != std::string::npos) {
    size_t len = 2;
    if (pos + 2 < result.size() &&
        (result[pos + 2] == '/' || result[pos + 2] == '\\')) {
      len = 3;
    }
    result.erase(pos, len);
  }

  // Remove null bytes
  result.erase(std::remove(result.begin(), result.end(), '\0'), result.end());

  return result;
}

std::string InputValidator::sanitizeSymbol(const std::string& symbol) {
  std::string result;
  result.reserve(symbol.length());

  for (char c : symbol) {
    if (isValidSymbolChar(c)) {
      result += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
  }

  return result;
}

ValidationResult InputValidator::validatePassword(const std::string& password) {
  if (password.length() < 8) {
    return ValidationResult(false,
                            "Password must be at least 8 characters long");
  }

  if (password.length() > 128) {
    return ValidationResult(false,
                            "Password too long (maximum 128 characters)");
  }

  bool hasUpper = false, hasLower = false, hasDigit = false, hasSpecial = false;

  for (char c : password) {
    unsigned char uc = static_cast<unsigned char>(c);
    if (std::isupper(uc))
      hasUpper = true;
    else if (std::islower(uc))
      hasLower = true;
    else if (std::isdigit(uc))
      hasDigit = true;
    else if (std::ispunct(uc))
      hasSpecial = true;
  }

  if (!(hasUpper && hasLower && hasDigit && hasSpecial)) {
    return ValidationResult(false, "Password must contain uppercase, "
                                   "lowercase, digit, and special character");
  }

  return ValidationResult(true);
}

ValidationResult
InputValidator::checkForSqlInjection(const std::string& input) {
  if (input.length() > kMaxPatternInputLength) {
    return ValidationResult(false, "Input too long");
  }

  for (const auto& pattern : SQL_INJECTION_PATTERNS) {
    if (std::regex_search(input, pattern)) {
      spdlog::warn("Potential SQL injection attempt detected: {}",
                   input.substr(0, 50));
      return ValidationResult(
          false, "Input contains potentially malicious SQL patterns");
    }
  }

  return ValidationResult(true);
}

ValidationResult InputValidator::checkForXss(const std::string& input) {
  if (input.length() > kMaxPatternInputLength) {
    return ValidationResult(false, "Input too long");
  }

  for (const auto& pattern : XSS_PATTERNS) {
    if (std::regex_search(input, pattern)) {
      spdlog::warn("Potential XSS attempt detected: {}", input.substr(0, 50));
      return ValidationResult(
          false, "Input contains potentially malicious script patterns");
    }
  }

  return ValidationResult(true);
}

ValidationResult
InputValidator::checkForPathTraversal(const std::string& path) {
  const ValidationResult rejected(false,
                                  "Path contains potential traversal patterns");

  if (path.length() > kMaxPathLength || path.find('\0') != std::string::npos) {
    return rejected;
  }

  // Encoded dots or separators have no business in a path that is about to be
  // used on the filesystem; they only appear when a caller forgot to decode.
  const std::string lower = toLowerAscii(path);
  for (const char* encoded : {"%2e", "%2f", "%5c", "%25"}) {
    if (lower.find(encoded) != std::string::npos) {
      spdlog::warn("Potential path traversal attempt detected");
      return rejected;
    }
  }

  // Any ".." component, with either separator, including a trailing one
  size_t start = 0;
  while (start <= path.size()) {
    size_t end = path.find_first_of("/\\", start);
    if (end == std::string::npos) {
      end = path.size();
    }
    if (path.compare(start, end - start, "..") == 0) {
      spdlog::warn("Potential path traversal attempt detected");
      return rejected;
    }
    start = end + 1;
  }

  return ValidationResult(true);
}

// Private helper functions
bool InputValidator::containsOnlyAllowedChars(const std::string& input,
                                              const std::string& allowed) {
  for (char c : input) {
    if (allowed.find(c) == std::string::npos) {
      return false;
    }
  }
  return true;
}

bool InputValidator::isValidSymbolChar(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' ||
         c == '/';
}

std::unordered_set<std::string> InputValidator::getSupportedExchanges() {
  return {"coinbase", "kraken", "binance",
          "bitstamp", "gemini", "interactive_brokers",
          "oanda",    "fxcm",   "simulator"};
}

} // namespace utils
} // namespace pinnacle
