#include "../../exchange/simulator/ExchangeSimulator.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <gtest/gtest.h>
#include <limits>
#include <memory>
#include <string>
#include <thread>

using namespace pinnacle;
using namespace pinnacle::exchange;

namespace {

// Waits until the condition holds, at most five seconds
bool waitFor(const std::function<bool()>& condition) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return true;
}

// A market in which nobody trades
SimulatorConfig quietMarket(double volatility = 0.0, double drift = 0.0) {
  SimulatorConfig config;
  config.volatility = volatility;
  config.drift = drift;
  config.participants.clear();
  return config;
}

std::shared_ptr<Order> limitOrder(const std::string& id, OrderSide side,
                                  double price, double quantity) {
  return std::make_shared<Order>(id, "BTC-USD", side, OrderType::LIMIT, price,
                                 quantity, 1);
}

// Largest distance from the start price that is seen while the simulator runs
double largestMove(double volatility) {
  auto book = std::make_shared<OrderBook>("BTC-USD");
  ExchangeSimulator simulator(book);
  simulator.configure(quietMarket(volatility));
  simulator.start();
  double move = 0.0;
  for (int i = 0; i < 100; ++i) {
    move = std::max(move, std::abs(simulator.getLastPrice() - 10000.0));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  simulator.stop();
  return move;
}

} // namespace

TEST(ExchangeSimulatorTests, StartFillsAnEmptyBook) {
  auto book = std::make_shared<OrderBook>("ETH-USD");
  ExchangeSimulator simulator(book);
  SimulatorConfig config = quietMarket();
  config.startPrices = {{"ETH-USD", 3000.0}, {"BTC-USD", 60000.0}};
  ASSERT_TRUE(simulator.configure(config));
  EXPECT_DOUBLE_EQ(simulator.getLastPrice(), 3000.0);

  ASSERT_TRUE(simulator.start());
  // Both sides have orders before the first participant is active
  EXPECT_NEAR(book->getBestBidPrice(), 2998.5, 1e-9);
  EXPECT_NEAR(book->getBestAskPrice(), 3001.5, 1e-9);
  EXPECT_NEAR(book->getMidPrice(), 3000.0, 1e-9);
  EXPECT_TRUE(simulator.stop());
}

TEST(ExchangeSimulatorTests, OtherSymbolsStartAtTheDefaultPrice) {
  ExchangeSimulator simulator(std::make_shared<OrderBook>("SOL-USD"));
  SimulatorConfig config = quietMarket();
  config.defaultStartPrice = 150.0;
  config.startPrices = {{"ETH-USD", 3000.0}};
  ASSERT_TRUE(simulator.configure(config));
  EXPECT_DOUBLE_EQ(simulator.getLastPrice(), 150.0);
}

TEST(ExchangeSimulatorTests, ABookWithOrdersKeepsItsPrice) {
  auto book = std::make_shared<OrderBook>("BTC-USD");
  book->addOrder(limitOrder("mine-bid", OrderSide::BUY, 499.0, 1.0));
  book->addOrder(limitOrder("mine-ask", OrderSide::SELL, 501.0, 1.0));
  ExchangeSimulator simulator(book);
  ASSERT_TRUE(simulator.configure(quietMarket()));
  EXPECT_DOUBLE_EQ(simulator.getLastPrice(), 500.0);

  simulator.start();
  simulator.stop();
  EXPECT_EQ(book->getOrderCount(), 2u);
}

TEST(ExchangeSimulatorTests, VolatilityScalesThePriceSteps) {
  EXPECT_DOUBLE_EQ(largestMove(0.0), 0.0);

  // About ten steps with a standard deviation of 1 and of 50
  const double calm = largestMove(0.02);
  const double wild = largestMove(1.0);
  EXPECT_GT(calm, 0.0);
  EXPECT_GT(wild, 3 * calm);
}

TEST(ExchangeSimulatorTests, DriftMovesThePriceWithoutVolatility) {
  auto book = std::make_shared<OrderBook>("BTC-USD");
  ExchangeSimulator simulator(book);
  simulator.configure(quietMarket(0.0, 1.0));
  simulator.start();
  EXPECT_TRUE(waitFor([&] { return simulator.getLastPrice() > 10000.1; }));
  simulator.stop();
}

TEST(ExchangeSimulatorTests, MarketOrdersReportTheFillPrice) {
  auto book = std::make_shared<OrderBook>("BTC-USD");
  // Every taker order fills completely against these small orders, which
  // removes them from the book
  for (int i = 0; i < 3000; ++i) {
    book->addOrder(
        limitOrder("bid-" + std::to_string(i), OrderSide::BUY, 99.0, 0.001));
    book->addOrder(
        limitOrder("ask-" + std::to_string(i), OrderSide::SELL, 101.0, 0.001));
  }
  auto feed = std::make_shared<SimulatedMarketDataFeed>();
  std::atomic<int> trades{0};
  std::atomic<int> wrongPrices{0};
  feed->subscribeToMarketUpdates("BTC-USD", [&](const MarketUpdate& update) {
    // The feed also generates updates of its own, near 10000
    if (update.price > 5000.0) {
      return;
    }
    if (std::abs(update.price - (update.isBuy ? 101.0 : 99.0)) > 1e-9) {
      ++wrongPrices;
    }
    ++trades;
  });

  ExchangeSimulator simulator(book);
  SimulatorConfig config = quietMarket();
  config.participants = {{"taker", 60000.0, 0.0}};
  simulator.configure(config);
  simulator.setMarketDataFeed(feed);
  simulator.start();
  EXPECT_TRUE(waitFor([&] { return trades.load() >= 5; }));
  simulator.stop();
  EXPECT_EQ(wrongPrices.load(), 0);
}

