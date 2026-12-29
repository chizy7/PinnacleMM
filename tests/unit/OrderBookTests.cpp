#include "../../core/orderbook/OrderBook.h"
#include "../../core/persistence/PersistenceManager.h"
#include "../../core/utils/DomainTypes.h"
#include "../../core/utils/TimeUtils.h"

#include <atomic>
#include <barrier>
#include <chrono>
#include <filesystem>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace pinnacle;

// Test fixture for OrderBook tests
class OrderBookTest : public ::testing::Test {
protected:
  void SetUp() override {
    // Initialize persistence manager with a temporary directory
    tempDir = std::filesystem::temp_directory_path() / "pinnaclemm_test";
    std::filesystem::create_directories(tempDir);
    auto& persistenceManager = persistence::PersistenceManager::getInstance();
    persistenceManager.initialize(tempDir.string());

    orderBook = std::make_shared<OrderBook>("BTC-USD");
  }

  void TearDown() override {
    orderBook->clear();
    // Clean up temporary directory
    if (std::filesystem::exists(tempDir)) {
      std::filesystem::remove_all(tempDir);
    }
  }

  // Helper to create a buy order
  std::shared_ptr<Order> createBuyOrder(double price, double quantity) {
    std::string orderId = "buy-" + std::to_string(orderIdCounter++);
    return std::make_shared<Order>(orderId, "BTC-USD", OrderSide::BUY,
                                   OrderType::LIMIT, price, quantity,
                                   utils::TimeUtils::getCurrentNanos());
  }

  // Helper to create a sell order
  std::shared_ptr<Order> createSellOrder(double price, double quantity) {
    std::string orderId = "sell-" + std::to_string(orderIdCounter++);
    return std::make_shared<Order>(orderId, "BTC-USD", OrderSide::SELL,
                                   OrderType::LIMIT, price, quantity,
                                   utils::TimeUtils::getCurrentNanos());
  }

  std::shared_ptr<OrderBook> orderBook;
  int orderIdCounter = 1;
  std::filesystem::path tempDir;
};

// Test adding orders
TEST_F(OrderBookTest, AddOrder) {
  auto buyOrder = createBuyOrder(10000.0, 1.0);
  auto sellOrder = createSellOrder(10100.0, 1.0);

  // Add orders
  EXPECT_TRUE(orderBook->addOrder(buyOrder));
  EXPECT_TRUE(orderBook->addOrder(sellOrder));

  // Verify order count
  EXPECT_EQ(orderBook->getOrderCount(), 2);

  // Verify best prices
  EXPECT_EQ(orderBook->getBestBidPrice(), 10000.0);
  EXPECT_EQ(orderBook->getBestAskPrice(), 10100.0);

  // Verify spread and mid price
  EXPECT_EQ(orderBook->getSpread(), 100.0);
  EXPECT_EQ(orderBook->getMidPrice(), 10050.0);
}

