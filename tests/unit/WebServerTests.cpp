#include "../../visualization/WebServer.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <thread>
#include <unistd.h>

namespace pinnacle::visualization {

class RestHandler : public ::testing::Test {
protected:
  std::shared_ptr<PerformanceCollector> collector =
      std::make_shared<PerformanceCollector>();
  RestAPIServer server{collector};

  http::response<http::string_body> get(const std::string& target) {
    http::request<http::string_body> request{http::verb::get, target, 11};
    return server.handleRequest(std::move(request));
  }
};

class PerformanceHistory : public ::testing::Test {
protected:
  PerformanceCollector collector;
};

TEST_F(PerformanceHistory, FiltersSnapshotsInclusivelyByTimeRange) {
  PerformanceData first;
  first.timestamp = 100;
  first.pnl = 1.0;
  PerformanceData second;
  second.timestamp = 200;
  second.pnl = 2.0;
  PerformanceData third;
  third.timestamp = 300;
  third.pnl = 3.0;

  collector.recordPerformance("strategy", first);
  collector.recordPerformance("strategy", second);
  collector.recordPerformance("strategy", third);

  auto history = collector.getPerformanceHistory("strategy", 200, 300);

  ASSERT_EQ(history.size(), 2);
  EXPECT_EQ(history[0].timestamp, 200);
  EXPECT_EQ(history[1].timestamp, 300);
}

TEST_F(PerformanceHistory, AppliesMaximumHistorySize) {
  collector.setMaxHistorySize(2);

  for (uint64_t timestamp = 1; timestamp <= 3; ++timestamp) {
    PerformanceData data;
    data.timestamp = timestamp;
    collector.recordPerformance("strategy", data);
  }

  auto history = collector.getPerformanceHistory("strategy", 0, 3);

  ASSERT_EQ(history.size(), 2);
  EXPECT_EQ(history[0].timestamp, 2);
  EXPECT_EQ(history[1].timestamp, 3);
}

TEST_F(PerformanceHistory, LimitKeepsNewestSnapshotsInChronologicalOrder) {
  for (uint64_t timestamp = 1; timestamp <= 3; ++timestamp) {
    PerformanceData data;
    data.timestamp = timestamp;
    collector.recordPerformance("strategy", data);
  }

  auto history = collector.getPerformanceHistory("strategy", 0, 3, 2);

  ASSERT_EQ(history.size(), 2);
  EXPECT_EQ(history[0].timestamp, 2);
  EXPECT_EQ(history[1].timestamp, 3);
}

TEST_F(PerformanceHistory, StartEqualToFirstTimestampIsInclusive) {
  PerformanceData data;
  data.timestamp = 100;
  collector.recordPerformance("strategy", data);

  auto history = collector.getPerformanceHistory("strategy", 100, 100);

  ASSERT_EQ(history.size(), 1);
  EXPECT_EQ(history[0].timestamp, 100);
}

TEST(ChartHistory, DerivesPointsFromPerformanceHistory) {
  PerformanceCollector collector;
  for (uint64_t timestamp = 100; timestamp <= 300; timestamp += 100) {
    PerformanceData data;
    data.timestamp = timestamp;
    data.pnl = static_cast<double>(timestamp) / 100.0;
    data.totalTrades = static_cast<int>(timestamp);
    collector.recordPerformance("strategy", data);
  }

  auto pnl = collector.getChartDataInRange("strategy", "pnl", 200, 300);
  ASSERT_EQ(pnl.size(), 2);
  EXPECT_EQ(pnl[0].timestamp, 200);
  EXPECT_DOUBLE_EQ(pnl[0].value, 2.0);
  EXPECT_EQ(pnl[1].timestamp, 300);
  EXPECT_DOUBLE_EQ(pnl[1].value, 3.0);

  auto trades =
      collector.getChartDataInRange("strategy", "total_trades", 0, 100);
  ASSERT_EQ(trades.size(), 1);
  EXPECT_DOUBLE_EQ(trades[0].value, 100.0);
}

TEST(ChartHistory, ReportsSupportedMetricsAndRejectsUnknown) {
  for (const auto* metric :
       {"pnl", "position", "sharpe_ratio", "max_drawdown", "win_rate",
        "total_trades", "ml_accuracy", "prediction_time"}) {
    EXPECT_TRUE(PerformanceCollector::isChartMetricSupported(metric)) << metric;
  }
  EXPECT_FALSE(PerformanceCollector::isChartMetricSupported("volume"));
  EXPECT_FALSE(PerformanceCollector::isChartMetricSupported(""));

  PerformanceCollector collector;
  PerformanceData data;
  data.timestamp = 100;
  collector.recordPerformance("strategy", data);
  EXPECT_TRUE(
      collector.getChartDataInRange("strategy", "volume", 0, 1000).empty());
}

TEST(QueryString, ParsesStandardQueryParameters) {
  auto params = parseQueryString("start=1234567890&end=9876543210&limit=100");

  EXPECT_EQ(params.at("start"), "1234567890");
  EXPECT_EQ(params.at("end"), "9876543210");
  EXPECT_EQ(params.at("limit"), "100");
}

TEST(QueryString, SupportsEncodedValuesAndOptionalQuestionMark) {
  auto params =
      parseQueryString("?name=Oore%20Fasawe&search=C%2B%2B&note=hello+world");

  EXPECT_EQ(params.at("name"), "Oore Fasawe");
  EXPECT_EQ(params.at("search"), "C++");
  EXPECT_EQ(params.at("note"), "hello world");
}

TEST(QueryString, ReturnsEmptyMapForEmptyQuery) {
  EXPECT_TRUE(parseQueryString("").empty());
}

TEST(QueryString, HandlesEmptyMissingAndRepeatedValues) {
  auto params = parseQueryString("limit=&debug&metric=pnl&metric=sharpe");

  EXPECT_EQ(params.at("limit"), "");
  EXPECT_EQ(params.at("debug"), "");
  EXPECT_EQ(params.at("metric"), "sharpe");
}

TEST(QueryString, PreservesEqualsCharactersInValues) {
  auto params = parseQueryString("token=abc=123");

  EXPECT_EQ(params.at("token"), "abc=123");
}

TEST(QueryString, SkipsMalformedParameters) {
  auto params =
      parseQueryString("valid=value&bad=%ZZ&truncated=%A&empty-key=value");

  EXPECT_EQ(params.at("valid"), "value");
  EXPECT_EQ(params.count("bad"), 0);
  EXPECT_EQ(params.count("truncated"), 0);
  EXPECT_EQ(params.count("empty-key"), 1);
}

TEST(ChartRouting, ExtractsStrategyAndMetricPath) {
  EXPECT_EQ(extractPath("/api/v1/strategies/strategy/charts/pnl?range=1h"),
            "/api/v1/strategies/strategy/charts/pnl");
}

TEST_F(RestHandler, ReturnsFilteredPerformanceHistoryAndPreservesLatestShape) {
  PerformanceData first;
  first.timestamp = 100;
  first.pnl = 1.0;
  PerformanceData second;
  second.timestamp = 200;
  second.pnl = 2.0;
  collector->recordPerformance("strategy", first);
  collector->recordPerformance("strategy", second);

  auto ranged =
      get("/api/v1/strategies/strategy/performance?start=100&end=200");
  auto latest = get("/api/v1/strategies/strategy/performance");

  ASSERT_EQ(ranged.result(), http::status::ok);
  EXPECT_TRUE(nlohmann::json::parse(ranged.body())["data"].is_array());
  EXPECT_TRUE(nlohmann::json::parse(latest.body())["data"].is_object());
}

TEST_F(RestHandler, RejectsInvalidAndReversedPerformanceRanges) {
  EXPECT_EQ(get("/api/v1/strategies/strategy/performance?start=abc").result(),
            http::status::bad_request);
  EXPECT_EQ(
      get("/api/v1/strategies/strategy/performance?start=200&end=100").result(),
      http::status::bad_request);
}

TEST_F(RestHandler, ReturnsEmptyArrayForPerformanceRangeWithNoMatches) {
  PerformanceData data;
  data.timestamp = 100;
  collector->recordPerformance("strategy", data);

  auto response =
      get("/api/v1/strategies/strategy/performance?start=200&end=300");
  auto body = nlohmann::json::parse(response.body());

  ASSERT_EQ(response.result(), http::status::ok);
  EXPECT_TRUE(body["data"].is_array());
  EXPECT_TRUE(body["data"].empty());
}

TEST_F(RestHandler, RejectsInvalidPerformanceLimitWithLimitMessage) {
  for (const auto* query : {"limit=abc", "limit=0", "limit=-1", "limit="}) {
    auto response =
        get(std::string("/api/v1/strategies/strategy/performance?") + query);
    auto body = nlohmann::json::parse(response.body());

    EXPECT_EQ(response.result(), http::status::bad_request) << query;
    EXPECT_EQ(body["error"], "Invalid performance limit") << query;
  }
}

TEST_F(RestHandler, LimitReturnsNewestSnapshotsInOrder) {
  for (uint64_t timestamp = 1; timestamp <= 3; ++timestamp) {
    PerformanceData data;
    data.timestamp = timestamp;
    collector->recordPerformance("strategy", data);
  }

  auto response = get("/api/v1/strategies/strategy/performance?limit=2");
  auto body = nlohmann::json::parse(response.body());

  ASSERT_EQ(response.result(), http::status::ok);
  ASSERT_EQ(body["data"].size(), 2);
  EXPECT_EQ(body["data"][0]["timestamp"], 2);
  EXPECT_EQ(body["data"][1]["timestamp"], 3);
}

TEST_F(RestHandler, ReturnsRecordedPerformanceThroughRangeQuery) {
  PerformanceData data;
  data.timestamp = 100;
  data.pnl = 4.5;
  collector->recordPerformance("strategy", data);

  auto response =
      get("/api/v1/strategies/strategy/performance?start=100&end=100");
  auto body = nlohmann::json::parse(response.body());

  ASSERT_EQ(response.result(), http::status::ok);
  ASSERT_EQ(body["data"].size(), 1);
  EXPECT_EQ(body["data"][0]["timestamp"], 100);
  EXPECT_DOUBLE_EQ(body["data"][0]["pnl"], 4.5);
}

TEST_F(PerformanceHistory, UnregisterClearsHistory) {
  PerformanceData data;
  data.timestamp = 100;
  collector.recordPerformance("strategy", data);
  collector.unregisterStrategy("strategy");

  EXPECT_TRUE(collector.getPerformanceHistory("strategy", 0, 200).empty());
  EXPECT_TRUE(collector.getChartDataInRange("strategy", "pnl", 0, 200).empty());
}

TEST_F(RestHandler, ReturnsChartPointsForRangeQuery) {
  PerformanceData data;
  data.timestamp = wallClockNanos();
  data.pnl = 4.5;
  data.position = -0.25;
  collector->recordPerformance("strategy", data);

  auto pnl = get("/api/v1/strategies/strategy/charts/pnl?range=30m");
  auto pnlBody = nlohmann::json::parse(pnl.body());
  ASSERT_EQ(pnl.result(), http::status::ok);
  ASSERT_EQ(pnlBody["data"].size(), 1);
  EXPECT_EQ(pnlBody["data"][0]["timestamp"], data.timestamp);
  EXPECT_DOUBLE_EQ(pnlBody["data"][0]["value"], 4.5);
  EXPECT_FALSE(pnlBody["data"][0].contains("label"));

  auto position = get("/api/v1/strategies/strategy/charts/position?range=30m");
  auto positionBody = nlohmann::json::parse(position.body());
  ASSERT_EQ(position.result(), http::status::ok);
  ASSERT_EQ(positionBody["data"].size(), 1);
  EXPECT_DOUBLE_EQ(positionBody["data"][0]["value"], -0.25);
}

TEST_F(RestHandler, DefaultsChartWindowToOneHour) {
  constexpr uint64_t nanosPerSecond = 1000000000ULL;
  const auto now = wallClockNanos();

  PerformanceData stale;
  stale.timestamp = now - 2 * 3600 * nanosPerSecond;
  PerformanceData recent;
  recent.timestamp = now - 60 * nanosPerSecond;
  collector->recordPerformance("strategy", stale);
  collector->recordPerformance("strategy", recent);

  auto response = get("/api/v1/strategies/strategy/charts/pnl");
  auto body = nlohmann::json::parse(response.body());

  ASSERT_EQ(response.result(), http::status::ok);
  ASSERT_EQ(body["data"].size(), 1);
  EXPECT_EQ(body["data"][0]["timestamp"], recent.timestamp);
}

TEST_F(RestHandler, RejectsMalformedChartRanges) {
  for (const auto* query :
       {"range=1x", "range=m", "range=1.5h", "range=", "range=-1h"}) {
    auto response =
        get(std::string("/api/v1/strategies/strategy/charts/pnl?") + query);
    auto body = nlohmann::json::parse(response.body());

    EXPECT_EQ(response.result(), http::status::bad_request) << query;
    EXPECT_EQ(body["error"], "Invalid chart range") << query;
  }
}

TEST_F(RestHandler, RejectsInvalidAndReversedChartBounds) {
  EXPECT_EQ(get("/api/v1/strategies/strategy/charts/pnl?start=abc").result(),
            http::status::bad_request);
  EXPECT_EQ(
      get("/api/v1/strategies/strategy/charts/pnl?start=200&end=100").result(),
      http::status::bad_request);
}

TEST_F(RestHandler, ExplicitChartBoundsTakePrecedenceOverRange) {
  PerformanceData old;
  old.timestamp = 100;
  old.pnl = 1.0;
  PerformanceData recent;
  recent.timestamp = wallClockNanos();
  recent.pnl = 2.0;
  collector->recordPerformance("strategy", old);
  collector->recordPerformance("strategy", recent);

  auto response =
      get("/api/v1/strategies/strategy/charts/pnl?range=1h&start=100&end=100");
  auto body = nlohmann::json::parse(response.body());

  ASSERT_EQ(response.result(), http::status::ok);
  ASSERT_EQ(body["data"].size(), 1);
  EXPECT_EQ(body["data"][0]["timestamp"], 100);
  EXPECT_DOUBLE_EQ(body["data"][0]["value"], 1.0);
}

TEST_F(RestHandler, RejectsUnsupportedChartMetric) {
  auto response = get("/api/v1/strategies/strategy/charts/volume?range=1h");
  auto body = nlohmann::json::parse(response.body());

  EXPECT_EQ(response.result(), http::status::bad_request);
  EXPECT_EQ(body["error"], "Unsupported chart metric: volume");
}

TEST_F(RestHandler, ReturnsEmptyArrayForChartRangeWithNoMatches) {
  PerformanceData data;
  data.timestamp = 100;
  collector->recordPerformance("strategy", data);

  auto response =
      get("/api/v1/strategies/strategy/charts/pnl?start=200&end=300");
  auto body = nlohmann::json::parse(response.body());

  ASSERT_EQ(response.result(), http::status::ok);
  EXPECT_TRUE(body["data"].is_array());
  EXPECT_TRUE(body["data"].empty());
}

// ---------------------------------------------------------------------------
// Access control and static file serving
// ---------------------------------------------------------------------------

class RestSecurity : public ::testing::Test {
protected:
  void SetUp() override {
    base = std::filesystem::temp_directory_path() /
           ("pinnacle-web-" + std::to_string(::getpid()) + "-" +
            ::testing::UnitTest::GetInstance()->current_test_info()->name());
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base / "static" / "sub");

