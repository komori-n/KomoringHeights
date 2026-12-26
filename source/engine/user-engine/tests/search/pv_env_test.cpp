#include "komori/search/pv/pv_env.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "komori/search/params/evaluation_parameters.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
class TempJson {
 public:
  explicit TempJson(std::string_view contents) {
    static std::uint64_t serial = 0;
    path_ = std::filesystem::temp_directory_path() /
            ("pv_env_test_" + std::to_string(::getpid()) + "_" + std::to_string(++serial) + ".json");
    std::ofstream ofs(path_);
    ofs << contents;
  }
  ~TempJson() { std::filesystem::remove(path_); }
  std::string Path() const { return path_.string(); }

 private:
  std::filesystem::path path_;
};

TEST(PvEnvTest, DefaultSettingsGiveDefaults) {
  const auto env = PvEnv::FromSettings(DiagnosticSettings{});
  EXPECT_FALSE(env.trace);
  EXPECT_FALSE(env.work_limits);
}

TEST(PvEnvTest, FromSettingsCopiesEveryField) {
  DiagnosticSettings settings;
  settings.pv_trace = true;
  settings.pv_work_limits = "pv_nodes=1";
  const auto env = PvEnv::FromSettings(settings);
  EXPECT_TRUE(env.trace);
  EXPECT_EQ(env.work_limits, "pv_nodes=1");
}

TEST(PvEnvTest, IsCaptureCompatibleRejectsTraceAndOverridesButNotCapturePath) {
  EXPECT_TRUE(DiagnosticSettings{}.IsCaptureCompatible());
  DiagnosticSettings capture;
  capture.pv_capture = "/tmp/fixture.bin";
  capture.pv_capture_version = "5";
  EXPECT_TRUE(capture.IsCaptureCompatible());
  DiagnosticSettings traced;
  traced.pv_trace = true;
  EXPECT_FALSE(traced.IsCaptureCompatible());
  DiagnosticSettings limited;
  limited.pv_work_limits = "pv_nodes=1";
  EXPECT_FALSE(limited.IsCaptureCompatible());
  // 根の返却則の読みは、保存の前に終わる。
  DiagnosticSettings read_limited;
  read_limited.root_retsq_reads = 20480;
  EXPECT_TRUE(read_limited.IsCaptureCompatible());
}

// 廃止したPvParallel用の診断キー（diag_pv_parallel_*）は、旧設定ファイルに残っていても警告なしで無視する。
TEST(PvEnvTest, JsonKeysPopulateSettings) {
  const TempJson file{R"({
    "diag_debug_output": true, "diag_pv_trace": true,
    "diag_pv_disable_fail_safe": true, "diag_pv_disable_proof_cycle_repair": true,
    "diag_pv_capture_user_result": true,
    "diag_pv_work_limits": "pv_nodes=1", "diag_pv_parallel_variant": "v", "diag_pv_parallel_threads": 4,
    "diag_pv_capture": "/tmp/f.bin", "diag_pv_capture_version": 5, "diag_pv_fixture_pndn_step": 1,
    "diag_pv_fixture_spill_flags": "/tmp/f.flags"
  })"};
  EngineOption option{};
  std::vector<std::string> warnings;
  LoadSearchSettings(file.Path(), option, &warnings);
  EXPECT_TRUE(warnings.empty());
  const auto& d = option.diag;
  EXPECT_TRUE(d.debug_output);
  EXPECT_TRUE(d.pv_trace);
  EXPECT_TRUE(d.pv_disable_fail_safe);
  EXPECT_TRUE(d.pv_disable_proof_cycle_repair);
  EXPECT_TRUE(d.pv_capture_user_result);
  EXPECT_EQ(d.pv_work_limits, "pv_nodes=1");
  EXPECT_EQ(d.pv_capture, "/tmp/f.bin");
  EXPECT_EQ(d.pv_capture_version, "5");
  EXPECT_EQ(d.pv_fixture_pndn_step, "1");
  EXPECT_EQ(d.pv_fixture_spill_flags, "/tmp/f.flags");
}

TEST(PvEnvTest, JsonKeysAreReadWithoutAnyGate) {
  // PvDiagnostics のような関門は無い。結果を変えるキーも JSON に書けば常に反映される。
  const TempJson file{R"({"diag_pv_work_limits": "repair_nodes=0"})"};
  EngineOption option{};
  LoadSearchSettings(file.Path(), option);
  EXPECT_EQ(option.diag.pv_work_limits, "repair_nodes=0");
}