// Test canceling orders
TEST_F(OrderBookTest, AddOrderRejectsUnusableOrders) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  const double inf = std::numeric_limits<double>::infinity();
  int id = 0;
  auto makeOrder = [&id](OrderSide side, double price, double quantity) {
    return std::make_shared<Order>("unusable-" + std::to_string(++id),
                                   "BTC-USD", side, OrderType::LIMIT, price,
                                   quantity, 1);
  };

  for (OrderSide side : {OrderSide::BUY, OrderSide::SELL}) {
    for (double bad : {nan, inf, 0.0}) {
      EXPECT_FALSE(orderBook->addOrder(makeOrder(side, bad, 1.0)))
          << "price " << bad;
      EXPECT_FALSE(orderBook->addOrder(makeOrder(side, 10000.0, bad)))
          << "quantity " << bad;
    }

    auto canceled = makeOrder(side, 10000.0, 1.0);
    ASSERT_TRUE(canceled->cancel(2));
    EXPECT_FALSE(orderBook->addOrder(canceled));

    auto filled = makeOrder(side, 10000.0, 1.0);
    ASSERT_TRUE(filled->fill(1.0, 2));
    EXPECT_FALSE(orderBook->addOrder(filled));

    auto rejected = makeOrder(side, 10000.0, 1.0);
    ASSERT_TRUE(rejected->reject(2));
    EXPECT_FALSE(orderBook->addOrder(rejected));

    auto expired = makeOrder(side, 10000.0, 1.0);
    ASSERT_TRUE(expired->expire(2));
    EXPECT_FALSE(orderBook->addOrder(expired));
  }

  // Nothing was left behind, not even an empty price level
  EXPECT_EQ(orderBook->getOrderCount(), 0);
  EXPECT_TRUE(orderBook->getBidLevels(5).empty());
  EXPECT_TRUE(orderBook->getAskLevels(5).empty());

  // A partially filled order is still active, for example after a restart
  auto partial = makeOrder(OrderSide::BUY, 10000.0, 1.0);
  ASSERT_TRUE(partial->fill(0.4, 2));
  EXPECT_TRUE(orderBook->addOrder(partial));
}

TEST_F(OrderBookTest, CancelOrder) {
  auto buyOrder = createBuyOrder(10000.0, 1.0);
  auto sellOrder = createSellOrder(10100.0, 1.0);

  // Add orders
  EXPECT_TRUE(orderBook->addOrder(buyOrder));
  EXPECT_TRUE(orderBook->addOrder(sellOrder));

  // Cancel buy order
  EXPECT_TRUE(orderBook->cancelOrder(buyOrder->getOrderId()));

  // Verify order count
  EXPECT_EQ(orderBook->getOrderCount(), 1);

  // Verify best prices
  EXPECT_EQ(orderBook->getBestBidPrice(), 0.0);
  EXPECT_EQ(orderBook->getBestAskPrice(), 10100.0);
}

// Test executing orders
TEST_F(OrderBookTest, ExecuteOrder) {
  auto buyOrder = createBuyOrder(10000.0, 1.0);
  auto sellOrder = createSellOrder(10100.0, 1.0);

  // Add orders
  EXPECT_TRUE(orderBook->addOrder(buyOrder));
  EXPECT_TRUE(orderBook->addOrder(sellOrder));

  // Partially execute buy order
  EXPECT_TRUE(orderBook->executeOrder(buyOrder->getOrderId(), 0.5));

  // Verify order status
  auto updatedBuyOrder = orderBook->getOrder(buyOrder->getOrderId());
  EXPECT_EQ(updatedBuyOrder->getStatus(), OrderStatus::PARTIALLY_FILLED);
  EXPECT_EQ(updatedBuyOrder->getFilledQuantity(), 0.5);

  // Fully execute buy order
  EXPECT_TRUE(orderBook->executeOrder(buyOrder->getOrderId(), 0.5));

  // Verify order count (buy order should be removed)
  EXPECT_EQ(orderBook->getOrderCount(), 1);

  // Verify best prices
  EXPECT_EQ(orderBook->getBestBidPrice(), 0.0);
  EXPECT_EQ(orderBook->getBestAskPrice(), 10100.0);
}

