#pragma once

#include "../core/utils/DomainTypes.h"
#include "../core/utils/TimeUtils.h"
#include "../strategies/backtesting/BacktestEngine.h"
#include "../strategies/basic/MLEnhancedMarketMaker.h"

#include <atomic>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <chrono>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <queue>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace pinnacle {
namespace visualization {

using json = nlohmann::json;
using tcp = boost::asio::ip::tcp;
namespace websocket = boost::beast::websocket;
namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;

std::unordered_map<std::string, std::string>
parseQueryString(const std::string& query);
std::string extractPath(const std::string& target);

// Wall-clock (Unix epoch) nanoseconds. Performance history is recorded with
// this clock so REST clients can supply absolute start/end bounds.
uint64_t wallClockNanos();

// Simple data structures for visualization
struct PerformanceData {
  uint64_t timestamp{0};
  double pnl{0.0};
  double position{0.0};
  double totalReturn{0.0};
  double sharpeRatio{0.0};
  double maxDrawdown{0.0};
  double winRate{0.0};
  int totalTrades{0};
  double mlAccuracy{0.0};
  double avgPredictionTime{0.0};
  bool mlModelReady{false};
  int mlPredictions{0};
  int currentRegime{0};
  double regimeConfidence{0.0};
  // Risk management fields
  double var95{0.0};
  double var99{0.0};
  double currentExposure{0.0};
  double positionUtilization{0.0};
  double dailyPnL{0.0};
  double dailyLossLimitUtilization{0.0};
  int circuitBreakerState{0};
  std::string riskStatus{"normal"};
};

struct MarketData {
  uint64_t timestamp{0};
  std::string symbol;
  double price{0.0};
  double volume{0.0};
  double bid{0.0};
  double ask{0.0};
  double midPrice{0.0};
  double bidPrice{0.0};
  double askPrice{0.0};
  double spread{0.0};
};

struct ChartDataPoint {
  uint64_t timestamp{0};
  double value{0.0};
  std::string label;
  std::string color;
};

// Simple performance collector
class PerformanceCollector {
public:
  PerformanceCollector();
  ~PerformanceCollector();

  void registerStrategy(const std::string& strategyId,
                        std::shared_ptr<void> strategy);
  void unregisterStrategy(const std::string& strategyId);
  void recordPerformance(const std::string& strategyId,
                         const PerformanceData& data);
  void startCollection(uint64_t intervalMs = 1000);
  void stopCollection();

  PerformanceData getLatestPerformance(const std::string& strategyId) const;
  std::vector<PerformanceData>
  getPerformanceHistory(const std::string& strategyId, uint64_t startTime,
                        uint64_t endTime, size_t limit = 0) const;
  // Chart data is derived from the retained performance history. Supported
  // metrics: pnl, position, sharpe_ratio, max_drawdown, win_rate,
  // total_trades, ml_accuracy, prediction_time.
  static bool isChartMetricSupported(const std::string& metric);
  std::vector<ChartDataPoint> getChartData(const std::string& strategyId,
                                           const std::string& metric,
                                           uint64_t timeRange) const;
  std::vector<ChartDataPoint> getChartDataInRange(const std::string& strategyId,
                                                  const std::string& metric,
                                                  uint64_t startTime,
                                                  uint64_t endTime) const;
  size_t getRegisteredStrategiesCount() const;
  void setMaxHistorySize(size_t maxSize);
  void updateMarketData(const std::string& symbol, const MarketData& data);

private:
  mutable std::mutex m_mutex;
  std::unordered_map<std::string, PerformanceData> m_performanceData;
  std::atomic<bool> m_collecting{false};
  std::thread m_collectionThread;
  size_t m_maxHistorySize{10000};
  std::unordered_map<std::string, std::deque<PerformanceData>>
      m_performanceHistory;
  std::unordered_map<std::string, MarketData> m_marketData;
};

// Forward declarations
class WebSocketSession;
class WebSocketHandler;

/**
 * @struct AccessPolicy
 * @brief Who may reach the visualization servers
 *
 * The servers expose position, P&L and risk state and have no user accounts,
 * so the default is to listen on loopback only.
 */
struct AccessPolicy {
  // Address to listen on. Anything other than a loopback address exposes the
  // servers to the network; set authToken when doing that.
  std::string bindAddress{"127.0.0.1"};