    write(base / "static" / "index.html", "<html>dashboard</html>");
    write(base / "static" / "app.js", "console.log('app');");
    write(base / "static" / "sub" / "nested.css", "body{}");
    write(base / "secret.txt", "TOP-SECRET");
    // A sibling whose name starts with the root's name must not match
    std::filesystem::create_directories(base / "static-private");
    write(base / "static-private" / "keys.txt", "TOP-SECRET");

    server.setStaticRoot((base / "static").string());
  }

  void TearDown() override { std::filesystem::remove_all(base); }

  static void write(const std::filesystem::path& path,
                    const std::string& content) {
    std::ofstream out(path, std::ios::binary);
    out << content;
  }

  http::response<http::string_body>
  request(const std::string& target, http::verb verb = http::verb::get,
          const std::string& host = "", const std::string& authorization = "") {
    http::request<http::string_body> req{verb, target, 11};
    if (!host.empty()) {
      req.set(http::field::host, host);
    }
    if (!authorization.empty()) {
      req.set(http::field::authorization, authorization);
    }
    return server.handleRequest(std::move(req));
  }

  std::filesystem::path base;
  std::shared_ptr<PerformanceCollector> collector =
      std::make_shared<PerformanceCollector>();
  RestAPIServer server{collector};
};

TEST_F(RestSecurity, ServesFilesInsideStaticRoot) {
  auto index = request("/");
  EXPECT_EQ(index.result(), http::status::ok);
  EXPECT_EQ(index.body(), "<html>dashboard</html>");
  EXPECT_EQ(index[http::field::content_type], "text/html");

  auto script = request("/app.js");
  EXPECT_EQ(script.result(), http::status::ok);
  EXPECT_EQ(script[http::field::content_type], "application/javascript");

  auto nested = request("/sub/nested.css?v=1");
  EXPECT_EQ(nested.result(), http::status::ok);
  EXPECT_EQ(nested.body(), "body{}");

  EXPECT_EQ(request("/missing.html").result(), http::status::not_found);
  // Directories are not files
  EXPECT_EQ(request("/sub").result(), http::status::not_found);
}

