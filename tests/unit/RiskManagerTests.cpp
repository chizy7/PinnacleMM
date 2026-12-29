#include "../../core/orderbook/Order.h"
#include "../../core/risk/RiskConfig.h"
#include "../../core/risk/RiskManager.h"

#include <cmath>
#include <gtest/gtest.h>
#include <limits>
#include <string>

using namespace pinnacle;
using namespace pinnacle::risk;

// ---------------------------------------------------------------------------
// Fixture: resets singleton state before each test
// ---------------------------------------------------------------------------
class RiskManagerTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto& rm = RiskManager::getInstance();
    // Resume in case a previous test left us halted
    rm.resume();
    // Reset daily counters
    rm.resetDaily();
  }

  void TearDown() override {
    auto& rm = RiskManager::getInstance();
    rm.resume();
    rm.resetDaily();
  }

  static RiskLimits defaultLimits() {
    RiskLimits limits;
    limits.maxPositionSize = 100.0;
    limits.maxOrderSize = 10.0;
    limits.dailyLossLimit = 10000.0;
    limits.maxDrawdownPct = 5.0;
    limits.maxDailyVolume = 1000.0;
    limits.maxOrderValue = 500000.0;
    limits.maxOrdersPerSecond = 1000;
    return limits;
  }
};

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, CheckOrderApproved) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  auto result = rm.checkOrder(OrderSide::BUY, 100.0, 1.0, "BTC-USD");
  EXPECT_EQ(result, RiskCheckResult::APPROVED);
}

TEST_F(RiskManagerTest, CheckOrderRejectsUnusableNumbers) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  for (OrderSide side : {OrderSide::BUY, OrderSide::SELL}) {
    for (double bad : {nan, inf, -inf, 0.0, -1.0}) {
      EXPECT_EQ(rm.checkOrder(side, bad, 1.0, "BTC-USD"),
                RiskCheckResult::REJECTED_INVALID_ORDER)
          << "price " << bad;
      EXPECT_EQ(rm.checkOrder(side, 100.0, bad, "BTC-USD"),
                RiskCheckResult::REJECTED_INVALID_ORDER)
          << "quantity " << bad;
    }
    for (double bad : {nan, inf, -1.0}) {
      EXPECT_EQ(rm.checkOrder(side, 100.0, 1.0, "BTC-USD", bad),
                RiskCheckResult::REJECTED_INVALID_ORDER)
          << "resting quantity " << bad;
    }
    EXPECT_EQ(rm.checkOrder(side, 100.0, 1.0, "BTC-USD", 0.0),
              RiskCheckResult::APPROVED);
  }
}

TEST_F(RiskManagerTest, CheckOrderPositionLimit) {
  auto& rm = RiskManager::getInstance();

  RiskLimits limits = defaultLimits();
  limits.maxPositionSize = 2.0; // very small position cap
  rm.initialize(limits);

  // Fill up position to the limit first
  rm.onFill(OrderSide::BUY, 100.0, 2.0, "BTC-USD");

  // Now a new buy should be rejected due to position limit
  auto result = rm.checkOrder(OrderSide::BUY, 100.0, 1.0, "BTC-USD");
  EXPECT_EQ(result, RiskCheckResult::REJECTED_POSITION_LIMIT);
}

TEST_F(RiskManagerTest, CheckOrderSizeLimit) {
  auto& rm = RiskManager::getInstance();

  RiskLimits limits = defaultLimits();
  limits.maxOrderSize = 0.5; // tiny per-order limit
  rm.initialize(limits);

  auto result = rm.checkOrder(OrderSide::BUY, 100.0, 1.0, "BTC-USD");
  EXPECT_EQ(result, RiskCheckResult::REJECTED_ORDER_SIZE_LIMIT);
}

TEST_F(RiskManagerTest, DailyLossLimit) {
  auto& rm = RiskManager::getInstance();

  RiskLimits limits = defaultLimits();
  limits.dailyLossLimit = 100.0;
  rm.initialize(limits);

  // Simulate a heavy loss exceeding the daily limit
  rm.onPnLUpdate(-150.0);

  EXPECT_TRUE(rm.isHalted());
}

