#include "WebServer.h"
#include "../core/risk/AlertManager.h"
#include "../core/risk/CircuitBreaker.h"
#include "../core/risk/RiskManager.h"
#include "../core/risk/VaREngine.h"
#include "../core/utils/InputValidator.h"
#include "../core/utils/RateLimiter.h"
#include "../strategies/analytics/MarketRegimeDetector.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <openssl/crypto.h>
#include <spdlog/spdlog.h>
#include <sstream>

namespace pinnacle {
namespace visualization {

// ============================================================================
// Access policy helpers
// ============================================================================

namespace {

std::string toLowerCopy(const std::string& input) {
  std::string result = input;
  std::transform(result.begin(), result.end(), result.begin(),
                 [](unsigned char c) { return std::tolower(c); });
  return result;
}

bool parseIpLiteral(const std::string& host, net::ip::address& address) {
  if (host.empty()) {
    return false;
  }
  std::string candidate = host;
  if (candidate.size() > 2 && candidate.front() == '[' &&
      candidate.back() == ']') {
    candidate = candidate.substr(1, candidate.size() - 2);
  }
  boost::system::error_code ec;
  address = net::ip::make_address(candidate, ec);
  return !ec;
}

bool isIpLiteral(const std::string& host) {
  net::ip::address address;
  return parseIpLiteral(host, address);
}

bool isLoopbackName(const std::string& host) {
  if (host == "localhost") {
    return true;
  }
  // Only a real IP literal counts: "127.evil.example" is a DNS name
  net::ip::address address;
  return parseIpLiteral(host, address) && address.is_loopback();
}

// Remote address, or empty when it cannot be determined. Callers must not
// fold such clients into one shared lockout key.
std::string clientAddress(const beast::tcp_stream& stream) {
  boost::system::error_code ec;
  auto endpoint = stream.socket().remote_endpoint(ec);
  return ec ? std::string() : endpoint.address().to_string();
}

// Key for the general (non-auth) rate limiters
std::string rateLimitKey(const std::string& client) {
  return client.empty() ? std::string("unknown") : client;
}

void applySecurityHeaders(http::response<http::string_body>& res) {
  res.set("X-Content-Type-Options", "nosniff");
  res.set("X-Frame-Options", "DENY");
  res.set("Referrer-Policy", "no-referrer");
  res.set(http::field::cache_control, "no-store");
}

} // namespace

std::string extractHostName(const std::string& hostOrOrigin) {
  std::string value = toLowerCopy(hostOrOrigin);

  auto scheme = value.find("://");
  if (scheme != std::string::npos) {
    value = value.substr(scheme + 3);
  }
  auto slash = value.find('/');
  if (slash != std::string::npos) {
    value = value.substr(0, slash);
  }

  if (!value.empty() && value.front() == '[') {
    // IPv6 literal: keep the brackets, drop any port after them
    auto close = value.find(']');
    return close == std::string::npos ? value : value.substr(0, close + 1);
  }

  auto colon = value.rfind(':');
  if (colon != std::string::npos) {
    value = value.substr(0, colon);
  }
  return value;
}

bool isHostHeaderAllowed(const std::string& hostHeader,
                         const AccessPolicy& policy) {
  if (hostHeader.empty()) {
    // Browsers always send Host; a client that does not cannot be used for
    // DNS rebinding
    return true;
  }

  const std::string host = extractHostName(hostHeader);
  if (isLoopbackName(host) || isIpLiteral(host)) {
    return true;
  }

  for (const auto& origin : policy.allowedOrigins) {
    if (extractHostName(origin) == host) {
      return true;
    }
  }
  return false;
}

bool isOriginAllowed(const std::string& origin, const std::string& hostHeader,
                     const AccessPolicy& policy) {
  if (origin.empty()) {
    return true;
  }

  const std::string normalized = toLowerCopy(origin);
  for (const auto& allowed : policy.allowedOrigins) {
    if (toLowerCopy(allowed) == normalized) {
      return true;
    }
  }

  if (normalized == "null") {
    // file:// pages and sandboxed frames; only when explicitly allowed above
    return false;
  }

  // Otherwise only the dashboard's own origin is accepted: plain http, the
  // host this request was addressed to, and the port the dashboard is served
  // from. Matching on host alone would let any other page served from this
  // machine (a dev server, another local tool) read the stream. The Host
  // header must itself be acceptable, or a DNS rebinding page would match.
  const std::string schemePrefix = "http://";
  if (normalized.compare(0, schemePrefix.size(), schemePrefix) != 0) {
    return false;
  }

  const std::string originHost = extractHostName(normalized);
  const std::string requestHost = extractHostName(hostHeader);
  if (originHost.empty() || !isHostHeaderAllowed(hostHeader, policy)) {
    return false;
  }

  // Port: explicit, or 80 for http
  int originPort = 80;
  {
    std::string authority = normalized.substr(schemePrefix.size());
    auto slash = authority.find('/');
    if (slash != std::string::npos) {
      authority = authority.substr(0, slash);
    }
    auto colon = authority.rfind(':');
    auto bracket = authority.rfind(']');
    if (colon != std::string::npos &&
        (bracket == std::string::npos || colon > bracket)) {
      const std::string portText = authority.substr(colon + 1);
      int parsed = 0;
      auto result = std::from_chars(portText.data(),
                                    portText.data() + portText.size(), parsed);
      if (result.ec != std::errc() ||
          result.ptr != portText.data() + portText.size()) {
        return false;
      }
      originPort = parsed;
    }
  }
  if (originPort != policy.dashboardPort) {
    return false;
  }

  if (isLoopbackName(originHost) && isLoopbackName(requestHost)) {
    return true;
  }
  return originHost == requestHost;
}

bool isTokenValid(const std::string& presented, const AccessPolicy& policy) {
  if (policy.authToken.empty()) {
    return true;
  }
  if (presented.size() != policy.authToken.size()) {
    return false;
  }
  return CRYPTO_memcmp(presented.data(), policy.authToken.data(),
                       presented.size()) == 0;
}

TokenAttemptThrottle::TokenAttemptThrottle(size_t maxFailures,
                                           std::chrono::milliseconds window,
                                           std::chrono::milliseconds lockout)
    : m_maxFailures(maxFailures), m_window(window), m_lockout(lockout) {}

TokenAttemptThrottle& TokenAttemptThrottle::instance() {
  static TokenAttemptThrottle throttle;
  return throttle;
}

bool TokenAttemptThrottle::isLockedOut(const std::string& client) {
  std::lock_guard<std::mutex> lock(m_mutex);
  auto it = m_entries.find(client);
  return it != m_entries.end() && Clock::now() < it->second.lockedUntil;
}

void TokenAttemptThrottle::recordFailure(const std::string& client) {
  const auto now = Clock::now();
  std::lock_guard<std::mutex> lock(m_mutex);

  // Bound memory against a flood of distinct client addresses
  if (m_entries.size() >= 4096 && m_entries.find(client) == m_entries.end()) {
    pruneLocked(now);
  }

  auto& entry = m_entries[client];
  while (!entry.failures.empty() && now - entry.failures.front() >= m_window) {
    entry.failures.pop_front();
  }
  entry.failures.push_back(now);

  if (entry.failures.size() >= m_maxFailures) {
    // The lockout replaces the counted failures, so the client has a full
    // budget again when it ends
    entry.lockedUntil = now + m_lockout;
    entry.failures.clear();
  }
}

void TokenAttemptThrottle::reset(const std::string& client) {
  std::lock_guard<std::mutex> lock(m_mutex);
  m_entries.erase(client);
}

void TokenAttemptThrottle::pruneLocked(Clock::time_point now) {
  for (auto it = m_entries.begin(); it != m_entries.end();) {
    auto& entry = it->second;
    while (!entry.failures.empty() &&
           now - entry.failures.front() >= m_window) {
      entry.failures.pop_front();
    }
    if (entry.failures.empty() && now >= entry.lockedUntil) {
      it = m_entries.erase(it);
    } else {
      ++it;
    }
  }
}

TokenCheck checkAccessToken(const std::string& presented,
                            const AccessPolicy& policy,
                            const std::string& clientId,
                            TokenAttemptThrottle& throttle) {
  if (policy.authToken.empty()) {
    return TokenCheck::OK;
  }

  // Checked before the token is compared, so a locked-out client learns
  // nothing from further guesses
  if (!clientId.empty() && throttle.isLockedOut(clientId)) {
    return TokenCheck::LOCKED_OUT;
  }

  if (isTokenValid(presented, policy)) {
    return TokenCheck::OK;
  }

  // Only an actual wrong token counts as a guess
  if (!clientId.empty() && !presented.empty()) {
    throttle.recordFailure(clientId);
  }
  return TokenCheck::INVALID;
}

std::string extractBearerToken(const std::string& authorizationHeader) {
  const std::string prefix = "bearer ";
  if (authorizationHeader.size() > prefix.size() &&
      toLowerCopy(authorizationHeader.substr(0, prefix.size())) == prefix) {
    return authorizationHeader.substr(prefix.size());
  }
  return "";
}

std::string extractAccessToken(const std::string& authorizationHeader,
                               const std::string& target) {
  std::string bearer = extractBearerToken(authorizationHeader);
  if (!bearer.empty()) {
    return bearer;
  }

  auto queryPos = target.find('?');
  if (queryPos != std::string::npos) {
    auto params = parseQueryString(target.substr(queryPos + 1));
    auto it = params.find("token");
    if (it != params.end()) {
      return it->second;
    }
  }
  return "";
}

bool urlDecodePath(const std::string& input, std::string& output) {
  output.clear();
  output.reserve(input.size());

  auto hexValue = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
      return c - 'A' + 10;
    return -1;
  };

