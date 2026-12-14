#include "komori/ui/usi/usi_options.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <types.h>

namespace komori::ui::usi {
using std::string_literals::operator""s;

TEST(ReadIntegerTest, All) {
  USI::OptionsMap o;
  o["Test"] = USI::Option(33, 4, 334);

  EXPECT_EQ(ReadInteger(o, "Test"), 33);
  EXPECT_EQ(ReadInteger(o, "Invalid"), 0);
}

TEST(ReadStringTest, All) {
  USI::OptionsMap o;
  o["Test"] = USI::Option("33-4");

  EXPECT_EQ(ReadString(o, "Test"), "33-4");
  EXPECT_EQ(ReadString(o, "Invalid"), "");
}

TEST(InitializeOptionsMapTest, AlwaysGeneratesAllLegalMoves) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  EXPECT_EQ(o.count("GenerateAllLegalMoves"), 0U);
}

TEST(InitializeOptionsMapTest, Valid) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  o["USI_Hash"] = "33"s;
  o["Threads"] = "4"s;
  o["MultiPV"] = "334"s;
  o["NodesLimit"] = "33433"s;
  o["PvInterval"] = "334334"s;
  o["PvMode"] = "Fast"s;
  o["SearchParameterFile"] = "/tmp/kh-search-params.json"s;
  o["ScoreCalculation"] = "Dn"s;

  const auto maybe_engine_option = ParseEngineOption(o);
  ASSERT_TRUE(maybe_engine_option.has_value());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  EXPECT_EQ(maybe_engine_option->hash_mb, 33);
  EXPECT_EQ(maybe_engine_option->threads, 4);
  EXPECT_EQ(maybe_engine_option->multi_pv, 334);
  EXPECT_EQ(maybe_engine_option->node_limit, 33433);
  EXPECT_EQ(maybe_engine_option->pv_interval_ms, 334334);
  EXPECT_EQ(maybe_engine_option->pv_construction_iteration, 4);
  EXPECT_TRUE(maybe_engine_option->enable_final_pv_construction);
  EXPECT_TRUE(maybe_engine_option->enable_pv_redundant_interposition);
  EXPECT_TRUE(maybe_engine_option->enable_pv_length_first);
  EXPECT_FALSE(maybe_engine_option->enable_pv_validation);
  EXPECT_EQ(maybe_engine_option->search_parameter_file, "/tmp/kh-search-params.json");

  EXPECT_EQ(maybe_engine_option->score_calculation, komori::ScoreCalculationMethod::kDn);
  EXPECT_TRUE(maybe_engine_option->root_is_and_node_if_checked);
  // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(InitializeOptionsMapTest, HashRangeIsSixteenMbOrMore) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  o["USI_Hash"] = "15"s;
  EXPECT_EQ(static_cast<int>(o["USI_Hash"]), 4096);
  o["USI_Hash"] = "16"s;
  EXPECT_EQ(static_cast<int>(o["USI_Hash"]), 16);
}

TEST(InitializeOptionsMapTest, Invalid) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);

  // 初期化後に値の範囲を変えて無理やり不正な値を入れる
  o["USI_Hash"] = USI::Option(0, 0, 100);

  EXPECT_FALSE(ParseEngineOption(o));
}

TEST(InitializeOptionsMapTest, PvRedundantInterposition) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  o["PvRedundantInterposition"] = "false"s;

  const auto maybe_engine_option = ParseEngineOption(o);
  ASSERT_TRUE(maybe_engine_option.has_value());
  EXPECT_FALSE(maybe_engine_option->enable_pv_redundant_interposition);
}

TEST(InitializeOptionsMapTest, PvParallelOptionIsNotRegistered) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  EXPECT_EQ(o.count("PvParallel"), 0U);
}

TEST(InitializeOptionsMapTest, PvLengthFirstIsNotRegisteredAndReadsSearchParameterFile) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  EXPECT_EQ(o.count("PvLengthFirst"), 0U);
  auto parsed = ParseEngineOption(o);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->enable_pv_length_first);

  const auto path = std::filesystem::temp_directory_path() / "usi_options_test_length_first.json";
  for (const bool enabled : {false, true}) {
    {
      std::ofstream ofs(path);
      ofs << (enabled ? R"({"pv_length_first": true})" : R"({"pv_length_first": false})");
    }
    o["SearchParameterFile"] = path.string();
    std::vector<std::string> warnings;
    parsed = ParseEngineOption(o, &warnings);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(warnings.empty());
    EXPECT_EQ(parsed->enable_pv_length_first, enabled);
  }
  std::filesystem::remove(path);
}

