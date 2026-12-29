#include "BasicMarketMaker.h"
#include "../../core/risk/CircuitBreaker.h"
#include "../../core/risk/RiskManager.h"
#include "../../core/utils/AuditLogger.h"
#include "../../core/utils/TimeUtils.h"
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>

namespace pinnacle {
namespace strategy {

using pinnacle::utils::AuditLogger;

BasicMarketMaker::BasicMarketMaker(const std::string& symbol,
                                   const StrategyConfig& config)
    : m_symbol(symbol), m_config(config) {
  // Validate configuration
  std::string errorReason;
  if (!config.validate(errorReason)) {
    throw std::invalid_argument("Invalid strategy configuration: " +
                                errorReason);
  }
}

BasicMarketMaker::~BasicMarketMaker() {
  // Ensure strategy is stopped before destruction
  stop();
}

bool BasicMarketMaker::initialize(std::shared_ptr<OrderBook> orderBook) {
  if (!orderBook) {
    return false;
  }

  m_orderBook = orderBook;

  // Register for order book updates
  m_orderBook->registerUpdateCallback([this](const OrderBook& orderBook) {
    this->onOrderBookUpdate(orderBook);
  });

  return true;
}

bool BasicMarketMaker::start() {
  // Check if already running
  if (m_isRunning.load(std::memory_order_acquire)) {
    return false;
  }

  // Reset stop flag
  m_shouldStop.store(false, std::memory_order_release);

  // Start the strategy thread
  m_strategyThread = std::thread(&BasicMarketMaker::strategyMainLoop, this);

  // Mark as running
  m_isRunning.store(true, std::memory_order_release);

  AUDIT_SYSTEM_EVENT("Strategy started: " + m_symbol, true);

  return true;
}

bool BasicMarketMaker::stop() {
  // Check if already stopped
  if (!m_isRunning.load(std::memory_order_acquire)) {
    return false;
  }

  // Set stop flag
  m_shouldStop.store(true, std::memory_order_release);

  // Notify the strategy thread
  m_eventCondition.notify_all();

  // Wait for the strategy thread to exit
  if (m_strategyThread.joinable()) {
    m_strategyThread.join();
  }

  // Cancel all outstanding orders
  cancelAllOrders();

  // Mark as stopped
  m_isRunning.store(false, std::memory_order_release);

  AUDIT_SYSTEM_EVENT("Strategy stopped: " + m_symbol, true);

  return true;
}

bool BasicMarketMaker::isRunning() const {
  return m_isRunning.load(std::memory_order_acquire);
}

void BasicMarketMaker::onOrderBookUpdate(const OrderBook& orderBook) {
  // Create an order book update event
  Event event;
  event.type = EventType::ORDER_BOOK_UPDATE;
  event.timestamp = utils::TimeUtils::getCurrentNanos();
  // event.data = std::make_shared<OrderBook>(orderBook);
  // Store a pointer to the existing OrderBook instead of copying it
  event.data = std::shared_ptr<void>(std::shared_ptr<OrderBook>{},
                                     const_cast<OrderBook*>(&orderBook));

  // Add to event queue
  if (!m_eventQueue.tryEnqueue(event)) {
    // Queue is full, this shouldn't happen in normal operation
    // In a production system, we would log this and possibly alert
  }

  // Notify the strategy thread
  m_eventCondition.notify_one();
}

void BasicMarketMaker::onTrade(const std::string& symbol, double price,
                               double quantity, OrderSide side,
                               uint64_t timestamp) {
  // Ignore trades for other symbols
  if (symbol != m_symbol) {
    return;
  }

  // Create a trade event
  auto tradeInfo = std::make_shared<TradeInfo>();
  tradeInfo->symbol = symbol;
  tradeInfo->price = price;
  tradeInfo->quantity = quantity;
  tradeInfo->side = side;
  tradeInfo->timestamp = timestamp;

  Event event;
  event.type = EventType::TRADE;
  event.timestamp = utils::TimeUtils::getCurrentNanos();
  event.data = tradeInfo;

  // Add to event queue
  if (!m_eventQueue.tryEnqueue(event)) {
    // Queue is full, this shouldn't happen in normal operation
  }

  // Notify the strategy thread
  m_eventCondition.notify_one();
}

void BasicMarketMaker::onOrderUpdate(const std::string& orderId,
                                     OrderStatus status, double filledQuantity,
                                     uint64_t timestamp) {
  // Create an order update event
  auto updateInfo = std::make_shared<OrderUpdateInfo>();
  updateInfo->orderId = orderId;
  updateInfo->status = status;
  updateInfo->filledQuantity = filledQuantity;
  updateInfo->timestamp = timestamp;

  Event event;
  event.type = EventType::ORDER_UPDATE;
  event.timestamp = utils::TimeUtils::getCurrentNanos();
  event.data = updateInfo;

  // Add to event queue
  if (!m_eventQueue.tryEnqueue(event)) {
    // Queue is full, this shouldn't happen in normal operation
  }

  // Notify the strategy thread
  m_eventCondition.notify_one();
}

void BasicMarketMaker::onMarketUpdate(
    const pinnacle::exchange::MarketUpdate& update) {
  if (update.symbol != m_symbol) {
    return; // Ignore updates for other symbols
  }

  spdlog::debug("Strategy received ticker update for {}: price={:.2f}, "
                "volume={:.6f}, bid={:.2f}, ask={:.2f}",
                update.symbol, update.price, update.volume, update.bidPrice,
                update.askPrice);

  // Update strategy statistics for ticker processing
  {
    std::lock_guard<std::mutex> lock(m_statsMutex);
    m_stats.quoteUpdateCount++;
  }

  // Log strategy metrics to JSON if enabled
  if (m_jsonLogger) {
    nlohmann::json metrics = {{"strategy_name", "BasicMarketMaker"},
                              {"quote_updates", m_stats.quoteUpdateCount},
                              {"position", m_position.load()},
                              {"pnl", m_pnl.load()},
                              {"market_price", update.price},
                              {"bid_price", update.bidPrice},
                              {"ask_price", update.askPrice},
                              {"volume", update.volume}};
    m_jsonLogger->logStrategyMetrics("BasicMarketMaker", m_symbol, metrics);
  }

  // Here I could add logic to:
  // - Update internal market state tracking
  // - Adjust spread parameters based on market volatility
  // - Trigger rebalancing based on price movements
  // - Update ML features if using enhanced strategies

  // For now, I'll just log the ticker data reception
  // This confirms the callback registration is working
}

std::string BasicMarketMaker::getStatistics() const {
  // Lock for thread safety
  std::lock_guard<std::mutex> lock(m_statsMutex);

  std::ostringstream oss;
  oss << "BasicMarketMaker Statistics:" << std::endl;
  oss << "  Symbol: " << m_symbol << std::endl;
  oss << "  Running: " << (m_isRunning.load() ? "Yes" : "No") << std::endl;
  oss << "  Position: " << std::fixed << std::setprecision(6)
      << m_position.load() << std::endl;
  oss << "  PnL: $" << std::fixed << std::setprecision(2) << m_pnl.load()
      << std::endl;
  oss << "  Quote Updates: " << m_stats.quoteUpdateCount << std::endl;
  oss << "  Orders Placed: " << m_stats.orderPlacedCount << std::endl;
  oss << "  Orders Filled: " << m_stats.orderFilledCount << std::endl;
  oss << "  Orders Canceled: " << m_stats.orderCanceledCount << std::endl;
  oss << "  Total Volume Traded: " << std::fixed << std::setprecision(6)
      << m_stats.totalVolumeTraded << std::endl;
  oss << "  Max Position: " << std::fixed << std::setprecision(6)
      << m_stats.maxPosition << std::endl;
  oss << "  Min Position: " << std::fixed << std::setprecision(6)
      << m_stats.minPosition << std::endl;
  oss << "  Max PnL: $" << std::fixed << std::setprecision(2) << m_stats.maxPnL
      << std::endl;
  oss << "  Min PnL: $" << std::fixed << std::setprecision(2) << m_stats.minPnL
      << std::endl;

  return oss.str();
}

size_t BasicMarketMaker::getActiveOrderCount() const {
  std::lock_guard<std::mutex> lock(m_ordersMutex);
  return m_activeOrders.size();
}

double BasicMarketMaker::getPosition() const {
  return m_position.load(std::memory_order_relaxed);
}

double BasicMarketMaker::getPnL() const {
  return m_pnl.load(std::memory_order_relaxed);
}

uint64_t BasicMarketMaker::getFilledOrderCount() const {
  std::lock_guard<std::mutex> lock(m_statsMutex);
  return m_stats.orderFilledCount;
}

bool BasicMarketMaker::updateConfig(const StrategyConfig& config) {
  // Validate the new configuration
  std::string errorReason;
  if (!config.validate(errorReason)) {
    // Log the error reason for debugging
    // In a production system, this would use a proper logging framework
    // such as the spdlog I've integrated in main.cpp
    std::cerr << "Invalid configuration update: " << errorReason << std::endl;
    return false;
  }

  // Create a config update event
  Event event;
  event.type = EventType::CONFIG_UPDATE;
  event.timestamp = utils::TimeUtils::getCurrentNanos();
  event.data = std::make_shared<StrategyConfig>(config);

  // Add to event queue
  if (!m_eventQueue.tryEnqueue(event)) {
    // Queue is full, this shouldn't happen in normal operation
    return false;
  }

  // Notify the strategy thread
  m_eventCondition.notify_one();

  return true;
}

void BasicMarketMaker::strategyMainLoop() {
  uint64_t lastQuoteUpdateTime = 0;

  while (!m_shouldStop.load(std::memory_order_acquire)) {
    // Process all pending events
    processEvents();

    // Current time
    uint64_t currentTime = utils::TimeUtils::getCurrentNanos();

    // Check circuit breaker before updating quotes
    auto& circuitBreaker = risk::CircuitBreaker::getInstance();
    if (!circuitBreaker.isTradingAllowed()) {
      // Trading halted - cancel all orders and wait
      cancelAllOrders();
      spdlog::warn("Circuit breaker OPEN - trading halted, waiting...");
      std::this_thread::sleep_for(
          std::chrono::milliseconds(m_config.quoteUpdateIntervalMs));
      continue;
    }

    // Check if it's time to update quotes
    if (currentTime - lastQuoteUpdateTime >
        m_config.quoteUpdateIntervalMs * 1000000) {
      updateQuotes();
      lastQuoteUpdateTime = currentTime;
    }

    // Update statistics
    updateStatistics();

    // Wait for events or timeout
    {
      std::unique_lock<std::mutex> lock(m_eventMutex);
      m_eventCondition.wait_for(
          lock, std::chrono::milliseconds(m_config.quoteUpdateIntervalMs / 2),
          [this] { return !m_eventQueue.isEmpty() || m_shouldStop.load(); });
    }
  }
}

void BasicMarketMaker::processEvents() {
  // Process up to 100 events per call to avoid blocking for too long
  for (int i = 0; i < 100; ++i) {
    // Try to dequeue an event
    Event event;
    bool success = m_eventQueue.tryDequeue(event);
    if (!success) {
      break;
    }

    // Process based on event type
    switch (event.type) {
    case EventType::ORDER_BOOK_UPDATE:
      // Order book update handled separately - just triggers quote updates
      break;

    case EventType::TRADE: {
      // Market trade notification
      auto tradeInfo = std::static_pointer_cast<TradeInfo>(event.data);

      // Update market state based on trade
      // This could adjust our spread or order sizes based on market activity
      break;
    }

    case EventType::ORDER_UPDATE: {
      // Order status update
      auto updateInfo = std::static_pointer_cast<OrderUpdateInfo>(event.data);

      // Lock for thread safety
      std::lock_guard<std::mutex> lock(m_ordersMutex);

      auto* orders = &m_activeOrders;
      auto it = orders->find(updateInfo->orderId);
      if (it == orders->end()) {
        // The update may be about an order that has just been canceled
        orders = &m_canceledOrders;
        it = orders->find(updateInfo->orderId);
      }
      if (it != orders->end()) {
        OrderInfo& orderInfo = it->second;

        // Calculate fill delta
        double fillDelta =
            updateInfo->filledQuantity - orderInfo.filledQuantity;

        // Update order info
        orderInfo.status = updateInfo->status;
        orderInfo.filledQuantity = updateInfo->filledQuantity;

        // Update position and P&L if there was a fill
        if (fillDelta > 0) {
          // Update position
          double positionDelta =
              (orderInfo.side == OrderSide::BUY) ? fillDelta : -fillDelta;
          double currentPosition = m_position.load(std::memory_order_relaxed);
          double newPosition = currentPosition + positionDelta;
          m_position.store(newPosition, std::memory_order_relaxed);

          // Notify risk manager of fill
          risk::RiskManager::getInstance().onFill(
              orderInfo.side, orderInfo.price, fillDelta, m_symbol);

          // Audit log the fill
          AUDIT_ORDER_ACTIVITY("strategy", orderInfo.orderId, "fill", m_symbol,
                               true);

          // Update statistics
          {
            std::lock_guard<std::mutex> statsLock(m_statsMutex);
            m_stats.orderFilledCount++;
            m_stats.totalVolumeTraded += fillDelta;
            m_stats.maxPosition = std::max(m_stats.maxPosition, newPosition);
            m_stats.minPosition = std::min(m_stats.minPosition, newPosition);
          }
        }

        // Remove completed orders
        if (orderInfo.status == OrderStatus::FILLED ||
            orderInfo.status == OrderStatus::CANCELED ||
            orderInfo.status == OrderStatus::REJECTED ||
            orderInfo.status == OrderStatus::EXPIRED) {

          // Update statistics for cancellations
          if (orderInfo.status == OrderStatus::CANCELED &&
              !orderInfo.countedAsCanceled) {
            std::lock_guard<std::mutex> statsLock(m_statsMutex);
            m_stats.orderCanceledCount++;
          }

          // Remove the order
          orders->erase(it);
        }
      }
      break;
    }

    case EventType::CONFIG_UPDATE: {
      // Configuration update
      auto newConfig = std::static_pointer_cast<StrategyConfig>(event.data);

      // Update configuration
      m_config = *newConfig;

      // Immediately update quotes with new config
      updateQuotes();
      break;
    }
    }
  }
}

void BasicMarketMaker::updateQuotes() {
  // Ensure we have a valid order book
  if (!m_orderBook) {
    return;
  }

  // Cancel existing orders
  cancelAllOrders();

  // Get current market prices
  double bestBid = m_orderBook->getBestBidPrice();
  double bestAsk = m_orderBook->getBestAskPrice();
  double midPrice = m_orderBook->getMidPrice();

  // Skip if market is not two-sided
  if (bestBid <= 0 || bestAsk >= std::numeric_limits<double>::max()) {
    return;
  }

  // Calculate target spread
  double targetSpread = calculateTargetSpread();

  // Calculate prices for our quotes
  double bidPrice = midPrice - (targetSpread / 2.0);
  double askPrice = midPrice + (targetSpread / 2.0);

  // Apply inventory skew
  const double skew = calculateInventorySkew(targetSpread);
  bidPrice = roundToTick(OrderSide::BUY, bidPrice - skew);
  askPrice = roundToTick(OrderSide::SELL, askPrice - skew);

  // Calculate order quantities
  double bidQuantity = calculateOrderQuantity(OrderSide::BUY);
  double askQuantity = calculateOrderQuantity(OrderSide::SELL);

  // Place orders (ensure minimum sizes)
  if (bidPrice > 0.0 && bidQuantity >= m_config.minOrderQuantity) {
    placeOrder(OrderSide::BUY, bidPrice, bidQuantity);
  }

  if (askQuantity >= m_config.minOrderQuantity) {
    placeOrder(OrderSide::SELL, askPrice, askQuantity);
  }

  // Update quote statistics
  {
    std::lock_guard<std::mutex> lock(m_statsMutex);
    m_stats.quoteUpdateCount++;
  }
}

void BasicMarketMaker::cancelAllOrders() {
  std::vector<std::string> orderIds;
  {
    std::lock_guard<std::mutex> lock(m_ordersMutex);

    const uint64_t now = utils::TimeUtils::getCurrentNanos();
    while (!m_canceledOrderQueue.empty() &&
           now - m_canceledOrderQueue.front().first >
               CANCELED_ORDER_RETENTION_NS) {
      m_canceledOrders.erase(m_canceledOrderQueue.front().second);
      m_canceledOrderQueue.pop_front();
    }

    // After this pass no order is active: one that cannot be canceled is no
    // longer in the book
    for (const auto& pair : m_activeOrders) {
      orderIds.push_back(pair.first);
      m_canceledOrderQueue.emplace_back(now, pair.first);
    }
    m_canceledOrders.merge(m_activeOrders);
    m_activeOrders.clear();
  }

  // Cancel without the lock, because the book calls its update callbacks from
  // here and they may read the strategy
  std::vector<std::string> canceledIds;
  for (const auto& orderId : orderIds) {
    // In a real system, we would call the exchange API here
    const bool canceled = m_orderBook->cancelOrder(orderId);
    AUDIT_ORDER_ACTIVITY("strategy", orderId, "cancel", m_symbol, canceled);
    if (canceled) {
      canceledIds.push_back(orderId);
    }
  }

  std::lock_guard<std::mutex> lock(m_ordersMutex);
  for (const auto& orderId : canceledIds) {
    auto it = m_canceledOrders.find(orderId);
    if (it != m_canceledOrders.end()) {
      it->second.countedAsCanceled = true;
    }
  }

  std::lock_guard<std::mutex> statsLock(m_statsMutex);
  m_stats.orderCanceledCount += canceledIds.size();
}

void BasicMarketMaker::placeOrder(OrderSide side, double price,
                                  double quantity) {
  // Quantity that is already waiting in the book on this side
  double restingQuantity = 0.0;
  {
    std::lock_guard<std::mutex> lock(m_ordersMutex);
    for (const auto& pair : m_activeOrders) {
      if (pair.second.side == side) {
        restingQuantity += pair.second.quantity - pair.second.filledQuantity;
      }
    }
  }

  // Pre-trade risk check
  auto& riskMgr = risk::RiskManager::getInstance();
  auto riskResult =
      riskMgr.checkOrder(side, price, quantity, m_symbol, restingQuantity);
  if (riskResult != risk::RiskCheckResult::APPROVED) {
    spdlog::warn("Order rejected by risk manager: {} (side={}, price={:.2f}, "
                 "qty={:.6f}, symbol={})",
                 risk::RiskManager::resultToString(riskResult),
                 side == OrderSide::BUY ? "BUY" : "SELL", price, quantity,
                 m_symbol);
    AUDIT_ORDER_ACTIVITY("strategy", "rejected",
                         risk::RiskManager::resultToString(riskResult),
                         m_symbol, false);
    return;
  }

  // Generate a unique order ID
  std::string orderId = nextOrderId(side == OrderSide::BUY ? "-BUY-" : "-SELL-",
                                    utils::TimeUtils::getCurrentNanos());

  // Create the order
  auto order =
      std::make_shared<Order>(orderId, m_symbol, side, OrderType::LIMIT, price,
                              quantity, utils::TimeUtils::getCurrentNanos());

  // Add to order book
  if (m_orderBook->addOrder(order)) {
    // Track the order
    std::lock_guard<std::mutex> lock(m_ordersMutex);

    OrderInfo orderInfo;
    orderInfo.orderId = orderId;
    orderInfo.side = side;
    orderInfo.price = price;
    orderInfo.quantity = quantity;
    orderInfo.filledQuantity = 0.0;
    orderInfo.status = OrderStatus::NEW;
    orderInfo.timestamp = utils::TimeUtils::getCurrentNanos();

    m_activeOrders[orderId] = orderInfo;

    // Update statistics
    {
      std::lock_guard<std::mutex> statsLock(m_statsMutex);
      m_stats.orderPlacedCount++;
    }

    // Audit log the order placement
    AUDIT_ORDER_ACTIVITY("strategy", orderId, "submit", m_symbol, true);
  }
}

void BasicMarketMaker::updateStatistics() {
  // Update PnL
  double currentPosition = m_position.load(std::memory_order_relaxed);
  double midPrice = m_orderBook->getMidPrice();
  double unrealizedPnL = currentPosition * midPrice;

  // Value the risk exposure of this symbol at the same price
  risk::RiskManager::getInstance().updateMarkPrice(m_symbol, midPrice);

  // In a real system, we would track realized P&L from fills
  double estimatedPnL = unrealizedPnL;
  m_pnl.store(estimatedPnL, std::memory_order_relaxed);

  // Update P&L statistics
  {
    std::lock_guard<std::mutex> lock(m_statsMutex);
    m_stats.maxPnL = std::max(m_stats.maxPnL, estimatedPnL);
    m_stats.minPnL = std::min(m_stats.minPnL, estimatedPnL);
  }
}

double BasicMarketMaker::calculateTargetSpread() const {
  // Start with base spread
  double targetSpread =
      m_config.baseSpreadBps * 0.0001 * m_orderBook->getMidPrice();

  // Adjust for order book imbalance
  double imbalance = std::abs(m_orderBook->calculateOrderBookImbalance(5));
  if (imbalance > m_config.imbalanceThreshold) {
    targetSpread *= (1.0 + imbalance);
  }

  // Adjust for market volatility (simplified)
  // In a real system, we would calculate actual volatility

  // Ensure spread is within min/max bounds
  double minSpread =
      m_config.minSpreadBps * 0.0001 * m_orderBook->getMidPrice();
  double maxSpread =
      m_config.maxSpreadBps * 0.0001 * m_orderBook->getMidPrice();

  return std::max(minSpread, std::min(targetSpread, maxSpread));
}

double BasicMarketMaker::calculateOrderQuantity(OrderSide side) const {
  const double currentPosition = m_position.load(std::memory_order_relaxed);

  // How much this side can still trade before the position limit is reached
  const double room = (side == OrderSide::BUY)
                          ? m_config.maxPosition - currentPosition
                          : m_config.maxPosition + currentPosition;
  if (!(room > 0.0)) {
    return 0.0; // at the limit: do not quote this side
  }

  // Reduce buy quantity when long, reduce sell quantity when short
  double quantity = m_config.orderQuantity;
  const bool increasesPosition =
      (side == OrderSide::BUY) ? currentPosition > 0.0 : currentPosition < 0.0;
  if (increasesPosition) {
    quantity *= room / m_config.maxPosition;
  }

  // Ensure within min/max bounds
  quantity = std::max(m_config.minOrderQuantity,
                      std::min(quantity, m_config.maxOrderQuantity));

  // Less than the smallest order is left: a fill would pass the limit
  const double tolerance = Order::quantityTolerance(quantity);
  if (room < m_config.minOrderQuantity - tolerance) {
    return 0.0;
  }
  return room < quantity - tolerance ? room : quantity;
}

double BasicMarketMaker::calculateInventorySkew(double spread) const {
  if (!(m_config.maxPosition > 0.0)) {
    return 0.0;
  }
  const double excess =
      m_position.load(std::memory_order_relaxed) - m_config.targetPosition;
  const double ratio = std::clamp(excess / m_config.maxPosition, -1.0, 1.0);

  // Both quotes move down when the position is above the target and up when it
  // is below. At most they move by half the spread, so that neither quote
  // crosses the mid price.
  return m_config.inventorySkewFactor.getValue() * ratio * spread / 2.0;
}

double BasicMarketMaker::roundToTick(OrderSide side, double price) const {
  const double tick = m_config.tickSize;
  if (!(tick > 0.0)) {
    return price;
  }
  // Round away from the mid price so that the spread never gets narrower. The
  // small offset keeps a price that is already on a tick where it is.
  const double ticks = price / tick;
  return (side == OrderSide::BUY ? std::floor(ticks + 1e-6)
                                 : std::ceil(ticks - 1e-6)) *
         tick;
}

std::string BasicMarketMaker::nextOrderId(const std::string& prefix,
                                          uint64_t timestamp) {
  return m_symbol + prefix + std::to_string(timestamp) + "-" +
         std::to_string(
             m_nextOrderNumber.fetch_add(1, std::memory_order_relaxed));
}

void BasicMarketMaker::setJsonLogger(
    std::shared_ptr<utils::JsonLogger> jsonLogger) {
  m_jsonLogger = jsonLogger;
}

void BasicMarketMaker::updateMarketData(
    const pinnacle::analytics::MarketDataPoint& data) {
  if (data.bid <= 0.0 || data.ask <= 0.0 || data.ask <= data.bid) {
    return;
  }
  m_btLastBid = data.bid;
  m_btLastAsk = data.ask;
  m_btLastMid = (data.bid + data.ask) * 0.5;
  m_btLastTimestamp = data.timestamp;
  generateBacktestQuotes();
}

void BasicMarketMaker::generateBacktestQuotes() {
  const double mid = m_btLastMid;
  if (mid <= 0.0) {
    return;
  }

  // Target spread from config, clamped to [min, max].
  double targetSpread = m_config.baseSpreadBps * 0.0001 * mid;
  const double minSpread = m_config.minSpreadBps * 0.0001 * mid;
  const double maxSpread = m_config.maxSpreadBps * 0.0001 * mid;
  targetSpread = std::max(minSpread, std::min(targetSpread, maxSpread));

  // Inventory skew: move both quotes against a position off its target.
  const double skew = calculateInventorySkew(targetSpread);

  const double bidPrice =
      roundToTick(OrderSide::BUY, mid - (targetSpread / 2.0) - skew);
  const double askPrice =
      roundToTick(OrderSide::SELL, mid + (targetSpread / 2.0) - skew);

  const double bidQty = calculateOrderQuantity(OrderSide::BUY);
  const double askQty = calculateOrderQuantity(OrderSide::SELL);

  std::lock_guard<std::mutex> lock(m_pendingOrdersMutex);
  m_pendingOrders.clear();

  if (bidPrice > 0.0 && bidQty >= m_config.minOrderQuantity) {
    std::string orderId = nextOrderId("-BT-BUY-", m_btLastTimestamp);
    m_pendingOrders.push_back(std::make_shared<Order>(
        orderId, m_symbol, OrderSide::BUY, OrderType::LIMIT, bidPrice, bidQty,
        m_btLastTimestamp));
  }
  if (askPrice > 0.0 && askQty >= m_config.minOrderQuantity) {
    std::string orderId = nextOrderId("-BT-SELL-", m_btLastTimestamp);
    m_pendingOrders.push_back(std::make_shared<Order>(
        orderId, m_symbol, OrderSide::SELL, OrderType::LIMIT, askPrice, askQty,
        m_btLastTimestamp));
  }

  {
    std::lock_guard<std::mutex> statsLock(m_statsMutex);
    m_stats.quoteUpdateCount++;
    m_stats.orderPlacedCount += m_pendingOrders.size();
  }
}

std::vector<std::shared_ptr<Order>> BasicMarketMaker::getPendingOrders() {
  std::lock_guard<std::mutex> lock(m_pendingOrdersMutex);
  std::vector<std::shared_ptr<Order>> out;
  out.swap(m_pendingOrders);
  return out;
}

void BasicMarketMaker::onBacktestFill(OrderSide side, double price,
                                      double quantity, uint64_t /*timestamp*/) {
  const double signedQty = (side == OrderSide::BUY) ? quantity : -quantity;

  // CAS loop: atomically add signedQty to m_position. In backtest mode this
  // runs single-threaded, but a CAS is cheap insurance against future callers
  // (and matches how fills are applied on the live path).
  double prev = m_position.load(std::memory_order_relaxed);
  double next;
  do {
    next = prev + signedQty;
  } while (
      !m_position.compare_exchange_weak(prev, next, std::memory_order_relaxed));

  // Keep a simple PnL estimate consistent with updateStatistics(): mark the
  // position at fill price. BacktestEngine tracks canonical realized PnL.
  m_pnl.store(next * price, std::memory_order_relaxed);

  std::lock_guard<std::mutex> statsLock(m_statsMutex);
  m_stats.orderFilledCount++;
  m_stats.totalVolumeTraded += quantity;
  m_stats.maxPosition = std::max(m_stats.maxPosition, next);
  m_stats.minPosition = std::min(m_stats.minPosition, next);
}

} // namespace strategy
} // namespace pinnacle