// Test market orders
TEST_F(OrderBookTest, MarketOrder) {
  // Add multiple buy and sell orders at different price levels
  orderBook->addOrder(createBuyOrder(10000.0, 1.0));
  orderBook->addOrder(createBuyOrder(9900.0, 2.0));
  orderBook->addOrder(createBuyOrder(9800.0, 3.0));

  orderBook->addOrder(createSellOrder(10100.0, 1.0));
  orderBook->addOrder(createSellOrder(10200.0, 2.0));
  orderBook->addOrder(createSellOrder(10300.0, 3.0));

  // Execute a buy market order
  std::vector<std::pair<std::string, double>> fills;
  double executedQuantity =
      orderBook->executeMarketOrder(OrderSide::BUY, 2.0, fills);

  // Verify execution
  EXPECT_EQ(executedQuantity, 2.0);
  EXPECT_EQ(fills.size(), 2); // Fills against 2 sell orders

  // Verify order book state
  EXPECT_EQ(orderBook->getOrderCount(), 5); // 3 buys + 2 remaining sells
  EXPECT_EQ(orderBook->getBestAskPrice(), 10200.0);

  // Execute a sell market order
  fills.clear();
  executedQuantity = orderBook->executeMarketOrder(OrderSide::SELL, 4.0, fills);

  // Verify execution
  EXPECT_EQ(executedQuantity, 4.0);
  EXPECT_EQ(fills.size(), 3); // Fills against 3 buy orders

  // Verify order book state
  EXPECT_EQ(orderBook->getOrderCount(), 3); // Remaining: 0 buys, 3 sells
  EXPECT_EQ(orderBook->getBestBidPrice(), 9800.0);
}

// Decimal quantities are not exact in binary: 0.1 + 0.2 > 0.3 and
// 0.03 + (0.33 - 0.03) > 0.33
TEST_F(OrderBookTest, ExecuteOrderWithInexactQuantities) {
  auto order = createSellOrder(10100.0, 0.3);
  ASSERT_TRUE(orderBook->addOrder(order));

  EXPECT_TRUE(orderBook->executeOrder(order->getOrderId(), 0.1));
  EXPECT_EQ(order->getStatus(), OrderStatus::PARTIALLY_FILLED);
  EXPECT_TRUE(orderBook->executeOrder(order->getOrderId(), 0.2));

  EXPECT_EQ(order->getStatus(), OrderStatus::FILLED);
  EXPECT_EQ(order->getRemainingQuantity(), 0.0);
  EXPECT_EQ(orderBook->getOrderCount(), 0);
  EXPECT_EQ(orderBook->getAskLevels(1).size(), 0);
}

TEST_F(OrderBookTest, MarketOrderFillsTheBestPriceCompletely) {
  auto best = createSellOrder(10100.0, 0.33);
  auto worse = createSellOrder(10200.0, 1.0);
  ASSERT_TRUE(orderBook->addOrder(best));
  ASSERT_TRUE(orderBook->addOrder(worse));

  std::vector<std::pair<std::string, double>> fills;
  orderBook->executeMarketOrder(OrderSide::BUY, 0.03, fills);
  double executed =
      orderBook->executeMarketOrder(OrderSide::BUY, 0.33 - 0.03, fills);

  EXPECT_DOUBLE_EQ(executed, 0.30);
  ASSERT_EQ(fills.size(), 1);
  EXPECT_EQ(fills[0].first, best->getOrderId());
  EXPECT_EQ(best->getStatus(), OrderStatus::FILLED);
  EXPECT_EQ(worse->getFilledQuantity(), 0.0);
  EXPECT_EQ(orderBook->getBestAskPrice(), 10200.0);
}

TEST_F(OrderBookTest, MarketOrderLeavesNoDust) {
  // 0.3 - 0.1 - 0.2 leaves 5.6e-17 of the market order, which must not trade
  // with the next order
  auto first = createBuyOrder(10000.0, 0.1);
  auto second = createBuyOrder(9900.0, 0.2 - 5e-17);
  auto third = createBuyOrder(9800.0, 1.0);
  ASSERT_TRUE(orderBook->addOrder(first));
  ASSERT_TRUE(orderBook->addOrder(second));
  ASSERT_TRUE(orderBook->addOrder(third));

  std::vector<std::pair<std::string, double>> fills;
  orderBook->executeMarketOrder(OrderSide::SELL, 0.3, fills);

  EXPECT_EQ(fills.size(), 2);
  EXPECT_EQ(third->getStatus(), OrderStatus::NEW);
  EXPECT_EQ(orderBook->getOrderCount(), 1);
}