TEST_F(RiskManagerTest, DrawdownLimit) {
  auto& rm = RiskManager::getInstance();

  RiskLimits limits = defaultLimits();
  limits.maxDrawdownPct = 5.0;
  rm.initialize(limits);

  // Push PnL up to establish a peak
  rm.onPnLUpdate(1000.0);
  EXPECT_FALSE(rm.isHalted());

  // Drop PnL well below peak => drawdown exceeds 5 %
  rm.onPnLUpdate(900.0); // 10 % drawdown from 1000
  EXPECT_TRUE(rm.isHalted());
}

TEST_F(RiskManagerTest, OnFill) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  rm.onFill(OrderSide::BUY, 100.0, 5.0, "BTC-USD");
  EXPECT_DOUBLE_EQ(rm.getPosition(), 5.0);

  rm.onFill(OrderSide::SELL, 100.0, 3.0, "BTC-USD");
  EXPECT_DOUBLE_EQ(rm.getPosition(), 2.0);
}

TEST_F(RiskManagerTest, HaltResume) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  EXPECT_FALSE(rm.isHalted());

  rm.halt("manual test halt");
  EXPECT_TRUE(rm.isHalted());

  // While halted, orders should be rejected
  auto result = rm.checkOrder(OrderSide::BUY, 100.0, 1.0, "BTC-USD");
  EXPECT_EQ(result, RiskCheckResult::REJECTED_HALTED);

  rm.resume();
  EXPECT_FALSE(rm.isHalted());

  // After resume, orders should be accepted again
  result = rm.checkOrder(OrderSide::BUY, 100.0, 1.0, "BTC-USD");
  EXPECT_EQ(result, RiskCheckResult::APPROVED);
}

TEST_F(RiskManagerTest, DailyReset) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  rm.onFill(OrderSide::BUY, 100.0, 5.0, "BTC-USD");
  rm.onPnLUpdate(500.0);

  EXPECT_NE(rm.getDailyPnL(), 0.0);

  rm.resetDaily();

  EXPECT_DOUBLE_EQ(rm.getDailyPnL(), 0.0);
}

TEST_F(RiskManagerTest, ResultToString) {
  EXPECT_FALSE(RiskManager::resultToString(RiskCheckResult::APPROVED).empty());
  EXPECT_FALSE(
      RiskManager::resultToString(RiskCheckResult::REJECTED_POSITION_LIMIT)
          .empty());
  EXPECT_FALSE(
      RiskManager::resultToString(RiskCheckResult::REJECTED_EXPOSURE_LIMIT)
          .empty());
  EXPECT_FALSE(
      RiskManager::resultToString(RiskCheckResult::REJECTED_DRAWDOWN_LIMIT)
          .empty());
  EXPECT_FALSE(
      RiskManager::resultToString(RiskCheckResult::REJECTED_DAILY_LOSS_LIMIT)
          .empty());
  EXPECT_FALSE(
      RiskManager::resultToString(RiskCheckResult::REJECTED_ORDER_SIZE_LIMIT)
          .empty());
  EXPECT_FALSE(RiskManager::resultToString(RiskCheckResult::REJECTED_RATE_LIMIT)
                   .empty());
  EXPECT_FALSE(
      RiskManager::resultToString(RiskCheckResult::REJECTED_CIRCUIT_BREAKER)
          .empty());
  EXPECT_FALSE(
      RiskManager::resultToString(RiskCheckResult::REJECTED_VOLUME_LIMIT)
          .empty());
  EXPECT_FALSE(
      RiskManager::resultToString(RiskCheckResult::REJECTED_HALTED).empty());
  EXPECT_EQ(
      RiskManager::resultToString(RiskCheckResult::REJECTED_INVALID_ORDER),
      "REJECTED_INVALID_ORDER");

  // Sanity: the strings should differ between distinct results
  EXPECT_NE(RiskManager::resultToString(RiskCheckResult::APPROVED),
            RiskManager::resultToString(RiskCheckResult::REJECTED_HALTED));
}

TEST_F(RiskManagerTest, PositionUtilization) {
  auto& rm = RiskManager::getInstance();

  RiskLimits limits = defaultLimits();
  limits.maxPositionSize = 10.0;
  rm.initialize(limits);

  rm.onFill(OrderSide::BUY, 100.0, 5.0, "BTC-USD");

  double util = rm.getPositionUtilization();
  EXPECT_NEAR(util, 50.0, 1.0); // 5/10 = 50 %
}

