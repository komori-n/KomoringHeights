#include "../usi_support.hpp"

#include <gtest/gtest.h>
#include "mate_len.hpp"
#include "search_state.hpp"
#include "types.h"

using komori::InitializeMap;
using komori::MultiPVInfo;
using komori::ParseEngineOption;
using komori::PVInfo;
using komori::ReadInteger;
using komori::ReadString;
using komori::Score;
using komori::SearchState;
using komori::UsiSerializer;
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

TEST(InitializeOptionsMapTest, Valid) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);
  o["USI_Hash"] = "33"s;
  o["Threads"] = "4"s;
  o["MultiPV"] = "334"s;
  o["NodesLimit"] = "33433"s;
  o["PvInterval"] = "334334"s;
  o["ScoreCalculation"] = "Dn"s;
  o["PostSearchLevel"] = "UpperBound"s;

  const auto maybe_engine_option = ParseEngineOption(o);
  ASSERT_TRUE(maybe_engine_option.has_value());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  EXPECT_EQ(maybe_engine_option->hash_mb, 33);
  EXPECT_EQ(maybe_engine_option->threads, 4);
  EXPECT_EQ(maybe_engine_option->multi_pv, 334);
  EXPECT_EQ(maybe_engine_option->nodes_limit, 33433);
  EXPECT_EQ(maybe_engine_option->pv_interval, 334334);

  EXPECT_EQ(maybe_engine_option->score_method, komori::ScoreCalculationMethod::kDn);
  EXPECT_EQ(maybe_engine_option->post_search_level, komori::PostSearchLevel::kUpperBound);
  // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(InitializeOptionsMapTest, Invalid) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);

  // 初期化後に値の範囲を変えて無理やり不正な値を入れる
  o["USI_Hash"] = USI::Option(0, 0, 100);

  EXPECT_FALSE(ParseEngineOption(o));
}

TEST(InitializeOptionsMapTest, NodesLimitSpecial) {
  USI::OptionsMap o;
  USI::init(o);
  InitializeMap(o);

  o["NodesLimit"] = "0"s;

  const auto maybe_engine_option = ParseEngineOption(o);
  ASSERT_TRUE(maybe_engine_option.has_value());
  // NOLINTBEGIN(bugprone-unchecked-optional-access)
  EXPECT_EQ(maybe_engine_option->nodes_limit, std::numeric_limits<std::uint64_t>::max());
  // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(ToUsiString, Unknown) {
  const Score score = Score::Make(komori::ScoreCalculationMethod::kDn,
                                  komori::SearchResult::MakeUnknown(33, 4, komori::kZeroMateLen, 1), true);
  EXPECT_EQ(ToUsiString(score), "cp 4");
}

TEST(ToUsiString, Proven) {
  const Score s1 = Score::MakeProven(komori::ScoreCalculationMethod::kDn, 33, true);
  EXPECT_EQ(ToUsiString(s1), "mate 33");

  const Score s2 = Score::MakeProven(komori::ScoreCalculationMethod::kDn, komori::kDepthMax, true);
  EXPECT_EQ(ToUsiString(s2), "mate 9999");
}

TEST(ToUsiString, Disproven) {
  const Score s1 = Score::MakeProven(komori::ScoreCalculationMethod::kDn, 33, false);
  EXPECT_EQ(ToUsiString(s1), "mate -33");

  const Score s2 = Score::MakeProven(komori::ScoreCalculationMethod::kDn, komori::kDepthMax, false);
  EXPECT_EQ(ToUsiString(s2), "mate -9999");
}

TEST(UsiSerializer, MessageInfo) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};

  SearchState state;
  const Move m1 = make_move(SQ_33, SQ_44, B_PAWN);  // 3c4d
  const Move m2 = make_move(SQ_34, SQ_43, W_PAWN);  // 3d4c
  state.best_move = m1;

  MultiPVInfo info;
  info.push_back(PVInfo{4, 33, std::nullopt, {m1, m2}});
  info.push_back(PVInfo{4, std::nullopt, std::nullopt, {m2, m1}});

  serializer(state, info);

  EXPECT_EQ(output,
            "info currmove 3c4d depth 4 seldepth 33 multipv 1 pv 3c4d 3d4c\n"
            "info currmove 3c4d depth 4 multipv 2 pv 3d4c 3c4d");
}

TEST(UsiSerializer, MessageOutput) {
  std::string output;
  UsiSerializer serializer{[&output](const std::string& s) { output = s; }};

  SearchState state;
  state.depth = 4;
  state.sel_depth = 33;
  state.score = Score::MakeProven(komori::ScoreCalculationMethod::kDn, 33, true);
  state.best_move = make_move(SQ_33, SQ_44, B_PAWN);
  state.nps = 334;
  state.nodes = 334334;
  state.hashfull = 0.334;
  state.elapsed_time = 334334334;

  serializer(state, "Test");

  EXPECT_EQ(output,
            "info currmove 3c4d nps 334 nodes 334334 hashfull 334 time 334334334"
            " depth 4 seldepth 33 score mate 33 string Test");
}