TEST_F(OrderBookTest, RepeatedDecimalFillsCompleteAnOrder) {
  // Every split of a quantity into two decimal parts must complete the order
  for (int total = 2; total <= 100; ++total) {
    for (int part = 1; part < total; ++part) {
      auto order = createSellOrder(10100.0, total / 100.0);
      ASSERT_TRUE(orderBook->addOrder(order));
      ASSERT_TRUE(orderBook->executeOrder(order->getOrderId(), part / 100.0));
      ASSERT_TRUE(orderBook->executeOrder(order->getOrderId(),
                                          order->getRemainingQuantity()));
      ASSERT_EQ(order->getStatus(), OrderStatus::FILLED)
          << part << " of " << total;
      ASSERT_EQ(orderBook->getOrderCount(), 0);
    }
  }
}

TEST_F(OrderBookTest, SmallestLotIsNotRounding) {
  for (double quantity : {1000.0, 20000.0, 1000000.0}) {
    orderBook->clear();
    auto order = createSellOrder(10100.0, quantity);
    ASSERT_TRUE(orderBook->addOrder(order));

    EXPECT_FALSE(
        orderBook->executeOrder(order->getOrderId(), quantity + 0.00000001));
    EXPECT_TRUE(
        orderBook->executeOrder(order->getOrderId(), quantity - 0.00000001));
    EXPECT_EQ(order->getStatus(), OrderStatus::PARTIALLY_FILLED) << quantity;
    EXPECT_EQ(orderBook->getOrderCount(), 1) << quantity;
  }
}

TEST_F(OrderBookTest, RoundedFillKeepsTheLevelVolumeExact) {
  auto order = createSellOrder(10100.0, 1000.0);
  ASSERT_TRUE(orderBook->addOrder(order));
  ASSERT_TRUE(orderBook->addOrder(createSellOrder(10100.0, 1.0)));

  // Within the tolerance, so the order is filled with exactly 1000
  ASSERT_TRUE(orderBook->executeOrder(order->getOrderId(), 1000.0 + 5e-10));
  EXPECT_EQ(order->getStatus(), OrderStatus::FILLED);
  EXPECT_EQ(orderBook->getVolumeAtPrice(10100.0), 1.0);
}

TEST_F(OrderBookTest, FillRejectsNaN) {
  auto order = createSellOrder(10100.0, 1.0);
  ASSERT_TRUE(orderBook->addOrder(order));

  EXPECT_FALSE(orderBook->executeOrder(
      order->getOrderId(), std::numeric_limits<double>::quiet_NaN()));
  EXPECT_EQ(order->getFilledQuantity(), 0.0);
}

TEST_F(OrderBookTest, GetBidLevelsZeroDepth) {
  auto buyOrder1 = createBuyOrder(1000.0, 1.0);

  ASSERT_TRUE(orderBook->addOrder(buyOrder1));
  EXPECT_EQ(orderBook->getBidLevels(0).size(), 0);
}

TEST_F(OrderBookTest, GetAskLevelsZeroDepth) {
  auto sellOrder1 = createSellOrder(100.0, 1.0);

  ASSERT_TRUE(orderBook->addOrder(sellOrder1));
  EXPECT_EQ(orderBook->getAskLevels(0).size(), 0);
}

TEST_F(OrderBookTest, CalculateOrderBookImbalanceZeroDepth) {
  auto buyOrder1 = createBuyOrder(1000.0, 1.0);

  ASSERT_TRUE(orderBook->addOrder(buyOrder1));
  EXPECT_EQ(orderBook->calculateOrderBookImbalance(0), 0.0);
}