  // Port the dashboard page is served from (the REST API port). A browser
  // origin is accepted without being listed below only if it is
  // http://<this host>:<dashboardPort>; pages served from any other local
  // port are treated as foreign.
  int dashboardPort{8081};

  // Extra browser origins allowed to open the WebSocket, and whose hosts are
  // accepted in the Host header, e.g. "https://dash.example.com". "null"
  // allows pages opened from file://.
  std::vector<std::string> allowedOrigins;

  // When non-empty, API requests and WebSocket connections must present this
  // token ("Authorization: Bearer <token>" or a "token" query parameter).
  // Static dashboard files and the health/readiness probes stay open.
  std::string authToken;
};

// Host name from a Host header or an origin ("scheme://host:port"), lower
// case, without port. IPv6 literals keep their brackets.
std::string extractHostName(const std::string& hostOrOrigin);

// True for an IP literal or a loopback name. Such a Host header cannot be the
// product of DNS rebinding, which needs an attacker-controlled DNS name.
bool isHostHeaderAllowed(const std::string& hostHeader,
                         const AccessPolicy& policy);

// Browser cross-site WebSocket check. Requests without an Origin header come
// from non-browser clients and are allowed.
bool isOriginAllowed(const std::string& origin, const std::string& hostHeader,
                     const AccessPolicy& policy);

// Constant-time comparison of a presented token against the configured one.
// Always true when no token is configured.
bool isTokenValid(const std::string& presented, const AccessPolicy& policy);

// Outcome of presenting a token
enum class TokenCheck { OK, INVALID, LOCKED_OUT };

// Counts wrong tokens per client. After maxFailures within `window` the
// client is locked out for `lockout`; when the lockout ends it starts again
// with a clean count, so access comes back after exactly one lockout period.
class TokenAttemptThrottle {
public:
  using Clock = std::chrono::steady_clock;

  explicit TokenAttemptThrottle(
      size_t maxFailures = 5,
      std::chrono::milliseconds window = std::chrono::minutes(15),
      std::chrono::milliseconds lockout = std::chrono::minutes(5));

  bool isLockedOut(const std::string& client);
  void recordFailure(const std::string& client);
  void reset(const std::string& client);

  // Shared by the REST API and the WebSocket server
  static TokenAttemptThrottle& instance();

private:
  struct Entry {
    std::deque<Clock::time_point> failures;
    Clock::time_point lockedUntil{};
  };

  void pruneLocked(Clock::time_point now);

  const size_t m_maxFailures;
  const std::chrono::milliseconds m_window;
  const std::chrono::milliseconds m_lockout;
  std::mutex m_mutex;
  std::unordered_map<std::string, Entry> m_entries;
};

// Validates a presented token and throttles guessing (see
// TokenAttemptThrottle). A locked-out client is refused even with the right
// token. An empty token is refused without being counted: it is not a guess.
// clientId is normally the remote address; empty disables the throttle.
TokenCheck checkAccessToken(
    const std::string& presented, const AccessPolicy& policy,
    const std::string& clientId,
    TokenAttemptThrottle& throttle = TokenAttemptThrottle::instance());

// Token from an "Authorization: Bearer <t>" header, or empty
std::string extractBearerToken(const std::string& authorizationHeader);

// Token from "Authorization: Bearer <t>" or the "token" query parameter.
// Used for the WebSocket upgrade, where browsers cannot set headers. The
// REST API uses extractBearerToken only: a URL is something any web page can
// make a browser request, a custom header is not.
std::string extractAccessToken(const std::string& authorizationHeader,
                               const std::string& target);

// Percent-decode a URL path. Returns false on malformed escapes.
bool urlDecodePath(const std::string& input, std::string& output);

/**
 * @class WebSocketSession
 * @brief Individual WebSocket session using Boost.Beast
 */
class WebSocketSession : public std::enable_shared_from_this<WebSocketSession> {
public:
  explicit WebSocketSession(tcp::socket&& socket,
                            std::shared_ptr<PerformanceCollector> collector,
                            std::shared_ptr<WebSocketHandler> handler);
  ~WebSocketSession();

  void start();
  bool send(const json& data);
  void close();

private:
  websocket::stream<beast::tcp_stream> m_ws;
  std::shared_ptr<PerformanceCollector> m_collector;
  std::shared_ptr<WebSocketHandler> m_handler;
  beast::flat_buffer m_buffer;