TEST_F(RiskManagerTest, DailyLossUtilization) {
  auto& rm = RiskManager::getInstance();

  RiskLimits limits = defaultLimits();
  limits.dailyLossLimit = 1000.0;
  rm.initialize(limits);

  rm.onPnLUpdate(-500.0);

  double util = rm.getDailyLossUtilization();
  EXPECT_NEAR(util, 50.0, 1.0); // 500/1000 = 50 %
}

// ---------------------------------------------------------------------------
// Per-Symbol Risk Tracking Tests
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, PerSymbolTracking) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  rm.registerSymbol("BTC-USD");
  rm.registerSymbol("ETH-USD");

  rm.onFill(OrderSide::BUY, 100.0, 5.0, "BTC-USD");
  rm.onFill(OrderSide::BUY, 50.0, 3.0, "ETH-USD");

  auto* btcState = rm.getSymbolState("BTC-USD");
  auto* ethState = rm.getSymbolState("ETH-USD");

  ASSERT_NE(btcState, nullptr);
  ASSERT_NE(ethState, nullptr);

  EXPECT_DOUBLE_EQ(btcState->position.load(), 5.0);
  EXPECT_DOUBLE_EQ(ethState->position.load(), 3.0);

  // Global position should be the sum
  EXPECT_DOUBLE_EQ(rm.getPosition(), 8.0);
}

TEST_F(RiskManagerTest, PerSymbolLimits) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  rm.registerSymbol("BTC-USD");

  pinnacle::risk::PerSymbolLimits btcLimits{};
  btcLimits.symbol = "BTC-USD";
  btcLimits.maxPositionSize = 3.0; // Very tight per-symbol limit

  rm.setSymbolLimits(btcLimits);

  // Fill up to per-symbol limit
  rm.onFill(OrderSide::BUY, 100.0, 3.0, "BTC-USD");

  // Next buy on BTC-USD should be rejected (per-symbol limit)
  auto result = rm.checkOrder(OrderSide::BUY, 100.0, 1.0, "BTC-USD");
  EXPECT_EQ(result, RiskCheckResult::REJECTED_POSITION_LIMIT);
}

TEST_F(RiskManagerTest, AggregateAcrossSymbols) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  rm.registerSymbol("BTC-USD");
  rm.registerSymbol("ETH-USD");

  rm.onFill(OrderSide::BUY, 100.0, 2.0, "BTC-USD");
  rm.onFill(OrderSide::SELL, 50.0, 1.0, "ETH-USD");

  // Global position = 2.0 + (-1.0) = 1.0
  EXPECT_DOUBLE_EQ(rm.getPosition(), 1.0);

  // Per-symbol positions
  auto* btcState = rm.getSymbolState("BTC-USD");
  auto* ethState = rm.getSymbolState("ETH-USD");
  ASSERT_NE(btcState, nullptr);
  ASSERT_NE(ethState, nullptr);
  EXPECT_DOUBLE_EQ(btcState->position.load(), 2.0);
  EXPECT_DOUBLE_EQ(ethState->position.load(), -1.0);
}

TEST_F(RiskManagerTest, UnregisteredSymbolFallbackToGlobal) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  // Don't register any symbols — should use global limits
  auto result = rm.checkOrder(OrderSide::BUY, 100.0, 1.0, "UNKNOWN-USD");
  EXPECT_EQ(result, RiskCheckResult::APPROVED);

  EXPECT_EQ(rm.getSymbolState("UNKNOWN-USD"), nullptr);
}

// ---------------------------------------------------------------------------
// Exposure Tests
// ---------------------------------------------------------------------------