TEST_F(RestSecurity, BlocksPathTraversalOutOfStaticRoot) {
  for (const char* target : {
           "/../secret.txt",
           "/sub/../../secret.txt",
           "/%2e%2e/secret.txt",
           "/%2E%2E%2Fsecret.txt",
           "/..%2fsecret.txt",
           "/%252e%252e/secret.txt",
           "/..\\secret.txt",
           "/%5c..%5csecret.txt",
           "/../static-private/keys.txt",
           "/sub/..",
           "/%00/../secret.txt",
           "/app.js%00.html",
           "/%zz",
           "/../../../../../../../../etc/passwd",
           "//etc/passwd",
       }) {
    auto res = request(target);
    EXPECT_EQ(res.result(), http::status::not_found) << target;
    EXPECT_EQ(res.body().find("TOP-SECRET"), std::string::npos) << target;
    EXPECT_EQ(res.body().find("root:"), std::string::npos) << target;
  }
}

TEST_F(RestSecurity, DoesNotFollowSymlinkOutOfStaticRoot) {
  std::error_code ec;
  std::filesystem::create_symlink(base / "secret.txt",
                                  base / "static" / "link.txt", ec);
  if (ec) {
    GTEST_SKIP() << "symlinks not available";
  }

  auto res = request("/link.txt");
  EXPECT_EQ(res.result(), http::status::not_found);
  EXPECT_EQ(res.body().find("TOP-SECRET"), std::string::npos);
}