TEST(InitializeOptionsMapTest, PvCertifiedRepairIsSetOnlyBySearchParameterFile) {
  const std::string path = "/tmp/kh-usi-options-pv-certified-repair.json";
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  EXPECT_EQ(o.find("PvCertifiedRepair"), o.end());
  auto parsed = ParseEngineOption(o);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(parsed->enable_pv_certified_repair);

  o["SearchParameterFile"] = std::string{path};
  for (const bool enabled : {false, true}) {
    std::ofstream(path) << "{\"pv_certified_repair\": " << (enabled ? "true" : "false") << "}";
    std::vector<std::string> warnings;
    parsed = ParseEngineOption(o, &warnings);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(warnings.empty());
    EXPECT_EQ(parsed->enable_pv_certified_repair, enabled);
  }
  std::filesystem::remove(path);
}

TEST(InitializeOptionsMapTest, UnknownComboValuesWarnAndUseDefaults) {
  for (const char* name : {"PvMode", "ScoreCalculation"}) {
    USI::OptionsMap o;
    USI::init(o);
    InitializeMap(o);
    o[name] = "off"s;
    std::vector<std::string> warnings;
    const auto parsed = ParseEngineOption(o, &warnings);
    ASSERT_TRUE(parsed.has_value()) << name;
    ASSERT_EQ(warnings.size(), 1U) << name;
    EXPECT_NE(warnings.front().find(name), std::string::npos) << warnings.front();
  }
}

TEST(InitializeOptionsMapTest, PvConstructionIterationRangeFitsReadType) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  o["PvConstructionIteration"] = "4294967296"s;
  const auto parsed = ParseEngineOption(o);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_NE(parsed->pv_construction_iteration, 0U);
}

TEST(InitializeOptionsMapTest, SettingKeysAreReadFromTopLevelOnly) {
  const auto path = std::filesystem::temp_directory_path() / "usi_options_test_nested_key.json";
  {
    std::ofstream ofs(path);
    ofs << R"({"note": {"tca_reset_min_depth": 7}, "tca_reset_min_depth": 6})";
  }
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  o["SearchParameterFile"] = path.string();
  const auto parsed = ParseEngineOption(o);
  std::filesystem::remove(path);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->tca_reset_min_depth, 6U);
}

TEST(InitializeOptionsMapTest, TableDrivenSettingKeysApplyOrWarn) {
  const auto path = std::filesystem::temp_directory_path() / "usi_options_test_table_keys.json";
  const auto parse = [&](const std::string& json, std::vector<std::string>* warnings) {
    {
      std::ofstream ofs(path);
      ofs << json;
    }
    USI::OptionsMap o;
    USI::init(o);
    InitializeMap(o);
    o["SearchParameterFile"] = path.string();
    return ParseEngineOption(o, warnings);
  };

  std::vector<std::string> warnings;
  auto parsed =
      parse(R"({"pre_pv_proof_factor": 3, "tca_reset_min_depth": 5, "diag_pv_capture_version": 5})", &warnings);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(warnings.empty());
  EXPECT_EQ(parsed->pre_pv_proof_factor, 3U);
  EXPECT_EQ(parsed->tca_reset_min_depth, 5U);
  EXPECT_EQ(parsed->diag.pv_capture_version, "5");
  EXPECT_EQ(parsed->enable_pre_pv_proof_on_memo_mismatch, search::kDefaultPrePvProofOnMemoMismatch);

  warnings.clear();
  parsed = parse(R"({"pre_pv_proof_on_memo_mismatch": false})", &warnings);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(warnings.empty());
  EXPECT_FALSE(parsed->enable_pre_pv_proof_on_memo_mismatch);

  warnings.clear();
  parsed = parse(R"({"tca_reset_min_depth": 12345, "pv_length_first": 1})", &warnings);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(warnings.size(), 2U);
  EXPECT_EQ(parsed->tca_reset_min_depth, search::kDefaultTcaResetMinDepth);
  EXPECT_TRUE(parsed->enable_pv_length_first);
  std::filesystem::remove(path);
}

TEST(InitializeOptionsMapTest, DefaultsProduceNoWarningsAndNoDiagnostics) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  std::vector<std::string> warnings;
  const auto parsed = ParseEngineOption(o, &warnings);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(warnings.empty());
  EXPECT_FALSE(parsed->diag.pv_trace);
  EXPECT_TRUE(parsed->diag.IsCaptureCompatible());
  EXPECT_TRUE(parsed->enable_pv_length_first);
}

