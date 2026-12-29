#include "../../core/orderbook/OrderBook.h"
#include "../../core/persistence/PersistenceManager.h"
#include "../../core/utils/TimeUtils.h"
#include "../../strategies/basic/BasicMarketMaker.h"
#include "../../strategies/config/StrategyConfig.h"
#include <cmath>
#include <filesystem>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <set>

using namespace pinnacle;
using namespace pinnacle::strategy;

// Test fixture for strategy tests
class StrategyTestFixture : public ::testing::Test {
protected:
  void SetUp() override {
    // Initialize persistence manager with a temporary directory
    tempDir = std::filesystem::temp_directory_path() / "pinnaclemm_test";
    std::filesystem::create_directories(tempDir);
    auto& persistenceManager = persistence::PersistenceManager::getInstance();
    persistenceManager.initialize(tempDir.string());

    // Create order book
    orderBook = std::make_shared<OrderBook>("BTC-USD");

    // Create default config
    config = StrategyConfig();
    config.symbol = "BTC-USD";
    config.baseSpreadBps = 10.0;
    config.orderQuantity = 0.01;

    // Initialize strategy
    strategy = std::make_shared<BasicMarketMaker>("BTC-USD", config);
    strategy->initialize(orderBook);
  }

  void TearDown() override {
    if (strategy->isRunning()) {
      strategy->stop();
    }
    orderBook->clear();
    // Clean up temporary directory
    if (std::filesystem::exists(tempDir)) {
      std::filesystem::remove_all(tempDir);
    }
  }

  std::shared_ptr<OrderBook> orderBook;
  StrategyConfig config;
  std::shared_ptr<BasicMarketMaker> strategy;
  std::filesystem::path tempDir;
};

// Test strategy initialization
TEST_F(StrategyTestFixture, StrategyInitialization) {
  ASSERT_FALSE(strategy->isRunning());

  // Start the strategy
  ASSERT_TRUE(strategy->start());
  ASSERT_TRUE(strategy->isRunning());

  // Stop the strategy
  ASSERT_TRUE(strategy->stop());
  ASSERT_FALSE(strategy->isRunning());
}

// Test config validation
TEST_F(StrategyTestFixture, ConfigValidation) {
  std::string errorReason;
  ASSERT_TRUE(config.validate(errorReason));

  // Test invalid config
  StrategyConfig invalidConfig = config;
  invalidConfig.baseSpreadBps = -1.0; // Invalid value
  ASSERT_FALSE(invalidConfig.validate(errorReason));
  ASSERT_FALSE(errorReason.empty());
}

// Test strategy behavior with market data
TEST_F(StrategyTestFixture, MarketDataResponse) {
  // Start the strategy
  ASSERT_TRUE(strategy->start());

  // Add some orders to create a market
  auto buyOrder = std::make_shared<Order>(
      "buy-1", "BTC-USD", OrderSide::BUY, OrderType::LIMIT, 9900.0, 1.0,
      pinnacle::utils::TimeUtils::getCurrentNanos() // Fix namespace
  );

  auto sellOrder = std::make_shared<Order>(
      "sell-1", "BTC-USD", OrderSide::SELL, OrderType::LIMIT, 10100.0, 1.0,
      pinnacle::utils::TimeUtils::getCurrentNanos() // Fix namespace
  );

  orderBook->addOrder(buyOrder);
  orderBook->addOrder(sellOrder);

  // Let the strategy run for a short time
  std::this_thread::sleep_for(std::chrono::milliseconds(500));

  // Stop the strategy
  ASSERT_TRUE(strategy->stop());

  // Check strategy statistics
  std::string stats = strategy->getStatistics();
  ASSERT_FALSE(stats.empty());
}

// The quotes the strategy makes for one market data tick at the given position
struct Quotes {
  std::shared_ptr<Order> bid;
  std::shared_ptr<Order> ask;
};

static Quotes quotesAt(const StrategyConfig& config, double position,
                       double bid = 9999.0, double ask = 10001.0) {
  BasicMarketMaker maker(config.symbol, config);
  if (position != 0.0) {
    maker.onBacktestFill(position > 0.0 ? OrderSide::BUY : OrderSide::SELL,
                         10000.0, std::abs(position), 1);
  }
  analytics::MarketDataPoint data;
  data.timestamp = 1;
  data.bid = bid;
  data.ask = ask;
  maker.updateMarketData(data);
  Quotes quotes;
  for (const auto& order : maker.getPendingOrders()) {
    (order->isBuy() ? quotes.bid : quotes.ask) = order;
  }
  return quotes;
}

