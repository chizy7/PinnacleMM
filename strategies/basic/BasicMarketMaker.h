#pragma once

#include "../../core/orderbook/OrderBook.h"
#include "../../core/risk/CircuitBreaker.h"
#include "../../core/risk/RiskManager.h"
#include "../../core/utils/AuditLogger.h"
#include "../../core/utils/JsonLogger.h"
#include "../../core/utils/LockFreeQueue.h"
#include "../../exchange/simulator/MarketDataFeed.h"
#include "../analytics/MarketRegimeDetector.h"
#include "../config/StrategyConfig.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace pinnacle {
namespace strategy {

/**
 * @class BasicMarketMaker
 * @brief Implements a basic market making strategy with dynamic spread
 * adjustment
 */
class BasicMarketMaker {
public:
  /**
   * @brief Constructor
   *
   * @param symbol Trading symbol
   * @param config Strategy configuration
   */
  BasicMarketMaker(const std::string& symbol, const StrategyConfig& config);

  /**
   * @brief Destructor
   */
  virtual ~BasicMarketMaker();

  /**
   * @brief Initialize the strategy
   *
   * @param orderBook Reference to the order book
   * @return true if initialization was successful, false otherwise
   */
  bool initialize(std::shared_ptr<OrderBook> orderBook);

  /**
   * @brief Start the strategy
   *
   * @return true if the strategy was started successfully, false otherwise
   */
  bool start();

  /**
   * @brief Stop the strategy
   *
   * @return true if the strategy was stopped successfully, false otherwise
   */
  bool stop();

  /**
   * @brief Check if the strategy is running
   *
   * @return true if the strategy is running, false otherwise
   */
  bool isRunning() const;

  /**
   * @brief Handle order book updates
   *
   * @param orderBook Reference to the updated order book
   */
  void onOrderBookUpdate(const OrderBook& orderBook);

  /**
   * @brief Handle trade notifications
   *
   * @param symbol Trading symbol
   * @param price Trade price
   * @param quantity Trade quantity
   * @param side Trade side (buy or sell)
   * @param timestamp Trade timestamp
   */
  void onTrade(const std::string& symbol, double price, double quantity,
               OrderSide side, uint64_t timestamp);

  /**
   * @brief Handle order status updates
   *
   * @param orderId Order ID
   * @param status New order status
   * @param filledQuantity Filled quantity
   * @param timestamp Update timestamp
   */
  void onOrderUpdate(const std::string& orderId, OrderStatus status,
                     double filledQuantity, uint64_t timestamp);

  /**
   * @brief Handle market update notifications (ticker data)
   *
   * @param update Market update containing price, volume, bid/ask data
   */
  void onMarketUpdate(const pinnacle::exchange::MarketUpdate& update);

  /**
   * @brief Feed a backtest market-data tick into the strategy.
   *
   * Updates the strategy's view of the market and regenerates the set of
   * quotes it would like to place. Intended for synchronous driving from
   * BacktestEngine; the strategy's worker thread is not required to be
   * running.
   */
  virtual void
  updateMarketData(const pinnacle::analytics::MarketDataPoint& data);

  /**
   * @brief Pull (and clear) the set of orders the strategy wants to submit
   *        based on the most recent updateMarketData call.
   */
  std::vector<std::shared_ptr<Order>> getPendingOrders();

  /**
   * @brief Notify the strategy that one of its pending orders was filled in
   *        backtest. Updates position and fill statistics.
   */
  void onBacktestFill(OrderSide side, double price, double quantity,
                      uint64_t timestamp);

  /**
   * @brief Get the current strategy statistics
   *
   * @return String representation of the strategy statistics
   */
  std::string getStatistics() const;

  /**
   * @brief Get the number of orders the strategy currently tracks
   *
   * @return Number of orders placed and not yet canceled or completed
   */
  size_t getActiveOrderCount() const;

  /**
   * @brief Get the current position
   *
   * @return Current position (positive for long, negative for short)
   */
  double getPosition() const;

  /**
   * @brief Get the current profit and loss
   *
   * @return Current profit and loss
   */
  double getPnL() const;

  /**
   * @brief Get the number of fills received since the strategy was created
   *
   * @return Count of filled orders (live and backtest fills)
   */
  uint64_t getFilledOrderCount() const;