TEST_F(RestSecurity, RejectsNonReadMethods) {
  for (auto verb : {http::verb::post, http::verb::put, http::verb::delete_,
                    http::verb::patch}) {
    auto res = request("/api/v1/strategies", verb);
    EXPECT_EQ(res.result(), http::status::method_not_allowed);
  }

  auto head = request("/api/health", http::verb::head);
  EXPECT_EQ(head.result(), http::status::ok);
  EXPECT_TRUE(head.body().empty());
}

TEST_F(RestSecurity, RejectsUnexpectedHostHeader) {
  // DNS rebinding: the browser believes it is talking to attacker.example
  EXPECT_EQ(
      request("/api/v1/strategies", http::verb::get, "attacker.example:8081")
          .result(),
      http::status::forbidden);
  EXPECT_EQ(
      request("/", http::verb::get, "127.0.0.1.attacker.example").result(),
      http::status::forbidden);

  for (const char* host : {"localhost:8081", "127.0.0.1:8081", "[::1]:8081",
                           "192.168.1.20:8081", "LOCALHOST"}) {
    EXPECT_EQ(request("/api/v1/strategies", http::verb::get, host).result(),
              http::status::ok)
        << host;
  }

  AccessPolicy policy;
  policy.allowedOrigins = {"https://dash.example.com"};
  server.setAccessPolicy(policy);
  EXPECT_EQ(request("/api/v1/strategies", http::verb::get, "dash.example.com")
                .result(),
            http::status::ok);
}

