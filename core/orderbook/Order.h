#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>

namespace pinnacle {

/**
 * @enum OrderSide
 * @brief Represents the side of an order (buy or sell)
 */
enum class OrderSide : uint8_t { BUY = 0, SELL = 1 };

/**
 * @enum OrderType
 * @brief Represents the type of order
 */
enum class OrderType : uint8_t {
  LIMIT = 0,
  MARKET = 1,
  STOP = 2,
  STOP_LIMIT = 3,
  IOC = 4, // Immediate or Cancel
  FOK = 5  // Fill or Kill
};

/**
 * @enum OrderStatus
 * @brief Represents the current status of an order
 */
enum class OrderStatus : uint8_t {
  NEW = 0,
  PARTIALLY_FILLED = 1,
  FILLED = 2,
  CANCELED = 3,
  REJECTED = 4,
  EXPIRED = 5
};

/**
 * @class Order
 * @brief Represents a single order in the trading system
 *
 * Optimized for memory layout and cache-friendliness.
 *
 * Thread safety: getters are lock-free reads of atomic fields. The state
 * transitions (fill, cancel, reject, expire, updateStatus) are serialized by a
 * per-order lock so that the status check, the filled-quantity update and the
 * status update of one transition are never interleaved with another.
 * Without this a fill racing a cancel could resurrect the cancelled order, and
 * two concurrent fills could leave a fully filled order marked
 * PARTIALLY_FILLED.
 */
class Order {
public:
  // Constructor for creating a new order
  Order(const std::string& orderId, const std::string& symbol, OrderSide side,
        OrderType type, double price, double quantity, uint64_t timestamp);

  // Default constructor and destructor
  Order() = default;
  ~Order() = default;

  // Move constructor and assignment operator
  Order(Order&& other) noexcept;
  Order& operator=(Order&& other) noexcept;

  // Copy constructor and assignment operator (deleted to prevent unexpected
  // copies)
  Order(const Order&) = delete;
  Order& operator=(const Order&) = delete;

  // Getters (const to ensure they don't modify state)
  const std::string& getOrderId() const { return m_orderId; }
  const std::string& getSymbol() const { return m_symbol; }
  OrderSide getSide() const { return m_side; }
  OrderType getType() const { return m_type; }
  OrderStatus getStatus() const {
    return m_status.load(std::memory_order_relaxed);
  }
  double getPrice() const { return m_price; }
  double getQuantity() const { return m_quantity; }
  double getFilledQuantity() const {
    return m_filledQuantity.load(std::memory_order_relaxed);
  }
  double getRemainingQuantity() const;

  // Quantities are decimals stored as doubles, so sums of fills are off by a
  // few units in the last place. A difference up to this tolerance is rounding,
  // not quantity. The cap keeps it below the smallest lot (1e-8) for large
  // orders too.
  static double quantityTolerance(double quantity) {
    return std::min(quantity * 1e-12, 1e-9);
  }

  uint64_t getTimestamp() const { return m_timestamp; }
  uint64_t getLastUpdateTime() const {
    return m_lastUpdateTime.load(std::memory_order_relaxed);
  }

  // Setters and modifiers
  void updateStatus(OrderStatus newStatus);
  // On success, applied (if given) receives the change of the filled quantity.
  // It differs from fillQuantity when the fill was rounded to complete the
  // order
  bool fill(double fillQuantity, uint64_t timestamp, double* applied = nullptr);
  bool cancel(uint64_t timestamp);
  bool reject(uint64_t timestamp);
  bool expire(uint64_t timestamp);

  // A price or quantity an order can trade at: finite and above zero
  static bool isValidAmount(double value) {
    return std::isfinite(value) && value > 0.0;
  }

  // Whether the order can rest in an order book: a usable price and quantity,
  // and not already filled, canceled, rejected or expired
  bool isBookable() const {
    return isValidAmount(m_price) && isValidAmount(m_quantity) && isActive();
  }

  // Utility methods
  bool isBuy() const { return m_side == OrderSide::BUY; }
  bool isSell() const { return m_side == OrderSide::SELL; }
  bool isActive() const;
  bool isCompleted() const;

  // Price comparison operators for priority queue
  bool operator<(const Order& other) const;
  bool operator>(const Order& other) const;

private:
  std::string m_orderId;              // Unique order identifier
  std::string m_symbol;               // Trading symbol (e.g., "BTC-USD")
  OrderSide m_side{OrderSide::BUY};   // Buy or Sell
  OrderType m_type{OrderType::LIMIT}; // Order type
  std::atomic<OrderStatus> m_status{
      OrderStatus::NEW};  // Current status (atomic for thread safety)
  double m_price{0.0};    // Price level
  double m_quantity{0.0}; // Original quantity
  std::atomic<double> m_filledQuantity{
      0.0};                // Filled quantity (atomic for thread safety)
  uint64_t m_timestamp{0}; // Creation timestamp (nanoseconds)
  std::atomic<uint64_t> m_lastUpdateTime{
      0};                            // Last update timestamp (nanoseconds)
  std::atomic_flag m_transitionLock; // Serializes state transitions (not moved)

  // Update the last update time
  void updateLastUpdateTime(uint64_t timestamp);

  // Returns true if status allows further fills / cancellation / expiry
  static bool isActiveStatus(OrderStatus status) {
    return status == OrderStatus::NEW ||
           status == OrderStatus::PARTIALLY_FILLED;
  }
};

} // namespace pinnacle