// Test price level management
TEST_F(OrderBookTest, PriceLevels) {
  // Add multiple orders at the same price level
  auto buyOrder1 = createBuyOrder(10000.0, 1.0);
  auto buyOrder2 = createBuyOrder(10000.0, 2.0);
  auto buyOrder3 = createBuyOrder(9900.0, 3.0);

  orderBook->addOrder(buyOrder1);
  orderBook->addOrder(buyOrder2);
  orderBook->addOrder(buyOrder3);

  // Verify bid levels
  auto bidLevels = orderBook->getBidLevels(10);
  EXPECT_EQ(bidLevels.size(), 2);
  EXPECT_EQ(bidLevels[0].price, 10000.0);
  EXPECT_EQ(bidLevels[0].totalQuantity, 3.0);
  EXPECT_EQ(bidLevels[1].price, 9900.0);
  EXPECT_EQ(bidLevels[1].totalQuantity, 3.0);

  // Cancel one order at the best price level
  orderBook->cancelOrder(buyOrder1->getOrderId());

  // Verify updated bid levels
  bidLevels = orderBook->getBidLevels(10);
  EXPECT_EQ(bidLevels.size(), 2);
  EXPECT_EQ(bidLevels[0].price, 10000.0);
  EXPECT_EQ(bidLevels[0].totalQuantity, 2.0);

  // Cancel the last order at the best price level
  orderBook->cancelOrder(buyOrder2->getOrderId());

  // Verify that the price level is removed
  bidLevels = orderBook->getBidLevels(10);
  EXPECT_EQ(bidLevels.size(), 1);
  EXPECT_EQ(bidLevels[0].price, 9900.0);
}

// Test order book imbalance calculation
TEST_F(OrderBookTest, OrderBookImbalance) {
  // Add orders with more volume on the bid side
  orderBook->addOrder(createBuyOrder(10000.0, 5.0));
  orderBook->addOrder(createBuyOrder(9900.0, 5.0));

  orderBook->addOrder(createSellOrder(10100.0, 2.0));
  orderBook->addOrder(createSellOrder(10200.0, 2.0));

  // Calculate imbalance
  double imbalance = orderBook->calculateOrderBookImbalance(10);

  // Verify positive imbalance (more bids than asks)
  EXPECT_GT(imbalance, 0.0);

  // Clear order book
  orderBook->clear();

  // Add orders with more volume on the ask side
  orderBook->addOrder(createBuyOrder(10000.0, 2.0));
  orderBook->addOrder(createBuyOrder(9900.0, 2.0));

  orderBook->addOrder(createSellOrder(10100.0, 5.0));
  orderBook->addOrder(createSellOrder(10200.0, 5.0));

  // Calculate imbalance
  imbalance = orderBook->calculateOrderBookImbalance(10);

  // Verify negative imbalance (more asks than bids)
  EXPECT_LT(imbalance, 0.0);
}

// Test market impact calculation
TEST_F(OrderBookTest, MarketImpact) {
  // Add orders at different price levels
  orderBook->addOrder(createBuyOrder(10000.0, 1.0));
  orderBook->addOrder(createBuyOrder(9900.0, 2.0));
  orderBook->addOrder(createBuyOrder(9800.0, 3.0));

  orderBook->addOrder(createSellOrder(10100.0, 1.0));
  orderBook->addOrder(createSellOrder(10200.0, 2.0));
  orderBook->addOrder(createSellOrder(10300.0, 3.0));

  // Calculate impact of a small buy order
  double impact1 = orderBook->calculateMarketImpact(OrderSide::BUY, 0.5);

  // Calculate impact of a larger buy order
  double impact2 = orderBook->calculateMarketImpact(OrderSide::BUY, 2.5);

  // Verify that larger order has higher price impact
  EXPECT_GT(impact2, impact1);

  // Calculate impact of a small sell order
  double impact3 = orderBook->calculateMarketImpact(OrderSide::SELL, 0.5);

  // Calculate impact of a larger sell order
  double impact4 = orderBook->calculateMarketImpact(OrderSide::SELL, 2.5);

  // Verify that larger order has lower price impact (for sells)
  EXPECT_LT(impact4, impact3);
}

