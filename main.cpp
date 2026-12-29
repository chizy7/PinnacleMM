#include "core/instrument/InstrumentManager.h"
#include "core/orderbook/LockFreeOrderBook.h"
#include "core/orderbook/OrderBook.h"
#include "core/persistence/PersistenceManager.h"
#include "core/risk/AlertManager.h"
#include "core/risk/CircuitBreaker.h"
#include "core/risk/DisasterRecovery.h"
#include "core/risk/RiskConfig.h"
#include "core/risk/RiskConfigFile.h"
#include "core/risk/RiskManager.h"
#include "core/risk/VaREngine.h"
#include "core/utils/AuditLogger.h"
#include "core/utils/InputValidator.h"
#include "core/utils/JsonLogger.h"
#include "core/utils/SecureInput.h"
#include "core/utils/TimeUtils.h"
#include "exchange/connector/ExchangeConnectorFactory.h"
#include "exchange/connector/SecureConfig.h"
#include "exchange/simulator/ExchangeSimulator.h"
#include "strategies/arbitrage/ArbitrageDetector.h"
#include "strategies/arbitrage/ArbitrageExecutor.h"
#include "strategies/backtesting/BacktestEngine.h"
#include "strategies/basic/BasicMarketMaker.h"
#include "strategies/basic/MLEnhancedMarketMaker.h"
#include "strategies/config/StrategyConfig.h"
#ifdef BUILD_VISUALIZATION
#include "visualization/WebServer.h"
#endif

#include <atomic>
#ifdef BUILD_VISUALIZATION
#include <boost/dll/runtime_symbol_info.hpp>
#endif
#include <boost/filesystem.hpp>
#include <boost/program_options.hpp>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <sstream>
#include <string>
#include <thread>

namespace po = boost::program_options;
using pinnacle::utils::AuditLogger;

// Global flag for signal handling
std::atomic<bool> g_running{true};

// Signal handler function
void signalHandler(int signal) {
  spdlog::warn("Received signal {}, shutting down...", signal);
  g_running.store(false);
}

// Credential setup function
int setupCredentials() {
  std::cout << "=== PinnacleMM API Credential Setup ===" << std::endl;
  std::cout << std::endl;

  // Get master password securely
  std::string masterPassword = pinnacle::utils::SecureInput::readPassword(
      "Enter master password (used to encrypt all API credentials): ");

  if (masterPassword.empty()) {
    std::cerr << "Error: Master password cannot be empty" << std::endl;
    return 1;
  }

  // The master password is the only thing protecting the stored API keys
  // against offline guessing if the file is copied, so require a strong one.
  auto passwordCheck =
      pinnacle::utils::InputValidator::validatePassword(masterPassword);
  if (!passwordCheck.valid) {
    std::cerr << "Error: " << passwordCheck.errorMessage << std::endl;
    pinnacle::utils::SecureInput::clearSensitiveString(masterPassword);
    return 1;
  }

  // Initialize secure config
  pinnacle::utils::SecureConfig secureConfig;
  pinnacle::utils::ApiCredentials apiCredentials(secureConfig);

  // Setup exchange credentials
  std::vector<std::string> exchanges = {"coinbase", "kraken", "gemini",
                                        "binance", "bitstamp"};

  for (const auto& exchange : exchanges) {
    std::cout << std::endl;
    std::cout << "--- " << exchange << " Configuration ---" << std::endl;

    std::string choice;
    std::cout << "Configure " << exchange << " credentials? (y/n): ";
    std::getline(std::cin, choice);

    if (choice == "y" || choice == "Y" || choice == "yes" || choice == "Yes") {
      std::string apiKey, apiSecret, passphrase;

      std::cout << "Enter API Key: ";
      std::getline(std::cin, apiKey);

      apiSecret =
          pinnacle::utils::SecureInput::readPassword("Enter API Secret: ");

      if (exchange == "coinbase" || exchange == "gemini") {
        passphrase = pinnacle::utils::SecureInput::readPassword(
            "Enter Passphrase (required for " + exchange + "): ");
      } else {
        passphrase = pinnacle::utils::SecureInput::readPassword(
            "Enter Passphrase (optional, press Enter to skip): ");
      }

      // Validate before storing: a key with stray whitespace or control
      // characters would be saved and then fail at connect time
      auto keyCheck = pinnacle::utils::InputValidator::validateApiKey(apiKey);
      if (!keyCheck.valid) {
        std::cerr << "✗ " << exchange
                  << " credentials not saved: " << keyCheck.errorMessage
                  << std::endl;
      } else if (apiSecret.empty()) {
        std::cerr << "✗ " << exchange
                  << " credentials not saved: API secret cannot be empty"
                  << std::endl;
      } else {
        // Set credentials
        std::optional<std::string> passphraseOpt =
            passphrase.empty() ? std::nullopt : std::make_optional(passphrase);
        if (apiCredentials.setCredentials(exchange, apiKey, apiSecret,
                                          passphraseOpt)) {
          std::cout << "✓ " << exchange
                    << " credentials configured successfully" << std::endl;
        } else {
          std::cerr << "✗ Failed to configure " << exchange << " credentials"
                    << std::endl;
        }
        if (passphraseOpt) {
          pinnacle::utils::SecureInput::clearSensitiveString(*passphraseOpt);
        }
      }

      // Don't leave copies of the secrets in freed memory
      pinnacle::utils::SecureInput::clearSensitiveString(apiSecret);
      pinnacle::utils::SecureInput::clearSensitiveString(passphrase);
    } else {
      std::cout << "Skipping " << exchange << " configuration" << std::endl;
    }
  }

  // Save configuration
  std::cout << std::endl;
  std::cout << "Saving encrypted configuration..." << std::endl;

  // Ensure config directory exists (always use project root config)
  boost::filesystem::path projectRoot = boost::filesystem::current_path();
  // If we're in build directory, go up one level to project root
  if (projectRoot.filename() == "build") {
    projectRoot = projectRoot.parent_path();
  }
  std::string configPath = (projectRoot / "config").string();

  if (!boost::filesystem::exists(configPath)) {
    try {
      boost::filesystem::create_directories(configPath);
    } catch (const std::exception& e) {
      std::cerr << "Failed to create config directory: " << e.what()
                << std::endl;
      return 1;
    }
  }

  std::string secureConfigPath = configPath + "/secure_config.json";
  bool saved = secureConfig.saveToFile(secureConfigPath, masterPassword);
  pinnacle::utils::SecureInput::clearSensitiveString(masterPassword);
  if (saved) {
    std::cout << "✓ Configuration saved to " << secureConfigPath << std::endl;
    std::cout << std::endl;
    std::cout << "Setup complete! You can now run PinnacleMM in live mode:"
              << std::endl;
    std::cout
        << "  ./pinnaclemm --mode live --exchange coinbase --symbol BTC-USD"
        << std::endl;
  } else {
    std::cerr << "✗ Failed to save configuration" << std::endl;
    return 1;
  }

  return 0;
}

