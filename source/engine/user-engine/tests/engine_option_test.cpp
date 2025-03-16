#include <gtest/gtest.h>
#include "usi.h"

#include "../engine_option.hpp"

using komori::EngineOption;
using komori::PostSearchLevel;
using komori::ScoreCalculationMethod;

TEST(EngineOptionTest, Init) {
  USI::OptionsMap o;
  EngineOption::Init(o);

  EXPECT_NE(o.find("NodesLimit"), o.end());
  EXPECT_NE(o.find("PvInterval"), o.end());
  EXPECT_NE(o.find("RootIsAndNodeIfChecked"), o.end());
  EXPECT_NE(o.find("ScoreCalculation"), o.end());
  EXPECT_NE(o.find("PostSearchLevel"), o.end());
}

TEST(EngineOptionTest, Default) {
  USI::OptionsMap o;
  USI::init(o);
  EngineOption::Init(o);

  EngineOption op;
  op.Reload(o);

  EXPECT_EQ(op.nodes_limit, std::numeric_limits<std::uint64_t>::max());
  EXPECT_EQ(op.pv_interval, 1000);
  EXPECT_EQ(op.root_is_and_node_if_checked, true);
  EXPECT_EQ(op.score_method, ScoreCalculationMethod::kPonanza);
  EXPECT_EQ(op.post_search_level, PostSearchLevel::kMinLength);
}

TEST(EningeOptionTest, Reload) {
  USI::OptionsMap o;
  USI::init(o);
  EngineOption::Init(o);

  using std::string_literals::operator""s;
  o["USI_Hash"] = "334"s;
  o["Threads"] = "33"s;
  o["MultiPV"] = "4"s;
  o["NodesLimit"] = "3333"s;
  o["PvInterval"] = "44"s;
  o["RootIsAndNodeIfChecked"] = "false"s;
  o["ScoreCalculation"] = "Dn"s;
  o["PostSearchLevel"] = "UpperBound"s;

  EngineOption op;
  op.Reload(o);

  EXPECT_EQ(op.hash_mb, 334);
  EXPECT_EQ(op.threads, 33);
  EXPECT_EQ(op.multi_pv, 4);
  EXPECT_EQ(op.nodes_limit, 3333);
  EXPECT_EQ(op.pv_interval, 44);
  EXPECT_EQ(op.root_is_and_node_if_checked, false);
  EXPECT_EQ(op.score_method, ScoreCalculationMethod::kDn);
  EXPECT_EQ(op.post_search_level, PostSearchLevel::kUpperBound);
}

TEST(EngineOptionTest, ReloadSpecial) {
  USI::OptionsMap o;
  USI::init(o);
  EngineOption::Init(o);

  using std::string_literals::operator""s;
  o["NodesLimit"] = "0"s;
  o["PvInterval"] = "0"s;
  o["ScoreCalculation"] = "33-4"s;
  o["PostSearchLevel"] = "33-4"s;

  EngineOption op;
  op.Reload(o);

  EXPECT_EQ(op.nodes_limit, std::numeric_limits<std::uint64_t>::max());
  EXPECT_EQ(op.pv_interval, std::numeric_limits<std::uint64_t>::max());
  EXPECT_EQ(op.score_method, ScoreCalculationMethod::kPonanza);
  EXPECT_EQ(op.post_search_level, PostSearchLevel::kNone);
}