// Test order book snapshot
TEST_F(OrderBookTest, OrderBookSnapshot) {
  // Add orders
  orderBook->addOrder(createBuyOrder(10000.0, 1.0));
  orderBook->addOrder(createBuyOrder(9900.0, 2.0));

  orderBook->addOrder(createSellOrder(10100.0, 1.0));
  orderBook->addOrder(createSellOrder(10200.0, 2.0));

  // Take snapshot
  auto snapshot = orderBook->getSnapshot();

  // Verify snapshot
  EXPECT_EQ(snapshot->getSymbol(), "BTC-USD");
  EXPECT_EQ(snapshot->getBids().size(), 2);
  EXPECT_EQ(snapshot->getAsks().size(), 2);
  EXPECT_EQ(snapshot->getBids()[0].price, 10000.0);
  EXPECT_EQ(snapshot->getBids()[1].price, 9900.0);
  EXPECT_EQ(snapshot->getAsks()[0].price, 10100.0);
  EXPECT_EQ(snapshot->getAsks()[1].price, 10200.0);

  // Modify order book after snapshot
  orderBook->cancelOrder(snapshot->getBids()[0].orders[0]->getOrderId());

  // Verify that snapshot remains unchanged
  EXPECT_EQ(snapshot->getBids().size(), 2);
  EXPECT_EQ(snapshot->getBids()[0].price, 10000.0);
}

// Test concurrent order operations
TEST_F(OrderBookTest, ConcurrentOperations) {
  const int numOrders = 1000;
  const int numThreads = 4;

  // Add a large number of orders
  for (int i = 0; i < numOrders; ++i) {
    if (i % 2 == 0) {
      orderBook->addOrder(createBuyOrder(10000.0 - i * 0.1, 1.0));
    } else {
      orderBook->addOrder(createSellOrder(10100.0 + i * 0.1, 1.0));
    }
  }

  // Launch threads to concurrently query the order book
  std::vector<std::thread> threads;
  std::atomic<int> snapshotCount(0);

  for (int t = 0; t < numThreads; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 100; ++i) {
        auto snapshot = orderBook->getSnapshot();
        if (snapshot) {
          snapshotCount++;
        }

        orderBook->getBestBidPrice();
        orderBook->getBestAskPrice();
        orderBook->getMidPrice();
        orderBook->getSpread();

        // Small sleep to simulate workload
        std::this_thread::sleep_for(std::chrono::microseconds(10));
      }
    });
  }

  // Wait for all threads to finish
  for (auto& thread : threads) {
    thread.join();
  }

  // Verify that all snapshots were successfully taken
  EXPECT_EQ(snapshotCount, numThreads * 100);

  // Verify final order book state
  EXPECT_EQ(orderBook->getOrderCount(), numOrders);
}

// Test callback registration (uses separate OrderBook without persistence)
TEST_F(OrderBookTest, UpdateCallbacks) {
  // Create OrderBook without persistence to avoid deadlock in test
  OrderBook testOrderBook("BTC-USD", false);
  std::atomic<int> callbackCount(0);

  // Register update callback with atomic counter
  testOrderBook.registerUpdateCallback([&callbackCount](const OrderBook&) {
    callbackCount.fetch_add(1, std::memory_order_relaxed);
  });

  // Add orders
  testOrderBook.addOrder(createBuyOrder(10000.0, 1.0));
  testOrderBook.addOrder(createSellOrder(10100.0, 1.0));

  // Verify callback was called
  EXPECT_EQ(callbackCount.load(), 2);

  // Cancel order
  auto buyOrder = createBuyOrder(9900.0, 1.0);
  testOrderBook.addOrder(buyOrder);
  testOrderBook.cancelOrder(buyOrder->getOrderId());

  // Verify callback was called again
  EXPECT_EQ(callbackCount.load(), 4);
}

// A late or duplicate execution report for a terminal order must not
// resurrect it: fill() is only valid from NEW / PARTIALLY_FILLED.
TEST(OrderDefaults, DefaultOrderIsInitialised) {
  Order order;
  EXPECT_EQ(order.getSide(), OrderSide::BUY);
  EXPECT_EQ(order.getType(), OrderType::LIMIT);
  EXPECT_EQ(order.getStatus(), OrderStatus::NEW);
  EXPECT_EQ(order.getPrice(), 0.0);
  EXPECT_EQ(order.getQuantity(), 0.0);
  EXPECT_EQ(order.getFilledQuantity(), 0.0);
  EXPECT_EQ(order.getTimestamp(), 0u);
  EXPECT_EQ(order.getLastUpdateTime(), 0u);
  EXPECT_FALSE(order.isBookable());
}

