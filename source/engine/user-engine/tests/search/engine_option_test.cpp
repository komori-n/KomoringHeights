#include "komori/search/params/engine_option.hpp"

#include <gtest/gtest.h>

namespace komori::search {
namespace {
EngineOption MakeLegalOption() {
  EngineOption option{};
  option.hash_mb = 33;
  option.threads = 4;
  option.multi_pv = 334;
  option.node_limit = 0x334334;
  option.pv_interval_ms = 3304;
  option.score_calculation = komori::ScoreCalculationMethod::kDn;
  option.search_parameter_file = "";
  option.pv_construction_iteration = 1;
  option.enable_final_pv_construction = true;
  option.enable_pv_redundant_interposition = false;
  option.enable_pv_validation = false;
  option.root_is_and_node_if_checked = false;

  return option;
}
}  // namespace

TEST(EngineOption, FailSafeIsEnabledByDefault) {
  EXPECT_TRUE(IsPvFailSafeEnabled(MakeLegalOption()));
}

TEST(EngineOption, FailSafeIsDisabledByDiagnosticKey) {
  auto option = MakeLegalOption();
  option.diag.pv_disable_fail_safe = true;
  EXPECT_FALSE(IsPvFailSafeEnabled(option));
}

TEST(EngineOption, FailSafeIsDisabledWhileCapturingFixture) {
  auto option = MakeLegalOption();
  option.diag.pv_capture = "";
  EXPECT_TRUE(IsPvFailSafeEnabled(option));
  option.diag.pv_capture = "/tmp/capture.bin";
  EXPECT_FALSE(IsPvFailSafeEnabled(option));
}

// 捕捉中も、構築に失敗した後の fallback は使う（dificulu 09 の捕捉で手順を返さなかった）。
TEST(EngineOption, FailSafeAfterConstructionIsEnabledWhileCapturingFixture) {
  auto option = MakeLegalOption();
  EXPECT_TRUE(IsPvFailSafeAfterConstructionEnabled(option));
  option.diag.pv_capture = "/tmp/capture.bin";
  EXPECT_TRUE(IsPvFailSafeAfterConstructionEnabled(option));
  option.diag.pv_disable_fail_safe = true;
  EXPECT_FALSE(IsPvFailSafeAfterConstructionEnabled(option));
}

// `diag_pv_capture_user_result` を指定した捕捉では、ConstructPv の前の処理も通常の探索と同じく使う。
TEST(EngineOption, CaptureUserResultKeepsPvConstructionOfNormalSearch) {
  auto option = MakeLegalOption();
  option.diag.pv_capture = "/tmp/capture.bin";
  EXPECT_FALSE(IsPvFailSafeEnabled(option));
  EXPECT_FALSE(IsPvProofCycleRepairEnabled(option));
  EXPECT_FALSE(IsPvFastPathEnabled(option));
  option.diag.pv_capture_user_result = true;
  EXPECT_TRUE(IsPvFailSafeEnabled(option));
  EXPECT_TRUE(IsPvProofCycleRepairEnabled(option));
  EXPECT_TRUE(IsPvFastPathEnabled(option));
  EXPECT_TRUE(IsPvFailSafeAfterConstructionEnabled(option));
  // fallback と修復を止める診断キーは、捕捉の指定より優先する。
  option.diag.pv_disable_fail_safe = true;
  option.diag.pv_disable_proof_cycle_repair = true;
  EXPECT_FALSE(IsPvFailSafeEnabled(option));
  EXPECT_FALSE(IsPvProofCycleRepairEnabled(option));
  EXPECT_FALSE(IsPvFailSafeAfterConstructionEnabled(option));
}

TEST(EngineOption, VerifyOk) {
  EXPECT_TRUE(MakeLegalOption().Verify());
}

TEST(EngineOption, VerifyHashMbZero) {
  auto option = MakeLegalOption();
  option.hash_mb = 0;
  EXPECT_FALSE(option.Verify());
}

TEST(EngineOption, VerifyThreadsZero) {
  auto option = MakeLegalOption();
  option.threads = 0;
  EXPECT_FALSE(option.Verify());
}

TEST(EngineOption, VerifyMultiPvZero) {
  auto option = MakeLegalOption();
  option.multi_pv = 0;
  EXPECT_FALSE(option.Verify());
}

TEST(EngineOption, VerifyNodesLimitZero) {
  auto option = MakeLegalOption();
  option.node_limit = 0;
  EXPECT_FALSE(option.Verify());
}

TEST(EngineOption, VerifyPvConstructionIterationZero) {
  auto option = MakeLegalOption();
  option.pv_construction_iteration = 0;
  EXPECT_TRUE(option.Verify());
}
}  // namespace komori::search
