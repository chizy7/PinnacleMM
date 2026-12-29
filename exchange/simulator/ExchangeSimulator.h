#pragma once

#include "../../core/orderbook/OrderBook.h"
#include "MarketDataFeed.h"
#include "SimulatorConfig.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace pinnacle {
namespace exchange {

/**
 * @class ExchangeSimulator
 * @brief Simulates an exchange for testing strategies
 */
class ExchangeSimulator {
public:
  /**
   * @brief Constructor
   *
   * @param orderBook Reference to the order book
   */
  explicit ExchangeSimulator(std::shared_ptr<OrderBook> orderBook);

  /**
   * @brief Destructor
   */
  ~ExchangeSimulator();

  /**
   * @brief Start the simulator
   *
   * @return true if the simulator was started successfully, false otherwise
   */
  bool start();

  /**
   * @brief Stop the simulator
   *
   * @return true if the simulator was stopped successfully, false otherwise
   */
  bool stop();

  /**
   * @brief Check if the simulator is running
   *
   * @return true if the simulator is running, false otherwise
   */
  bool isRunning() const;

  /**
   * @brief Set the market data feed
   *
   * @param marketDataFeed Reference to the market data feed
   */
  void setMarketDataFeed(std::shared_ptr<MarketDataFeed> marketDataFeed);

  /**
   * @brief Apply a configuration, replacing the market participants
   *
   * @param config Market parameters
   * @return true if applied, false if the simulator is running
   * @throws std::runtime_error if a value is unusable
   */
  bool configure(const SimulatorConfig& config);

  /**
   * @brief Get the last simulated price
   */
  double getLastPrice() const {
    return m_lastPrice.load(std::memory_order_relaxed);
  }

  /**
   * @brief Set the volatility of the simulated market
   *
   * Scales the random price steps. At 0.0 the price only follows the drift.
   *
   * @param volatility Volatility value (0.0-1.0, where 1.0 is high volatility)
   */
  void setVolatility(double volatility) {
    if (volatility < 0.0 || volatility > 1.0) {
      throw std::out_of_range("Volatility must be between 0.0 and 1.0");
    }
    m_volatility = volatility;
  }

  /**
   * @brief Set the drift of the simulated market
   *
   * @param drift Drift value (-1.0 to 1.0, where positive values indicate
   * upward drift)
   */
  void setDrift(double drift) {
    if (drift < -1.0 || drift > 1.0) {
      throw std::out_of_range("Drift must be between -1.0 and 1.0");
    }
    m_drift = drift;
  }

  /**
   * @brief Set the tick size for price movements
   *
   * @param tickSize Minimum price movement
   */
  void setTickSize(double tickSize) {
    if (tickSize <= 0.0) {
      throw std::out_of_range("Tick size must be positive");
    }
    m_tickSize = tickSize;
  }

  /**
   * @brief Add a simulated market participant
   *
   * @param type Participant type ("taker", "maker", "arbitrageur", "noise")
   * @param frequency Activity frequency (trades per minute)
   * @param volumeRatio Ratio of market volume (0.0-1.0)
   */
  void addMarketParticipant(const std::string& type, double frequency,
                            double volumeRatio);

private:
  // Core components
  std::shared_ptr<OrderBook> m_orderBook;
  std::shared_ptr<MarketDataFeed> m_marketDataFeed;

  // Simulator state
  std::atomic<bool> m_isRunning{false};
  std::atomic<bool> m_shouldStop{false};

  // Simulator threads
  std::thread m_mainThread;
  std::thread m_marketDataThread;
  std::thread m_participantThread;

  // Market parameters
  // Atomic because the simulator threads and the setters share them
  std::atomic<double> m_volatility{0.2};
  std::atomic<double> m_drift{0.0};
  std::atomic<double> m_tickSize{0.01};
  std::atomic<double> m_lastPrice{10000.0};

  // Random number generation: one generator per thread
  std::mt19937 m_priceRng;       // main loop only
  std::mt19937 m_participantRng; // guarded by m_participantsMutex
  std::normal_distribution<double> m_priceDistribution; // main loop only

  std::atomic<uint64_t> m_nextOrderNumber{0};

  // Market participants
  struct MarketParticipant {
    std::string type;
    double frequency;
    double volumeRatio;
    std::exponential_distribution<double> activityDistribution;
    uint64_t nextActivityTime;
  };

  std::vector<MarketParticipant> m_participants;
  std::mutex m_participantsMutex;

  // Internal implementation
  void mainLoop();
  void marketDataLoop();
  void participantLoop();

  void seedOrderBook();
  void simulateMarketOrder(OrderSide side, double quantity);
  void simulateLimitOrder(OrderSide side, double price, double quantity);
  void simulateOrderCancellation();
  void updateMarketPrice();

  double generatePriceChange(double currentPrice);
  double roundToTickSize(double price) const;

  // Generate unique order ID
  std::string generateOrderId();
};

} // namespace exchange
} // namespace pinnacle
