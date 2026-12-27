#include "../../core/orderbook/OrderBook.h"
#include "../../core/persistence/PersistenceManager.h"
#include "../../core/utils/TimeUtils.h"
#include "../../strategies/basic/BasicMarketMaker.h"
#include "../../strategies/config/StrategyConfig.h"
#include <filesystem>
#include <functional>
#include <gtest/gtest.h>
#include <memory>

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