TEST(DomainTypes, NaNIsClampedToTheMinimum) {
  const double nan = std::numeric_limits<double>::quiet_NaN();
  EXPECT_EQ(utils::Factor(nan).getValue(), 0.0);
  EXPECT_EQ(utils::Percentage(nan).getValue(), 0.0);
  EXPECT_EQ(utils::Factor(0.5).getValue(), 0.5);
  EXPECT_EQ(utils::Percentage(250.0).getValue(), 100.0);
}

TEST(OrderTerminalFill, FillAfterCancelRejected) {
  Order order("fill-cancel-1", "BTC-USD", OrderSide::BUY, OrderType::LIMIT,
              10000.0, 1.0, utils::TimeUtils::getCurrentNanos());
  EXPECT_TRUE(order.cancel(utils::TimeUtils::getCurrentNanos()));
  EXPECT_EQ(order.getStatus(), OrderStatus::CANCELED);
  EXPECT_FALSE(order.fill(0.5, utils::TimeUtils::getCurrentNanos()));
  EXPECT_EQ(order.getStatus(), OrderStatus::CANCELED);
  EXPECT_DOUBLE_EQ(order.getFilledQuantity(), 0.0);
}

TEST(OrderTerminalFill, FillAfterRejectRejected) {
  Order order("fill-reject-1", "BTC-USD", OrderSide::BUY, OrderType::LIMIT,
              10000.0, 1.0, utils::TimeUtils::getCurrentNanos());
  EXPECT_TRUE(order.reject(utils::TimeUtils::getCurrentNanos()));
  EXPECT_FALSE(order.fill(1.0, utils::TimeUtils::getCurrentNanos()));
  EXPECT_EQ(order.getStatus(), OrderStatus::REJECTED);
}

TEST(OrderTerminalFill, FillAfterExpireRejected) {
  Order order("fill-expire-1", "BTC-USD", OrderSide::BUY, OrderType::LIMIT,
              10000.0, 1.0, utils::TimeUtils::getCurrentNanos());
  EXPECT_TRUE(order.expire(utils::TimeUtils::getCurrentNanos()));
  EXPECT_FALSE(order.fill(1.0, utils::TimeUtils::getCurrentNanos()));
  EXPECT_EQ(order.getStatus(), OrderStatus::EXPIRED);
}

TEST(OrderTerminalFill, FillAfterCancelOfPartiallyFilledRejected) {
  Order order("fill-cancel-partial-1", "BTC-USD", OrderSide::BUY,
              OrderType::LIMIT, 10000.0, 1.0,
              utils::TimeUtils::getCurrentNanos());
  EXPECT_TRUE(order.fill(0.4, utils::TimeUtils::getCurrentNanos()));
  EXPECT_TRUE(order.cancel(utils::TimeUtils::getCurrentNanos()));
  EXPECT_FALSE(order.fill(0.6, utils::TimeUtils::getCurrentNanos()));
  EXPECT_EQ(order.getStatus(), OrderStatus::CANCELED);
  EXPECT_DOUBLE_EQ(order.getFilledQuantity(), 0.4);
}

TEST(OrderTerminalFill, ActiveFillLifecycleUnaffected) {
  Order order("fill-active-1", "BTC-USD", OrderSide::BUY, OrderType::LIMIT,
              10000.0, 1.0, utils::TimeUtils::getCurrentNanos());
  EXPECT_TRUE(order.fill(0.4, utils::TimeUtils::getCurrentNanos()));
  EXPECT_EQ(order.getStatus(), OrderStatus::PARTIALLY_FILLED);
  EXPECT_TRUE(order.fill(0.6, utils::TimeUtils::getCurrentNanos()));
  EXPECT_EQ(order.getStatus(), OrderStatus::FILLED);
  EXPECT_FALSE(order.fill(0.1, utils::TimeUtils::getCurrentNanos()));
}