TEST_F(RestSecurity, RequiresTokenForApiWhenConfigured) {
  AccessPolicy policy;
  policy.authToken = "s3cret-token";
  server.setAccessPolicy(policy);

  EXPECT_EQ(request("/api/v1/strategies").result(), http::status::unauthorized);
  EXPECT_EQ(request("/api/risk/state").result(), http::status::unauthorized);
  EXPECT_EQ(request("/api/v1/strategies", http::verb::get, "", "Bearer wrong")
                .result(),
            http::status::unauthorized);
  EXPECT_EQ(
      request("/api/v1/strategies", http::verb::get, "", "Bearer s3cret-toke")
          .result(),
      http::status::unauthorized);

  // The REST API does not take the token from the URL
  EXPECT_EQ(request("/api/v1/strategies?token=s3cret-token").result(),
            http::status::unauthorized);
  EXPECT_EQ(
      request("/api/v1/strategies", http::verb::get, "", "Bearer s3cret-token")
          .result(),
      http::status::ok);

  // Liveness probe and the static shell carry no trading data
  EXPECT_EQ(request("/api/health").result(), http::status::ok);
  EXPECT_EQ(request("/").result(), http::status::ok);
}

TEST_F(RestSecurity, RejectsMalformedStrategyIds) {
  EXPECT_EQ(request("/api/v1/strategies/a%20b/performance").result(),
            http::status::bad_request);
  EXPECT_EQ(request("/api/v1/strategies/<script>/charts/pnl").result(),
            http::status::bad_request);
}