TEST_F(StrategyTestFixture, NoQuoteThatWouldPassThePositionLimit) {
  config.maxPosition = 1.0;
  config.orderQuantity = 0.5;
  config.minOrderQuantity = 0.1;

  for (double position : {1.0, 1.5}) { // at and past the limit
    Quotes quotes = quotesAt(config, position);
    EXPECT_FALSE(quotes.bid) << position;
    ASSERT_TRUE(quotes.ask) << position;
    EXPECT_DOUBLE_EQ(quotes.ask->getQuantity(), 0.5);

    quotes = quotesAt(config, -position);
    EXPECT_FALSE(quotes.ask) << -position;
    ASSERT_TRUE(quotes.bid) << -position;
    EXPECT_DOUBLE_EQ(quotes.bid->getQuantity(), 0.5);
  }

  // Less than the smallest order is left
  EXPECT_FALSE(quotesAt(config, 0.95).bid);
  // Halfway the quantity is reduced, as before
  Quotes halfway = quotesAt(config, 0.5);
  ASSERT_TRUE(halfway.bid);
  EXPECT_DOUBLE_EQ(halfway.bid->getQuantity(), 0.25);
  // The minimum quantity still fits
  Quotes nearLimit = quotesAt(config, 0.88);
  ASSERT_TRUE(nearLimit.bid);
  EXPECT_DOUBLE_EQ(nearLimit.bid->getQuantity(), 0.1);
}

TEST_F(StrategyTestFixture, SkewScalesWithTheSpreadAroundTheTarget) {
  config.maxPosition = 1.0;
  config.minOrderQuantity = 0.001;
  config.targetPosition = 0.5;
  config.inventorySkewFactor = utils::Factor(0.5);

  // 10 bps of 10000 is a spread of 10
  Quotes onTarget = quotesAt(config, 0.5);
  ASSERT_TRUE(onTarget.bid && onTarget.ask);
  EXPECT_NEAR(onTarget.bid->getPrice(), 9995.0, 1e-9);
  EXPECT_NEAR(onTarget.ask->getPrice(), 10005.0, 1e-9);

  // 0.4 above the target: 0.5 * 0.4 * half the spread
  Quotes above = quotesAt(config, 0.9);
  ASSERT_TRUE(above.bid && above.ask);
  EXPECT_NEAR(above.bid->getPrice(), 9994.0, 1e-9);
  EXPECT_NEAR(above.ask->getPrice(), 10004.0, 1e-9);

  // Below the target both quotes move up to buy
  Quotes below = quotesAt(config, 0.0);
  ASSERT_TRUE(below.bid && below.ask);
  EXPECT_NEAR(below.bid->getPrice(), 9996.25, 1e-9);
  EXPECT_NEAR(below.ask->getPrice(), 10006.25, 1e-9);

  // A full skew far from the target never crosses the mid price
  config.inventorySkewFactor = utils::Factor(1.0);
  Quotes extreme = quotesAt(config, 5.0);
  ASSERT_TRUE(extreme.ask);
  EXPECT_NEAR(extreme.ask->getPrice(), 10000.0, 1e-9);
}

TEST_F(StrategyTestFixture, QuotesAreRoundedToTheTick) {
  config.tickSize = 0.5;
  // Mid 10000.1, spread 10.0001: unrounded 9995.09995 and 10005.10005
  Quotes quotes = quotesAt(config, 0.0, 9999.1, 10001.1);
  ASSERT_TRUE(quotes.bid && quotes.ask);
  EXPECT_DOUBLE_EQ(quotes.bid->getPrice(), 9995.0);
  EXPECT_DOUBLE_EQ(quotes.ask->getPrice(), 10005.5);

  // A price that is on a tick stays there
  config.tickSize = 0.1;
  quotes = quotesAt(config, 0.0);
  ASSERT_TRUE(quotes.bid && quotes.ask);
  EXPECT_NEAR(quotes.bid->getPrice(), 9995.0, 1e-6);
  EXPECT_NEAR(quotes.ask->getPrice(), 10005.0, 1e-6);

  std::string errorReason;
  EXPECT_TRUE(config.validate(errorReason));
  config.tickSize = -0.1;
  EXPECT_FALSE(config.validate(errorReason));
}

TEST_F(StrategyTestFixture, OrderIdsAreUniqueForOneTimestamp) {
  BasicMarketMaker maker(config.symbol, config);
  analytics::MarketDataPoint data;
  data.timestamp = 1;
  data.bid = 9999.0;
  data.ask = 10001.0;
  std::set<std::string> ids;
  for (int i = 0; i < 3; ++i) {
    maker.updateMarketData(data);
    for (const auto& order : maker.getPendingOrders()) {
      EXPECT_TRUE(ids.insert(order->getOrderId()).second)
          << order->getOrderId();
    }
  }
  EXPECT_EQ(ids.size(), 6u);
}

