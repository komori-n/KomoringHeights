#include "../engine_option.hpp"

#include <gtest/gtest.h>

using komori::EngineOption;

namespace {
EngineOption MakeLegalOption() {
  EngineOption option{};
  option.hash_mb = 33;
  option.threads = 4;
  option.multi_pv = 334;
  option.nodes_limit = 0x334334;
  option.pv_interval = 3304;
  option.score_method = komori::ScoreCalculationMethod::kDn;
  option.post_search_level = komori::PostSearchLevel::kUpperBound;

  return option;
}
}  // namespace

TEST(EngineOption, VerifyOk) {
  EXPECT_TRUE(MakeLegalOption().Verify());
}

TEST(ENgineOption, VerifyHashMbZero) {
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
  option.nodes_limit = 0;
  EXPECT_FALSE(option.Verify());
}