TEST_F(RestSecurity, SetsSecurityHeaders) {
  auto res = request("/api/health");
  EXPECT_EQ(res["X-Content-Type-Options"], "nosniff");
  EXPECT_EQ(res["X-Frame-Options"], "DENY");
  // No cross-origin access is granted
  EXPECT_EQ(res.count(http::field::access_control_allow_origin), 0u);
}

// The dashboard is found from the executable, not from the working directory
TEST_F(RestSecurity, FindsStaticRootFromExecutableDirectory) {
  const auto staticDir = base / "repo" / "visualization" / "static";
  std::filesystem::create_directories(staticDir);
  std::filesystem::create_directories(base / "repo" / "build");

  // Without a dashboard there, the working directory is used as before
  EXPECT_EQ(findStaticRoot(base / "repo" / "build"), "visualization/static");
  EXPECT_EQ(findStaticRoot({}), "visualization/static");

  write(staticDir / "index.html", "<html>repo</html>");
  EXPECT_EQ(findStaticRoot(base / "repo" / "build"), staticDir.string());
  EXPECT_EQ(findStaticRoot(base / "repo"), staticDir.string());

  server.setStaticRoot(findStaticRoot(base / "repo" / "build"));
  EXPECT_EQ(request("/").body(), "<html>repo</html>");
}

TEST(AccessPolicyTest, DefaultsToLoopback) {
  AccessPolicy policy;
  EXPECT_EQ(policy.bindAddress, "127.0.0.1");
  VisualizationServer::Config config;
  EXPECT_EQ(config.bindAddress, "127.0.0.1");
}

TEST(AccessPolicyTest, ExtractsHostNames) {
  EXPECT_EQ(extractHostName("localhost:8080"), "localhost");
  EXPECT_EQ(extractHostName("http://LocalHost:8081"), "localhost");
  EXPECT_EQ(extractHostName("https://dash.example.com/path"),
            "dash.example.com");
  EXPECT_EQ(extractHostName("[::1]:8080"), "[::1]");
  EXPECT_EQ(extractHostName("http://[::1]:8081"), "[::1]");
  EXPECT_EQ(extractHostName("null"), "null");
}

TEST(AccessPolicyTest, OriginCheckBlocksCrossSiteWebSockets) {
  AccessPolicy policy;

  // Non-browser clients send no Origin
  EXPECT_TRUE(isOriginAllowed("", "localhost:8080", policy));

  // The dashboard, served from the REST port on the same host
  EXPECT_TRUE(
      isOriginAllowed("http://localhost:8081", "localhost:8080", policy));
  EXPECT_TRUE(
      isOriginAllowed("http://127.0.0.1:8081", "localhost:8080", policy));
  EXPECT_TRUE(
      isOriginAllowed("http://192.168.1.20:8081", "192.168.1.20:8080", policy));

  // Other pages served from this machine (a dev server, another tool), and
  // the right host over the wrong scheme
  EXPECT_FALSE(
      isOriginAllowed("http://localhost:3000", "localhost:8080", policy));
  EXPECT_FALSE(isOriginAllowed("http://localhost", "localhost:8080", policy));
  EXPECT_FALSE(
      isOriginAllowed("http://127.0.0.1:8080", "localhost:8080", policy));
  EXPECT_FALSE(
      isOriginAllowed("https://localhost:8081", "localhost:8080", policy));
  EXPECT_FALSE(
      isOriginAllowed("http://localhost:8081x", "localhost:8080", policy));
  EXPECT_TRUE(isOriginAllowed("http://[::1]:8081", "[::1]:8080", policy));

  // The dashboard port follows the configured REST port
  AccessPolicy moved;
  moved.dashboardPort = 9001;
  EXPECT_TRUE(
      isOriginAllowed("http://localhost:9001", "localhost:9000", moved));
  EXPECT_FALSE(
      isOriginAllowed("http://localhost:8081", "localhost:9000", moved));

  // Any other website the user happens to have open
  EXPECT_FALSE(
      isOriginAllowed("https://attacker.example", "localhost:8080", policy));
  EXPECT_FALSE(isOriginAllowed("http://localhost.attacker.example",
                               "localhost:8080", policy));
  EXPECT_FALSE(isOriginAllowed("http://127.0.0.1.attacker.example:8081",
                               "127.0.0.1:8080", policy));
  // A page on another machine of the LAN
  EXPECT_FALSE(
      isOriginAllowed("http://192.168.1.99:3000", "192.168.1.20:8080", policy));
  // DNS rebinding: origin and Host agree, but on a name we do not know
  EXPECT_FALSE(isOriginAllowed("http://attacker.example:8081",
                               "attacker.example:8080", policy));
  // file:// pages and sandboxed frames, unless opted in
  EXPECT_FALSE(isOriginAllowed("null", "localhost:8080", policy));

  policy.allowedOrigins = {"null", "https://dash.example.com"};
  EXPECT_TRUE(isOriginAllowed("null", "localhost:8080", policy));
  EXPECT_TRUE(
      isOriginAllowed("https://DASH.example.com", "dash.example.com", policy));
  EXPECT_FALSE(
      isOriginAllowed("https://other.example.com", "dash.example.com", policy));
}

