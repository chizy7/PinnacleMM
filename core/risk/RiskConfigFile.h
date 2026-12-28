#pragma once

#include "RiskConfig.h"

#include <boost/filesystem.hpp>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace pinnacle {
namespace risk {

/**
 * @brief Resolve a path relative to the project root
 *
 * The documented workflow launches the binary from build/, so the project root
 * is the parent of the working directory in that case, the same as for
 * secure_config.json. An absolute path is returned unchanged.
 */
inline std::string
resolveFromProjectRoot(const std::string& path,
                       const boost::filesystem::path& workingDirectory =
                           boost::filesystem::current_path()) {
  boost::filesystem::path projectRoot = workingDirectory;
  if (projectRoot.filename() == "build") {
    projectRoot = projectRoot.parent_path();
  }
  return boost::filesystem::absolute(path, projectRoot).string();
}

/**
 * @brief Reject risk sections that RiskConfig::fromJson would silently skip
 *
 * A missing section is fine and keeps its defaults.
 */
inline void validateRiskSections(const nlohmann::json& config) {
  if (!config.is_object()) {
    throw std::runtime_error("expected a JSON object");
  }
  const auto riskManagement = config.find("risk_management");
  if (riskManagement == config.end()) {
    return;
  }
  if (!riskManagement->is_object()) {
    throw std::runtime_error("risk_management must be an object");
  }
  const auto perSymbol = riskManagement->find("per_symbol_limits");
  if (perSymbol == riskManagement->end()) {
    return;
  }
  if (!perSymbol->is_array()) {
    throw std::runtime_error("per_symbol_limits must be an array");
  }
  for (const auto& entry : *perSymbol) {
    if (!entry.is_object() || entry.value("symbol", std::string{}).empty()) {
      throw std::runtime_error("per_symbol_limits has an entry without a "
                               "symbol");
    }
  }
}

/**
 * @brief Read the configuration file and its risk settings
 *
 * @throws std::runtime_error if the file cannot be opened, is not a JSON object
 * or has a risk setting of the wrong type. Trading must not start with limits
 * other than the ones the operator asked for.
 */
inline RiskConfig loadRiskConfigFile(const std::string& path) {
  std::ifstream stream(path);
  if (!stream.is_open() || boost::filesystem::is_directory(path)) {
    throw std::runtime_error("Cannot open config file " + path);
  }

  try {
    const nlohmann::json config = nlohmann::json::parse(stream);
    validateRiskSections(config);
    return RiskConfig::fromJson(config);
  } catch (const std::exception& e) {
    throw std::runtime_error("Cannot read config file " + path + ": " +
                             e.what());
  }
}

} // namespace risk
} // namespace pinnacle