  for (size_t i = 0; i < input.size(); ++i) {
    if (input[i] != '%') {
      output.push_back(input[i]);
      continue;
    }
    if (i + 2 >= input.size()) {
      return false;
    }
    int hi = hexValue(input[i + 1]);
    int lo = hexValue(input[i + 2]);
    if (hi < 0 || lo < 0) {
      return false;
    }
    output.push_back(static_cast<char>((hi << 4) | lo));
    i += 2;
  }
  return true;
}

namespace {

template <typename UnsignedT>
bool parseUnsigned(const std::string& value, UnsignedT& out) {
  if (value.empty()) {
    return false;
  }
  auto result = std::from_chars(value.data(), value.data() + value.size(), out);
  return result.ec == std::errc{} && result.ptr == value.data() + value.size();
}

// Maps a chart metric name onto the matching PerformanceData field. Returns
// false for an unsupported metric.
bool chartMetricValue(const std::string& metric, const PerformanceData& data,
                      double& value) {
  if (metric == "pnl") {
    value = data.pnl;
  } else if (metric == "position") {
    value = data.position;
  } else if (metric == "sharpe_ratio") {
    value = data.sharpeRatio;
  } else if (metric == "max_drawdown") {
    value = data.maxDrawdown;
  } else if (metric == "win_rate") {
    value = data.winRate;
  } else if (metric == "total_trades") {
    value = static_cast<double>(data.totalTrades);
  } else if (metric == "ml_accuracy") {
    value = data.mlAccuracy;
  } else if (metric == "prediction_time") {
    value = data.avgPredictionTime;
  } else {
    return false;
  }
  return true;
}

bool decodeQueryComponent(const std::string& encoded, std::string& decoded) {
  decoded.clear();
  decoded.reserve(encoded.size());

  const auto hexValue = [](char character) -> int {
    if (character >= '0' && character <= '9') {
      return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
      return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
      return character - 'A' + 10;
    }
    return -1;
  };

  for (std::size_t index = 0; index < encoded.size(); ++index) {
    if (encoded[index] == '+') {
      decoded.push_back(' ');
      continue;
    }

    if (encoded[index] != '%') {
      decoded.push_back(encoded[index]);
      continue;
    }

    if (index + 2 >= encoded.size()) {
      return false;
    }

    auto high = hexValue(encoded[index + 1]);
    auto low = hexValue(encoded[index + 2]);
    if (high < 0 || low < 0) {
      return false;
    }

    decoded.push_back(static_cast<char>((high << 4) | low));
    index += 2;
  }

  return true;
}

} // namespace

uint64_t wallClockNanos() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

// ============================================================================
// PerformanceCollector Implementation
// ============================================================================

PerformanceCollector::PerformanceCollector() = default;

PerformanceCollector::~PerformanceCollector() { stopCollection(); }

void PerformanceCollector::registerStrategy(const std::string& strategyId,
                                            std::shared_ptr<void> strategy) {
  std::lock_guard<std::mutex> lock(m_mutex);
  PerformanceData data;
  data.timestamp = 0; // Will be set during collection
  m_performanceData[strategyId] = data;
}

void PerformanceCollector::unregisterStrategy(const std::string& strategyId) {
  std::lock_guard<std::mutex> lock(m_mutex);
  m_performanceData.erase(strategyId);
  m_performanceHistory.erase(strategyId);
}

void PerformanceCollector::recordPerformance(const std::string& strategyId,
                                             const PerformanceData& data) {
  std::lock_guard<std::mutex> lock(m_mutex);
  m_performanceData[strategyId] = data;

  auto& history = m_performanceHistory[strategyId];
  history.push_back(data);
  while (history.size() > m_maxHistorySize) {
    history.pop_front();
  }
}

void PerformanceCollector::startCollection(uint64_t intervalMs) {
  if (m_collecting.load()) {
    return;
  }
  m_collecting.store(true);
  spdlog::info("Started performance data collection (interval: {}ms)",
               intervalMs);
}

void PerformanceCollector::stopCollection() {
  if (!m_collecting.load()) {
    return;
  }
  m_collecting.store(false);
  if (m_collectionThread.joinable()) {
    m_collectionThread.join();
  }
  spdlog::info("Stopped performance data collection");
}

PerformanceData PerformanceCollector::getLatestPerformance(
    const std::string& strategyId) const {
  std::lock_guard<std::mutex> lock(m_mutex);
  auto it = m_performanceData.find(strategyId);
  if (it != m_performanceData.end()) {
    return it->second;
  }
  return PerformanceData{};
}

std::vector<PerformanceData> PerformanceCollector::getPerformanceHistory(
    const std::string& strategyId, uint64_t startTime, uint64_t endTime,
    size_t limit) const {
  std::lock_guard<std::mutex> lock(m_mutex);
  std::vector<PerformanceData> result;

  auto it = m_performanceHistory.find(strategyId);
  if (it == m_performanceHistory.end()) {
    return result;
  }

  // Scan newest to oldest so `limit` keeps the most recent matches, then
  // restore chronological order for the caller.
  const auto& history = it->second;
  for (auto rit = history.rbegin(); rit != history.rend(); ++rit) {
    if (rit->timestamp >= startTime && rit->timestamp <= endTime) {
      result.push_back(*rit);
      if (limit > 0 && result.size() == limit) {
        break;
      }
    }
  }
  std::reverse(result.begin(), result.end());

  return result;
}

std::vector<ChartDataPoint>
PerformanceCollector::getChartData(const std::string& strategyId,
                                   const std::string& metric,
                                   uint64_t timeRange) const {
  auto endTime = wallClockNanos();
  auto startTime = endTime > timeRange ? endTime - timeRange : 0;
  return getChartDataInRange(strategyId, metric, startTime, endTime);
}

bool PerformanceCollector::isChartMetricSupported(const std::string& metric) {
  double unused = 0.0;
  return chartMetricValue(metric, PerformanceData{}, unused);
}

std::vector<ChartDataPoint> PerformanceCollector::getChartDataInRange(
    const std::string& strategyId, const std::string& metric,
    uint64_t startTime, uint64_t endTime) const {
  std::lock_guard<std::mutex> lock(m_mutex);
  std::vector<ChartDataPoint> result;
  auto it = m_performanceHistory.find(strategyId);
  if (it == m_performanceHistory.end()) {
    return result;
  }

  for (const auto& data : it->second) {
    if (data.timestamp < startTime || data.timestamp > endTime) {
      continue;
    }
    ChartDataPoint point;
    point.timestamp = data.timestamp;
    if (!chartMetricValue(metric, data, point.value)) {
      break; // unsupported metric: nothing to derive
    }
    result.push_back(std::move(point));
  }
  return result;
}

size_t PerformanceCollector::getRegisteredStrategiesCount() const {
  std::lock_guard<std::mutex> lock(m_mutex);
  return m_performanceData.size();
}

void PerformanceCollector::setMaxHistorySize(size_t maxSize) {
  std::lock_guard<std::mutex> lock(m_mutex);
  m_maxHistorySize = maxSize;

  for (auto& entry : m_performanceHistory) {
    auto& history = entry.second;
    while (history.size() > m_maxHistorySize) {
      history.pop_front();
    }
  }
}

void PerformanceCollector::updateMarketData(const std::string& symbol,
                                            const MarketData& data) {
  std::lock_guard<std::mutex> lock(m_mutex);
  m_marketData[symbol] = data;
}

// ============================================================================
// WebSocketSession Implementation
// ============================================================================

WebSocketSession::WebSocketSession(
    tcp::socket&& socket, std::shared_ptr<PerformanceCollector> collector,
    std::shared_ptr<WebSocketHandler> handler)
    : m_ws(std::move(socket)), m_collector(collector), m_handler(handler) {
  spdlog::debug("WebSocketSession constructor called");
}

WebSocketSession::~WebSocketSession() {
  spdlog::debug("WebSocketSession destructor called");
  // Don't call shared_from_this() in destructor - the object is being destroyed
  // Session cleanup is handled by the handler when the session is closed
}

void WebSocketSession::start() {
  spdlog::debug("WebSocketSession::start() called");

  // Read the HTTP upgrade request ourselves so it can be checked before the
  // handshake is accepted. A client that never sends one is dropped.
  beast::get_lowest_layer(m_ws).expires_after(std::chrono::seconds(10));

  try {
    auto self = shared_from_this();
    http::async_read(m_ws.next_layer(), m_upgradeBuffer, m_upgradeReq,
                     [self](beast::error_code ec, std::size_t) {
                       self->onUpgradeRequest(ec);
                     });
  } catch (const std::exception& e) {
    spdlog::error("Exception starting WebSocket session: {}", e.what());
  }
}

void WebSocketSession::rejectUpgrade(http::status status,
                                     const std::string& reason) {
  spdlog::warn("Rejected WebSocket connection from {}: {}",
               rateLimitKey(clientAddress(beast::get_lowest_layer(m_ws))),
               reason);

  http::response<http::string_body> res{status, m_upgradeReq.version()};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "text/plain");
  res.keep_alive(false);
  res.body() = reason;
  res.prepare_payload();