TEST(AccessPolicyTest, TokenComparison) {
  AccessPolicy open;
  EXPECT_TRUE(isTokenValid("", open));
  EXPECT_TRUE(isTokenValid("anything", open));

  AccessPolicy locked;
  locked.authToken = "abc123";
  EXPECT_TRUE(isTokenValid("abc123", locked));
  EXPECT_FALSE(isTokenValid("", locked));
  EXPECT_FALSE(isTokenValid("abc124", locked));
  EXPECT_FALSE(isTokenValid("abc1234", locked));

  EXPECT_EQ(extractAccessToken("Bearer abc123", "/"), "abc123");
  EXPECT_EQ(extractAccessToken("bearer abc123", "/"), "abc123");
  EXPECT_EQ(extractAccessToken("", "/?token=abc123&x=1"), "abc123");
  EXPECT_EQ(extractAccessToken("", "/"), "");
  EXPECT_EQ(extractAccessToken("Basic abc123", "/"), "");

  EXPECT_EQ(extractBearerToken("Bearer abc123"), "abc123");
  EXPECT_EQ(extractBearerToken("Basic abc123"), "");
  EXPECT_EQ(extractBearerToken(""), "");
}

TEST(AccessPolicyTest, FailedTokenAttemptsLockTheClientOut) {
  AccessPolicy locked;
  locked.authToken = "abc123";
  const std::string client = "198.51.100.77";
  TokenAttemptThrottle throttle;

  // A correct token is fine, and does not count as a failure
  EXPECT_EQ(checkAccessToken("abc123", locked, client, throttle),
            TokenCheck::OK);

  // Neither does a request with no token at all: that is not a guess
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(checkAccessToken("", locked, client, throttle),
              TokenCheck::INVALID);
  }

  for (int i = 0; i < 5; ++i) {
    EXPECT_EQ(
        checkAccessToken("guess" + std::to_string(i), locked, client, throttle),
        TokenCheck::INVALID);
  }

  // Further guesses are refused without being evaluated, even the right one
  EXPECT_EQ(checkAccessToken("another", locked, client, throttle),
            TokenCheck::LOCKED_OUT);
  EXPECT_EQ(checkAccessToken("abc123", locked, client, throttle),
            TokenCheck::LOCKED_OUT);

  // Other clients are unaffected
  EXPECT_EQ(checkAccessToken("abc123", locked, "198.51.100.78", throttle),
            TokenCheck::OK);

  // No token configured: nothing to guess, nothing to throttle
  AccessPolicy open;
  EXPECT_EQ(checkAccessToken("", open, client, throttle), TokenCheck::OK);
}

TEST(AccessPolicyTest, AccessReturnsWhenTheLockoutEnds) {
  AccessPolicy locked;
  locked.authToken = "abc123";
  const std::string client = "198.51.100.79";

  // Long failure window, short lockout: the old failures are still inside
  // the window when the lockout ends, and must not start a second lockout
  TokenAttemptThrottle throttle(3, std::chrono::minutes(15),
                                std::chrono::milliseconds(200));

  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(checkAccessToken("bad", locked, client, throttle),
              TokenCheck::INVALID);
  }
  EXPECT_EQ(checkAccessToken("abc123", locked, client, throttle),
            TokenCheck::LOCKED_OUT);

  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  EXPECT_EQ(checkAccessToken("abc123", locked, client, throttle),
            TokenCheck::OK);

  // And a full budget again, not an immediate re-lock on the next mistake
  EXPECT_EQ(checkAccessToken("bad", locked, client, throttle),
            TokenCheck::INVALID);
  EXPECT_EQ(checkAccessToken("abc123", locked, client, throttle),
            TokenCheck::OK);
}