TEST(ExchangeSimulatorTests, NoiseTradersLeaveOtherOrdersAlone) {
  auto book = std::make_shared<OrderBook>("BTC-USD");
  for (int i = 0; i < 20; ++i) {
    // Far from the market, so that no trade reaches them
    book->addOrder(
        limitOrder("mine-" + std::to_string(i), OrderSide::BUY, 1.0, 1.0));
  }
  book->addOrder(limitOrder("near-bid", OrderSide::BUY, 99.0, 1000.0));
  book->addOrder(limitOrder("near-ask", OrderSide::SELL, 101.0, 1000.0));

  ExchangeSimulator simulator(book);
  SimulatorConfig config = quietMarket();
  for (int i = 0; i < 20; ++i) {
    config.participants.push_back({"noise", 60000.0, 0.1});
  }
  simulator.configure(config);
  simulator.start();
  std::this_thread::sleep_for(std::chrono::seconds(1));
  simulator.stop();

  for (int i = 0; i < 20; ++i) {
    EXPECT_NE(book->getOrder("mine-" + std::to_string(i)), nullptr) << i;
  }
}

TEST(ExchangeSimulatorTests, StopsWhenTheFeedWasStoppedFirst) {
  auto book = std::make_shared<OrderBook>("BTC-USD");
  auto feed = std::make_shared<SimulatedMarketDataFeed>();
  {
    ExchangeSimulator simulator(book);
    simulator.setMarketDataFeed(feed);
    ASSERT_TRUE(simulator.start());
    feed->stop();
    EXPECT_TRUE(simulator.stop());
    // A joinable thread here would end the program
  }
  EXPECT_FALSE(feed->isRunning());
}

TEST(ExchangeSimulatorTests, CanStartAgain) {
  auto book = std::make_shared<OrderBook>("BTC-USD");
  ExchangeSimulator simulator(book);
  for (int i = 0; i < 2; ++i) {
    EXPECT_TRUE(simulator.start());
    EXPECT_FALSE(simulator.configure(quietMarket()));
    EXPECT_TRUE(simulator.stop());
  }
  EXPECT_TRUE(simulator.configure(quietMarket()));
}

TEST(SimulatedMarketDataFeedTests, KeepsPublishing) {
  SimulatedMarketDataFeed feed;
  std::atomic<int> updates{0};
  std::atomic<int> bookUpdates{0};
  feed.subscribeToMarketUpdates("BTC-USD",
                                [&](const MarketUpdate&) { ++updates; });
  feed.subscribeToOrderBookUpdates(
      "BTC-USD", [&](const OrderBookUpdate&) { ++bookUpdates; });
  feed.start();
  EXPECT_TRUE(
      waitFor([&] { return updates.load() >= 2 && bookUpdates.load() >= 2; }));
  feed.stop();
}

TEST(SimulatorConfigTests, ReadsTheSection) {
  const auto config = SimulatorConfig::fromJson(nlohmann::json::parse(R"({
    "volatility": 0.5, "drift": -0.1, "tickSize": 0.5,
    "defaultStartPrice": 20.0, "startPrices": {"ETH-USD": 3000.0},
    "participants": [{"type": "maker", "frequency": 3.0, "volumeRatio": 0.2}]
  })"));
  EXPECT_DOUBLE_EQ(config.volatility, 0.5);
  EXPECT_DOUBLE_EQ(config.drift, -0.1);
  EXPECT_DOUBLE_EQ(config.tickSize, 0.5);
  EXPECT_DOUBLE_EQ(config.startPriceFor("ETH-USD"), 3000.0);
  EXPECT_DOUBLE_EQ(config.startPriceFor("SOL-USD"), 20.0);
  ASSERT_EQ(config.participants.size(), 1u);
  EXPECT_EQ(config.participants[0].type, "maker");
}

TEST(SimulatorConfigTests, MissingKeysKeepTheirDefault) {
  const auto config = SimulatorConfig::fromJson(nlohmann::json::object());
  EXPECT_DOUBLE_EQ(config.volatility, 0.2);
  EXPECT_DOUBLE_EQ(config.startPriceFor("BTC-USD"), 10000.0);
  EXPECT_EQ(config.participants.size(), 4u);
}

TEST(SimulatorConfigTests, RefusesUnusableValues) {
  for (const char* text :
       {R"({"volatility": -0.1})", R"({"volatility": 1.1})",
        R"({"drift": 2.0})", R"({"tickSize": 0.0})",
        R"({"defaultStartPrice": 0.0})", R"({"startPrices": {"A": -1.0}})",
        R"({"participants": [{"type": "maker", "frequency": 0.0,
                              "volumeRatio": 0.1}]})"}) {
    EXPECT_THROW(SimulatorConfig::fromJson(nlohmann::json::parse(text)),
                 std::runtime_error)
        << text;
  }
  SimulatorConfig config;
  config.volatility = std::numeric_limits<double>::quiet_NaN();
  EXPECT_THROW(config.validate(), std::runtime_error);
}