TEST_F(RiskManagerTest, RoundTripLeavesNoExposure) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());
  rm.registerSymbol("BTC-USD");

  // Open in two decimal fills and close at another price
  rm.onFill(OrderSide::BUY, 100.0, 0.1, "BTC-USD");
  rm.onFill(OrderSide::BUY, 100.0, 0.2, "BTC-USD");
  EXPECT_DOUBLE_EQ(rm.getState().grossExposure, 30.0);
  EXPECT_DOUBLE_EQ(rm.getState().netExposure, 30.0);
  EXPECT_DOUBLE_EQ(rm.getSymbolState("BTC-USD")->exposure.load(), 30.0);

  rm.onFill(OrderSide::SELL, 110.0, 0.3, "BTC-USD");
  EXPECT_EQ(rm.getState().grossExposure, 0.0);
  EXPECT_EQ(rm.getState().netExposure, 0.0);
  EXPECT_EQ(rm.getSymbolState("BTC-USD")->exposure.load(), 0.0);
}

TEST_F(RiskManagerTest, LongSessionDoesNotUseUpExposure) {
  auto& rm = RiskManager::getInstance();
  auto limits = defaultLimits();
  limits.maxDailyVolume = 1e9;
  limits.maxOrdersPerSecond = 1000000;
  rm.initialize(limits);

  // 10,000 round trips trade 20 times the gross limit of 2,000,000
  for (int i = 0; i < 10000; ++i) {
    ASSERT_EQ(rm.checkOrder(OrderSide::BUY, 1000.0, 2.0, "BTC-USD"),
              RiskCheckResult::APPROVED)
        << "round trip " << i;
    rm.onFill(OrderSide::BUY, 1000.0, 2.0, "BTC-USD");
    ASSERT_EQ(rm.checkOrder(OrderSide::SELL, 1001.0, 2.0, "BTC-USD"),
              RiskCheckResult::APPROVED)
        << "round trip " << i;
    rm.onFill(OrderSide::SELL, 1001.0, 2.0, "BTC-USD");
  }
  EXPECT_EQ(rm.getState().grossExposure, 0.0);
  EXPECT_EQ(rm.getState().netExposure, 0.0);
}

TEST_F(RiskManagerTest, ExposureOfSeveralSymbols) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());

  rm.onFill(OrderSide::BUY, 100.0, 5.0, "BTC-USD");
  rm.onFill(OrderSide::SELL, 50.0, 4.0, "ETH-USD");
  EXPECT_DOUBLE_EQ(rm.getState().grossExposure, 700.0);
  EXPECT_DOUBLE_EQ(rm.getState().netExposure, 300.0);

  // A new price revalues one symbol only
  rm.updateMarkPrice("BTC-USD", 120.0);
  EXPECT_DOUBLE_EQ(rm.getState().grossExposure, 800.0);
  EXPECT_DOUBLE_EQ(rm.getState().netExposure, 400.0);

  // An empty book has no price, and a symbol without fills has no exposure
  rm.updateMarkPrice("BTC-USD", 0.0);
  rm.updateMarkPrice("SOL-USD", 10.0);
  EXPECT_DOUBLE_EQ(rm.getState().grossExposure, 800.0);
}

TEST_F(RiskManagerTest, ReducingOrderPassesAtTheGrossLimit) {
  auto& rm = RiskManager::getInstance();
  auto limits = defaultLimits();
  limits.maxGrossExposure = 1000.0;
  rm.initialize(limits);

  rm.onFill(OrderSide::BUY, 100.0, 10.0, "BTC-USD");
  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 100.0, 1.0, "BTC-USD"),
            RiskCheckResult::REJECTED_EXPOSURE_LIMIT);
  EXPECT_EQ(rm.checkOrder(OrderSide::SELL, 100.0, 1.0, "BTC-USD"),
            RiskCheckResult::APPROVED);
  // The same order adds exposure in another symbol
  EXPECT_EQ(rm.checkOrder(OrderSide::SELL, 100.0, 1.0, "ETH-USD"),
            RiskCheckResult::REJECTED_EXPOSURE_LIMIT);
}