  beast::error_code ec;
  http::write(m_ws.next_layer(), res, ec);
  beast::get_lowest_layer(m_ws).socket().shutdown(tcp::socket::shutdown_both,
                                                  ec);
}

void WebSocketSession::onUpgradeRequest(beast::error_code ec) {
  if (ec) {
    spdlog::debug("WebSocket upgrade read failed: {}", ec.message());
    return;
  }

  if (!websocket::is_upgrade(m_upgradeReq)) {
    rejectUpgrade(http::status::bad_request, "WebSocket upgrade required");
    return;
  }

  const AccessPolicy policy = m_handler ? m_handler->policy() : AccessPolicy{};
  const std::string host(m_upgradeReq[http::field::host]);
  const std::string origin(m_upgradeReq[http::field::origin]);
  const std::string target(m_upgradeReq.target());

  if (!isHostHeaderAllowed(host, policy)) {
    rejectUpgrade(http::status::forbidden, "Host not allowed");
    return;
  }

  // A page on any website can open a WebSocket to a local port; the Origin
  // header is the only thing that tells such a page apart from the dashboard
  if (!isOriginAllowed(origin, host, policy)) {
    rejectUpgrade(http::status::forbidden, "Origin not allowed");
    return;
  }

  // Connection rate limit first, so every attempt (including ones with a
  // bad token) is counted
  const std::string client = clientAddress(beast::get_lowest_layer(m_ws));
  auto limit = utils::RateLimiter::getInstance().checkAndRecord(
      "websocket_connections", rateLimitKey(client));
  if (!limit.allowed) {
    rejectUpgrade(http::status::too_many_requests, "Too many connections");
    return;
  }

  switch (checkAccessToken(
      extractAccessToken(std::string(m_upgradeReq[http::field::authorization]),
                         target),
      policy, client)) {
  case TokenCheck::OK:
    break;
  case TokenCheck::LOCKED_OUT:
    rejectUpgrade(http::status::too_many_requests,
                  "Too many failed token attempts");
    return;
  case TokenCheck::INVALID:
    rejectUpgrade(http::status::unauthorized, "Missing or invalid token");
    return;
  }

  // The handshake timeout is now handled by the WebSocket stream itself
  beast::get_lowest_layer(m_ws).expires_never();

  m_ws.set_option(
      websocket::stream_base::timeout::suggested(beast::role_type::server));
  m_ws.set_option(
      websocket::stream_base::decorator([](websocket::response_type& res) {
        res.set(http::field::server, "PinnacleMM-Visualization/1.0");
      }));
  // Client messages are small JSON requests; don't buffer arbitrary amounts
  m_ws.read_message_max(64 * 1024);

  try {
    auto self = shared_from_this();
    m_ws.async_accept(m_upgradeReq, [self](beast::error_code acceptEc) {
      if (!acceptEc) {
        self->onAccept(acceptEc);

        // Register session with handler AFTER onAccept completes
        if (self->m_handler) {
          try {
            self->m_handler->addSession(self);
          } catch (const std::exception& e) {
            spdlog::error("Exception adding session to handler: {}", e.what());
          }
        }
      } else {
        spdlog::error("async_accept failed: {}", acceptEc.message());
      }
    });
  } catch (const std::exception& e) {
    spdlog::error("Exception accepting WebSocket connection: {}", e.what());
  }
}

void WebSocketSession::onAccept(beast::error_code ec) {
  spdlog::debug("WebSocketSession::onAccept() called");
  if (ec) {
    spdlog::error("WebSocket accept error: {}", ec.message());
    // Clean up session on accept failure
    if (m_handler) {
      try {
        auto self = shared_from_this();
        m_handler->removeSession(self);
      } catch (...) {
        // Ignore errors during cleanup
      }
    }
    return;
  }

  spdlog::info("WebSocket client connected");

  try {
    spdlog::debug("WebSocketSession::onAccept() completed successfully - "
                  "starting doRead()");
    doRead();
    spdlog::debug("doRead() started successfully");
  } catch (const std::exception& e) {
    spdlog::error("Exception in WebSocketSession::onAccept(): {}", e.what());
    return;
  }
}

void WebSocketSession::doRead() {
  spdlog::debug("WebSocketSession::doRead() called");
  try {
    auto self = shared_from_this();
    spdlog::debug("shared_from_this() successful in doRead()");
    m_ws.async_read(m_buffer,
                    beast::bind_front_handler(&WebSocketSession::onRead, self));
  } catch (const std::exception& e) {
    spdlog::error("Exception in WebSocketSession::doRead(): {}", e.what());
    return;
  }
}

void WebSocketSession::onRead(beast::error_code ec,
                              std::size_t bytes_transferred) {
  boost::ignore_unused(bytes_transferred);

  if (ec == websocket::error::closed) {
    spdlog::info("WebSocket client disconnected");
    return;
  }

  if (ec) {
    spdlog::error("WebSocket read error: {}", ec.message());
    return;
  }

  // Process the message
  auto message = beast::buffers_to_string(m_buffer.data());
  m_buffer.consume(m_buffer.size());

  try {
    handleMessage(message);
  } catch (const std::exception& e) {
    spdlog::error("Error processing WebSocket message: {}", e.what());
  }

  // Continue reading
  doRead();
}

void WebSocketSession::handleMessage(const std::string& message) {
  try {
    json request = json::parse(message);
    std::string type = request.value("type", "");

    if (type == "subscribe") {
      handleSubscribe(request);
    } else if (type == "get_history") {
      handleGetHistory(request);
    } else if (type == "get_strategies") {
      handleGetStrategies(request);
    } else {
      json errorMsg = {{"type", "error"},
                       {"message", "Unknown message type: " + type},
                       {"timestamp", utils::TimeUtils::getCurrentNanos()}};
      send(errorMsg);
    }
  } catch (const std::exception& e) {
    json errorMsg = {
        {"type", "error"},
        {"message", "Failed to parse message: " + std::string(e.what())},
        {"timestamp", utils::TimeUtils::getCurrentNanos()}};
    send(errorMsg);
  }
}