  // HTTP upgrade request, read explicitly so it can be checked (Host, Origin,
  // token, rate limit) before the WebSocket handshake is accepted
  beast::flat_buffer m_upgradeBuffer;
  http::request<http::empty_body> m_upgradeReq;
  void onUpgradeRequest(beast::error_code ec);
  void rejectUpgrade(http::status status, const std::string& reason);
  std::mutex m_writeMutex;
  std::queue<std::string> m_writeQueue;
  bool m_writing{false};

  void onAccept(beast::error_code ec);
  void doRead();
  void onRead(beast::error_code ec, std::size_t bytes_transferred);
  void doWrite();
  void onWrite(beast::error_code ec, std::size_t bytes_transferred);

  // Message handlers
  void handleMessage(const std::string& message);
  void handleSubscribe(const json& request);
  void handleGetHistory(const json& request);
  void handleGetStrategies(const json& request);
};

/**
 * @class WebSocketHandler
 * @brief WebSocket server handler using Boost.Beast
 */
class WebSocketHandler : public std::enable_shared_from_this<WebSocketHandler> {
public:
  explicit WebSocketHandler(std::shared_ptr<PerformanceCollector> collector);
  ~WebSocketHandler();

  bool initialize(int port = 8080, const AccessPolicy& policy = {});
  void start();
  void stop();

  const AccessPolicy& policy() const { return m_policy; }

  // Client management
  void broadcastUpdate(const json& data);
  void addSession(std::shared_ptr<WebSocketSession> session);
  void removeSession(std::shared_ptr<WebSocketSession> session);
  size_t getConnectedClients() const;

private:
  std::shared_ptr<PerformanceCollector> m_collector;
  std::shared_ptr<net::io_context> m_ioc;
  std::shared_ptr<tcp::acceptor> m_acceptor;
  std::thread m_serverThread;
  std::atomic<bool> m_running{false};
  int m_port{8080};
  AccessPolicy m_policy;

  // Session management with better safety
  std::vector<std::shared_ptr<WebSocketSession>> m_sessions;
  mutable std::mutex m_sessionsMutex;

  // Server operations
  void acceptConnections();
  void runServer();
  void startBroadcastLoop();
  void broadcastLoop();
  std::thread m_broadcastThread;

  // Data formatting
  json formatPerformanceData(const PerformanceData& data);
  json formatMarketData(const MarketData& data);
  json formatChartData(const std::vector<ChartDataPoint>& data);
};

// Forward declaration for HTTP session
class HttpSession;

/**
 * @brief Find the directory with the dashboard files
 *
 * Looks next to the executable (Docker image) and in its parent directory
 * (binary in build/), so the result does not depend on the working directory.
 * Falls back to "visualization/static" relative to the working directory.
 */
std::string findStaticRoot(const std::filesystem::path& executableDir);

/**
 * @class RestAPIServer
 * @brief REST API server for data access and configuration using Boost.Beast
 */
class RestAPIServer : public std::enable_shared_from_this<RestAPIServer> {
public:
  explicit RestAPIServer(std::shared_ptr<PerformanceCollector> collector);
  ~RestAPIServer();

  bool initialize(int port = 8081, const AccessPolicy& policy = {},
                  const std::string& staticRoot = "visualization/static");
  void start();
  void stop();

  // Applies the access policy (Host header, method, token), then routes.
  // clientId (the remote address) keys the failed-token throttle.
  http::response<http::string_body>
  handleRequest(http::request<http::string_body>&& req,
                const std::string& clientId = "");

  // Access policy and static root can also be set without binding a socket
  void setAccessPolicy(const AccessPolicy& policy) { m_policy = policy; }
  void setStaticRoot(const std::string& staticRoot) {
    m_staticRoot = staticRoot;
  }

private:
  std::shared_ptr<PerformanceCollector> m_collector;
  std::shared_ptr<net::io_context> m_ioc;
  std::shared_ptr<tcp::acceptor> m_acceptor;
  std::thread m_serverThread;
  std::atomic<bool> m_running{false};
  int m_port{8081};
  AccessPolicy m_policy;
  std::string m_staticRoot{"visualization/static"};

  void acceptConnections();
  void runServer();

  http::response<http::string_body> routeRequest(const std::string& target,
                                                 unsigned version);
  http::response<http::string_body> errorResponse(http::status status,
                                                  const std::string& message);

