#pragma once

#include <cmath>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace pinnacle {
namespace exchange {

/**
 * @struct SimulatorConfig
 * @brief Parameters of the simulated market
 */
struct SimulatorConfig {
  struct Participant {
    std::string type;      // "taker", "maker", "arbitrageur" or "noise"
    double frequency{1.0}; // actions per minute
    double volumeRatio{0.0};
  };

  double volatility{0.2}; // 0.0-1.0, scales the random price steps
  double drift{0.0};      // -1.0 to 1.0
  double tickSize{0.01};
  double defaultStartPrice{10000.0};
  // Price a symbol starts at while its order book is empty
  std::unordered_map<std::string, double> startPrices;
  std::vector<Participant> participants{{"taker", 10.0, 0.3},
                                        {"maker", 20.0, 0.4},
                                        {"noise", 5.0, 0.1},
                                        {"arbitrageur", 2.0, 0.2}};

  double startPriceFor(const std::string& symbol) const {
    auto it = startPrices.find(symbol);
    return it != startPrices.end() ? it->second : defaultStartPrice;
  }

  // Throws std::runtime_error if a value is unusable
  void validate() const {
    auto positive = [](double v) { return std::isfinite(v) && v > 0.0; };
    if (!(volatility >= 0.0 && volatility <= 1.0)) {
      throw std::runtime_error("volatility must be between 0.0 and 1.0");
    }
    if (!(drift >= -1.0 && drift <= 1.0)) {
      throw std::runtime_error("drift must be between -1.0 and 1.0");
    }
    if (!positive(tickSize)) {
      throw std::runtime_error("tickSize must be greater than 0");
    }
    if (!positive(defaultStartPrice)) {
      throw std::runtime_error("defaultStartPrice must be greater than 0");
    }
    for (const auto& [symbol, price] : startPrices) {
      if (!positive(price)) {
        throw std::runtime_error("startPrices." + symbol +
                                 " must be greater than 0");
      }
    }
    for (const auto& participant : participants) {
      if (!positive(participant.frequency)) {
        throw std::runtime_error("the frequency of a participant must be "
                                 "greater than 0");
      }
    }
  }

  // Reads the "simulator" object. Missing keys keep their default.
  static SimulatorConfig fromJson(const nlohmann::json& j) {
    SimulatorConfig config;
    config.volatility = j.value("volatility", config.volatility);
    config.drift = j.value("drift", config.drift);
    config.tickSize = j.value("tickSize", config.tickSize);
    config.defaultStartPrice =
        j.value("defaultStartPrice", config.defaultStartPrice);
    config.startPrices = j.value("startPrices", config.startPrices);
    if (j.contains("participants")) {
      config.participants.clear();
      for (const auto& entry : j.at("participants")) {
        config.participants.push_back({entry.at("type").get<std::string>(),
                                       entry.at("frequency").get<double>(),
                                       entry.at("volumeRatio").get<double>()});
      }
    }
    config.validate();
    return config;
  }
};

/**
 * @brief Load exchange.simulator from a configuration file
 *
 * A file without that section gives the defaults.
 *
 * @throws std::runtime_error if the file cannot be read or a value is unusable
 */
inline SimulatorConfig loadSimulatorConfigFile(const std::string& filename) {
  std::ifstream file(filename);
  if (!file.is_open()) {
    throw std::runtime_error("Cannot open " + filename);
  }
  try {
    const nlohmann::json j = nlohmann::json::parse(file);
    if (!j.contains("exchange") || !j.at("exchange").contains("simulator")) {
      return SimulatorConfig{};
    }
    return SimulatorConfig::fromJson(j.at("exchange").at("simulator"));
  } catch (const std::exception& e) {
    throw std::runtime_error("Invalid exchange.simulator settings in " +
                             filename + ": " + e.what());
  }
}

} // namespace exchange
} // namespace pinnacle