// Canceled orders must be forgotten, or every quote cycle cancels every order
// ever placed again
TEST_F(StrategyTestFixture, CanceledOrdersAreNotTracked) {
  config.quoteUpdateIntervalMs = 1;
  orderBook = std::make_shared<OrderBook>("BTC-USD");
  strategy = std::make_shared<BasicMarketMaker>("BTC-USD", config);
  ASSERT_TRUE(strategy->initialize(orderBook));

  const uint64_t now = pinnacle::utils::TimeUtils::getCurrentNanos();
  orderBook->addOrder(std::make_shared<Order>(
      "buy-1", "BTC-USD", OrderSide::BUY, OrderType::LIMIT, 9900.0, 1.0, now));
  orderBook->addOrder(std::make_shared<Order>("sell-1", "BTC-USD",
                                              OrderSide::SELL, OrderType::LIMIT,
                                              10100.0, 1.0, now));

  auto statistic = [this](const std::string& name) {
    const std::string stats = strategy->getStatistics();
    return std::stoull(stats.substr(stats.find(name) + name.size()));
  };

  // A callback of the book may read the strategy that changes the book
  orderBook->registerUpdateCallback(
      [this](const OrderBook&) { strategy->getActiveOrderCount(); });

  ASSERT_TRUE(strategy->start());
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  size_t maxActive = 0;
  while (statistic("Quote Updates: ") < 50 &&
         std::chrono::steady_clock::now() < deadline) {
    maxActive = std::max(maxActive, strategy->getActiveOrderCount());
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  ASSERT_TRUE(strategy->stop());

  ASSERT_GE(statistic("Quote Updates: "), 50u);
  const auto placed = statistic("Orders Placed: ");
  EXPECT_GT(placed, 10u);
  // One bid and one ask per cycle
  EXPECT_LE(maxActive, 2u);
  EXPECT_EQ(strategy->getActiveOrderCount(), 0u);
  EXPECT_EQ(statistic("Orders Canceled: "), placed);
  // Only the two orders that made the market are left
  EXPECT_EQ(orderBook->getOrderCount(), 2u);
}

// A fill can arrive after the order was canceled. It must still change the
// position, and only once.
TEST_F(StrategyTestFixture, FillAfterCancelChangesPosition) {
  config.quoteUpdateIntervalMs = 1;
  orderBook = std::make_shared<OrderBook>("BTC-USD");
  strategy = std::make_shared<BasicMarketMaker>("BTC-USD", config);
  ASSERT_TRUE(strategy->initialize(orderBook));

  const uint64_t now = pinnacle::utils::TimeUtils::getCurrentNanos();
  orderBook->addOrder(std::make_shared<Order>(
      "buy-1", "BTC-USD", OrderSide::BUY, OrderType::LIMIT, 9900.0, 1.0, now));
  orderBook->addOrder(std::make_shared<Order>("sell-1", "BTC-USD",
                                              OrderSide::SELL, OrderType::LIMIT,
                                              10100.0, 1.0, now));

  auto waitFor = [](const std::function<bool()>& condition) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!condition() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    return condition();
  };

  ASSERT_TRUE(strategy->start());

  // Take the ID of one of the strategy's bids
  std::string orderId;
  ASSERT_TRUE(waitFor([&] {
    for (const auto& level : orderBook->getBidLevels(5)) {
      for (const auto& order : level.orders) {
        if (order->getOrderId() != "buy-1") {
          orderId = order->getOrderId();
          return true;
        }
      }
    }
    return false;
  }));

  // The next quote cycle cancels it
  ASSERT_TRUE(waitFor([&] { return orderBook->getOrder(orderId) == nullptr; }));

  strategy->onOrderUpdate(orderId, OrderStatus::PARTIALLY_FILLED, 0.01, now);
  EXPECT_TRUE(waitFor([&] { return strategy->getPosition() != 0.0; }));
  strategy->onOrderUpdate(orderId, OrderStatus::CANCELED, 0.01, now);
  ASSERT_TRUE(strategy->stop());
  EXPECT_DOUBLE_EQ(strategy->getPosition(), 0.01);

  const std::string stats = strategy->getStatistics();
  EXPECT_NE(stats.find("Orders Filled: 1\n"), std::string::npos) << stats;
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