  // Route handlers (to be called by HttpSession)
  http::response<http::string_body> handleGetStrategies();
  http::response<http::string_body>
  handleGetPerformance(const std::string& strategyId, const std::string& query);
  http::response<http::string_body>
  handleGetChartData(const std::string& strategyId, const std::string& metric,
                     const std::string& query);
  http::response<http::string_body> handleGetBacktestResults();
  http::response<http::string_body> handleStaticFile(const std::string& path);

  // Risk management endpoints
  http::response<http::string_body> handleGetRiskState();
  http::response<http::string_body> handleGetRiskVaR();
  http::response<http::string_body> handleGetRiskLimits();
  http::response<http::string_body> handleGetCircuitBreaker();
  http::response<http::string_body> handleGetAlerts();
  http::response<http::string_body> handleGetHealth();
  http::response<http::string_body> handleGetReady();

  // Utility methods
  json createErrorResponse(const std::string& error, int code = 400);
  json createSuccessResponse(const json& data);
  http::response<http::string_body> badRequest(const std::string& message);
  std::string getContentType(const std::string& path);

  friend class HttpSession;
};

/**
 * @class HttpSession
 * @brief Individual HTTP session using Boost.Beast
 */
class HttpSession : public std::enable_shared_from_this<HttpSession> {
public:
  explicit HttpSession(tcp::socket&& socket,
                       std::shared_ptr<RestAPIServer> server);
  ~HttpSession();

  void start();

private:
  beast::tcp_stream m_stream;
  std::shared_ptr<RestAPIServer> m_server;
  beast::flat_buffer m_buffer;
  http::request<http::string_body> m_req;

  void doRead();
  void onRead(beast::error_code ec, std::size_t bytes_transferred);
  void sendResponse(http::response<http::string_body>&& res);
  void onWrite(beast::error_code ec, std::size_t bytes_transferred, bool close);
};

/**
 * @class VisualizationServer
 * @brief Main visualization server coordinating all components
 */
class VisualizationServer {
public:
  struct Config {
    int webSocketPort{8080};
    int restApiPort{8081};
    // Listen address; loopback unless the operator opts in to exposure
    std::string bindAddress{"127.0.0.1"};
    // Extra allowed browser origins (see AccessPolicy)
    std::vector<std::string> allowedOrigins;
    // Optional access token (see AccessPolicy)
    std::string authToken;
    std::string staticFilesPath{"visualization/static"};
    uint64_t dataCollectionIntervalMs{1000};
    size_t maxHistorySize{10000};
    bool enableRealTimeUpdates{true};
    bool enableBacktestVisualization{true};
    bool enablePerformanceAnalytics{true};
    bool enableMarketRegimeVisualization{true};
    bool enableMLMetricsVisualization{true};
  };

  explicit VisualizationServer(const Config& config);
  ~VisualizationServer();

  // Lifecycle
  bool initialize();
  bool start();
  void stop();

  // Strategy management
  void registerStrategy(const std::string& strategyId,
                        std::shared_ptr<strategy::BasicMarketMaker> strategy);
  void unregisterStrategy(const std::string& strategyId);

  // Market data updates
  void updateMarketData(const std::string& symbol, const MarketData& data);
  void recordPerformance(const std::string& strategyId,
                         const PerformanceData& data);

  // Backtest integration
  void addBacktestResults(const std::string& backtestId,
                          const backtesting::TradingStatistics& results);
  void updateBacktestProgress(const std::string& backtestId, double progress);

  // Status
  bool isRunning() const { return m_running.load(); }
  size_t getConnectedClients() const;
  std::string getStatus() const;

private:
  Config m_config;
  std::atomic<bool> m_running{false};

  std::shared_ptr<PerformanceCollector> m_collector;
  std::shared_ptr<WebSocketHandler> m_webSocketHandler;
  std::shared_ptr<RestAPIServer> m_restApiServer;

  // Backtest data storage
  struct BacktestData {
    backtesting::TradingStatistics results;
    double progress{0.0};
    uint64_t timestamp{0};
    std::string status{"running"};
  };

  std::unordered_map<std::string, BacktestData> m_backtestResults;
  mutable std::mutex m_backtestMutex;

  // Static file serving
  void setupStaticFileServer();
  std::string getContentType(const std::string& filename);
  std::string loadStaticFile(const std::string& path);

  // Logging and monitoring
  void logServerEvent(const std::string& event,
                      const std::string& details = "");
};

} // namespace visualization
} // namespace pinnacle