void WebSocketSession::handleSubscribe(const json& request) {
  try {
    std::string strategyId = request.value("strategy_id", "");
    std::string dataType = request.value("data_type", "performance");

    spdlog::debug(
        "Processing subscribe request for strategy: '{}', data_type: '{}'",
        strategyId, dataType);

    json response = {{"type", "subscribe_ack"},
                     {"strategy_id", strategyId},
                     {"data_type", dataType},
                     {"status", "subscribed"},
                     {"timestamp", utils::TimeUtils::getCurrentNanos()}};

    spdlog::debug("About to send subscribe response");
    send(response);
    spdlog::debug("Subscribe response sent successfully");
    spdlog::info("Client subscribed to {} data for strategy {}", dataType,
                 strategyId);
  } catch (const std::exception& e) {
    spdlog::error("Exception in handleSubscribe: {}", e.what());
  }
}

void WebSocketSession::handleGetHistory(const json& request) {
  std::string strategyId = request.value("strategy_id", "");
  std::string metric = request.value("metric", "pnl");
  uint64_t timeRange =
      request.value("time_range", 3600000000000ULL); // 1 hour default

  auto chartData = m_collector->getChartData(strategyId, metric, timeRange);

  json chartJson = json::array();
  for (const auto& point : chartData) {
    chartJson.push_back({{"timestamp", point.timestamp},
                         {"value", point.value},
                         {"label", point.label},
                         {"color", point.color}});
  }

  json response = {{"type", "history_data"},
                   {"strategy_id", strategyId},
                   {"metric", metric},
                   {"data", chartJson},
                   {"timestamp", utils::TimeUtils::getCurrentNanos()}};

  send(response);
}

void WebSocketSession::handleGetStrategies(const json& request) {
  boost::ignore_unused(request);

  json strategies = json::array();
  strategies.push_back({{"id", "primary_strategy"},
                        {"name", "ML-Enhanced Market Maker"},
                        {"symbol", "BTC-USD"},
                        {"status", "running"},
                        {"ml_enabled", true}});

  json response = {{"type", "strategies_list"},
                   {"strategies", strategies},
                   {"count", strategies.size()},
                   {"timestamp", utils::TimeUtils::getCurrentNanos()}};

  send(response);
}

bool WebSocketSession::send(const json& data) {
  try {
    // Check if WebSocket is still valid before sending
    if (!m_ws.is_open()) {
      spdlog::debug("WebSocket is closed, skipping send");
      return false;
    }

    bool shouldStartWrite = false;
    {
      std::lock_guard<std::mutex> lock(m_writeMutex);
      m_writeQueue.push(data.dump());

      if (!m_writing) {
        shouldStartWrite = true;
      }
    }

    if (shouldStartWrite) {
      doWrite();
    }
    return true;
  } catch (const std::exception& e) {
    spdlog::error("Exception in WebSocketSession::send(): {}", e.what());
    return false;
  }
}

void WebSocketSession::doWrite() {
  std::string message;
  {
    std::lock_guard<std::mutex> lock(m_writeMutex);
    if (m_writeQueue.empty()) {
      m_writing = false;
      return;
    }

    m_writing = true;
    message = m_writeQueue.front();
    m_writeQueue.pop();
  }

  spdlog::debug("WebSocketSession::doWrite() called");
  try {
    // Check if WebSocket is still open before writing
    if (!m_ws.is_open()) {
      spdlog::debug("WebSocket is closed, skipping write");
      std::lock_guard<std::mutex> lock(m_writeMutex);
      m_writing = false;
      return;
    }

    auto self = shared_from_this();
    spdlog::debug("shared_from_this() successful in doWrite()");
    m_ws.async_write(
        net::buffer(message),
        beast::bind_front_handler(&WebSocketSession::onWrite, self));
  } catch (const std::exception& e) {
    spdlog::error("Exception in WebSocketSession::doWrite(): {}", e.what());
    std::lock_guard<std::mutex> lock(m_writeMutex);
    m_writing = false;
    return;
  }
}

void WebSocketSession::onWrite(beast::error_code ec,
                               std::size_t bytes_transferred) {
  boost::ignore_unused(bytes_transferred);

  if (ec) {
    spdlog::error("WebSocket write error: {}", ec.message());
    return;
  }

  std::lock_guard<std::mutex> lock(m_writeMutex);
  if (!m_writeQueue.empty()) {
    doWrite();
  } else {
    m_writing = false;
  }
}

void WebSocketSession::close() {
  // Remove this session from the handler before closing
  if (m_handler) {
    try {
      auto self = shared_from_this();
      m_handler->removeSession(self);
    } catch (const std::exception& e) {
      spdlog::error("Exception in WebSocketSession::close() calling "
                    "shared_from_this(): {}",
                    e.what());
    }
  }

  m_ws.async_close(websocket::close_code::normal, [](beast::error_code ec) {
    if (ec) {
      spdlog::error("WebSocket close error: {}", ec.message());
    }
  });
}

// ============================================================================
// WebSocketHandler Implementation
// ============================================================================

WebSocketHandler::WebSocketHandler(
    std::shared_ptr<PerformanceCollector> collector)
    : m_collector(collector), m_ioc(std::make_shared<net::io_context>()) {}

WebSocketHandler::~WebSocketHandler() { stop(); }

bool WebSocketHandler::initialize(int port, const AccessPolicy& policy) {
  try {
    m_port = port;
    m_policy = policy;
    auto address = net::ip::make_address(policy.bindAddress);
    m_acceptor = std::make_shared<tcp::acceptor>(
        *m_ioc, tcp::endpoint(address, static_cast<unsigned short>(port)));

    spdlog::info("WebSocket server initialized on {}:{}", policy.bindAddress,
                 port);
    return true;
  } catch (const std::exception& e) {
    spdlog::error("Failed to initialize WebSocket server: {}", e.what());
    return false;
  }
}

void WebSocketHandler::start() {
  if (m_running.load()) {
    return;
  }

  m_running.store(true);

  // Start the server thread
  m_serverThread = std::thread(&WebSocketHandler::runServer, this);

  // Start the broadcast thread
  m_broadcastThread = std::thread(&WebSocketHandler::broadcastLoop, this);

  spdlog::info("WebSocket server started on port {}", m_port);
}

void WebSocketHandler::stop() {
  if (!m_running.load()) {
    return;
  }

  m_running.store(false);

  // Close all sessions
  {
    std::lock_guard<std::mutex> lock(m_sessionsMutex);
    for (auto& session : m_sessions) {
      session->close();
    }
    m_sessions.clear();
  }

  // Stop the acceptor
  if (m_acceptor) {
    m_acceptor->close();
  }

  // Stop the io_context
  m_ioc->stop();

  // Join threads
  if (m_serverThread.joinable()) {
    m_serverThread.join();
  }

  if (m_broadcastThread.joinable()) {
    m_broadcastThread.join();
  }

  spdlog::info("WebSocket server stopped");
}

void WebSocketHandler::runServer() {
  acceptConnections();
  m_ioc->run();
}

void WebSocketHandler::acceptConnections() {
  if (!m_running.load()) {
    return;
  }

  m_acceptor->async_accept(
      [self = shared_from_this()](beast::error_code ec, tcp::socket socket) {
        if (!ec) {
          // Create a new session
          spdlog::debug("Creating new WebSocketSession");
          auto session = std::make_shared<WebSocketSession>(
              std::move(socket), self->m_collector, self);
          spdlog::debug("WebSocketSession created, about to call start()");
          session->start();
          spdlog::debug("WebSocketSession start() completed");
        } else {
          spdlog::error("Accept error: {}", ec.message());
        }

        // Continue accepting connections
        if (self->m_running.load()) {
          self->acceptConnections();
        }
      });
}

void WebSocketHandler::addSession(std::shared_ptr<WebSocketSession> session) {
  if (!session) {
    spdlog::error("Attempted to add null session");
    return;
  }

  // Use a simple approach with better error handling
  try {
    std::lock_guard<std::mutex> lock(m_sessionsMutex);

    // Check if session already exists
    auto it = std::find(m_sessions.begin(), m_sessions.end(), session);
    if (it != m_sessions.end()) {
      spdlog::warn("Session already exists in container");
      return;
    }

    // Add session safely
    m_sessions.push_back(session);
    spdlog::info("WebSocket client connected. Total clients: {}",
                 m_sessions.size());

  } catch (const std::exception& e) {
    spdlog::error("Exception in addSession: {}", e.what());
  }
}

void WebSocketHandler::removeSession(
    std::shared_ptr<WebSocketSession> session) {
  if (!session) {
    return;
  }

  try {
    std::lock_guard<std::mutex> lock(m_sessionsMutex);
    auto it = std::find(m_sessions.begin(), m_sessions.end(), session);
    if (it != m_sessions.end()) {
      m_sessions.erase(it);
      spdlog::info("WebSocket client disconnected. Total clients: {}",
                   m_sessions.size());
    }
  } catch (const std::exception& e) {
    spdlog::error("Exception in removeSession: {}", e.what());
  }
}

