#include "../../core/risk/RiskConfigFile.h"

#include <boost/filesystem.hpp>
#include <fstream>
#include <gtest/gtest.h>
#include <stdexcept>
#include <string>

using namespace pinnacle::risk;
namespace fs = boost::filesystem;

class RiskConfigFile : public ::testing::Test {
protected:
  void SetUp() override {
    base = fs::temp_directory_path() / fs::unique_path("pinnacle-config-%%%%");
    fs::create_directories(base);
  }

  void TearDown() override { fs::remove_all(base); }

  std::string write(const std::string& content) {
    const std::string path = (base / "config.json").string();
    std::ofstream(path) << content;
    return path;
  }

  // Message of the error thrown for this file, empty if it loads
  static std::string loadError(const std::string& path) {
    try {
      loadRiskConfigFile(path);
      return "";
    } catch (const std::runtime_error& e) {
      return e.what();
    }
  }

  fs::path base;
};

TEST_F(RiskConfigFile, LoadsTheConfiguredLimits) {
  const auto config = loadRiskConfigFile(
      write(R"({"risk_management": {"limits": {"max_position_size": 3.5}}})"));
  EXPECT_DOUBLE_EQ(config.limits.maxPositionSize, 3.5);
  EXPECT_DOUBLE_EQ(config.limits.maxOrderSize, RiskLimits{}.maxOrderSize);
}

TEST_F(RiskConfigFile, RejectsAMissingFile) {
  const std::string path = (base / "typo.json").string();
  EXPECT_EQ(loadError(path), "Cannot open config file " + path);
}

TEST_F(RiskConfigFile, RejectsADirectory) {
  EXPECT_EQ(loadError(base.string()),
            "Cannot open config file " + base.string());
}

TEST_F(RiskConfigFile, RejectsContentThatIsNotAValidConfig) {
  for (const char* content :
       {"", "{\"risk_management\": ", "[]",
        R"({"risk_management": {"limits": {"max_position_size": "ten"}}})"}) {
    const std::string path = write(content);
    EXPECT_EQ(loadError(path).find("Cannot read config file " + path + ": "),
              0u)
        << content;
  }
}

TEST_F(RiskConfigFile, RejectsSectionsThatWouldBeSkipped) {
  for (const char* content :
       {R"({"risk_management": []})", R"({"risk_management": null})",
        R"({"risk_management": {"per_symbol_limits":
            {"symbol": "BTC-USD", "max_position_size": 0.1}}})",
        R"({"risk_management": {"per_symbol_limits": ["BTC-USD"]}})",
        R"({"risk_management": {"per_symbol_limits":
            [{"max_position_size": 0.1}]}})"}) {
    const std::string path = write(content);
    EXPECT_EQ(loadError(path).find("Cannot read config file " + path + ": "),
              0u)
        << content;
  }
}

TEST_F(RiskConfigFile, LoadsPerSymbolLimitsAndAcceptsMissingSections) {
  const auto config =
      loadRiskConfigFile(write(R"({"risk_management": {"per_symbol_limits":
                [{"symbol": "BTC-USD", "max_position_size": 0.1}]}})"));
  ASSERT_EQ(config.perSymbolLimits.size(), 1u);
  EXPECT_DOUBLE_EQ(config.perSymbolLimits[0].maxPositionSize, 0.1);

  EXPECT_EQ(loadError(write("{}")), "");
  EXPECT_EQ(loadError(write(R"({"risk_management": {}})")), "");
}

TEST(ResolveFromProjectRoot, UsesTheParentOfTheBuildDirectory) {
  const std::string path = "config/default_config.json";
  EXPECT_EQ(resolveFromProjectRoot(path, "/repo/build"),
            "/repo/config/default_config.json");
  EXPECT_EQ(resolveFromProjectRoot(path, "/repo"),
            "/repo/config/default_config.json");
  EXPECT_EQ(resolveFromProjectRoot("/etc/pinnaclemm.json", "/repo/build"),
            "/etc/pinnaclemm.json");
}
