#include "ExchangeSimulator.h"
#include "../../core/utils/TimeUtils.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>

namespace pinnacle {
namespace exchange {

namespace {

// Orders of the simulator carry this prefix, so that it never cancels an order
// that somebody else placed in the shared book
const std::string kOrderIdPrefix = "sim-";

// Standard deviation of a price step at full volatility, as a share of the
// price. The default volatility of 0.2 gives 0.1%.
constexpr double kStepAtFullVolatility = 0.005;
// Price step per unit of drift, as a share of the price
constexpr double kStepPerDrift = 0.00002;

// The first orders in an empty book
constexpr int kSeedLevels = 5;
constexpr double kSeedSpacing = 0.0005; // as a share of the price
constexpr double kSeedQuantity = 1.0;

} // namespace

ExchangeSimulator::ExchangeSimulator(std::shared_ptr<OrderBook> orderBook)
    : m_orderBook(orderBook), m_priceRng(std::random_device()()),
      m_participantRng(std::random_device()()), m_priceDistribution(0.0, 1.0) {
  configure(SimulatorConfig{});
}

bool ExchangeSimulator::configure(const SimulatorConfig& config) {
  if (m_isRunning.load(std::memory_order_acquire)) {
    return false;
  }
  config.validate();

  m_volatility = config.volatility;
  m_drift = config.drift;
  m_tickSize = config.tickSize;

  // The start price only matters until the book has a price of its own
  if (m_orderBook) {
    const double midPrice = m_orderBook->getMidPrice();
    m_lastPrice = midPrice > 0 ? midPrice
                               : config.startPriceFor(m_orderBook->getSymbol());
  }

  {
    std::lock_guard<std::mutex> lock(m_participantsMutex);
    m_participants.clear();
  }
  for (const auto& participant : config.participants) {
    addMarketParticipant(participant.type, participant.frequency,
                         participant.volumeRatio);
  }
  return true;
}

ExchangeSimulator::~ExchangeSimulator() {
  // Ensure simulator is stopped
  stop();
}

bool ExchangeSimulator::start() {
  // Check if already running
  if (m_isRunning.load(std::memory_order_acquire)) {
    return false;
  }

  // Reset stop flag
  m_shouldStop.store(false, std::memory_order_release);

  seedOrderBook();

  // Start threads
  m_mainThread = std::thread(&ExchangeSimulator::mainLoop, this);
  m_participantThread = std::thread(&ExchangeSimulator::participantLoop, this);

  // If we have a market data feed, start the market data thread
  if (m_marketDataFeed) {
    m_marketDataThread = std::thread(&ExchangeSimulator::marketDataLoop, this);
    m_marketDataFeed->start();
  }

  // Mark as running
  m_isRunning.store(true, std::memory_order_release);

  return true;
}

bool ExchangeSimulator::stop() {
  // Check if already stopped
  if (!m_isRunning.load(std::memory_order_acquire)) {
    return false;
  }

  // Set stop flag
  m_shouldStop.store(true, std::memory_order_release);

  // Join threads
  if (m_mainThread.joinable()) {
    m_mainThread.join();
  }

  if (m_participantThread.joinable()) {
    m_participantThread.join();
  }

  // Stop market data feed
  if (m_marketDataFeed && m_marketDataFeed->isRunning()) {
    m_marketDataFeed->stop();
  }

  // Join the thread even if the feed was already stopped: destroying a joinable
  // thread ends the program
  if (m_marketDataThread.joinable()) {
    m_marketDataThread.join();
  }

  // Mark as stopped
  m_isRunning.store(false, std::memory_order_release);

  return true;
}

bool ExchangeSimulator::isRunning() const {
  return m_isRunning.load(std::memory_order_acquire);
}

void ExchangeSimulator::setMarketDataFeed(
    std::shared_ptr<MarketDataFeed> marketDataFeed) {
  // Only allow setting market data feed when not running
  if (!m_isRunning.load(std::memory_order_acquire)) {
    m_marketDataFeed = marketDataFeed;
  }
}

void ExchangeSimulator::addMarketParticipant(const std::string& type,
                                             double frequency,
                                             double volumeRatio) {
  // Lock for thread safety
  std::lock_guard<std::mutex> lock(m_participantsMutex);

  // Create participant
  MarketParticipant participant;
  participant.type = type;
  participant.frequency = std::max(0.1, frequency);
  participant.volumeRatio = std::max(0.0, std::min(volumeRatio, 1.0));

  // Configure activity distribution (exponential with mean = 1/frequency
  // minutes)
  participant.activityDistribution =
      std::exponential_distribution<double>(participant.frequency / 60.0);

  // Set initial activity time
  participant.nextActivityTime =
      utils::TimeUtils::getCurrentSeconds() +
      static_cast<uint64_t>(participant.activityDistribution(m_participantRng));

  // Add to participants list
  m_participants.push_back(participant);
}

void ExchangeSimulator::mainLoop() {
  // Main simulator loop
  while (!m_shouldStop.load(std::memory_order_acquire)) {
    // Update market price
    updateMarketPrice();

    // Sleep for a short interval
    utils::TimeUtils::sleepForMillis(100);
  }
}

void ExchangeSimulator::marketDataLoop() {
  // Market data loop
  while (!m_shouldStop.load(std::memory_order_acquire) && m_marketDataFeed) {
    // Get current order book state
    if (m_orderBook) {
      std::shared_ptr<OrderBookSnapshot> snapshot = m_orderBook->getSnapshot();

      if (snapshot) {
        // Create order book update
        OrderBookUpdate update;
        update.symbol = m_orderBook->getSymbol();
        update.timestamp = utils::TimeUtils::getCurrentNanos();

        // Extract bids and asks
        const auto& bids = snapshot->getBids();
        const auto& asks = snapshot->getAsks();

        // Add bids to update
        for (const auto& level : bids) {
          update.bids.emplace_back(level.price, level.totalQuantity);
        }

        // Add asks to update
        for (const auto& level : asks) {
          update.asks.emplace_back(level.price, level.totalQuantity);
        }

        // Publish update
        m_marketDataFeed->publishOrderBookUpdate(update);
      }
    }

    // Sleep for a short interval
    utils::TimeUtils::sleepForMillis(500);
  }
}

void ExchangeSimulator::participantLoop() {
  // Participant activity loop
  while (!m_shouldStop.load(std::memory_order_acquire)) {
    uint64_t currentTime = utils::TimeUtils::getCurrentSeconds();

    // Lock for thread safety, but not while sleeping
    std::unique_lock<std::mutex> lock(m_participantsMutex);

    // Check each participant
    for (auto& participant : m_participants) {
      // Check if it's time for activity
      if (currentTime >= participant.nextActivityTime) {
        // Perform activity based on participant type
        if (participant.type == "taker") {
          // Takers submit market orders
          double quantity = 0.01 + (0.1 * participant.volumeRatio *
                                    (m_participantRng() % 10) / 10.0);
          OrderSide side =
              (m_participantRng() % 2 == 0) ? OrderSide::BUY : OrderSide::SELL;
          simulateMarketOrder(side, quantity);
        } else if (participant.type == "maker") {
          // Makers submit limit orders
          double quantity = 0.01 + (0.2 * participant.volumeRatio *
                                    (m_participantRng() % 10) / 10.0);
          OrderSide side =
              (m_participantRng() % 2 == 0) ? OrderSide::BUY : OrderSide::SELL;
          double priceOffset = m_tickSize * (1 + m_participantRng() % 5);
          double price;

          if (side == OrderSide::BUY) {
            price = m_lastPrice - priceOffset;
          } else {
            price = m_lastPrice + priceOffset;
          }

          simulateLimitOrder(side, roundToTickSize(price), quantity);
        } else if (participant.type == "arbitrageur") {
          // Arbitrageurs look for imbalances
          double imbalance =
              m_orderBook ? m_orderBook->calculateOrderBookImbalance(5) : 0.0;

          if (std::abs(imbalance) > 0.3) {
            // Trade against the imbalance
            OrderSide side = (imbalance > 0) ? OrderSide::SELL : OrderSide::BUY;
            double quantity = 0.05 + (0.2 * participant.volumeRatio *
                                      (m_participantRng() % 10) / 10.0);
            simulateMarketOrder(side, quantity);
          }
        } else if (participant.type == "noise") {
          // Noise traders randomly cancel orders or submit small orders
          if (m_participantRng() % 3 == 0) {
            simulateOrderCancellation();
          } else {
            double quantity = 0.001 + (0.01 * (m_participantRng() % 10) / 10.0);
            OrderSide side = (m_participantRng() % 2 == 0) ? OrderSide::BUY
                                                           : OrderSide::SELL;

            if (m_participantRng() % 2 == 0) {
              simulateMarketOrder(side, quantity);
            } else {
              double priceOffset = m_tickSize * (1 + m_participantRng() % 10);
              double price;

              if (side == OrderSide::BUY) {
                price = m_lastPrice - priceOffset;
              } else {
                price = m_lastPrice + priceOffset;
              }

              simulateLimitOrder(side, roundToTickSize(price), quantity);
            }
          }
        }

        // Schedule next activity
        participant.nextActivityTime =
            currentTime +
            static_cast<uint64_t>(
                participant.activityDistribution(m_participantRng));
      }
    }
    lock.unlock();

    // Sleep for a short interval
    utils::TimeUtils::sleepForMillis(100);
  }
}

void ExchangeSimulator::seedOrderBook() {
  if (!m_orderBook || m_orderBook->getOrderCount() > 0) {
    return;
  }

  const double startPrice = m_lastPrice;
  const double tickSize = m_tickSize;
  const double spacing = std::max(tickSize, startPrice * kSeedSpacing);
  for (int level = 1; level <= kSeedLevels; ++level) {
    const double bid = roundToTickSize(startPrice - level * spacing);
    if (bid > 0.0) {
      simulateLimitOrder(OrderSide::BUY, bid, kSeedQuantity);
    }
    simulateLimitOrder(OrderSide::SELL,
                       roundToTickSize(startPrice + level * spacing),
                       kSeedQuantity);
  }
}

void ExchangeSimulator::simulateMarketOrder(OrderSide side, double quantity) {
  if (!m_orderBook) {
    return;
  }

  // Execute market order
  std::vector<std::pair<std::string, double>> fills;
  std::vector<double> fillPrices;
  double executedQuantity =
      m_orderBook->executeMarketOrder(side, quantity, fills, &fillPrices);

  // Update last price if there was a fill
  if (!fills.empty() && executedQuantity > 0) {
    // Calculate volume-weighted price
    double volumeWeightedPrice = 0.0;
    double totalVolume = 0.0;

    for (size_t i = 0; i < fills.size(); ++i) {
      volumeWeightedPrice += fillPrices[i] * fills[i].second;
      totalVolume += fills[i].second;
    }

    if (totalVolume > 0) {
      volumeWeightedPrice /= totalVolume;
      m_lastPrice = volumeWeightedPrice;
    }

    // Publish market update if market data feed is available
    if (m_marketDataFeed) {
      MarketUpdate update;
      update.symbol = m_orderBook->getSymbol();
      update.price = volumeWeightedPrice;
      update.volume = executedQuantity;
      update.timestamp = utils::TimeUtils::getCurrentNanos();
      update.isBuy = (side == OrderSide::BUY);

      m_marketDataFeed->publishMarketUpdate(update);
    }
  }
}

void ExchangeSimulator::simulateLimitOrder(OrderSide side, double price,
                                           double quantity) {
  if (!m_orderBook) {
    return;
  }

  // Generate order ID
  std::string orderId = generateOrderId();

  // Create and add order
  auto order = std::make_shared<Order>(orderId, m_orderBook->getSymbol(), side,
                                       OrderType::LIMIT, price, quantity,
                                       utils::TimeUtils::getCurrentNanos());

  m_orderBook->addOrder(order);
}

void ExchangeSimulator::simulateOrderCancellation() {
  if (!m_orderBook) {
    return;
  }

  // Get all orders
  auto snapshot = m_orderBook->getSnapshot();
  if (!snapshot) {
    return;
  }

  // Combine bids and asks. Only orders of the simulator: the book also holds
  // the quotes of the strategy.
  std::vector<std::string> orderIds;
  auto addSimulatedOrder = [&orderIds](const std::shared_ptr<Order>& order) {
    if (order->getOrderId().rfind(kOrderIdPrefix, 0) == 0) {
      orderIds.push_back(order->getOrderId());
    }
  };

  // Add bid orders
  for (const auto& level : snapshot->getBids()) {
    for (const auto& order : level.orders) {
      addSimulatedOrder(order);
    }
  }

  // Add ask orders
  for (const auto& level : snapshot->getAsks()) {
    for (const auto& order : level.orders) {
      addSimulatedOrder(order);
    }
  }

  // Select random order to cancel
  if (!orderIds.empty()) {
    size_t index = m_participantRng() % orderIds.size();
    m_orderBook->cancelOrder(orderIds[index]);
  }
}

void ExchangeSimulator::updateMarketPrice() {
  // Get current mid price from order book if available
  double currentPrice = m_lastPrice;
  if (m_orderBook) {
    double midPrice = m_orderBook->getMidPrice();
    if (midPrice > 0) {
      currentPrice = midPrice;
    }
  }

  // Generate price change
  double priceChange = generatePriceChange(currentPrice);

  // Apply price change and ensure the price is positive
  m_lastPrice =
      std::max(m_tickSize.load(), roundToTickSize(currentPrice + priceChange));
}

double ExchangeSimulator::generatePriceChange(double currentPrice) {
  // The volatility scales the random part and the drift moves the price
  // independently of it
  const double noise =
      m_priceDistribution(m_priceRng) * m_volatility * kStepAtFullVolatility;
  const double drift = m_drift * kStepPerDrift;

  return currentPrice * (noise + drift);
}

double ExchangeSimulator::roundToTickSize(double price) const {
  const double tickSize = m_tickSize;
  return std::round(price / tickSize) * tickSize;
}

std::string ExchangeSimulator::generateOrderId() {
  // Generate a unique order ID
  std::ostringstream oss;
  oss << kOrderIdPrefix << utils::TimeUtils::getCurrentNanos() << "-"
      << m_nextOrderNumber.fetch_add(1, std::memory_order_relaxed);
  return oss.str();
}

} // namespace exchange
} // namespace pinnacle