int main(int argc, char* argv[]) {
  try {
    // Set up signal handlers
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

    // Define and parse command line options
    po::options_description desc("PinnacleMM Options");
    desc.add_options()("help", "Show help message")(
        "symbol", po::value<std::string>()->default_value("BTC-USD"),
        "Trading symbol")("mode",
                          po::value<std::string>()->default_value("simulation"),
                          "Trading mode (simulation/live/backtest)")(
        "config",
        po::value<std::string>()->default_value("config/default_config.json"),
        "Configuration file")(
        "logfile", po::value<std::string>()->default_value("pinnaclemm.log"),
        "Log file")("verbose", po::bool_switch()->default_value(false),
                    "Verbose output")("lock-free",
                                      po::bool_switch()->default_value(true),
                                      "Use lock-free data structures")(
        "exchange", po::value<std::string>()->default_value("coinbase"),
        "Exchange name (coinbase/kraken/gemini/binance/bitstamp)")(
        "setup-credentials", "Setup API credentials for exchanges")(
        "enable-ml", po::bool_switch()->default_value(false),
        "Enable ML-enhanced market making")(
        "ml-config",
        po::value<std::string>()->default_value("config/ml_config.json"),
        "ML configuration file")
#ifdef BUILD_VISUALIZATION
        ("enable-visualization", po::bool_switch()->default_value(false),
         "Enable performance visualization dashboard")(
            "viz-ws-port", po::value<int>()->default_value(8080),
            "WebSocket port for real-time updates")(
            "viz-api-port", po::value<int>()->default_value(8081),
            "REST API port for data access")(
            "viz-bind", po::value<std::string>()->default_value("127.0.0.1"),
            "Address the visualization servers listen on. The default only "
            "accepts connections from this machine; use 0.0.0.0 to expose "
            "them and set PINNACLE_VIZ_TOKEN to require a token")(
            "viz-allowed-origins", po::value<std::string>()->default_value(""),
            "Comma-separated extra browser origins allowed to open the "
            "WebSocket (e.g. https://dash.example.com, or null for a "
            "dashboard opened from file://)")(
            "static-dir", po::value<std::string>(),
            "Directory with the dashboard files (default: "
            "visualization/static next to the executable or one level up, "
            "then in the working directory)")
#endif
            ("json-log", po::bool_switch()->default_value(false),
             "Enable JSON structured logging to file")(
                "json-log-file",
                po::value<std::string>()->default_value(
                    "pinnaclemm_data.jsonl"),
                "JSON log file path")(
                "backtest-output",
                po::value<std::string>()->default_value("backtest_results"),
                "Backtest output directory (data CSVs go in <dir>/data/)")(
                "initial-balance", po::value<double>()->default_value(100000.0),
                "Starting balance for backtest")(
                "trading-fee", po::value<double>()->default_value(0.001),
                "Trading fee as decimal (e.g. 0.001 = 0.1%)")(
                "disable-slippage", po::bool_switch()->default_value(false),
                "Disable slippage simulation in backtest")(
                "slippage-bps", po::value<double>()->default_value(2.0),
                "Slippage in basis points for backtest")(
                "backtest-duration", po::value<uint64_t>()->default_value(3600),
                "Backtest duration in seconds (default: 3600 = 1 hour)")(
                "symbols", po::value<std::string>(),
                "Comma-separated list of symbols (e.g. BTC-USD,ETH-USD)")(
                "enable-arbitrage", po::bool_switch()->default_value(false),
                "Enable cross-exchange arbitrage detection")(
                "arb-min-spread", po::value<double>()->default_value(5.0),
                "Minimum spread in bps for arbitrage")(
                "arb-dry-run", po::bool_switch()->default_value(true),
                "Arbitrage dry-run mode (log only, no execution)");

    po::variables_map vm;
    po::store(po::parse_command_line(argc, argv, desc), vm);
    po::notify(vm);

    // Show help message
    if (vm.count("help")) {
      std::cout << desc << std::endl;
      return 0;
    }

    // Handle credential setup
    if (vm.count("setup-credentials")) {
      return setupCredentials();
    }

    // Get command line parameters
    std::string symbol = vm["symbol"].as<std::string>();
    std::string mode = vm["mode"].as<std::string>();
    std::string exchangeName = vm["exchange"].as<std::string>();
    std::string configFile = vm["config"].as<std::string>();
    std::string logFile = vm["logfile"].as<std::string>();
    bool verbose = vm["verbose"].as<bool>();
    bool useLockFree = vm["lock-free"].as<bool>();

    // Parse multi-symbol flag
    std::vector<std::string> symbols;
    if (vm.count("symbols")) {
      std::string symbolsStr = vm["symbols"].as<std::string>();
      std::istringstream iss(symbolsStr);
      std::string tok;
      while (std::getline(iss, tok, ',')) {
        if (!tok.empty()) {
          symbols.push_back(tok);
        }
      }
    }
    if (symbols.empty()) {
      symbols.push_back(symbol); // fallback to --symbol
    }
    bool multiInstrument = symbols.size() > 1;

    // Validate command line input before it is used to build file names,
    // subscription messages or listening sockets
    {
      using pinnacle::utils::InputValidator;
      std::vector<std::pair<std::string, pinnacle::utils::ValidationResult>>
          checks;

      checks.emplace_back("--symbol", InputValidator::validateSymbol(symbol));
      for (const auto& s : symbols) {
        checks.emplace_back("--symbols (" + InputValidator::sanitizeString(s) +
                                ")",
                            InputValidator::validateSymbol(s));
      }
      checks.emplace_back("--exchange",
                          InputValidator::validateExchangeName(exchangeName));

      // Paths come from the operator, so they may point anywhere (including
      // ../config/... when launched from build/), but must be well formed
      checks.emplace_back("--config",
                          InputValidator::validateFilePath(configFile, true));
      checks.emplace_back("--logfile",
                          InputValidator::validateFilePath(logFile, true));
      checks.emplace_back("--ml-config",
                          InputValidator::validateFilePath(
                              vm["ml-config"].as<std::string>(), true));
      checks.emplace_back("--json-log-file",
                          InputValidator::validateFilePath(
                              vm["json-log-file"].as<std::string>(), true));
      checks.emplace_back("--backtest-output",
                          InputValidator::validateFilePath(
                              vm["backtest-output"].as<std::string>(), true));
#ifdef BUILD_VISUALIZATION
      checks.emplace_back("--viz-ws-port", InputValidator::validatePort(
                                               vm["viz-ws-port"].as<int>()));
      checks.emplace_back("--viz-api-port", InputValidator::validatePort(
                                                vm["viz-api-port"].as<int>()));
      if (vm.count("static-dir")) {
        checks.emplace_back("--static-dir",
                            InputValidator::validateFilePath(
                                vm["static-dir"].as<std::string>(), true));
      }
#endif

      for (const auto& check : checks) {
        if (!check.second.valid) {
          std::cerr << "Invalid value for " << check.first << ": "
                    << check.second.errorMessage << std::endl;
          return 1;
        }
      }
    }

    // Initialize logger
    auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    auto file_sink =
        std::make_shared<spdlog::sinks::basic_file_sink_mt>(logFile, true);
    auto logger = std::make_shared<spdlog::logger>(
        "pinnaclemm", spdlog::sinks_init_list{console_sink, file_sink});
    if (verbose) {
      logger->set_level(spdlog::level::debug);
    } else {
      logger->set_level(spdlog::level::info);
    }
    spdlog::set_default_logger(logger);

    // Load risk configuration before anything else starts: running with other
    // limits than the operator configured is worse than not running
    if (vm["config"].defaulted()) {
      configFile = pinnacle::risk::resolveFromProjectRoot(configFile);
    }
    pinnacle::risk::RiskConfig riskConfig;
    pinnacle::exchange::SimulatorConfig simulatorConfig;
    try {
      riskConfig = pinnacle::risk::loadRiskConfigFile(configFile);
      simulatorConfig = pinnacle::exchange::loadSimulatorConfigFile(configFile);
    } catch (const std::exception& e) {
      spdlog::error("{}. Pass a valid file with --config.", e.what());
      return 1;
    }
    spdlog::info("Risk configuration loaded from {}", configFile);
    spdlog::info("Effective risk settings: {}",
                 riskConfig.toJson()["risk_management"].dump());

    if (multiInstrument) {
      std::string symbolList;
      for (size_t i = 0; i < symbols.size(); ++i) {
        if (i > 0)
          symbolList += ", ";
        symbolList += symbols[i];
      }
      spdlog::info("Starting PinnacleMM with {} instruments [{}] in {} mode",
                   symbols.size(), symbolList, mode);
    } else {
      spdlog::info("Starting PinnacleMM for {} in {} mode", symbol, mode);
    }
    spdlog::info("Using lock-free data structures: {}",
                 useLockFree ? "enabled" : "disabled");

    // Initialize audit logger
    auto& auditLogger = pinnacle::utils::AuditLogger::getInstance();
    auditLogger.initialize("logs/audit.log");
    std::string sessionId =
        "session_" +
        std::to_string(pinnacle::utils::TimeUtils::getCurrentMillis());
    auditLogger.setCurrentSession("system", sessionId);
    AUDIT_SYSTEM_EVENT("PinnacleMM system starting", true);
    spdlog::info("Audit logger initialized with session: {}", sessionId);

    // Initialize persistence
    auto& persistenceManager =
        pinnacle::persistence::PersistenceManager::getInstance();
    std::string dataDirectory = "data"; // Default data directory from config
    if (!persistenceManager.initialize(dataDirectory)) {
      spdlog::error("Failed to initialize persistence");
      return 1;
    }
    spdlog::info("Persistence initialized with data directory: {}",
                 dataDirectory);

    // Attempt to recover state from persistence
    auto recoveryStatus = persistenceManager.recoverState();
    switch (recoveryStatus) {
    case pinnacle::persistence::RecoveryStatus::Success:
      spdlog::info("Successfully recovered persistence state");
      break;
    case pinnacle::persistence::RecoveryStatus::CleanStart:
      spdlog::info("No previous state to recover (clean start)");
      break;
    case pinnacle::persistence::RecoveryStatus::Failed:
      spdlog::error(
          "Recovery failed - encountered errors while recovering persistence "
          "state. System may be in an inconsistent state.");
      spdlog::error("Please check logs for details or remove data directory to "
                    "start fresh.");
      return 1;
    }

    // Initialize Risk Manager
    auto& riskManager = pinnacle::risk::RiskManager::getInstance();
    riskManager.initialize(riskConfig.limits);
    spdlog::info("Risk Manager initialized");

    // Initialize Circuit Breaker
    auto& circuitBreaker = pinnacle::risk::CircuitBreaker::getInstance();
    circuitBreaker.initialize(riskConfig.circuitBreaker);
    spdlog::info("Circuit Breaker initialized");

    // Initialize Alert Manager
    auto& alertManager = pinnacle::risk::AlertManager::getInstance();
    alertManager.initialize(riskConfig.alerts);
    spdlog::info("Alert Manager initialized");

    // Initialize Disaster Recovery
    auto& disasterRecovery = pinnacle::risk::DisasterRecovery::getInstance();
    disasterRecovery.initialize("data/backups");
    spdlog::info("Disaster Recovery initialized");

    // Initialize VaR Engine
    auto varEngine = std::make_shared<pinnacle::risk::VaREngine>();
    varEngine->initialize(riskConfig.var);
    varEngine->start();
    spdlog::info("VaR Engine initialized and started");

    // Wire circuit breaker state changes to alert manager
    circuitBreaker.setStateCallback(
        [&alertManager](pinnacle::risk::CircuitBreakerState oldState,
                        pinnacle::risk::CircuitBreakerState newState,
                        pinnacle::risk::CircuitBreakerTrigger trigger) {
          pinnacle::risk::AlertSeverity severity =
              (newState == pinnacle::risk::CircuitBreakerState::OPEN)
                  ? pinnacle::risk::AlertSeverity::EMERGENCY
                  : pinnacle::risk::AlertSeverity::WARNING;
          pinnacle::risk::AlertType alertType;
          if (newState == pinnacle::risk::CircuitBreakerState::OPEN)
            alertType = pinnacle::risk::AlertType::CIRCUIT_BREAKER_OPEN;
          else if (newState == pinnacle::risk::CircuitBreakerState::HALF_OPEN)
            alertType = pinnacle::risk::AlertType::CIRCUIT_BREAKER_HALF_OPEN;
          else
            alertType = pinnacle::risk::AlertType::CIRCUIT_BREAKER_CLOSED;

          alertManager.raiseAlert(
              alertType, severity,
              "Circuit breaker: " +
                  pinnacle::risk::CircuitBreaker::stateToString(oldState) +
                  " -> " +
                  pinnacle::risk::CircuitBreaker::stateToString(newState) +
                  " (trigger: " +
                  pinnacle::risk::CircuitBreaker::triggerToString(trigger) +
                  ")",
              "CircuitBreaker");
        });

    // Register all symbols with the risk manager for per-symbol tracking
    for (const auto& sym : symbols) {
      riskManager.registerSymbol(sym);
    }

    // Apply per-symbol limits from config
    for (const auto& psl : riskConfig.perSymbolLimits) {
      riskManager.setSymbolLimits(psl);
    }

    // InstrumentManager for multi-instrument mode
    pinnacle::instrument::InstrumentManager instrumentManager;
    bool enableML = vm["enable-ml"].as<bool>();

    // Initialize JSON logger if enabled
    std::shared_ptr<pinnacle::utils::JsonLogger> jsonLogger;
    if (vm["json-log"].as<bool>()) {
      std::string jsonLogFile = vm["json-log-file"].as<std::string>();
      jsonLogger =
          std::make_shared<pinnacle::utils::JsonLogger>(jsonLogFile, true);
      spdlog::info("JSON logging enabled, output file: {}", jsonLogFile);
    }

    if (multiInstrument) {
      // Multi-instrument path: use InstrumentManager
      for (const auto& sym : symbols) {
        pinnacle::instrument::InstrumentConfig instCfg;
        instCfg.symbol = sym;
        instCfg.useLockFree = useLockFree;
        instCfg.enableML = enableML;
        instCfg.simulator = simulatorConfig;
        instrumentManager.addInstrument(instCfg, mode);
      }

      // For backtest mode with multiple instruments, not yet supported
      if (mode == "backtest") {
        spdlog::warn("Backtest mode with multiple instruments not yet "
                     "supported. Using first symbol only.");
        // Fall through to single-instrument backtest below
      } else if (mode != "live") {
        // Simulation mode: start all instruments
        if (!instrumentManager.startAll()) {
          spdlog::error("Failed to start all instruments");
          return 1;
        }

        spdlog::info("All {} instruments started in simulation mode",
                     symbols.size());

        // Setup arbitrage if enabled
        std::unique_ptr<pinnacle::arbitrage::ArbitrageDetector> arbDetector;
        std::unique_ptr<pinnacle::arbitrage::ArbitrageExecutor> arbExecutor;
        if (vm["enable-arbitrage"].as<bool>()) {
          pinnacle::arbitrage::ArbitrageConfig arbConfig;
          arbConfig.minSpreadBps = vm["arb-min-spread"].as<double>();
          arbConfig.dryRun = vm["arb-dry-run"].as<bool>();
          arbConfig.symbols = symbols;
          arbConfig.scanIntervalMs = 100;

          arbDetector =
              std::make_unique<pinnacle::arbitrage::ArbitrageDetector>(
                  arbConfig);
          arbExecutor =
              std::make_unique<pinnacle::arbitrage::ArbitrageExecutor>(
                  arbConfig.dryRun);

          arbDetector->setOpportunityCallback(
              [&arbExecutor](
                  const pinnacle::arbitrage::ArbitrageOpportunity& opp) {
                arbExecutor->execute(opp);
              });

          arbDetector->start();
          spdlog::info("Arbitrage detector started (dryRun={})",
                       arbConfig.dryRun);
        }

        // Main loop for multi-instrument simulation
        uint64_t lastStatsTime = 0;
        uint64_t lastCheckpointTime = 0;

        while (g_running.load()) {
          uint64_t currentTime = pinnacle::utils::TimeUtils::getCurrentMillis();

          if (currentTime - lastStatsTime > 5000) {
            spdlog::info("======================");
            spdlog::info("Current time: {}",
                         pinnacle::utils::TimeUtils::getCurrentISOTimestamp());
            spdlog::info("{}", instrumentManager.getAggregateStatistics());

            if (arbDetector) {
              spdlog::info("{}", arbDetector->getStatistics());
            }

            spdlog::info("======================");
            lastStatsTime = currentTime;
          }

          if (currentTime - lastCheckpointTime > 5 * 60 * 1000) {
            instrumentManager.createCheckpoints();
            lastCheckpointTime = currentTime;
          }

          std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        // Shutdown
        spdlog::info("Shutting down multi-instrument mode...");

        if (arbDetector) {
          arbDetector->stop();
        }

        instrumentManager.stopAll();

        if (varEngine) {
          varEngine->stop();
        }

        spdlog::info("Final statistics:");
        spdlog::info("{}", instrumentManager.getAggregateStatistics());

        AUDIT_SYSTEM_EVENT("PinnacleMM system shutdown complete", true);
        spdlog::info("Shutdown complete");
        return 0;
      }
    }

    // --- Single-instrument path (backward compatible) ---

    // Create or retrieve order book
    std::shared_ptr<pinnacle::OrderBook> orderBook;

    // First, try to get recovered order book for this symbol
    orderBook = persistenceManager.getRecoveredOrderBook(symbol);

    if (orderBook) {
      spdlog::info("Using recovered order book for {} with {} existing orders",
                   symbol, orderBook->getOrderCount());
    } else {
      // No recovered order book, create a new one
      if (useLockFree) {
        // Use lock-free order book
        spdlog::info("Using lock-free order book implementation");
        orderBook = std::make_shared<pinnacle::LockFreeOrderBook>(symbol);
      } else {
        // Use default order book
        spdlog::info("Using mutex-based order book implementation");
        orderBook = std::make_shared<pinnacle::OrderBook>(symbol);
      }
    }

    // Load strategy configuration
    pinnacle::strategy::StrategyConfig config;
    config.symbol = symbol;

    // Initialize strategy (basic or ML-enhanced)
    std::shared_ptr<pinnacle::strategy::BasicMarketMaker> strategy;

    if (enableML) {
      spdlog::info("Initializing ML-enhanced market maker");

      // Load ML configuration
      pinnacle::strategy::MLEnhancedMarketMaker::MLConfig mlConfig{};
      mlConfig.enableMLSpreadOptimization = true;
      mlConfig.enableOnlineLearning = true;
      mlConfig.fallbackToHeuristics = true;
      mlConfig.mlConfidenceThreshold = 0.5;

      strategy = std::make_shared<pinnacle::strategy::MLEnhancedMarketMaker>(
          symbol, config, mlConfig);
    } else {
      spdlog::info("Initializing basic market maker");
      strategy = std::make_shared<pinnacle::strategy::BasicMarketMaker>(symbol,
                                                                        config);
    }

    if (!strategy->initialize(orderBook)) {
      spdlog::error("Failed to initialize strategy");
      return 1;
    }

    // Set JSON logger for strategy if enabled
    if (jsonLogger) {
      strategy->setJsonLogger(jsonLogger);
    }

    // Start strategy
    if (!strategy->start()) {
      spdlog::error("Failed to start strategy");
      return 1;
    }

    spdlog::info("Strategy started successfully");

    // Backtest mode: run backtest and exit
    if (mode == "backtest") {
      uint64_t durationSec = vm["backtest-duration"].as<uint64_t>();
      uint64_t nowNs = pinnacle::utils::TimeUtils::getCurrentNanos();

      pinnacle::backtesting::BacktestConfiguration btConfig;
      btConfig.endTimestamp = nowNs;
      btConfig.startTimestamp = nowNs - (durationSec * 1000000000ULL);
      btConfig.initialBalance = vm["initial-balance"].as<double>();
      btConfig.tradingFee = vm["trading-fee"].as<double>();
      btConfig.enableSlippage = !vm["disable-slippage"].as<bool>();
      btConfig.slippageBps = vm["slippage-bps"].as<double>();
      btConfig.outputDirectory = vm["backtest-output"].as<std::string>();
      btConfig.speedMultiplier = 10000.0;
      btConfig.enableML = enableML;

      pinnacle::backtesting::BacktestEngine engine(btConfig);
      if (!engine.initialize()) {
        spdlog::error("Failed to initialize backtest engine");
        strategy->stop();
        if (varEngine)
          varEngine->stop();
        return 1;
      }

      if (jsonLogger) {
        engine.setJsonLogger(jsonLogger);
      }

      // BacktestEngine requires MLEnhancedMarketMaker; create one with ML
      // disabled when --enable-ml is not set
      std::shared_ptr<pinnacle::strategy::MLEnhancedMarketMaker> btStrategy;
      if (enableML) {
        btStrategy = std::dynamic_pointer_cast<
            pinnacle::strategy::MLEnhancedMarketMaker>(strategy);
      } else {
        pinnacle::strategy::MLEnhancedMarketMaker::MLConfig mlCfg{};
        mlCfg.enableMLSpreadOptimization = false;
        mlCfg.fallbackToHeuristics = true;
        btStrategy =
            std::make_shared<pinnacle::strategy::MLEnhancedMarketMaker>(
                symbol, config, mlCfg);
        auto btOrderBook = std::make_shared<pinnacle::OrderBook>(symbol);
        if (!btStrategy->initialize(btOrderBook) || !btStrategy->start()) {
          spdlog::error("Failed to initialize backtest strategy");
          strategy->stop();
          if (varEngine)
            varEngine->stop();
          return 1;
        }
      }
      engine.setStrategy(btStrategy);

      spdlog::info("Running backtest for {} ({} seconds of data)...", symbol,
                   durationSec);
      if (!engine.runBacktest(symbol)) {
        spdlog::error("Backtest failed");
        strategy->stop();
        if (varEngine)
          varEngine->stop();
        return 1;
      }

      std::cout << engine.getDetailedReport() << std::endl;
      spdlog::info("Results saved to {}", btConfig.outputDirectory);

      if (strategy->isRunning())
        strategy->stop();
      if (varEngine)
        varEngine->stop();
      return 0;
    }

#ifdef BUILD_VISUALIZATION
    // Initialize visualization server if enabled
    std::unique_ptr<pinnacle::visualization::VisualizationServer> vizServer;
    uint64_t vizRecordIntervalMs = 1000; // How often to sample performance
    if (vm["enable-visualization"].as<bool>()) {
      spdlog::info("Initializing performance visualization dashboard");

      pinnacle::visualization::VisualizationServer::Config vizConfig;
      vizConfig.webSocketPort = vm["viz-ws-port"].as<int>();
      vizConfig.restApiPort = vm["viz-api-port"].as<int>();
      vizConfig.bindAddress = vm["viz-bind"].as<std::string>();
      if (vm.count("static-dir")) {
        vizConfig.staticFilesPath = vm["static-dir"].as<std::string>();
      } else {
        // An empty path if the location is unknown: only the working directory
        // is tried then
        boost::dll::fs::error_code locationError;
        std::error_code ec;
        const auto executable = std::filesystem::canonical(
            boost::dll::program_location(locationError).string(), ec);
        vizConfig.staticFilesPath =
            pinnacle::visualization::findStaticRoot(executable.parent_path());
      }
      {
        std::istringstream origins(vm["viz-allowed-origins"].as<std::string>());
        std::string origin;
        while (std::getline(origins, origin, ',')) {
          if (!origin.empty()) {
            vizConfig.allowedOrigins.push_back(origin);
          }
        }
      }
      // The token comes from the environment, not a flag, so it does not show
      // up in the process list or shell history
      if (const char* token = std::getenv("PINNACLE_VIZ_TOKEN")) {
        vizConfig.authToken = token;
      }
      vizConfig.enableRealTimeUpdates = true;
      vizConfig.dataCollectionIntervalMs = 1000;

      vizServer =
          std::make_unique<pinnacle::visualization::VisualizationServer>(
              vizConfig);

      if (!vizServer->initialize()) {
        spdlog::error("Failed to initialize visualization server");
        return 1;
      }

      if (!vizServer->start()) {
        spdlog::error("Failed to start visualization server");
        return 1;
      }

      // Register the strategy (basic or ML-enhanced) so the id answered by
      // /performance is also listed by /api/v1/strategies.
      vizServer->registerStrategy("primary_strategy", strategy);
      vizRecordIntervalMs = vizConfig.dataCollectionIntervalMs;
      spdlog::info("Registered {} strategy for visualization",
                   enableML ? "ML-enhanced" : "basic");

      spdlog::info("Visualization dashboard listening on {}:",
                   vizConfig.bindAddress);
      spdlog::info("  WebSocket: ws://{}:{}", vizConfig.bindAddress,
                   vizConfig.webSocketPort);
      spdlog::info("  REST API and dashboard: http://{}:{}/",
                   vizConfig.bindAddress, vizConfig.restApiPort);
      spdlog::info("  Access token required: {}",
                   vizConfig.authToken.empty() ? "no" : "yes");
    }
#endif

    // In simulation mode, start the exchange simulator - also in live mode
    std::shared_ptr<pinnacle::exchange::ExchangeSimulator> simulator;

    if (mode == "live") {
      // Get master password for secure configuration
      std::string masterPassword =
          pinnacle::utils::SecureInput::readPassword("Enter master password: ");

      // Initialize exchange connector factory (always use project root config)
      boost::filesystem::path projectRoot = boost::filesystem::current_path();
      // If we're in build directory, go up one level to project root
      if (projectRoot.filename() == "build") {
        projectRoot = projectRoot.parent_path();
      }
      std::string configPath = (projectRoot / "config").string();

      auto& factory =
          pinnacle::exchange::ExchangeConnectorFactory::getInstance();
      bool factoryReady = factory.initialize(configPath, masterPassword);
      // The password is not needed again; don't keep it for the process
      // lifetime
      pinnacle::utils::SecureInput::clearSensitiveString(masterPassword);
      if (!factoryReady) {
        spdlog::error("Failed to initialize exchange connector factory");
        return 1;
      }

      // Get market data feed for the specified exchange
      auto marketDataFeed = factory.getMarketDataFeed(exchangeName);
      if (!marketDataFeed) {
        spdlog::error("Failed to create market data feed");
        return 1;
      }

      // Set JSON logger for market data feed if enabled
      if (jsonLogger) {
        // Cast to WebSocketMarketDataFeed and set JSON logger
        auto webSocketFeed = std::dynamic_pointer_cast<
            pinnacle::exchange::WebSocketMarketDataFeed>(marketDataFeed);
        if (webSocketFeed) {
          webSocketFeed->setJsonLogger(jsonLogger);
        }
      }

      // Subscribe to market data and connect to order book
      marketDataFeed->subscribeToOrderBookUpdates(
          symbol, [orderBook,
                   symbol](const pinnacle::exchange::OrderBookUpdate& update) {
            // Update order book with real market data
            for (const auto& bid : update.bids) {
              if (bid.second > 0) {
                auto order = std::make_shared<pinnacle::Order>(
                    "market_bid_" + std::to_string(bid.first), symbol,
                    pinnacle::OrderSide::BUY, pinnacle::OrderType::LIMIT,
                    bid.first, bid.second,
                    pinnacle::utils::TimeUtils::getCurrentNanos());
                orderBook->addOrder(order);
              }
            }
            for (const auto& ask : update.asks) {
              if (ask.second > 0) {
                auto order = std::make_shared<pinnacle::Order>(
                    "market_ask_" + std::to_string(ask.first), symbol,
                    pinnacle::OrderSide::SELL, pinnacle::OrderType::LIMIT,
                    ask.first, ask.second,
                    pinnacle::utils::TimeUtils::getCurrentNanos());
                orderBook->addOrder(order);
              }
            }
          });

      // Subscribe strategy to market updates (ticker data)
      marketDataFeed->subscribeToMarketUpdates(
          symbol, [strategy](const pinnacle::exchange::MarketUpdate& update) {
            // Forward ticker data to strategy
            strategy->onMarketUpdate(update);
          });

      // Start market data feed
      if (!marketDataFeed->start()) {
        spdlog::error("Failed to start market data feed");
        return 1;
      }

      spdlog::info("Connected to live exchange: {}", exchangeName);
    } else {
      simulator =
          std::make_shared<pinnacle::exchange::ExchangeSimulator>(orderBook);
      simulator->configure(simulatorConfig);
      simulator->start();
      spdlog::info("Exchange simulator started");
    }
    // if (mode == "simulation") {
    //     // Configure simulator (placeholder - actual implementation would be
    //     more complex) simulator =
    //     std::make_shared<pinnacle::exchange::ExchangeSimulator>(orderBook);
    //     simulator->start();
    //     spdlog::info("Exchange simulator started");
    // }

    // Main application loop
    uint64_t lastStatsTime = 0;
    uint64_t lastCheckpointTime = 0; // Checkpoint persistence timing

    // Null unless --enable-ml; used for ML stats and visualization samples
    auto mlStrategy =
        std::dynamic_pointer_cast<pinnacle::strategy::MLEnhancedMarketMaker>(
            strategy);
#ifdef BUILD_VISUALIZATION
    uint64_t lastVizRecordTime = 0; // Performance sample timing
#endif

    while (g_running.load()) {
      // Current time
      uint64_t currentTime = pinnacle::utils::TimeUtils::getCurrentMillis();

#ifdef BUILD_VISUALIZATION
      // Sample performance at the configured collection interval rather than
      // on every loop iteration, so the bounded history spans hours, not
      // minutes. Timestamps are wall-clock so REST start/end bounds work.
      if (vizServer && currentTime - lastVizRecordTime >= vizRecordIntervalMs) {
        pinnacle::visualization::PerformanceData performanceData;
        performanceData.timestamp = pinnacle::visualization::wallClockNanos();
        performanceData.pnl = strategy->getPnL();
        performanceData.position = strategy->getPosition();
        performanceData.totalTrades =
            static_cast<int>(strategy->getFilledOrderCount());

        // sharpeRatio, maxDrawdown and winRate stay 0 for live samples: the
        // strategy does not track realized/unrealized profit per trade
        // (getPnL() is a mark-to-market estimate), so none of them can be
        // derived honestly here.

        if (mlStrategy) {
          auto mlMetrics = mlStrategy->getMLMetrics();
          performanceData.mlAccuracy = mlMetrics.accuracy;
          performanceData.avgPredictionTime = mlMetrics.avgPredictionTime;
          performanceData.mlPredictions =
              static_cast<int>(mlMetrics.totalPredictions);
          performanceData.mlModelReady = mlStrategy->isMLModelReady();
          performanceData.currentRegime =
              static_cast<int>(mlStrategy->getCurrentRegime());
          performanceData.regimeConfidence = mlStrategy->getRegimeConfidence();
        }

        vizServer->recordPerformance("primary_strategy", performanceData);
        lastVizRecordTime = currentTime;
      }
#endif

      // Print statistics periodically
      if (currentTime - lastStatsTime > 5000) { // Every 5 seconds
        spdlog::info("======================");
        spdlog::info("Current time: {}",
                     pinnacle::utils::TimeUtils::getCurrentISOTimestamp());
        spdlog::info("Order book status:");
        spdlog::info("  Best bid: {}", orderBook->getBestBidPrice());
        spdlog::info("  Best ask: {}", orderBook->getBestAskPrice());
        spdlog::info("  Mid price: {}", orderBook->getMidPrice());
        spdlog::info("  Spread: {}", orderBook->getSpread());
        spdlog::info("  Order count: {}", orderBook->getOrderCount());
        spdlog::info("Strategy status:");
        spdlog::info("{}", strategy->getStatistics());

        // Additional ML-specific statistics if using ML-enhanced strategy
        if (mlStrategy) {
          auto mlMetrics = mlStrategy->getMLMetrics();
          spdlog::info("ML Model Status:");
          spdlog::info("  Model Ready: {}", mlStrategy->isMLModelReady());
          spdlog::info("  Total Predictions: {}", mlMetrics.totalPredictions);
          spdlog::info("  Avg Prediction Time: {:.2f} μs",
                       mlMetrics.avgPredictionTime);
          spdlog::info("  Model Accuracy: {:.2f}%", mlMetrics.accuracy * 100);
          spdlog::info("  Retrain Count: {}", mlMetrics.retrainCount);
        }

        spdlog::info("======================");

        lastStatsTime = currentTime;
      }

      // Create checkpoint periodically
      if (currentTime - lastCheckpointTime > 5 * 60 * 1000) { // Every 5 minutes
        spdlog::info("Creating order book checkpoint...");
        orderBook->createCheckpoint();
        lastCheckpointTime = currentTime;
        spdlog::info("Checkpoint created successfully");
      }

      // Sleep to avoid busy-waiting
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // Shutdown
    spdlog::info("Shutting down...");

    // Save risk state before shutdown
    try {
      auto riskState = riskManager.toJson();
      nlohmann::json strategyState = {
          {"position", strategy->getPosition()},
          {"pnl", strategy->getPnL()},
          {"symbol", symbol},
          {"timestamp", pinnacle::utils::TimeUtils::getCurrentNanos()}};
      disasterRecovery.emergencySave(riskState, strategyState);
      disasterRecovery.createBackup(
          "shutdown_" +
          std::to_string(pinnacle::utils::TimeUtils::getCurrentMillis()));
      spdlog::info("Risk state saved on shutdown");
    } catch (const std::exception& e) {
      spdlog::error("Failed to save risk state on shutdown: {}", e.what());
    }

    // Stop VaR engine
    if (varEngine) {
      varEngine->stop();
    }

    // Stop strategy
    if (strategy->isRunning()) {
      strategy->stop();
    }

    // Stop simulator if running
    if (simulator) {
      simulator->stop();
    }

    spdlog::info("Final statistics:");
    spdlog::info("{}", strategy->getStatistics());

    AUDIT_SYSTEM_EVENT("PinnacleMM system shutdown complete", true);
    spdlog::info("Shutdown complete");
    return 0;
  } catch (const std::exception& e) {
    spdlog::error("Error: {}", e.what());
    return 1;
  }
}