TEST_F(RestSecurity, LocksOutClientAfterRepeatedBadTokens) {
  AccessPolicy policy;
  policy.authToken = "s3cret-token";
  server.setAccessPolicy(policy);
  const std::string client = "198.51.100.90-rest-lockout-test";
  TokenAttemptThrottle::instance().reset(client);

  auto attempt = [&](const std::string& target, const std::string& token) {
    http::request<http::string_body> req{http::verb::get, target, 11};
    if (!token.empty()) {
      req.set(http::field::authorization, "Bearer " + token);
    }
    return server.handleRequest(std::move(req), client).result();
  };

  for (int i = 0; i < 5; ++i) {
    EXPECT_EQ(attempt("/api/v1/strategies", "bad"), http::status::unauthorized);
  }
  EXPECT_EQ(attempt("/api/v1/strategies", "s3cret-token"),
            http::status::too_many_requests);

  // Probes and static files never needed the token and stay reachable
  EXPECT_EQ(attempt("/api/health", ""), http::status::ok);
  EXPECT_EQ(attempt("/", ""), http::status::ok);

  TokenAttemptThrottle::instance().reset(client);
}

TEST_F(RestSecurity, CrossSiteRequestsCannotTriggerLockout) {
  AccessPolicy policy;
  policy.authToken = "s3cret-token";
  server.setAccessPolicy(policy);
  const std::string client = "198.51.100.91-cross-site-test";
  TokenAttemptThrottle::instance().reset(client);

  auto send = [&](const std::string& target, const std::string& token,
                  const std::string& origin, const std::string& fetchSite) {
    http::request<http::string_body> req{http::verb::get, target, 11};
    req.set(http::field::host, "localhost:8081");
    if (!token.empty()) {
      req.set(http::field::authorization, "Bearer " + token);
    }
    if (!origin.empty()) {
      req.set(http::field::origin, origin);
    }
    if (!fetchSite.empty()) {
      req.set("Sec-Fetch-Site", fetchSite);
    }
    return server.handleRequest(std::move(req), client).result();
  };

  // A page on another site hammering the API with bad tokens through the
  // user's browser: refused outright, never counted as token attempts
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(send("/api/v1/strategies", "bad", "", "cross-site"),
              http::status::forbidden);
    EXPECT_EQ(send("/api/v1/strategies", "bad", "https://attacker.example", ""),
              http::status::forbidden);
    // Another local port is a different origin too
    EXPECT_EQ(send("/api/v1/strategies", "bad", "", "same-site"),
              http::status::forbidden);

    // What an <img> or link on a plain-HTTP page produces when the dashboard
    // is on a LAN address: no Origin, no Sec-Fetch-Site, and the only place
    // such a page can put a token is the URL. Refused, but not a counted
    // attempt.
    EXPECT_EQ(send("/api/v1/strategies?token=bad", "", "", ""),
              http::status::unauthorized);
  }

  // The user is not locked out: dashboard, direct requests and scripts with
  // the right token still work
  EXPECT_EQ(send("/api/v1/strategies", "s3cret-token", "http://localhost:8081",
                 "same-origin"),
            http::status::ok);
  EXPECT_EQ(send("/api/v1/strategies", "s3cret-token", "", "none"),
            http::status::ok);
  EXPECT_EQ(send("/api/v1/strategies", "s3cret-token", "", ""),
            http::status::ok);

  // Even a correct token is not honoured cross-site
  EXPECT_EQ(send("/api/v1/strategies", "s3cret-token", "", "cross-site"),
            http::status::forbidden);

  // Probes and the static shell are unaffected (links to the dashboard work)
  EXPECT_EQ(send("/api/health", "", "", "cross-site"), http::status::ok);
  EXPECT_EQ(send("/", "", "", "cross-site"), http::status::ok);

  TokenAttemptThrottle::instance().reset(client);
}

TEST(AccessPolicyTest, UrlDecoding) {
  std::string out;
  EXPECT_TRUE(urlDecodePath("/a%20b/%2e%2E", out));
  EXPECT_EQ(out, "/a b/..");
  EXPECT_FALSE(urlDecodePath("/bad%2", out));
  EXPECT_FALSE(urlDecodePath("/bad%zz", out));
}

} // namespace pinnacle::visualization
