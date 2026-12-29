#pragma once

#include "../orderbook/Order.h"
#include "../utils/TimeUtils.h"
#include "RiskConfig.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace pinnacle {
namespace risk {

/**
 * @enum RiskCheckResult
 * @brief Outcome of a pre-trade risk check
 */
enum class RiskCheckResult {
  APPROVED,
  REJECTED_POSITION_LIMIT,
  REJECTED_EXPOSURE_LIMIT,
  REJECTED_DRAWDOWN_LIMIT,
  REJECTED_DAILY_LOSS_LIMIT,
  REJECTED_ORDER_SIZE_LIMIT,
  REJECTED_RATE_LIMIT,
  REJECTED_CIRCUIT_BREAKER,
  REJECTED_VOLUME_LIMIT,
  REJECTED_HALTED,
  REJECTED_INVALID_ORDER
};

/**
 * @struct RiskState
 * @brief Snapshot of the current risk manager state
 */
struct RiskState {
  double currentPosition{0.0};
  double totalPnL{0.0};
  double peakPnL{0.0};
  double dailyPnL{0.0};
  double dailyVolume{0.0};
  double currentDrawdown{0.0};
  double netExposure{0.0};
  double grossExposure{0.0};
  bool isHalted{false};
  std::string haltReason;
  uint64_t lastUpdateTime{0};
  uint64_t dailyResetTime{0};
  uint32_t ordersThisSecond{0};
  uint64_t currentSecond{0};
};

/**
 * @struct SymbolRiskState
 * @brief Per-symbol atomic tracking for position, PnL, and volume
 *
 * Uses atomics so the hot path can read without locks.
 * The map holding these is grow-only so readers are safe.
 */
struct SymbolRiskState {
  std::string symbol;
  std::atomic<double> position{0.0};
  std::atomic<double> dailyPnL{0.0};
  std::atomic<double> dailyVolume{0.0};
  std::atomic<double> exposure{0.0};

  SymbolRiskState() = default;
  explicit SymbolRiskState(const std::string& sym) : symbol(sym) {}

  // Non-copyable due to atomics — use shared_ptr
  SymbolRiskState(const SymbolRiskState&) = delete;
  SymbolRiskState& operator=(const SymbolRiskState&) = delete;
};

/**
 * @class RiskManager
 * @brief Singleton risk manager providing pre-trade checks and position
 * tracking
 *
 * The hot path (checkOrder) is fully lock-free, relying only on atomic loads.
 * State mutations (onFill, onPnLUpdate) use atomic stores and acquire the mutex
 * only when complex multi-field consistency is required.
 *
 * Per-symbol tracking is grow-only: once a symbol is registered, its
 * SymbolRiskState pointer is stable so reads need no lock.
 */
class RiskManager {
public:
  /**
   * @brief Get the singleton instance
   * @return Reference to the RiskManager singleton
   */
  static RiskManager& getInstance();

  /**
   * @brief Initialize with risk limits and optionally start the hedge thread
   * @param limits Risk limits to enforce
   */
  void initialize(const RiskLimits& limits);

  /**
   * @brief Pre-trade risk check (lock-free hot path)
   *
   * Checks are evaluated in order: halted, rate limit, order size, position
   * limit, daily volume, daily loss, drawdown, exposure.
   *
   * @param side Order side (BUY or SELL)
   * @param price Order price
   * @param quantity Order quantity
   * @param symbol Trading symbol
   * @param restingQuantity Unfilled quantity of the caller's open orders on the
   * same side of this symbol. The position and exposure checks assume that it
   * fills too, at the price of this order.
   * @return RiskCheckResult indicating approval or rejection reason
   */
  RiskCheckResult checkOrder(OrderSide side, double price, double quantity,
                             const std::string& symbol,
                             double restingQuantity = 0.0);

  /**
   * @brief Post-trade state update after a fill
   * @param side Fill side
   * @param price Fill price
   * @param quantity Fill quantity
   * @param symbol Trading symbol
   */
  void onFill(OrderSide side, double price, double quantity,
              const std::string& symbol);

  /**
   * @brief Revalue the exposure of a symbol at a new market price
   *
   * Each fill also sets the mark price of its symbol. A price that is not
   * positive, or a symbol without fills, is ignored.
   *
   * @param symbol Trading symbol
   * @param price Current market price
   */
  void updateMarkPrice(const std::string& symbol, double price);

  /**
   * @brief Update PnL tracking and evaluate drawdown / daily loss breaches
   * @param newPnL New total PnL value
   */
  void onPnLUpdate(double newPnL);

  /**
   * @brief Check if position exceeds hedge threshold
   * @return true if a hedge is needed
   */
  bool needsHedge() const;