TEST_F(RiskManagerTest, IncreasingOrderRevaluesThePosition) {
  auto& rm = RiskManager::getInstance();
  auto limits = defaultLimits();
  limits.maxGrossExposure = 1150.0;
  rm.initialize(limits);
  rm.onFill(OrderSide::BUY, 100.0, 10.0, "BTC-USD");

  // The fill at 110 would value all 11 units at 110, which is 1210
  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 110.0, 1.0, "BTC-USD"),
            RiskCheckResult::REJECTED_EXPOSURE_LIMIT);
  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 104.0, 1.0, "BTC-USD"),
            RiskCheckResult::APPROVED);
  // Resting orders are part of the revalued position: 11.4 x 104 is 1185.6
  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 104.0, 0.5, "BTC-USD", 0.9),
            RiskCheckResult::REJECTED_EXPOSURE_LIMIT);

  // The net limit follows the same rule
  limits.maxGrossExposure = 1e6;
  limits.maxNetExposure = 1150.0;
  rm.updateLimits(limits);
  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 110.0, 1.0, "BTC-USD"),
            RiskCheckResult::REJECTED_EXPOSURE_LIMIT);
}

TEST_F(RiskManagerTest, LowBidDoesNotHideExposure) {
  auto& rm = RiskManager::getInstance();
  auto limits = defaultLimits();
  limits.maxGrossExposure = 1000.0;
  rm.initialize(limits);
  rm.onFill(OrderSide::BUY, 100.0, 10.0, "BTC-USD");

  // 11 units at 50 are only 550, but the position is worth 1000 now
  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 50.0, 1.0, "BTC-USD"),
            RiskCheckResult::REJECTED_EXPOSURE_LIMIT);
}

TEST_F(RiskManagerTest, ReducingOrderAboveTheMarkPricePasses) {
  auto& rm = RiskManager::getInstance();
  auto limits = defaultLimits();
  limits.maxGrossExposure = 1000.0;
  rm.initialize(limits);
  rm.onFill(OrderSide::BUY, 100.0, 10.0, "BTC-USD");

  // 9.9 units at 102 are 1009.8, but the order only reduces the position
  EXPECT_EQ(rm.checkOrder(OrderSide::SELL, 102.0, 0.1, "BTC-USD"),
            RiskCheckResult::APPROVED);
}

TEST_F(RiskManagerTest, RestingOrdersCountTowardsLimits) {
  auto& rm = RiskManager::getInstance();
  auto limits = defaultLimits();
  limits.maxPositionSize = 10.0;
  rm.initialize(limits);

  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 100.0, 4.0, "BTC-USD", 6.0),
            RiskCheckResult::APPROVED);
  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 100.0, 4.0, "BTC-USD", 7.0),
            RiskCheckResult::REJECTED_POSITION_LIMIT);
  EXPECT_EQ(rm.checkOrder(OrderSide::SELL, 100.0, 4.0, "BTC-USD", 7.0),
            RiskCheckResult::REJECTED_POSITION_LIMIT);

  limits.maxPositionSize = 100.0;
  limits.maxGrossExposure = 1000.0;
  rm.initialize(limits);
  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 100.0, 4.0, "BTC-USD", 6.0),
            RiskCheckResult::APPROVED);
  EXPECT_EQ(rm.checkOrder(OrderSide::BUY, 100.0, 4.0, "BTC-USD", 7.0),
            RiskCheckResult::REJECTED_EXPOSURE_LIMIT);
}

TEST_F(RiskManagerTest, ExposureSurvivesJsonRoundTrip) {
  auto& rm = RiskManager::getInstance();
  rm.initialize(defaultLimits());
  rm.onFill(OrderSide::BUY, 100.0, 5.0, "BTC-USD");
  rm.onFill(OrderSide::BUY, 50.0, 2.0, "ETH-USD");
  auto saved = rm.toJson();

  rm.initialize(defaultLimits());
  rm.registerSymbol("BTC-USD");
  rm.registerSymbol("SOL-USD");
  rm.onFill(OrderSide::BUY, 10.0, 1.0, "SOL-USD");
  rm.fromJson(saved);
  EXPECT_DOUBLE_EQ(rm.getState().grossExposure, 600.0);
  EXPECT_DOUBLE_EQ(rm.getSymbolState("BTC-USD")->exposure.load(), 500.0);
  // Not in the saved state
  EXPECT_EQ(rm.getSymbolState("SOL-USD")->exposure.load(), 0.0);

  // Closing one restored position leaves the other
  rm.onFill(OrderSide::SELL, 100.0, 5.0, "BTC-USD");
  EXPECT_DOUBLE_EQ(rm.getState().grossExposure, 100.0);
  EXPECT_DOUBLE_EQ(rm.getState().netExposure, 100.0);
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