size_t WebSocketHandler::getConnectedClients() const {
  std::lock_guard<std::mutex> lock(m_sessionsMutex);
  return m_sessions.size();
}

void WebSocketHandler::broadcastUpdate(const json& data) {
  std::vector<std::shared_ptr<WebSocketSession>> sessionsCopy;

  // Copy sessions under lock
  {
    std::lock_guard<std::mutex> lock(m_sessionsMutex);
    sessionsCopy = m_sessions;
  }

  // Send to sessions without holding lock
  for (auto& session : sessionsCopy) {
    try {
      if (session) {
        session->send(data);
      }
    } catch (const std::exception& e) {
      spdlog::error("Failed to send update to client: {}", e.what());
      // Remove failed session
      removeSession(session);
    }
  }
}

void WebSocketHandler::broadcastLoop() {
  spdlog::debug("WebSocketHandler::broadcastLoop() started");
  while (m_running.load()) {
    try {
      spdlog::debug("Broadcast loop iteration starting");

      // Check if we have any connected clients before creating expensive
      // messages
      size_t clientCount = getConnectedClients();

      // Re-enabled broadcasting with production-ready session management

      if (clientCount == 0) {
        spdlog::debug("No connected clients, skipping broadcast");
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        continue;
      }

      spdlog::debug("About to create performance update message");
      // Create performance update message
      json updateMsg = {{"type", "performance_update"},
                        {"timestamp", utils::TimeUtils::getCurrentNanos()},
                        {"strategies", json::object()}};
      spdlog::debug("Performance update message created");

      // Get data for primary strategy if it exists
      if (m_collector && m_collector->getRegisteredStrategiesCount() > 0) {
        try {
          auto performanceData =
              m_collector->getLatestPerformance("primary_strategy");

          updateMsg["strategies"]["primary_strategy"] = {
              {"pnl", performanceData.pnl},
              {"position", performanceData.position},
              {"sharpe_ratio", performanceData.sharpeRatio},
              {"max_drawdown", performanceData.maxDrawdown},
              {"win_rate", performanceData.winRate},
              {"total_trades", performanceData.totalTrades},
              {"ml_accuracy", performanceData.mlAccuracy},
              {"prediction_time", performanceData.avgPredictionTime},
              {"ml_model_ready", performanceData.mlModelReady},
              {"ml_predictions", performanceData.mlPredictions},
              {"regime", static_cast<int>(performanceData.currentRegime)},
              {"regime_confidence", performanceData.regimeConfidence}};
        } catch (const std::exception& e) {
          spdlog::error("Error getting performance data: {}", e.what());
        }
      }

      spdlog::debug("About to call broadcastUpdate");
      broadcastUpdate(updateMsg);
      spdlog::debug("broadcastUpdate completed");

    } catch (const std::exception& e) {
      spdlog::error("Error in broadcast loop: {}", e.what());
    } catch (...) {
      spdlog::error("Unknown error in broadcast loop");
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
  }
}

json WebSocketHandler::formatPerformanceData(const PerformanceData& data) {
  return {{"timestamp", data.timestamp},
          {"pnl", data.pnl},
          {"position", data.position},
          {"total_return", data.totalReturn},
          {"sharpe_ratio", data.sharpeRatio},
          {"max_drawdown", data.maxDrawdown},
          {"win_rate", data.winRate},
          {"total_trades", data.totalTrades},
          {"ml_accuracy", data.mlAccuracy},
          {"prediction_time", data.avgPredictionTime},
          {"ml_model_ready", data.mlModelReady},
          {"ml_predictions", data.mlPredictions},
          {"regime", static_cast<int>(data.currentRegime)},
          {"regime_confidence", data.regimeConfidence}};
}

json WebSocketHandler::formatMarketData(const MarketData& data) {
  return {{"timestamp", data.timestamp}, {"symbol", data.symbol},
          {"mid_price", data.midPrice},  {"bid_price", data.bidPrice},
          {"ask_price", data.askPrice},  {"spread", data.spread}};
}

json WebSocketHandler::formatChartData(
    const std::vector<ChartDataPoint>& data) {
  json result = json::array();

  for (const auto& point : data) {
    result.push_back({{"timestamp", point.timestamp},
                      {"value", point.value},
                      {"label", point.label},
                      {"color", point.color}});
  }

  return result;
}

// ============================================================================
// HttpSession Implementation (Stub for now)
// ============================================================================

HttpSession::HttpSession(tcp::socket&& socket,
                         std::shared_ptr<RestAPIServer> server)
    : m_stream(std::move(socket)), m_server(server) {}

HttpSession::~HttpSession() = default;

void HttpSession::start() { doRead(); }

void HttpSession::doRead() {
  m_req = {};
  m_stream.expires_after(std::chrono::seconds(30));

  try {
    auto self = shared_from_this();
    http::async_read(m_stream, m_buffer, m_req,
                     beast::bind_front_handler(&HttpSession::onRead, self));
  } catch (const std::exception& e) {
    spdlog::error(
        "Exception in HttpSession::doRead() calling shared_from_this(): {}",
        e.what());
    return;
  }
}

void HttpSession::onRead(beast::error_code ec, std::size_t bytes_transferred) {
  boost::ignore_unused(bytes_transferred);

  if (ec == http::error::end_of_stream) {
    return;
  }

  if (ec) {
    spdlog::error("HTTP read error: {}", ec.message());
    return;
  }

  // Per-client rate limit, before any work is done for the request
  auto limit = utils::RateLimiter::getInstance().checkAndRecord(
      "api_general", rateLimitKey(clientAddress(m_stream)));
  if (!limit.allowed) {
    http::response<http::string_body> res{http::status::too_many_requests,
                                          m_req.version()};
    res.set(http::field::server, "PinnacleMM-Visualization/1.0");
    res.set(http::field::content_type, "application/json");
    res.set(http::field::retry_after,
            std::to_string(std::max<long long>(
                1, static_cast<long long>(limit.retryAfter.count() / 1000))));
    res.keep_alive(false);
    res.body() = R"({"success": false, "error": "Too Many Requests"})";
    res.prepare_payload();
    sendResponse(std::move(res));
    return;
  }

  // Process the request
  bool keepAlive = m_req.keep_alive();
  auto response =
      m_server->handleRequest(std::move(m_req), clientAddress(m_stream));
  response.keep_alive(keepAlive);
  response.prepare_payload();
  sendResponse(std::move(response));
}

void HttpSession::sendResponse(http::response<http::string_body>&& res) {
  bool close = res.need_eof();

  auto sp = std::make_shared<http::response<http::string_body>>(std::move(res));

  http::async_write(m_stream, *sp,
                    [self = shared_from_this(), sp, close](
                        beast::error_code ec, std::size_t bytes_transferred) {
                      self->onWrite(ec, bytes_transferred, close);
                    });
}

void HttpSession::onWrite(beast::error_code ec, std::size_t bytes_transferred,
                          bool close) {
  boost::ignore_unused(bytes_transferred);

  if (ec) {
    spdlog::error("HTTP write error: {}", ec.message());
    return;
  }

  if (close) {
    m_stream.socket().shutdown(tcp::socket::shutdown_send, ec);
    return;
  }

  // Continue reading
  doRead();
}

std::string findStaticRoot(const std::filesystem::path& executableDir) {
  namespace fs = std::filesystem;
  const fs::path relative = fs::path("visualization") / "static";

  for (const auto& base : {executableDir, executableDir.parent_path()}) {
    std::error_code ec;
    if (!base.empty() &&
        fs::is_regular_file(base / relative / "index.html", ec)) {
      return (base / relative).string();
    }
  }
  return relative.string();
}

// ============================================================================
// RestAPIServer Implementation (Simplified)
// ============================================================================

RestAPIServer::RestAPIServer(std::shared_ptr<PerformanceCollector> collector)
    : m_collector(collector), m_ioc(std::make_shared<net::io_context>()) {}

RestAPIServer::~RestAPIServer() { stop(); }

bool RestAPIServer::initialize(int port, const AccessPolicy& policy,
                               const std::string& staticRoot) {
  try {
    m_port = port;
    m_policy = policy;
    m_staticRoot = staticRoot;
    auto address = net::ip::make_address(policy.bindAddress);
    m_acceptor = std::make_shared<tcp::acceptor>(
        *m_ioc, tcp::endpoint(address, static_cast<unsigned short>(port)));

    spdlog::info("REST API server initialized on {}:{}", policy.bindAddress,
                 port);
    return true;
  } catch (const std::exception& e) {
    spdlog::error("Failed to initialize REST API server: {}", e.what());
    return false;
  }
}

void RestAPIServer::start() {
  if (m_running.load()) {
    return;
  }

  m_running.store(true);
  m_serverThread = std::thread(&RestAPIServer::runServer, this);

  spdlog::info("REST API server started on port {}", m_port);
}

void RestAPIServer::stop() {
  if (!m_running.load()) {
    return;
  }

  m_running.store(false);

  if (m_acceptor) {
    m_acceptor->close();
  }

  m_ioc->stop();

  if (m_serverThread.joinable()) {
    m_serverThread.join();
  }

  spdlog::info("REST API server stopped");
}

void RestAPIServer::runServer() {
  acceptConnections();
  m_ioc->run();
}

void RestAPIServer::acceptConnections() {
  if (!m_running.load()) {
    return;
  }

  m_acceptor->async_accept(
      [self = shared_from_this()](beast::error_code ec, tcp::socket socket) {
        if (!ec) {
          auto session = std::make_shared<HttpSession>(std::move(socket), self);
          session->start();
        }

        if (self->m_running.load()) {
          self->acceptConnections();
        }
      });
}

http::response<http::string_body>
RestAPIServer::errorResponse(http::status status, const std::string& message) {
  http::response<http::string_body> res{status, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = createErrorResponse(message, static_cast<int>(status)).dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body>
RestAPIServer::handleRequest(http::request<http::string_body>&& req,
                             const std::string& clientId) {
  const auto target = std::string(req.target());
  const auto path = extractPath(target);

  http::response<http::string_body> res;

  // The API is read-only
  if (req.method() != http::verb::get && req.method() != http::verb::head) {
    res = errorResponse(http::status::method_not_allowed, "Method Not Allowed");
    res.set(http::field::allow, "GET, HEAD");
  } else if (!isHostHeaderAllowed(std::string(req[http::field::host]),
                                  m_policy)) {
    // A Host that is neither an IP literal, a loopback name nor an allowed
    // origin means the browser reached us through an unexpected DNS name
    // (DNS rebinding)
    res = errorResponse(http::status::forbidden, "Host not allowed");
  } else {
    // Probes and the static dashboard shell stay open; everything that
    // returns trading data needs the token when one is configured
    const bool isProbe = path == "/api/health" || path == "/api/ready";
    const bool isApi = path.starts_with("/api/");
    // Requests a browser makes on behalf of another site (a page embedding
    // or fetching our URLs) are refused before the token is looked at.
    // Otherwise any website could burn the failed-token budget of the
    // user's own address and lock them out of their dashboard. Browsers
    // label such requests with Origin and/or Sec-Fetch-Site; non-browser
    // clients send neither.
    bool crossSite = false;
    if (isApi && !isProbe) {
      const std::string origin(req[http::field::origin]);
      const std::string fetchSite =
          toLowerCopy(std::string(req["Sec-Fetch-Site"]));
      if (!origin.empty()) {
        crossSite = !isOriginAllowed(
            origin, std::string(req[http::field::host]), m_policy);
      } else if (!fetchSite.empty()) {
        crossSite = fetchSite != "same-origin" && fetchSite != "none";
      }
    }

    TokenCheck tokenCheck = TokenCheck::OK;
    if (crossSite) {
      res = errorResponse(http::status::forbidden,
                          "Cross-site request not allowed");
    } else if (isApi && !isProbe) {
      // Header only. A token in the URL is ignored here: any web page can
      // make a browser request a URL (an <img> is enough, and over plain
      // HTTP to a LAN address such a request carries neither Origin nor
      // Sec-Fetch-Site), which would let it spend the user's attempts.
      // A custom header cannot be added cross-site without a preflight,
      // which this server does not answer.
      tokenCheck = checkAccessToken(
          extractBearerToken(std::string(req[http::field::authorization])),
          m_policy, clientId);
    }

    if (crossSite) {
      // already answered
    } else if (tokenCheck == TokenCheck::LOCKED_OUT) {
      res = errorResponse(http::status::too_many_requests,
                          "Too many failed token attempts");
    } else if (tokenCheck == TokenCheck::INVALID) {
      res =
          errorResponse(http::status::unauthorized, "Missing or invalid token");
      res.set(http::field::www_authenticate, "Bearer");
    } else {
      res = routeRequest(target, req.version());
    }
  }

  res.version(req.version());
  applySecurityHeaders(res);
  if (req.method() == http::verb::head) {
    res.body().clear();
  }
  res.prepare_payload();
  return res;
}

http::response<http::string_body>
RestAPIServer::routeRequest(const std::string& target, unsigned version) {
  // Simple routing
  auto path = extractPath(target);
  auto queryPos = target.find('?');
  auto query = queryPos == std::string::npos ? "" : target.substr(queryPos + 1);

  if (path == "/api/v1/strategies") {
    return handleGetStrategies();
  } else if (path.starts_with("/api/v1/strategies/") &&
             path.ends_with("/performance")) {
    // Extract strategy ID
    auto start = path.find("/api/v1/strategies/") + 19;
    auto end = path.find("/performance");
    auto strategyId = path.substr(start, end - start);
    if (!utils::InputValidator::validateOrderId(strategyId).valid) {
      return badRequest("Invalid strategy id");
    }
    return handleGetPerformance(strategyId, query);
  } else if (path.starts_with("/api/v1/strategies/") &&
             path.find("/charts/") != std::string::npos) {
    auto start = path.find("/api/v1/strategies/") + 19;
    auto charts = path.find("/charts/", start);
    auto strategyId = path.substr(start, charts - start);
    auto metric = path.substr(charts + 8);
    if (!utils::InputValidator::validateOrderId(strategyId).valid) {
      return badRequest("Invalid strategy id");
    }
    return handleGetChartData(strategyId, metric, query);
  } else if (path == "/api/risk/state") {
    return handleGetRiskState();
  } else if (path == "/api/risk/var") {
    return handleGetRiskVaR();
  } else if (path == "/api/risk/limits") {
    return handleGetRiskLimits();
  } else if (path == "/api/risk/circuit-breaker") {
    return handleGetCircuitBreaker();
  } else if (path == "/api/risk/alerts") {
    return handleGetAlerts();
  } else if (path == "/api/health") {
    return handleGetHealth();
  } else if (path == "/api/ready") {
    return handleGetReady();
  } else if (path.starts_with("/")) {
    // Serve static files
    return handleStaticFile(path);
  }

  // Not found
  http::response<http::string_body> res{http::status::not_found, version};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = R"({"error": "Not Found"})";
  res.prepare_payload();
  return res;
}

http::response<http::string_body> RestAPIServer::handleGetStrategies() {
  json strategies = json::array();
  strategies.push_back({{"id", "primary_strategy"},
                        {"name", "ML-Enhanced Market Maker"},
                        {"symbol", "BTC-USD"},
                        {"status", "running"},
                        {"ml_enabled", true}});

  auto response = createSuccessResponse(strategies);

  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = response.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body>
RestAPIServer::handleGetPerformance(const std::string& strategyId,
                                    const std::string& query) {
  auto params = parseQueryString(query);
  const auto hasStart = params.contains("start");
  const auto hasEnd = params.contains("end");
  const auto hasLimit = params.contains("limit");

  json performance;
  if (hasStart || hasEnd || hasLimit) {
    uint64_t startTime = 0;
    uint64_t endTime = std::numeric_limits<uint64_t>::max();
    if ((hasStart && !parseUnsigned(params.at("start"), startTime)) ||
        (hasEnd && !parseUnsigned(params.at("end"), endTime)) ||
        startTime > endTime) {
      return badRequest("Invalid performance time range");
    }

    // `limit` keeps the newest N matches. 0 is reserved internally for
    // "unlimited", so an explicit limit=0 is rejected rather than silently
    // meaning everything.
    size_t limit = 0;
    if (hasLimit && (!parseUnsigned(params.at("limit"), limit) || limit == 0)) {
      return badRequest("Invalid performance limit");
    }

    json history = json::array();
    for (const auto& data : m_collector->getPerformanceHistory(
             strategyId, startTime, endTime, limit)) {
      history.push_back({{"timestamp", data.timestamp},
                         {"pnl", data.pnl},
                         {"position", data.position},
                         {"sharpe_ratio", data.sharpeRatio},
                         {"max_drawdown", data.maxDrawdown},
                         {"win_rate", data.winRate},
                         {"total_trades", data.totalTrades},
                         {"ml_accuracy", data.mlAccuracy},
                         {"prediction_time", data.avgPredictionTime}});
    }
    performance = std::move(history);
  } else {
    auto data = m_collector->getLatestPerformance(strategyId);
    performance = {{"pnl", data.pnl},
                   {"position", data.position},
                   {"sharpe_ratio", data.sharpeRatio},
                   {"max_drawdown", data.maxDrawdown},
                   {"win_rate", data.winRate},
                   {"total_trades", data.totalTrades},
                   {"ml_accuracy", data.mlAccuracy},
                   {"prediction_time", data.avgPredictionTime}};
  }

  auto response = createSuccessResponse(performance);

  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = response.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body>
RestAPIServer::handleGetChartData(const std::string& strategyId,
                                  const std::string& metric,
                                  const std::string& query) {
  constexpr uint64_t nanosPerSecond = 1000000000ULL;
  constexpr uint64_t defaultWindow = 3600ULL * nanosPerSecond; // 1 hour

  if (!PerformanceCollector::isChartMetricSupported(metric)) {
    return badRequest("Unsupported chart metric: " + metric);
  }

  auto params = parseQueryString(query);
  auto endTime = wallClockNanos();
  auto startTime = endTime > defaultWindow ? endTime - defaultWindow : 0;

  auto parseRange = [&](const std::string& value, uint64_t& duration) {
    if (value.size() < 2) {
      return false;
    }
    uint64_t amount = 0;
    if (!parseUnsigned(value.substr(0, value.size() - 1), amount)) {
      return false;
    }
    const auto unit = value.back();
    const auto multiplier = unit == 's'   ? nanosPerSecond
                            : unit == 'm' ? 60ULL * nanosPerSecond
                            : unit == 'h' ? 3600ULL * nanosPerSecond
                            : unit == 'd' ? 86400ULL * nanosPerSecond
                                          : 0;
    if (multiplier == 0 ||
        amount > std::numeric_limits<uint64_t>::max() / multiplier) {
      return false;
    }
    duration = amount * multiplier;
    return true;
  };

  const auto hasStart = params.contains("start");
  const auto hasEnd = params.contains("end");
  const auto hasRange = params.contains("range");
  if (hasStart || hasEnd) {
    // Explicit bounds take precedence over `range`.
    startTime = 0;
    endTime = std::numeric_limits<uint64_t>::max();
    if ((hasStart && !parseUnsigned(params.at("start"), startTime)) ||
        (hasEnd && !parseUnsigned(params.at("end"), endTime)) ||
        startTime > endTime) {
      return badRequest("Invalid chart time range");
    }
  } else if (hasRange) {
    uint64_t duration = 0;
    if (!parseRange(params.at("range"), duration)) {
      return badRequest("Invalid chart range");
    }
    startTime = endTime > duration ? endTime - duration : 0;
  }

  auto chartData =
      m_collector->getChartDataInRange(strategyId, metric, startTime, endTime);

  json data = json::array();
  for (const auto& point : chartData) {
    data.push_back({{"timestamp", point.timestamp}, {"value", point.value}});
  }

  auto response = createSuccessResponse(data);

  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = response.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body> RestAPIServer::handleGetBacktestResults() {
  json backtests = json::array();

  auto response = createSuccessResponse(backtests);

  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = response.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body>
RestAPIServer::handleStaticFile(const std::string& path) {
  namespace fs = std::filesystem;

  auto notFound = []() {
    http::response<http::string_body> res{http::status::not_found, 11};
    res.set(http::field::server, "PinnacleMM-Visualization/1.0");
    res.set(http::field::content_type, "text/plain");
    res.body() = "File not found";
    res.prepare_payload();
    return res;
  };

  // Decode first, so that encoded separators and dots are seen by the checks
  // below exactly as the filesystem would see them
  std::string decoded;
  if (!urlDecodePath(path, decoded) || decoded.empty() ||
      decoded.front() != '/' || decoded.find('\\') != std::string::npos ||
      !utils::InputValidator::validateFilePath(decoded).valid) {
    return notFound();
  }

  const std::string relative =
      decoded == "/" ? std::string("index.html") : decoded.substr(1);

  // Resolve both paths (following symlinks) and require the file to be inside
  // the static root
  std::error_code ec;
  const fs::path root = fs::weakly_canonical(fs::path(m_staticRoot), ec);
  if (ec) {
    return notFound();
  }
  const fs::path resolved = fs::weakly_canonical(root / relative, ec);
  if (ec) {
    return notFound();
  }

  auto mismatch =
      std::mismatch(root.begin(), root.end(), resolved.begin(), resolved.end());
  if (mismatch.first != root.end()) {
    spdlog::warn("Blocked static file request outside the static root");
    return notFound();
  }

  if (!fs::is_regular_file(resolved, ec) || ec) {
    return notFound();
  }

  std::ifstream file(resolved, std::ios::binary);
  if (!file) {
    return notFound();
  }

  std::string content((std::istreambuf_iterator<char>(file)),
                      std::istreambuf_iterator<char>());

  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, getContentType(resolved.string()));
  res.body() = content;
  res.prepare_payload();
  return res;
}

http::response<http::string_body>
RestAPIServer::badRequest(const std::string& message) {
  http::response<http::string_body> res{http::status::bad_request, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = createErrorResponse(message, 400).dump();
  res.prepare_payload();
  return res;
}

json RestAPIServer::createErrorResponse(const std::string& error, int code) {
  return {{"success", false},
          {"error", error},
          {"code", code},
          {"timestamp", utils::TimeUtils::getCurrentNanos()}};
}

json RestAPIServer::createSuccessResponse(const json& data) {
  return {{"success", true},
          {"data", data},
          {"timestamp", utils::TimeUtils::getCurrentNanos()}};
}

std::unordered_map<std::string, std::string>
parseQueryString(const std::string& query) {
  std::unordered_map<std::string, std::string> params;

  auto queryStart = query.starts_with('?') ? 1 : 0;
  std::istringstream queryStream(query.substr(queryStart));
  std::string parameter;

  while (std::getline(queryStream, parameter, '&')) {
    if (parameter.empty()) {
      continue;
    }

    auto equalsPos = parameter.find('=');
    auto encodedKey = parameter.substr(0, equalsPos);
    auto encodedValue =
        equalsPos == std::string::npos ? "" : parameter.substr(equalsPos + 1);
    std::string key;
    std::string value;
    if (!decodeQueryComponent(encodedKey, key) ||
        !decodeQueryComponent(encodedValue, value) || key.empty()) {
      continue;
    }

    params[key] = value;
  }

  return params;
}

std::string extractPath(const std::string& target) {
  auto pos = target.find('?');
  return pos != std::string::npos ? target.substr(0, pos) : target;
}

std::string RestAPIServer::getContentType(const std::string& path) {
  if (path.ends_with(".html"))
    return "text/html";
  if (path.ends_with(".css"))
    return "text/css";
  if (path.ends_with(".js"))
    return "application/javascript";
  if (path.ends_with(".json"))
    return "application/json";
  return "text/plain";
}

// ============================================================================
// Risk Management REST Endpoints
// ============================================================================

http::response<http::string_body> RestAPIServer::handleGetRiskState() {
  auto state = risk::RiskManager::getInstance().getState();
  json riskState = {{"position", state.currentPosition},
                    {"total_pnl", state.totalPnL},
                    {"daily_pnl", state.dailyPnL},
                    {"peak_pnl", state.peakPnL},
                    {"drawdown", state.currentDrawdown},
                    {"daily_volume", state.dailyVolume},
                    {"net_exposure", state.netExposure},
                    {"gross_exposure", state.grossExposure},
                    {"is_halted", state.isHalted},
                    {"halt_reason", state.haltReason},
                    {"last_update_time", state.lastUpdateTime}};

  auto response = createSuccessResponse(riskState);
  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = response.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body> RestAPIServer::handleGetRiskVaR() {
  json varData = {{"message", "VaR data available when VaR engine is running"},
                  {"timestamp", utils::TimeUtils::getCurrentNanos()}};

  auto response = createSuccessResponse(varData);
  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = response.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body> RestAPIServer::handleGetRiskLimits() {
  auto limits = risk::RiskManager::getInstance().getLimits();
  json limitsJson = {{"max_position_size", limits.maxPositionSize},
                     {"max_notional_exposure", limits.maxNotionalExposure},
                     {"max_net_exposure", limits.maxNetExposure},
                     {"max_gross_exposure", limits.maxGrossExposure},
                     {"max_drawdown_pct", limits.maxDrawdownPct},
                     {"daily_loss_limit", limits.dailyLossLimit},
                     {"max_order_size", limits.maxOrderSize},
                     {"max_order_value", limits.maxOrderValue},
                     {"max_daily_volume", limits.maxDailyVolume},
                     {"max_orders_per_second", limits.maxOrdersPerSecond}};

  auto response = createSuccessResponse(limitsJson);
  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = response.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body> RestAPIServer::handleGetCircuitBreaker() {
  auto cbJson = risk::CircuitBreaker::getInstance().toJson();
  auto response = createSuccessResponse(cbJson);
  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = response.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body> RestAPIServer::handleGetAlerts() {
  auto alertsJson = risk::AlertManager::getInstance().toJson();
  auto response = createSuccessResponse(alertsJson);
  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = response.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body> RestAPIServer::handleGetHealth() {
  json health = {{"status", "healthy"},
                 {"timestamp", utils::TimeUtils::getCurrentNanos()},
                 {"uptime_ms", utils::TimeUtils::getCurrentMillis()}};

  http::response<http::string_body> res{http::status::ok, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = health.dump();
  res.prepare_payload();
  return res;
}

http::response<http::string_body> RestAPIServer::handleGetReady() {
  bool isReady = !risk::RiskManager::getInstance().isHalted() &&
                 risk::CircuitBreaker::getInstance().isTradingAllowed();

  json ready = {{"ready", isReady},
                {"timestamp", utils::TimeUtils::getCurrentNanos()}};

  auto statusCode =
      isReady ? http::status::ok : http::status::service_unavailable;
  http::response<http::string_body> res{statusCode, 11};
  res.set(http::field::server, "PinnacleMM-Visualization/1.0");
  res.set(http::field::content_type, "application/json");
  res.body() = ready.dump();
  res.prepare_payload();
  return res;
}

// ============================================================================
// VisualizationServer Implementation (Simplified)
// ============================================================================

VisualizationServer::VisualizationServer(const Config& config)
    : m_config(config), m_collector(std::make_shared<PerformanceCollector>()) {

  m_collector->setMaxHistorySize(config.maxHistorySize);
}

VisualizationServer::~VisualizationServer() { stop(); }

bool VisualizationServer::initialize() {
  try {
    // Initialize WebSocket handler
    m_webSocketHandler = std::make_shared<WebSocketHandler>(m_collector);
    AccessPolicy policy;
    policy.bindAddress = m_config.bindAddress;
    policy.allowedOrigins = m_config.allowedOrigins;
    policy.authToken = m_config.authToken;
    policy.dashboardPort = m_config.restApiPort;

    boost::system::error_code addressEc;
    auto bindAddress = net::ip::make_address(policy.bindAddress, addressEc);
    if (addressEc) {
      spdlog::error("Invalid visualization bind address: {}",
                    policy.bindAddress);
      return false;
    }
    if (!bindAddress.is_loopback() && policy.authToken.empty()) {
      spdlog::warn("Visualization servers are listening on {} without an "
                   "access token: anyone who can reach this address can read "
                   "positions, P&L and risk state. Set PINNACLE_VIZ_TOKEN or "
                   "bind to 127.0.0.1.",
                   policy.bindAddress);
    }

    if (!m_webSocketHandler->initialize(m_config.webSocketPort, policy)) {
      spdlog::error("Failed to initialize WebSocket handler");
      return false;
    }

    // Initialize REST API server
    m_restApiServer = std::make_shared<RestAPIServer>(m_collector);
    if (!m_restApiServer->initialize(m_config.restApiPort, policy,
                                     m_config.staticFilesPath)) {
      spdlog::error("Failed to initialize REST API server");
      return false;
    }

    spdlog::info("Visualization server initialized successfully");
    spdlog::info("WebSocket server on port {}", m_config.webSocketPort);
    spdlog::info("REST API server on port {}", m_config.restApiPort);

    std::error_code ec;
    const std::filesystem::path staticRoot =
        std::filesystem::absolute(m_config.staticFilesPath, ec);
    if (std::filesystem::is_regular_file(staticRoot / "index.html", ec)) {
      spdlog::info("Serving dashboard files from {}", staticRoot.string());
    } else {
      spdlog::warn("No dashboard found in {}: the page will answer 404. Pass "
                   "its directory with --static-dir.",
                   staticRoot.string());
    }

    return true;

  } catch (const std::exception& e) {
    spdlog::error("Failed to initialize visualization server: {}", e.what());
    return false;
  }
}

bool VisualizationServer::start() {
  if (m_running.load()) {
    return true;
  }

  try {
    // Start data collection
    if (m_config.enableRealTimeUpdates) {
      m_collector->startCollection(m_config.dataCollectionIntervalMs);
    }

    // Start WebSocket server
    m_webSocketHandler->start();

    // Start REST API server
    m_restApiServer->start();

    m_running.store(true);

    spdlog::info("Visualization server started successfully");
    return true;

  } catch (const std::exception& e) {
    spdlog::error("Failed to start visualization server: {}", e.what());
    return false;
  }
}

void VisualizationServer::stop() {
  if (!m_running.load()) {
    return;
  }

  m_running.store(false);

  // Stop components in reverse order
  if (m_restApiServer) {
    m_restApiServer->stop();
  }

  if (m_webSocketHandler) {
    m_webSocketHandler->stop();
  }

  if (m_collector) {
    m_collector->stopCollection();
  }

  spdlog::info("Visualization server stopped");
}

void VisualizationServer::registerStrategy(
    const std::string& strategyId,
    std::shared_ptr<strategy::BasicMarketMaker> strategy) {
  if (m_collector) {
    m_collector->registerStrategy(strategyId, strategy);
  }
}

void VisualizationServer::unregisterStrategy(const std::string& strategyId) {
  if (m_collector) {
    m_collector->unregisterStrategy(strategyId);
  }
}

void VisualizationServer::updateMarketData(const std::string& symbol,
                                           const MarketData& data) {
  if (m_collector) {
    m_collector->updateMarketData(symbol, data);
  }
}

void VisualizationServer::recordPerformance(const std::string& strategyId,
                                            const PerformanceData& data) {
  if (m_collector) {
    m_collector->recordPerformance(strategyId, data);
  }
}

size_t VisualizationServer::getConnectedClients() const {
  if (m_webSocketHandler) {
    return m_webSocketHandler->getConnectedClients();
  }
  return 0;
}

std::string VisualizationServer::getStatus() const {
  json status = {
      {"running", m_running.load()},
      {"connected_clients", getConnectedClients()},
      {"registered_strategies",
       m_collector ? m_collector->getRegisteredStrategiesCount() : 0},
      {"websocket_port", m_config.webSocketPort},
      {"rest_api_port", m_config.restApiPort},
      {"data_collection_interval_ms", m_config.dataCollectionIntervalMs},
      {"timestamp", utils::TimeUtils::getCurrentNanos()}};

  return status.dump(2);
}

void VisualizationServer::addBacktestResults(
    const std::string& backtestId,
    const backtesting::TradingStatistics& results) {
  std::lock_guard<std::mutex> lock(m_backtestMutex);

  BacktestData data;
  data.results = results;
  data.progress = 100.0;
  data.timestamp = utils::TimeUtils::getCurrentNanos();
  data.status = "completed";

  m_backtestResults[backtestId] = data;

  spdlog::info("Added backtest results for: {}", backtestId);
}

void VisualizationServer::updateBacktestProgress(const std::string& backtestId,
                                                 double progress) {
  std::lock_guard<std::mutex> lock(m_backtestMutex);

  auto it = m_backtestResults.find(backtestId);
  if (it != m_backtestResults.end()) {
    it->second.progress = progress;
    it->second.timestamp = utils::TimeUtils::getCurrentNanos();

    if (progress >= 100.0) {
      it->second.status = "completed";
    } else {
      it->second.status = "running";
    }
  }
}

} // namespace visualization
} // namespace pinnacle