  /**
   * @brief Evaluate and execute a hedge if needed
   */
  void evaluateHedge();

  /**
   * @brief Halt all trading activity
   * @param reason Human-readable halt reason
   */
  void halt(const std::string& reason);

  /**
   * @brief Resume trading activity after a halt
   */
  void resume();

  /**
   * @brief Check if trading is halted
   * @return true if halted
   */
  bool isHalted() const;

  // Getters
  RiskState getState() const;
  RiskLimits getLimits() const;
  double getPosition() const;
  double getDailyPnL() const;
  double getDrawdown() const;
  double getPositionUtilization() const;
  double getDailyLossUtilization() const;

  // --- Per-symbol tracking ---

  /**
   * @brief Register a symbol for per-symbol risk tracking
   * @param symbol Trading symbol
   */
  void registerSymbol(const std::string& symbol);

  /**
   * @brief Get per-symbol risk state (nullptr if not registered)
   */
  SymbolRiskState* getSymbolState(const std::string& symbol);

  /**
   * @brief Get per-symbol risk state (const, nullptr if not registered)
   */
  const SymbolRiskState* getSymbolState(const std::string& symbol) const;

  /**
   * @brief Set per-symbol limits (overrides global for that symbol)
   * @param limits Per-symbol limit configuration
   */
  void setSymbolLimits(const PerSymbolLimits& limits);

  /**
   * @brief Get per-symbol limits (returns nullptr if not set)
   */
  const PerSymbolLimits* getSymbolLimits(const std::string& symbol) const;

  /**
   * @brief Update risk limits at runtime
   * @param limits New risk limits
   */
  void updateLimits(const RiskLimits& limits);

  /**
   * @brief Set callback invoked when a hedge is needed
   * @param callback Function receiving side and quantity for the hedge order
   */
  using HedgeCallback = std::function<void(OrderSide side, double quantity)>;
  void setHedgeCallback(HedgeCallback callback);

  /**
   * @brief Serialize current state to JSON
   * @return JSON representation
   */
  nlohmann::json toJson() const;

  /**
   * @brief Restore state from JSON
   * @param j JSON object
   */
  void fromJson(const nlohmann::json& j);

  /**
   * @brief Reset daily counters (PnL, volume, rate limit)
   */
  void resetDaily();

  /**
   * @brief Convert a RiskCheckResult to a human-readable string
   * @param result The result to convert
   * @return String representation
   */
  static std::string resultToString(RiskCheckResult result);

private:
  RiskManager() = default;
  ~RiskManager();

  RiskManager(const RiskManager&) = delete;
  RiskManager& operator=(const RiskManager&) = delete;

  // Atomic state for lock-free reads on the hot path
  std::atomic<double> m_position{0.0};
  std::atomic<double> m_totalPnL{0.0};
  std::atomic<double> m_peakPnL{0.0};
  std::atomic<double> m_dailyPnL{0.0};
  std::atomic<double> m_dailyVolume{0.0};
  std::atomic<double> m_netExposure{0.0};
  std::atomic<double> m_grossExposure{0.0};
  std::atomic<bool> m_halted{false};
  std::atomic<uint32_t> m_ordersThisSecond{0};
  std::atomic<uint64_t> m_currentSecond{0};

  // Protected state requiring mutex
  mutable std::mutex m_stateMutex;
  RiskLimits m_limits;
  std::string m_haltReason;
  uint64_t m_dailyResetTime{0};

  // Per-symbol state (grow-only map — reads safe without lock once inserted)
  std::unordered_map<std::string, std::shared_ptr<SymbolRiskState>>
      m_symbolStates;
  std::unordered_map<std::string, PerSymbolLimits> m_symbolLimits;

  // Position and mark price of every symbol with a fill, registered or not.
  // Net and gross exposure are derived from these.
  struct SymbolExposure {
    double position{0.0};
    double markPrice{0.0};
    double value() const { return position * markPrice; }
  };
  std::unordered_map<std::string, SymbolExposure> m_exposures;
  mutable std::shared_mutex
      m_symbolMutex; // shared for reads, exclusive for writes

  // Hedge state
  std::mutex m_hedgeMutex;
  HedgeCallback m_hedgeCallback;
  std::thread m_hedgeThread;
  std::atomic<bool> m_hedgeRunning{false};

  /**
   * @brief Recompute net and gross exposure, and the exposure of one symbol.
   * Requires m_symbolMutex to be held exclusively.
   */
  void refreshExposure(const std::string& symbol);

  /**
   * @brief Background loop that periodically evaluates hedging
   */
  void hedgeLoop();

  /**
   * @brief Check if midnight has passed and reset daily counters if so
   */
  void checkDailyReset();
};

} // namespace risk
} // namespace pinnacle