// Concurrent fills must neither lose updates nor overfill, and the final
// status must agree with the final filled quantity (no FILLED order left
// marked PARTIALLY_FILLED by a slower thread).
TEST(OrderConcurrentTransitions, ConcurrentFillsAreExactAndConsistent) {
  constexpr int kThreads = 8;
  constexpr int kFillsPerThread = 250;
  constexpr double kFillQty = 0.25; // exactly representable, sums exactly
  constexpr double kQuantity = kThreads * kFillsPerThread * kFillQty;

  Order order("fill-concurrent-1", "BTC-USD", OrderSide::BUY, OrderType::LIMIT,
              10000.0, kQuantity, utils::TimeUtils::getCurrentNanos());

  std::atomic<int> accepted{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&order, &accepted]() {
      // Attempt more fills than our share; the surplus must be rejected.
      for (int i = 0; i < kFillsPerThread + 10; ++i) {
        if (order.fill(kFillQty, utils::TimeUtils::getCurrentNanos())) {
          accepted.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }

  EXPECT_EQ(accepted.load(), kThreads * kFillsPerThread);
  EXPECT_DOUBLE_EQ(order.getFilledQuantity(), kQuantity);
  EXPECT_EQ(order.getStatus(), OrderStatus::FILLED);
  EXPECT_FALSE(order.fill(kFillQty, utils::TimeUtils::getCurrentNanos()));
}

// A fill racing a cancel: exactly one of them wins. A cancelled order must
// never report a fill, and a filled order must never report a cancel. Two
// long-lived threads are released round by round through a barrier so each
// round races fill() against cancel() on a fresh order.
TEST(OrderConcurrentTransitions, FillAndCancelAreMutuallyExclusive) {
  constexpr int kRounds = 2000;

  std::vector<std::unique_ptr<Order>> orders;
  orders.reserve(kRounds);
  for (int round = 0; round < kRounds; ++round) {
    orders.push_back(std::make_unique<Order>(
        "fill-vs-cancel-" + std::to_string(round), "BTC-USD", OrderSide::SELL,
        OrderType::LIMIT, 10000.0, 1.0, utils::TimeUtils::getCurrentNanos()));
  }

  // One byte per round per thread; distinct bytes are distinct memory
  // locations, so the two writers never race with each other.
  std::vector<uint8_t> fillOk(kRounds, 0);
  std::vector<uint8_t> cancelOk(kRounds, 0);
  std::barrier sync(2);

  auto worker = [&](bool doFill) {
    for (int round = 0; round < kRounds; ++round) {
      sync.arrive_and_wait();
      uint64_t now = utils::TimeUtils::getCurrentNanos();
      if (doFill) {
        fillOk[round] = orders[round]->fill(1.0, now) ? 1 : 0;
      } else {
        cancelOk[round] = orders[round]->cancel(now) ? 1 : 0;
      }
    }
  };

  std::thread filler(worker, true);
  std::thread canceller(worker, false);
  filler.join();
  canceller.join();

  for (int round = 0; round < kRounds; ++round) {
    const Order& order = *orders[round];
    ASSERT_NE(fillOk[round], cancelOk[round]) << "round " << round;
    if (fillOk[round]) {
      EXPECT_EQ(order.getStatus(), OrderStatus::FILLED) << "round " << round;
      EXPECT_DOUBLE_EQ(order.getFilledQuantity(), 1.0) << "round " << round;
    } else {
      EXPECT_EQ(order.getStatus(), OrderStatus::CANCELED) << "round " << round;
      EXPECT_DOUBLE_EQ(order.getFilledQuantity(), 0.0) << "round " << round;
    }
  }
}

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