TEST(PvEnvTest, InvalidJsonValuesAreIgnoredWithWarning) {
  const TempJson file{R"({
    "diag_pv_trace": "yes", "diag_pv_capture_version": "5",
    "pv_length_first": false
  })"};
  EngineOption option{};
  std::vector<std::string> warnings;
  LoadSearchSettings(file.Path(), option, &warnings);
  EXPECT_FALSE(option.diag.pv_trace);
  EXPECT_FALSE(option.diag.pv_capture_version);
  EXPECT_FALSE(option.enable_pv_length_first);  // 正しいキーは反映される。
  EXPECT_EQ(warnings.size(), 2U);
  for (const auto& warning : warnings) {
    EXPECT_NE(warning.find("Invalid value for search parameter key (ignored): "), std::string::npos) << warning;
  }
}

TEST(PvEnvTest, PvIterationExtendMaxDefaultsToEightAndReadsJson) {
  EngineOption option{};
  EXPECT_EQ(option.pv_iteration_extend_max, kDefaultPvIterationExtendMax);
  EXPECT_EQ(option.pv_iteration_extend_max, 8U);

  {
    const TempJson file{R"({"pv_iteration_extend_max": 0})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_TRUE(warnings.empty());
    EXPECT_EQ(option.pv_iteration_extend_max, 0U);
  }
  {
    const TempJson file{R"({"pv_iteration_extend_max": 12})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_TRUE(warnings.empty());
    EXPECT_EQ(option.pv_iteration_extend_max, 12U);
  }
  {
    const TempJson file{R"({"pv_iteration_extend_max": 12345})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_EQ(warnings.size(), 1U);
    EXPECT_EQ(option.pv_iteration_extend_max, 12U);
  }
  {
    const TempJson file{R"({"pv_iteration_extend_max": "8"})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_EQ(warnings.size(), 1U);
    EXPECT_EQ(option.pv_iteration_extend_max, 12U);
  }
}

TEST(PvEnvTest, PrePvProofFactorDefaultsToZeroAndReadsJson) {
  EngineOption option{};
  EXPECT_EQ(option.pre_pv_proof_factor, kDefaultPrePvProofFactor);
  EXPECT_EQ(option.pre_pv_proof_factor, 0U);
  {
    const TempJson file{R"({"pre_pv_proof_factor": 4})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_TRUE(warnings.empty());
    EXPECT_EQ(option.pre_pv_proof_factor, 4U);
  }
  {
    const TempJson file{R"({"pre_pv_proof_factor": 12345})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_EQ(warnings.size(), 1U);
    EXPECT_EQ(option.pre_pv_proof_factor, 4U);
  }
}

TEST(PvEnvTest, RootRetSqReadsReadsJsonAndRejectsOverflow) {
  EngineOption option{};
  EXPECT_FALSE(option.diag.root_retsq_reads.has_value());
  {
    const TempJson file{R"({"diag_root_retsq_reads": 20480})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_TRUE(warnings.empty());
    EXPECT_EQ(option.diag.root_retsq_reads, 20480U);
  }
  {
    const TempJson file{R"({"diag_root_retsq_reads": 99999999999999999999})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_EQ(warnings.size(), 1U);
    EXPECT_EQ(option.diag.root_retsq_reads, 20480U);
  }
}

TEST(PvEnvTest, TcaResetMinDepthDefaultsToZeroAndReadsJson) {
  EngineOption option{};
  EXPECT_EQ(option.tca_reset_min_depth, 0U);
  {
    const TempJson file{R"({"tca_reset_min_depth": 10})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_TRUE(warnings.empty());
    EXPECT_EQ(option.tca_reset_min_depth, 10U);
  }
  {
    const TempJson file{R"({"tca_reset_min_depth": 12345})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_EQ(warnings.size(), 1U);
    EXPECT_EQ(option.tca_reset_min_depth, 10U);
  }
}

TEST(PvEnvTest, PvLengthFirstDefaultsToTrueAndReadsJson) {
  EngineOption option{};
  EXPECT_TRUE(option.enable_pv_length_first);
  {
    const TempJson file{R"({"pv_length_first": false})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_TRUE(warnings.empty());
    EXPECT_FALSE(option.enable_pv_length_first);
  }
  {
    const TempJson file{R"({"pv_length_first": true})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_TRUE(warnings.empty());
    EXPECT_TRUE(option.enable_pv_length_first);
  }
  {
    const TempJson file{R"({"pv_length_first": "false"})"};
    std::vector<std::string> warnings;
    LoadSearchSettings(file.Path(), option, &warnings);
    EXPECT_EQ(warnings.size(), 1U);
    EXPECT_TRUE(option.enable_pv_length_first);
  }
}

TEST(PvEnvTest, MissingOrEvaluationOnlyFileLeavesSettingsDefault) {
  EngineOption option{};
  LoadSearchSettings("/nonexistent/kh-search-params.json", option);
  EXPECT_TRUE(option.diag.IsCaptureCompatible());
  EXPECT_FALSE(option.diag.pv_trace);
  LoadSearchSettings("", option);
  EXPECT_FALSE(option.diag.pv_trace);
}
}  // namespace
}  // namespace komori::search