  /**
   * @brief Update the strategy configuration
   *
   * @param config New strategy configuration
   * @return true if the configuration was updated successfully, false otherwise
   */
  bool updateConfig(const StrategyConfig& config);

  /**
   * @brief Set JSON logger for structured data export
   *
   * @param jsonLogger Shared pointer to JsonLogger instance
   */
  void setJsonLogger(std::shared_ptr<utils::JsonLogger> jsonLogger);

protected:
  // Strategy identification
  std::string m_symbol;
  StrategyConfig m_config;

  // Order book reference
  std::shared_ptr<OrderBook> m_orderBook;

  // Virtual methods that can be overridden
  virtual double calculateTargetSpread() const;

private:
  // Strategy state
  std::atomic<bool> m_isRunning{false};
  std::atomic<bool> m_shouldStop{false};
  std::thread m_strategyThread;

  // Position and PnL tracking
  std::atomic<double> m_position{0.0};
  std::atomic<double> m_pnl{0.0};

  // Order tracking
  struct OrderInfo {
    std::string orderId;
    OrderSide side;
    double price;
    double quantity;
    double filledQuantity;
    OrderStatus status;
    uint64_t timestamp;
    bool countedAsCanceled{false};
  };

  // Trade and order update structs
  struct TradeInfo {
    std::string symbol;
    double price;
    double quantity;
    OrderSide side;
    uint64_t timestamp;
  };

  struct OrderUpdateInfo {
    std::string orderId;
    OrderStatus status;
    double filledQuantity;
    uint64_t timestamp;
  };

  std::unordered_map<std::string, OrderInfo> m_activeOrders;

  // Orders that cancelAllOrders took out of m_activeOrders. A fill that
  // happened before the cancel can arrive after it and still has to change the
  // position, so they are kept for a while. The queue holds the time and the ID
  // of each, oldest first.
  static constexpr uint64_t CANCELED_ORDER_RETENTION_NS = 60000000000ULL;
  std::unordered_map<std::string, OrderInfo> m_canceledOrders;
  std::deque<std::pair<uint64_t, std::string>> m_canceledOrderQueue;
  mutable std::mutex m_ordersMutex; // guards all three

  // Statistics
  struct Statistics {
    uint64_t quoteUpdateCount{0};
    uint64_t orderPlacedCount{0};
    uint64_t orderFilledCount{0};
    uint64_t orderCanceledCount{0};
    double totalVolumeTraded{0.0};
    double maxPosition{0.0};
    double minPosition{0.0};
    double maxPnL{0.0};
    double minPnL{0.0};
  };

  Statistics m_stats;
  mutable std::mutex m_statsMutex;

  // JSON logging
  std::shared_ptr<utils::JsonLogger> m_jsonLogger;

  // Internal event queue
  enum class EventType {
    ORDER_BOOK_UPDATE,
    TRADE,
    ORDER_UPDATE,
    CONFIG_UPDATE
  };

  struct Event {
    EventType type;
    uint64_t timestamp;
    std::shared_ptr<void> data;
  };

  utils::LockFreeMPMCQueue<Event, 1024> m_eventQueue;
  std::mutex m_eventMutex;
  std::condition_variable m_eventCondition;

  // Backtest driving state: populated by updateMarketData, consumed by
  // getPendingOrders. Not used in live/simulation paths.
  std::vector<std::shared_ptr<Order>> m_pendingOrders;
  mutable std::mutex m_pendingOrdersMutex;
  double m_btLastBid{0.0};
  double m_btLastAsk{0.0};
  double m_btLastMid{0.0};
  uint64_t m_btLastTimestamp{0};

  // Makes order IDs unique within a nanosecond
  std::atomic<uint64_t> m_nextOrderNumber{0};

  // Internal implementation methods
  void strategyMainLoop();
  void processEvents();
  void updateQuotes();
  void cancelAllOrders();
  void placeOrder(OrderSide side, double price, double quantity);
  void updateStatistics();
  double calculateOrderQuantity(OrderSide side) const;
  double calculateInventorySkew(double spread) const;
  double roundToTick(OrderSide side, double price) const;
  std::string nextOrderId(const std::string& prefix, uint64_t timestamp);
  void generateBacktestQuotes();
};

} // namespace strategy
} // namespace pinnacle