TEST(InitializeOptionsMapTest, DeprecatedOptionsAreNotRegistered) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  for (const char* name : {"DebugOutput", "PvConstructionMode", "FinalPvConstruction", "PvValidation", "PvCorridor",
                           "PvDiagnostics", "FinalEntryStats", "TtMoveStats", "PvLengthFirst"}) {
    EXPECT_EQ(o.count(name), 0U) << name;
  }
}

TEST(InitializeOptionsMapTest, SearchParameterFileSettingsAreApplied) {
  const auto path = std::filesystem::temp_directory_path() / "usi_options_test_settings.json";
  {
    std::ofstream ofs(path);
    ofs << R"({"diag_pv_trace": true,
               "pv_length_first": false,
               "diag_pv_work_limits": "repair_nodes=0"})";
  }
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  o["SearchParameterFile"] = path.string();
  std::vector<std::string> warnings;
  const auto parsed = ParseEngineOption(o, &warnings);
  std::filesystem::remove(path);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_TRUE(warnings.empty());
  EXPECT_TRUE(parsed->diag.pv_trace);
  EXPECT_FALSE(parsed->enable_pv_length_first);
  EXPECT_EQ(parsed->diag.pv_work_limits, "repair_nodes=0");
}

TEST(InitializeOptionsMapTest, PvConstructionIterationZero) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  o["PvConstructionIteration"] = "0"s;

  const auto maybe_engine_option = ParseEngineOption(o);
  ASSERT_TRUE(maybe_engine_option.has_value());
  EXPECT_EQ(maybe_engine_option->pv_construction_iteration, 0);
}

TEST(InitializeOptionsMapTest, PvConstructionModeDefault) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);

  const auto maybe_engine_option = ParseEngineOption(o);
  ASSERT_TRUE(maybe_engine_option.has_value());
}

TEST(InitializeOptionsMapTest, DoesNotExposePvConstructionBudget) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);

  EXPECT_EQ(o.count("PvConstructionBudget"), 0);
}

TEST(InitializeOptionsMapTest, PvValidationDefault) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);

  const auto maybe_engine_option = ParseEngineOption(o);
  ASSERT_TRUE(maybe_engine_option.has_value());
  EXPECT_TRUE(maybe_engine_option->enable_pv_validation);
}

TEST(InitializeOptionsMapTest, FinalPvConstructionDefault) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);

  const auto maybe_engine_option = ParseEngineOption(o);
  ASSERT_TRUE(maybe_engine_option.has_value());
  EXPECT_TRUE(maybe_engine_option->enable_final_pv_construction);
}

TEST(InitializeOptionsMapTest, NodesLimitSpecial) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);

  o["NodesLimit"] = "0"s;

  const auto maybe_engine_option = ParseEngineOption(o);
  ASSERT_TRUE(maybe_engine_option.has_value());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  EXPECT_EQ(maybe_engine_option->node_limit, std::numeric_limits<std::uint64_t>::max());
  // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(InitializeOptionsMapTest, PvRetryOptionsAreRemoved) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  EXPECT_EQ(o.find("PvRetry"), o.end());
  EXPECT_EQ(o.find("PvProbeRetry"), o.end());
  EXPECT_EQ(o.find("PvProtectedRevisit"), o.end());
}

}  // namespace komori::ui::usi

namespace komori::ui::usi {
namespace {

search::EngineOption ParseWith(const std::vector<std::pair<std::string, std::string>>& settings,
                               std::vector<std::string>* warnings = nullptr) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  for (const auto& [name, value] : settings) {
    o[name] = value;
  }
  const auto parsed = ParseEngineOption(o, warnings);
  EXPECT_TRUE(parsed.has_value());
  return parsed.value_or(search::EngineOption{});
}

}  // namespace

TEST(InitializeOptionsMapTest, PvModeDefaultsToQualityWithoutWarnings) {
  std::vector<std::string> warnings;
  const auto option = ParseWith({}, &warnings);
  EXPECT_TRUE(warnings.empty());
  EXPECT_TRUE(option.enable_final_pv_construction);
  EXPECT_TRUE(option.enable_pv_validation);
}

TEST(InitializeOptionsMapTest, PvModeMapsEachValue) {
  struct Case {
    const char* value;
    bool final_construction;
    bool validation;
  };
  for (const auto& c : {Case{"Off", false, true}, Case{"Fast", true, false}, Case{"Quality", true, true}}) {
    std::vector<std::string> warnings;
    const auto option = ParseWith({{"PvMode", c.value}}, &warnings);
    EXPECT_TRUE(warnings.empty()) << c.value;
    EXPECT_EQ(option.enable_final_pv_construction, c.final_construction) << c.value;
    EXPECT_EQ(option.enable_pv_validation, c.validation) << c.value;
  }
}

}  // namespace komori::ui::usi
